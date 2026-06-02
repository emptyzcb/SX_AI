/**
 * @file music_player.cc
 * @brief HTTP MP3 download + minimp3 decode + resample + I2S playback
 *
 * Streaming pipeline:
 *   HTTP GET (HTTPS) -> chunked read -> minimp3 decode -> 16kHz resample -> I2S output
 *
 * Runs in a dedicated FreeRTOS task at priority 9 (below mm_recv=10, audio_play=11).
 */

#include "music_player.h"
#include "bsp_board.h"
#include "minimp3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

static const char *TAG = "music_player";

/* ── Buffer sizes ─────────────────────────────────────────────── */
#define HTTP_READ_BUF_SIZE   8192
#define MP3_INPUT_BUF_SIZE   16384
#define PCM_FRAME_SAMPLES    2304    /* 1152*2 stereo max */
#define RESAMPLE_BUF_SAMPLES 4096
#define STEREO_BUF_SAMPLES   4096
#define PREBUF_SAMPLES       16384   /* 1s pre-buffer at 16kHz */
#define PREBUF_MIN           1600    /* 100ms before starting I2S */
#define I2S_CHUNK_SAMPLES    320     /* 10ms at 16kHz */
#define TASK_STACK_SIZE      20480
#define TASK_PRIO            9

/* ── Player context (single instance) ──────────────────────────── */
typedef struct {
    volatile bool     running;
    volatile bool     stop_req;
    volatile music_player_state_t state;
    TaskHandle_t      task_handle;
    music_player_callback_t callback;
    void             *cb_user_data;
    char              url[512];

    esp_http_client_handle_t http_client;
    mp3dec_t          mp3d;       /* ~6.7KB, kept off task stack */

    /* PSRAM buffers */
    uint8_t  *mp3_input;
    size_t    mp3_input_len;
    int16_t  *pcm_frame;
    int16_t  *resample_buf;
    int16_t  *stereo_buf;
    int16_t  *prebuf;          /* pre-buffer: accumulate PCM before I2S */
    size_t    prebuf_len;      /* samples in prebuf */
    bool      prebuf_active;   /* still in pre-buffer phase */
} music_player_ctx_t;

static music_player_ctx_t g_player;

/* ── Helpers ──────────────────────────────────────────────────── */

static void set_state(music_player_state_t s, const char *detail)
{
    g_player.state = s;
    if (g_player.callback) {
        g_player.callback(s, detail, g_player.cb_user_data);
    }
}

static size_t resample_to_16k(const int16_t *in, size_t in_samples,
                               int src_rate, int16_t *out, size_t out_max)
{
    if (src_rate == 16000) {
        size_t n = (in_samples < out_max) ? in_samples : out_max;
        memcpy(out, in, n * sizeof(int16_t));
        return n;
    }
    float ratio = 16000.0f / (float)src_rate;
    size_t out_count = (size_t)((float)in_samples * ratio);
    if (out_count > out_max) out_count = out_max;
    for (size_t i = 0; i < out_count; i++) {
        float pos = (float)i / ratio;
        size_t idx = (size_t)pos;
        float frac = pos - (float)idx;
        if (idx + 1 < in_samples) {
            float s = (float)in[idx] * (1.0f - frac) + (float)in[idx + 1] * frac;
            if (s > 32767.0f) s = 32767.0f;
            if (s < -32768.0f) s = -32768.0f;
            out[i] = (int16_t)s;
        } else if (idx < in_samples) {
            out[i] = in[idx];
        } else {
            out[i] = 0;
        }
    }
    return out_count;
}

/* ── Player task ──────────────────────────────────────────────── */

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
    case HTTP_EVENT_ON_CONNECTED:
        break;
    case HTTP_EVENT_ON_HEADER:
        ESP_LOGD(TAG, "HTTP header: %s: %s", evt->header_key, evt->header_value);
        break;
    case HTTP_EVENT_ON_DATA:
        break;
    case HTTP_EVENT_ON_FINISH:
        break;
    case HTTP_EVENT_DISCONNECTED:
        break;
    case HTTP_EVENT_ERROR:
        ESP_LOGE(TAG, "HTTP event error");
        break;
    default:
        break;
    }
    return ESP_OK;
}

static void music_player_task(void *arg)
{
    mp3dec_init(&g_player.mp3d);
    mp3dec_frame_info_t info;
    int64_t total_decoded = 0;
    int src_sample_rate = 0;

    g_player.prebuf_active = true;
    g_player.prebuf_len = 0;

    set_state(MUSIC_STATE_DOWNLOADING, NULL);
    ESP_LOGI(TAG, "开始下载: %s", g_player.url);

    /* ── HTTP client config ── */
    esp_http_client_config_t http_cfg = {};
    http_cfg.url = g_player.url;
    http_cfg.method = HTTP_METHOD_GET;
    http_cfg.timeout_ms = 15000;
    http_cfg.buffer_size = 4096;
    http_cfg.event_handler = http_event_handler;
    http_cfg.disable_auto_redirect = false;
    http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    http_cfg.keep_alive_enable = true;

    g_player.http_client = esp_http_client_init(&http_cfg);
    if (!g_player.http_client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        set_state(MUSIC_STATE_ERROR, "HTTP init failed");
        g_player.running = false;
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(g_player.http_client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(g_player.http_client);
        g_player.http_client = NULL;
        set_state(MUSIC_STATE_ERROR, "HTTP open failed");
        g_player.running = false;
        vTaskDelete(NULL);
        return;
    }

    int content_length = esp_http_client_fetch_headers(g_player.http_client);
    int status_code = esp_http_client_get_status_code(g_player.http_client);
    ESP_LOGI(TAG, "HTTP status=%d, content_length=%d", status_code, content_length);
    if (status_code != 200) {
        ESP_LOGE(TAG, "HTTP not 200: %d", status_code);
        esp_http_client_close(g_player.http_client);
        esp_http_client_cleanup(g_player.http_client);
        g_player.http_client = NULL;
        set_state(MUSIC_STATE_ERROR, "HTTP status not 200");
        g_player.running = false;
        vTaskDelete(NULL);
        return;
    }

    g_player.mp3_input_len = 0;
    uint8_t *http_buf = NULL;
    bool http_eof = false;

    /* ── Streaming read + decode loop ── */
    while (!g_player.stop_req) {

        /* Only read from HTTP if we haven't reached EOF yet */
        if (!http_eof) {
            if (!http_buf) {
                http_buf = (uint8_t *)malloc(HTTP_READ_BUF_SIZE);
                if (!http_buf) {
                    ESP_LOGE(TAG, "HTTP read buffer alloc failed");
                    break;
                }
            }

            int rd = esp_http_client_read(g_player.http_client, (char *)http_buf, HTTP_READ_BUF_SIZE);
            if (rd < 0) {
                ESP_LOGE(TAG, "HTTP read error: %d", rd);
                break;
            }
            if (rd == 0) {
                ESP_LOGI(TAG, "HTTP EOF reached, flushing remaining %zu bytes",
                         g_player.mp3_input_len);
                http_eof = true;
            } else {
                /* Append to mp3_input */
                if (g_player.mp3_input_len + rd > MP3_INPUT_BUF_SIZE) {
                    if (g_player.mp3_input_len > 0) {
                        memmove(g_player.mp3_input, g_player.mp3_input + (g_player.mp3_input_len / 2),
                                g_player.mp3_input_len / 2);
                        g_player.mp3_input_len /= 2;
                    }
                }
                memcpy(g_player.mp3_input + g_player.mp3_input_len, http_buf, rd);
                g_player.mp3_input_len += rd;
            }
        }

        /* Decode all complete frames in accumulated data */
    decode_more:
        if (g_player.stop_req) break;

        /* EOF reached and no data left in input buffer */
        if (http_eof && g_player.mp3_input_len == 0) break;

        int samples = mp3dec_decode_frame(&g_player.mp3d,
                                           g_player.mp3_input, (int)g_player.mp3_input_len,
                                           g_player.pcm_frame, &info);

        if (samples == 0) {
            /* Need more data */
            if (http_eof) {
                /* No more data from HTTP, give up */
                break;
            }
            continue;
        }

        if (samples < 0) {
            /* Sync error — skip 1 byte and retry */
            if (g_player.mp3_input_len > 1) {
                memmove(g_player.mp3_input, g_player.mp3_input + 1,
                        g_player.mp3_input_len - 1);
                g_player.mp3_input_len--;
            }
            if (http_eof && g_player.mp3_input_len < 4) {
                break;  /* Trailing junk after EOF */
            }
            mp3dec_init(&g_player.mp3d);
            goto decode_more;
        }

        /* Consume decoded frame bytes */
        if (info.frame_bytes > 0 && info.frame_bytes <= (int)g_player.mp3_input_len) {
            size_t remaining = g_player.mp3_input_len - info.frame_bytes;
            if (remaining > 0) {
                memmove(g_player.mp3_input, g_player.mp3_input + info.frame_bytes, remaining);
            }
            g_player.mp3_input_len = remaining;
        }

        src_sample_rate = info.hz;
        total_decoded += samples;
        int channels = info.channels;

        if (!g_player.stop_req && g_player.state != MUSIC_STATE_PLAYING) {
            ESP_LOGI(TAG, "MP3: %dHz %dch %dkbps, 已解码 %lld 采样",
                     info.hz, info.channels, info.bitrate_kbps, total_decoded);
            set_state(MUSIC_STATE_PLAYING, NULL);
        }

        /* Stereo-to-mono if needed */
        if (channels == 2) {
            for (int i = 0; i < samples; i++) {
                int32_t mixed = (int32_t)g_player.pcm_frame[i * 2]
                              + (int32_t)g_player.pcm_frame[i * 2 + 1];
                g_player.pcm_frame[i] = (int16_t)(mixed / 2);
            }
        }

        /* Resample mono to 16kHz */
        size_t resampled = resample_to_16k(g_player.pcm_frame, (size_t)samples,
                                            src_sample_rate,
                                            g_player.resample_buf,
                                            RESAMPLE_BUF_SAMPLES);

        if (resampled == 0) continue;

        /* ── Pre-buffer phase: accumulate PCM before I2S ── */
        if (g_player.prebuf_active) {
            if (g_player.prebuf_len + resampled <= PREBUF_SAMPLES) {
                memcpy(g_player.prebuf + g_player.prebuf_len,
                       g_player.resample_buf, resampled * sizeof(int16_t));
                g_player.prebuf_len += resampled;
            }
            if (g_player.prebuf_len < PREBUF_MIN) continue;

            /* Flush prebuf to I2S (mono→stereo, chunked) */
            ESP_LOGI(TAG, "预缓冲完成 (%zu 采样, %.0fms), 开始播放",
                     g_player.prebuf_len, (float)g_player.prebuf_len / 16.0f);
            size_t pb_offset = 0;
            while (pb_offset < g_player.prebuf_len && !g_player.stop_req) {
                size_t chunk = g_player.prebuf_len - pb_offset;
                if (chunk > I2S_CHUNK_SAMPLES) chunk = I2S_CHUNK_SAMPLES;
                for (size_t i = 0; i < chunk; i++) {
                    g_player.stereo_buf[i * 2]     = g_player.prebuf[pb_offset + i];
                    g_player.stereo_buf[i * 2 + 1] = g_player.prebuf[pb_offset + i];
                }
                bsp_play_audio_stream((const uint8_t *)g_player.stereo_buf,
                                      chunk * 2 * sizeof(int16_t));
                pb_offset += chunk;
            }
            g_player.prebuf_active = false;
            goto decode_more;   /* 处理 mp3_input 中剩余已解码帧 */
        }

        /* ── Normal playback: mono→stereo + I2S write ── */
        size_t offset = 0;
        while (offset < resampled && !g_player.stop_req) {
            size_t chunk = resampled - offset;
            if (chunk > I2S_CHUNK_SAMPLES) chunk = I2S_CHUNK_SAMPLES;

            for (size_t i = 0; i < chunk; i++) {
                g_player.stereo_buf[i * 2]     = g_player.resample_buf[offset + i];
                g_player.stereo_buf[i * 2 + 1] = g_player.resample_buf[offset + i];
            }

            bsp_play_audio_stream((const uint8_t *)g_player.stereo_buf,
                                  chunk * 2 * sizeof(int16_t));
            offset += chunk;
        }

        goto decode_more;
    }

    /* ── Flush partial prebuffer if HTTP ended before PREBUF_MIN ── */
    if (g_player.prebuf_active && g_player.prebuf_len > 0 && !g_player.stop_req) {
        size_t pb_offset = 0;
        while (pb_offset < g_player.prebuf_len) {
            size_t chunk = g_player.prebuf_len - pb_offset;
            if (chunk > I2S_CHUNK_SAMPLES) chunk = I2S_CHUNK_SAMPLES;
            for (size_t i = 0; i < chunk; i++) {
                g_player.stereo_buf[i * 2]     = g_player.prebuf[pb_offset + i];
                g_player.stereo_buf[i * 2 + 1] = g_player.prebuf[pb_offset + i];
            }
            bsp_play_audio_stream((const uint8_t *)g_player.stereo_buf,
                                  chunk * 2 * sizeof(int16_t));
            pb_offset += chunk;
        }
        g_player.prebuf_active = false;
    }

    /* ── Determine final state before cleanup ── */
    music_player_state_t final_state;
    const char *final_detail = NULL;
    if (g_player.stop_req) {
        ESP_LOGI(TAG, "音乐播放被中断 (解码了 %lld 采样)", total_decoded);
        final_state = MUSIC_STATE_FINISHED;
    } else if (total_decoded > 0) {
        ESP_LOGI(TAG, "音乐播放完毕 (%lld 采样, %.1f 秒)",
                 total_decoded, (double)total_decoded / 16000.0);
        final_state = MUSIC_STATE_FINISHED;
    } else {
        ESP_LOGE(TAG, "未能解码任何音频数据");
        final_state = MUSIC_STATE_ERROR;
        final_detail = "No audio decoded";
    }

    /* ── Cleanup: HTTP + I2S ── */
    free(http_buf);
    esp_http_client_handle_t client = g_player.http_client;
    g_player.http_client = NULL;
    if (client) {
        esp_http_client_cleanup(client);
    }
    bsp_audio_flush_tx_dma();

    /* ── Signal completion BEFORE callback, so main loop sees consistent state ── */
    g_player.running = false;
    set_state(final_state, final_detail);
    vTaskDelete(NULL);
}

/* ── Public API ───────────────────────────────────────────────── */

esp_err_t music_player_init(void)
{
    if (g_player.mp3_input) return ESP_OK;  /* Already initialized */

    g_player.mp3_input    = (uint8_t *)malloc(MP3_INPUT_BUF_SIZE);
    g_player.pcm_frame    = (int16_t *)malloc(PCM_FRAME_SAMPLES * sizeof(int16_t));
    g_player.resample_buf = (int16_t *)malloc(RESAMPLE_BUF_SAMPLES * sizeof(int16_t));
    g_player.stereo_buf   = (int16_t *)malloc(STEREO_BUF_SAMPLES * sizeof(int16_t));
    g_player.prebuf       = (int16_t *)malloc(PREBUF_SAMPLES * sizeof(int16_t));

    if (!g_player.mp3_input || !g_player.pcm_frame
        || !g_player.resample_buf || !g_player.stereo_buf || !g_player.prebuf) {
        ESP_LOGE(TAG, "PSRAM buffer allocation failed");
        free(g_player.mp3_input);
        free(g_player.pcm_frame);
        free(g_player.resample_buf);
        free(g_player.stereo_buf);
        free(g_player.prebuf);
        memset(&g_player, 0, sizeof(g_player));
        return ESP_ERR_NO_MEM;
    }

    g_player.running = false;
    g_player.state = MUSIC_STATE_IDLE;
    g_player.prebuf_len = 0;
    ESP_LOGI(TAG, "音乐播放器已初始化 (%zu KB PSRAM)",
             (MP3_INPUT_BUF_SIZE + PCM_FRAME_SAMPLES * 2
              + RESAMPLE_BUF_SAMPLES * 2 + STEREO_BUF_SAMPLES * 2
              + PREBUF_SAMPLES * 2) / 1024);
    return ESP_OK;
}

esp_err_t music_player_play(const char *url,
                            music_player_callback_t callback,
                            void *user_data)
{
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;
    if (g_player.running) return ESP_ERR_INVALID_STATE;

    size_t url_len = strlen(url);
    if (url_len >= sizeof(g_player.url)) {
        ESP_LOGE(TAG, "URL too long (%zu chars)", url_len);
        return ESP_ERR_INVALID_ARG;
    }

    g_player.stop_req = false;
    g_player.running = true;
    g_player.state = MUSIC_STATE_IDLE;
    g_player.callback = callback;
    g_player.cb_user_data = user_data;
    g_player.http_client = NULL;
    snprintf(g_player.url, sizeof(g_player.url), "%s", url);

    BaseType_t ret = xTaskCreate(music_player_task, "music_play",
                                  TASK_STACK_SIZE, NULL, TASK_PRIO,
                                  &g_player.task_handle);
    if (ret != pdPASS) {
        g_player.running = false;
        ESP_LOGE(TAG, "Failed to create music task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void music_player_stop(void)
{
    if (!g_player.running) return;
    g_player.stop_req = true;
    if (g_player.http_client) {
        esp_http_client_close(g_player.http_client);
    }
}

bool music_player_is_playing(void)
{
    return g_player.running;
}

music_player_state_t music_player_get_state(void)
{
    return g_player.state;
}
