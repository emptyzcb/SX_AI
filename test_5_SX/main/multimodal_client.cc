/**
 * @file multimodal_client.cc
 * @brief 阿里云百炼多模态交互协议客户端实现
 *
 * 使用原生 lwip socket + mbedtls TLS + 手动 WebSocket 帧编解码。
 * 音频通过二进制帧直传 (PCM16)，不再使用 Base64 编码。
 *
 * 协议: https://help.aliyun.com/zh/model-studio/multimodal-interaction-protocol
 * 端点: wss://dashscope.aliyuncs.com/api-ws/v1/inference
 */

extern "C" {
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
}

#include "multimodal_client.h"

static const char* TAG = "MultimodalAPI";

/* ── 默认配置 ───────────────────────────────────────────────── */
#define DEFAULT_VOICE          "longxiaochun_v3"
#define DEFAULT_HOST           "dashscope.aliyuncs.com"
#define DEFAULT_PORT           443
#define DEFAULT_PATH           "/api-ws/v1/inference"
#define DEFAULT_INPUT_RATE     16000
#define DEFAULT_OUTPUT_RATE    24000

/* ── 缓冲区常量 ─────────────────────────────────────────────── */
#define RING_BUF_SIZE          786432   // 768KB (~32秒@24kHz mono, 吸收突发下发)
#define JSON_BUF_SIZE          4096
#define RECV_BUF_SIZE          65536
#define SEND_FRAME_BUF_SIZE    3000
#define RECV_TASK_STACK        10240
#define HEARTBEAT_INTERVAL_MS  30000    // 30s (服务端 60s 超时)

/* ── 事件组标志位 ──────────────────────────────────────────── */
#define BIT_CONNECTED     (1 << 0)
#define BIT_SESSION_READY (1 << 1)
#define BIT_DISCONNECTED  (1 << 2)
#define BIT_STOP_REQUEST  (1 << 3)

/* ── WebSocket 协议常量 ─────────────────────────────────────── */
#define WS_OPCODE_TEXT   0x1
#define WS_OPCODE_BINARY 0x2
#define WS_OPCODE_CLOSE  0x8
#define WS_OPCODE_PING   0x9
#define WS_OPCODE_PONG   0xA
#define WS_FIN_BIT       0x80
#define WS_MASK_BIT      0x80

/* ── 内部结构体 ─────────────────────────────────────────────── */

struct multimodal_client {
    /* 配置 */
    multimodal_config_t config;
    char api_key[128];
    char app_id[64];
    char workspace_id[64];
    char voice[32];
    char ws_host[64];
    char task_id[40];       // 36-char UUID + null
    char dialog_id[40];     // 当前会话 dialog_id
    char device_id[40];     // 设备 UUID
    int input_rate;
    int output_rate;

    /* 原生 TLS 连接 */
    esp_tls_t* tls;
    TaskHandle_t recv_task;
    TaskHandle_t heartbeat_task;
    volatile bool ws_connected;
    volatile bool stop_requested;
    volatile bool discard_audio;

    /* 发送帧缓冲区 */
    uint8_t* send_frame_buf;
    SemaphoreHandle_t send_mutex;

    /* 状态 */
    volatile multimodal_state_t state;
    char last_error[256];
    volatile bool audio_responding;  // 在 RespondingStarted/RespondingEnded 之间

    /* 待发送文本: interrupt_with_text() 写入, send_start() 消费并清空 */
    char pending_input_text[256];

    /* 同步 */
    EventGroupHandle_t event_group;
    SemaphoreHandle_t audio_mutex;
    SemaphoreHandle_t state_mutex;
    SemaphoreHandle_t audio_semaphore;  // 数据就绪信号量, 唤醒播放任务
    SemaphoreHandle_t backpressure_sem; // 背压信号量: recv 任务等待缓冲区空间,
                                        // 由播放任务(消费数据)或中断(discard_incoming)给出

    /* 音频输出环形缓冲区 */
    int16_t* ring_buf;
    volatile size_t ring_write;
    volatile size_t ring_read;
    size_t ring_size;

    /* 接收缓冲区 */
    uint8_t recv_buf[RECV_BUF_SIZE];
    size_t recv_buf_len;

    /* 回调 */
    multimodal_event_callback_t event_cb;
    void* event_user_data;
};

/* ── 前向声明 ───────────────────────────────────────────────── */
static void recv_task_func(void* arg);
static void heartbeat_task_func(void* arg);
static esp_err_t send_start(multimodal_client_t* c);
static void process_json_message(multimodal_client_t* c, const char* json, size_t len);
static void dispatch_event(multimodal_client_t* c, multimodal_event_t event,
                           const uint8_t* data, size_t len);
static void clear_ring_buffer(multimodal_client_t* c);
static int ws_send_frame(multimodal_client_t* c, int opcode, const uint8_t* data, size_t len);

/* ── JSON 解析缓冲区 (静态, 跨连接复用, do_connect 中清零) ──── */
static char json_accum[65536];
static size_t json_accum_len = 0;

/* ── 工具函数 ────────────────────────────────────────────────── */

static void set_state(multimodal_client_t* c, multimodal_state_t new_state)
{
    if (xSemaphoreTake(c->state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        c->state = new_state;
        xSemaphoreGive(c->state_mutex);
    }
}

static void dispatch_event(multimodal_client_t* c, multimodal_event_t event,
                           const uint8_t* data, size_t len)
{
    if (c->event_cb) {
        c->event_cb(event, data, len, c->event_user_data);
    }
}

static void clear_ring_buffer(multimodal_client_t* c)
{
    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        c->ring_write = 0;
        c->ring_read  = 0;
        if (c->ring_buf) memset(c->ring_buf, 0, c->ring_size * sizeof(int16_t));
        xSemaphoreGive(c->audio_mutex);
    }
}

static void generate_uuid(char* buf, size_t bufsz)
{
    /* 生成 36 字符 UUID v4 风格 */
    const char hex[] = "0123456789abcdef";
    uint8_t rnd[16];
    esp_fill_random(rnd, 16);
    rnd[6] = (rnd[6] & 0x0f) | 0x40;  // version 4
    rnd[8] = (rnd[8] & 0x3f) | 0x80;  // variant 1

    size_t pos = 0;
    for (int i = 0; i < 16 && pos < bufsz - 1; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) buf[pos++] = '-';
        buf[pos++] = hex[rnd[i] >> 4];
        buf[pos++] = hex[rnd[i] & 0x0f];
    }
    buf[pos] = '\0';
}

/* ── 创建 / 销毁 ─────────────────────────────────────────────── */

multimodal_client_t* multimodal_client_create(const multimodal_config_t* config)
{
    multimodal_client_t* c = (multimodal_client_t*)calloc(1, sizeof(multimodal_client_t));
    if (!c) return NULL;

    c->input_rate  = config->input_sample_rate  ? config->input_sample_rate  : DEFAULT_INPUT_RATE;
    c->output_rate = config->output_sample_rate ? config->output_sample_rate : DEFAULT_OUTPUT_RATE;

    snprintf(c->api_key, sizeof(c->api_key), "%s",
             config->api_key ? config->api_key : "");
    snprintf(c->app_id, sizeof(c->app_id), "%s",
             config->app_id ? config->app_id : "");
    snprintf(c->workspace_id, sizeof(c->workspace_id), "%s",
             config->workspace_id ? config->workspace_id : "");
    snprintf(c->voice, sizeof(c->voice), "%s",
             config->voice && config->voice[0] ? config->voice : DEFAULT_VOICE);
    snprintf(c->ws_host, sizeof(c->ws_host), "%s",
             config->url ? config->url : DEFAULT_HOST);

    generate_uuid(c->task_id, sizeof(c->task_id));
    generate_uuid(c->device_id, sizeof(c->device_id));

    c->event_group = xEventGroupCreate();
    c->audio_mutex = xSemaphoreCreateMutex();
    c->state_mutex = xSemaphoreCreateMutex();
    c->send_mutex  = xSemaphoreCreateMutex();
    c->audio_semaphore = xSemaphoreCreateBinary();
    c->backpressure_sem = xSemaphoreCreateBinary();

    c->ring_size = RING_BUF_SIZE;
    c->ring_buf  = (int16_t*)malloc(c->ring_size * sizeof(int16_t));
    if (!c->ring_buf) {
        ESP_LOGE(TAG, "分配环形缓冲区失败");
        free(c);
        return NULL;
    }
    clear_ring_buffer(c);

    c->send_frame_buf = (uint8_t*)malloc(SEND_FRAME_BUF_SIZE);
    if (!c->send_frame_buf) {
        ESP_LOGE(TAG, "分配发送帧缓冲区失败");
        free(c->ring_buf);
        free(c);
        return NULL;
    }

    c->state = MM_STATE_DISCONNECTED;

    ESP_LOGI(TAG, "客户端创建成功 voice=%s app_id=%s workspace_id=%s task_id=%s",
             c->voice, c->app_id, c->workspace_id, c->task_id);
    return c;
}

void multimodal_client_destroy(multimodal_client_t* c)
{
    if (!c) return;
    multimodal_client_disconnect(c);

    if (c->ring_buf)       free(c->ring_buf);
    if (c->send_frame_buf) free(c->send_frame_buf);
    if (c->event_group)       vEventGroupDelete(c->event_group);
    if (c->audio_mutex)       vSemaphoreDelete(c->audio_mutex);
    if (c->state_mutex)       vSemaphoreDelete(c->state_mutex);
    if (c->send_mutex)        vSemaphoreDelete(c->send_mutex);
    if (c->audio_semaphore)   vSemaphoreDelete(c->audio_semaphore);
    if (c->backpressure_sem)  vSemaphoreDelete(c->backpressure_sem);

    free(c);
    ESP_LOGI(TAG, "客户端已销毁");
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket 帧发送
 * ═══════════════════════════════════════════════════════════════ */

static int ws_send_frame(multimodal_client_t* c, int opcode, const uint8_t* data, size_t len)
{
    if (!c || !c->tls || !c->ws_connected) return -1;
    if (len + 10 > SEND_FRAME_BUF_SIZE) return -1;

    if (xSemaphoreTake(c->send_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "获取发送锁超时 (1秒)");
        return -1;
    }

    uint8_t* buf = c->send_frame_buf;
    size_t pos = 0;

    buf[pos++] = WS_FIN_BIT | (opcode & 0x0F);

    uint8_t mask_key[4];
    esp_fill_random(mask_key, 4);

    if (len <= 125) {
        buf[pos++] = WS_MASK_BIT | (uint8_t)len;
    } else if (len <= 65535) {
        buf[pos++] = WS_MASK_BIT | 126;
        buf[pos++] = (uint8_t)(len >> 8);
        buf[pos++] = (uint8_t)(len & 0xFF);
    } else {
        buf[pos++] = WS_MASK_BIT | 127;
        for (int i = 7; i >= 0; i--) buf[pos++] = (uint8_t)(len >> (i * 8));
    }

    memcpy(buf + pos, mask_key, 4);
    pos += 4;

    for (size_t i = 0; i < len; i++) {
        buf[pos++] = data[i] ^ mask_key[i % 4];
    }

    int total = pos;
    int written = 0;
    while (written < total) {
        int ret = esp_tls_conn_write(c->tls, buf + written, total - written);
        if (ret <= 0) {
            ESP_LOGE(TAG, "TLS 写入失败: %d", ret);
            c->ws_connected = false;
            xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
            xEventGroupSetBits(c->event_group, BIT_DISCONNECTED);
            xSemaphoreGive(c->send_mutex);
            return -1;
        }
        written += ret;
    }

    xSemaphoreGive(c->send_mutex);
    return total;
}

/* ═══════════════════════════════════════════════════════════════
 * 环形缓冲区辅助 (提前定义, handle_ws_frame 背压机制需要)
 * ═══════════════════════════════════════════════════════════════ */

static size_t ring_available(multimodal_client_t* c)
{
    if (c->ring_write >= c->ring_read) {
        return c->ring_write - c->ring_read;
    }
    return c->ring_size - c->ring_read + c->ring_write;
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket 帧解析
 * ═══════════════════════════════════════════════════════════════ */

static void handle_ws_frame(multimodal_client_t* c, const uint8_t* data, size_t len)
{
    if (len < 2) return;

    uint8_t opcode = data[0] & 0x0F;
    uint8_t fin    = (data[0] & 0x80) ? 1 : 0;
    uint8_t masked = (data[1] & 0x80) ? 1 : 0;
    size_t payload_len = data[1] & 0x7F;
    size_t header_len = 2;

    if (payload_len == 126) {
        if (len < 4) return;
        payload_len = ((size_t)data[2] << 8) | data[3];
        header_len = 4;
    } else if (payload_len == 127) {
        if (len < 10) return;
        payload_len = 0;
        for (int i = 0; i < 8; i++) {
            payload_len = (payload_len << 8) | data[2 + i];
        }
        header_len = 10;
    }

    if (payload_len > RECV_BUF_SIZE) {
        ESP_LOGW(TAG, "WebSocket 帧过大: %d 字节", (int)payload_len);
        return;
    }

    size_t mask_offset = header_len;
    if (masked) header_len += 4;

    if (len < header_len + payload_len) return;

    const uint8_t* payload = data + header_len;

    if (masked) {
        uint8_t* payload_mut = (uint8_t*)payload;
        const uint8_t* mask_key = data + mask_offset;
        for (size_t i = 0; i < payload_len; i++) {
            payload_mut[i] ^= mask_key[i % 4];
        }
    }

    switch (opcode) {
    case WS_OPCODE_TEXT:
        if (fin) {
            ESP_LOGD(TAG, "收到文本帧: %.*s", (int)payload_len, (const char*)payload);
            process_json_message(c, (const char*)payload, payload_len);
        } else {
            if (c->recv_buf_len + payload_len < sizeof(c->recv_buf)) {
                memcpy(c->recv_buf + c->recv_buf_len, payload, payload_len);
                c->recv_buf_len += payload_len;
            }
        }
        break;

    case WS_OPCODE_BINARY:
        /* 二进制帧: TTS 音频 (24kHz PCM16)，服务端在 RespondingStarted 后下发 */
        {
            size_t samples = payload_len / sizeof(int16_t);
            ESP_LOGD(TAG, "收到二进制音频: %d 字节 (%d samples)", (int)payload_len, (int)samples);

            /* 丢弃模式下完全跳过: 不写入环形缓冲区, 不触发任何事件.
               中断/停止后旧响应残留的二进制帧必须完全忽略,
               否则会与新一轮响应的音频混合导致"双音". */
            if (c->discard_audio) {
                ESP_LOGD(TAG, "丢弃旧响应音频 %d 字节", (int)payload_len);
                break;
            }

            if (!c->audio_responding) {
                ESP_LOGI(TAG, "首帧二进制音频, 自动触发响应开始");
                c->audio_responding = true;
                clear_ring_buffer(c);
                set_state(c, MM_STATE_RESPONDING);
                dispatch_event(c, MM_EVENT_RESPONDING_STARTED, NULL, 0);
            }

            {
                const int16_t* pcm = (const int16_t*)payload;
                size_t written = 0;

                while (written < samples) {
                    if (!c->ws_connected || c->stop_requested || c->discard_audio) {
                        ESP_LOGD(TAG, "连接关闭/停止/丢弃, 中止写入");
                        break;
                    }

                    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                        size_t used = ring_available(c);
                        size_t free_space = c->ring_size - 1 - used;

                        if (free_space == 0) {
                            /* 环形缓冲区满, 等待播放任务消费或中断唤醒.
                               用信号量而非 vTaskDelay, 中断时 discard_incoming
                               会 give 此信号量立即唤醒 recv 任务去读 socket. */
                            xSemaphoreGive(c->audio_mutex);
                            xSemaphoreTake(c->backpressure_sem, pdMS_TO_TICKS(10));
                            continue;
                        }

                        size_t chunk = samples - written;
                        if (chunk > free_space) chunk = free_space;

                        for (size_t i = 0; i < chunk; i++) {
                            c->ring_buf[c->ring_write] = pcm[written + i];
                            c->ring_write = (c->ring_write + 1) % c->ring_size;
                        }
                        written += chunk;
                        xSemaphoreGive(c->audio_mutex);

                        if (chunk > 0) {
                            xSemaphoreGive(c->audio_semaphore);
                        }
                    }
                }

                if (written < samples && !c->discard_audio) {
                    ESP_LOGW(TAG, "缓冲区满, 已写 %d / %d 样本", (int)written, (int)samples);
                }
            }

            dispatch_event(c, MM_EVENT_AUDIO_DELTA, payload, payload_len);
        }
        break;

    case WS_OPCODE_CLOSE:
        ESP_LOGI(TAG, "收到 WebSocket Close 帧");
        ws_send_frame(c, WS_OPCODE_CLOSE, NULL, 0);
        c->ws_connected = false;
        xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
        xEventGroupSetBits(c->event_group, BIT_DISCONNECTED);
        set_state(c, MM_STATE_DISCONNECTED);
        dispatch_event(c, MM_EVENT_DISCONNECTED, NULL, 0);
        break;

    case WS_OPCODE_PING:
        ws_send_frame(c, WS_OPCODE_PONG, payload, payload_len);
        break;

    case WS_OPCODE_PONG:
        break;

    case 0x0:
        /* 分片延续帧 */
        if (c->recv_buf_len + payload_len < sizeof(c->recv_buf)) {
            memcpy(c->recv_buf + c->recv_buf_len, payload, payload_len);
            c->recv_buf_len += payload_len;
        }
        if (fin) {
            ESP_LOGD(TAG, "收到分片文本: %.*s", (int)c->recv_buf_len, (const char*)c->recv_buf);
            process_json_message(c, (const char*)c->recv_buf, c->recv_buf_len);
            c->recv_buf_len = 0;
        }
        break;

    default:
        ESP_LOGW(TAG, "未知 WebSocket opcode: %02X", opcode);
        break;
    }
}

/* ═══════════════════════════════════════════════════════════════
 * TLS 接收 → WebSocket 帧解析
 * ═══════════════════════════════════════════════════════════════ */

static int ws_read_and_parse(multimodal_client_t* c)
{
    uint8_t buf[1024];
    int ret = esp_tls_conn_read(c->tls, buf, sizeof(buf));
    if (ret <= 0) return ret;

    if (c->recv_buf_len + (size_t)ret > sizeof(c->recv_buf)) {
        ESP_LOGE(TAG, "接收缓冲区溢出");
        c->recv_buf_len = 0;
        return -1;
    }
    memcpy(c->recv_buf + c->recv_buf_len, buf, ret);
    c->recv_buf_len += ret;

    while (c->recv_buf_len >= 2 && !c->stop_requested) {
        size_t payload_len = c->recv_buf[1] & 0x7F;
        size_t header_len = 2;

        if (payload_len == 126) {
            if (c->recv_buf_len < 4) break;
            payload_len = ((size_t)c->recv_buf[2] << 8) | c->recv_buf[3];
            header_len = 4;
        } else if (payload_len == 127) {
            if (c->recv_buf_len < 10) break;
            payload_len = 0;
            for (int i = 0; i < 8; i++) {
                payload_len = (payload_len << 8) | c->recv_buf[2 + i];
            }
            header_len = 10;
        }

        if (c->recv_buf[1] & 0x80) header_len += 4;
        if (payload_len > RECV_BUF_SIZE) {
            ESP_LOGW(TAG, "帧过大: %d 字节", (int)payload_len);
            c->recv_buf_len = 0;
            return 1;
        }

        size_t frame_len = header_len + payload_len;
        if (c->recv_buf_len < frame_len) break;

        handle_ws_frame(c, c->recv_buf, frame_len);

        if (c->recv_buf_len > frame_len) {
            memmove(c->recv_buf, c->recv_buf + frame_len, c->recv_buf_len - frame_len);
        }
        c->recv_buf_len -= frame_len;
    }

    return ret;
}

/* ═══════════════════════════════════════════════════════════════
 * 接收任务
 * ═══════════════════════════════════════════════════════════════ */

static void recv_task_func(void* arg)
{
    multimodal_client_t* c = (multimodal_client_t*)arg;
    ESP_LOGI(TAG, "接收任务启动");

    while (!c->stop_requested) {
        int ret = ws_read_and_parse(c);
        if (ret < 0) {
            if (!c->stop_requested) {
                ESP_LOGI(TAG, "TLS 读取失败, 连接断开");
                c->ws_connected = false;
                xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
                xEventGroupSetBits(c->event_group, BIT_DISCONNECTED);
                set_state(c, MM_STATE_DISCONNECTED);
                dispatch_event(c, MM_EVENT_DISCONNECTED, NULL, 0);
            }
            break;
        }
    }

    ESP_LOGI(TAG, "接收任务退出");
    vTaskDelete(NULL);
}

/* ═══════════════════════════════════════════════════════════════
 * 心跳任务 — 每 30s 发送 HeartBeat 防止 60s 超时断开
 * 首次心跳延迟 10s, 之后按 HEARTBEAT_INTERVAL_MS 间隔发送
 * ═══════════════════════════════════════════════════════════════ */

static void heartbeat_task_func(void* arg)
{
    multimodal_client_t* c = (multimodal_client_t*)arg;
    ESP_LOGI(TAG, "心跳任务启动, 间隔 %d ms", HEARTBEAT_INTERVAL_MS);

    bool first = true;

    while (!c->stop_requested) {
        vTaskDelay(pdMS_TO_TICKS(first ? 10000 : HEARTBEAT_INTERVAL_MS));
        first = false;
        if (c->stop_requested) break;
        if (!c->ws_connected) continue;

        char json[256];
        int n = snprintf(json, sizeof(json),
            "{"
            "\"header\":{"
                "\"action\":\"continue-task\","
                "\"task_id\":\"%s\","
                "\"streaming\":\"duplex\""
            "},"
            "\"payload\":{"
                "\"input\":{"
                    "\"directive\":\"HeartBeat\""
                "}"
            "}"
            "}", c->task_id);

        if (n > 0 && n < (int)sizeof(json)) {
            int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
            if (sent > 0) {
                ESP_LOGD(TAG, "HeartBeat 已发送");
            }
        }
    }

    ESP_LOGI(TAG, "心跳任务退出");
    vTaskDelete(NULL);
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket HTTP Upgrade
 * ═══════════════════════════════════════════════════════════════ */

static esp_err_t ws_http_upgrade(multimodal_client_t* c)
{
    uint8_t rnd[16];
    esp_fill_random(rnd, 16);
    unsigned char ws_key_b64[32];
    size_t b64_len = 0;
    mbedtls_base64_encode(ws_key_b64, sizeof(ws_key_b64), &b64_len, rnd, 16);

    char req[1024];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Bearer %s\r\n"
        "User-Agent: ESP32-S3-MultimodalClient/1.0\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        DEFAULT_PATH, c->ws_host, c->api_key, (const char*)ws_key_b64);

    if (req_len < 0 || req_len >= (int)sizeof(req)) {
        ESP_LOGE(TAG, "HTTP 请求过长");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "发送 HTTP Upgrade: %s...", req);

    int written = 0;
    while (written < req_len) {
        int ret = esp_tls_conn_write(c->tls, req + written, req_len - written);
        if (ret <= 0) {
            ESP_LOGE(TAG, "发送 HTTP Upgrade 失败: %d", ret);
            return ESP_FAIL;
        }
        written += ret;
    }

    char resp[2048];
    int resp_len = 0;
    int64_t start = esp_timer_get_time();
    while (resp_len < (int)sizeof(resp) - 1) {
        int ret = esp_tls_conn_read(c->tls, (uint8_t*)(resp + resp_len), sizeof(resp) - 1 - resp_len);
        if (ret < 0) {
            ESP_LOGE(TAG, "读取 HTTP 响应失败: %d", ret);
            return ESP_FAIL;
        }
        if (ret == 0) {
            if (esp_timer_get_time() - start > 10000000) {
                ESP_LOGE(TAG, "HTTP 响应超时");
                return ESP_FAIL;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        resp_len += ret;
        resp[resp_len] = '\0';
        if (strstr(resp, "\r\n\r\n")) break;
    }

    ESP_LOGI(TAG, "HTTP 响应: %.200s", resp);

    if (strstr(resp, "101") == NULL && strstr(resp, "200") == NULL) {
        ESP_LOGE(TAG, "WebSocket Upgrade 失败: %.200s", resp);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "WebSocket Upgrade 成功");
    return ESP_OK;
}

/* ═══════════════════════════════════════════════════════════════
 * 连接管理
 * ═══════════════════════════════════════════════════════════════ */

static void do_connect(multimodal_client_t* c)
{
    if (!c || strlen(c->api_key) == 0) return;

    /* 每次连接生成新 task_id */
    generate_uuid(c->task_id, sizeof(c->task_id));

    /* 清空跨连接残留的 JSON 解析缓冲区, 防止旧连接碎片污染新消息 */
    json_accum_len = 0;

    esp_tls_cfg_t tls_cfg = {};
    tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    tls_cfg.timeout_ms = 15000;  // 15s (与30s心跳匹配, 快速发现断连)
    tls_cfg.non_block = false;

    ESP_LOGI(TAG, "正在连接 %s:%d...", c->ws_host, DEFAULT_PORT);

    c->tls = esp_tls_init();
    if (!c->tls) {
        ESP_LOGE(TAG, "esp_tls_init 失败");
        dispatch_event(c, MM_EVENT_ERROR, (const uint8_t*)"TLS init failed", 14);
        return;
    }
    int tls_ret = esp_tls_conn_new_sync(c->ws_host, strlen(c->ws_host),
                                         DEFAULT_PORT, &tls_cfg, c->tls);
    if (tls_ret != 1) {
        ESP_LOGE(TAG, "TLS 连接失败: %d", tls_ret);
        snprintf(c->last_error, sizeof(c->last_error), "TLS connection failed: %d", tls_ret);
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        dispatch_event(c, MM_EVENT_ERROR, (const uint8_t*)"TLS connection failed", 20);
        return;
    }

    ESP_LOGI(TAG, "TLS 握手成功");

    if (ws_http_upgrade(c) != ESP_OK) {
        ESP_LOGE(TAG, "WebSocket Upgrade 失败");
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        snprintf(c->last_error, sizeof(c->last_error), "WebSocket upgrade failed");
        dispatch_event(c, MM_EVENT_ERROR, (const uint8_t*)"WebSocket upgrade failed", 23);
        return;
    }

    c->ws_connected = true;
    c->stop_requested = false;
    c->recv_buf_len = 0;
    c->audio_responding = false;
    xEventGroupSetBits(c->event_group, BIT_CONNECTED);
    set_state(c, MM_STATE_CONNECTED);
    dispatch_event(c, MM_EVENT_CONNECTED, NULL, 0);

    /* 创建接收任务 */
    if (xTaskCreate(recv_task_func, "mm_recv", RECV_TASK_STACK,
                    c, 10, &c->recv_task) != pdPASS) {
        ESP_LOGE(TAG, "创建接收任务失败");
        c->ws_connected = false;
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        return;
    }

    /* 创建心跳任务 */
    if (xTaskCreate(heartbeat_task_func, "mm_hb", 3072,
                    c, 5, &c->heartbeat_task) != pdPASS) {
        ESP_LOGW(TAG, "创建心跳任务失败");
    }

    /* 发送 Start 消息 */
    send_start(c);
}

esp_err_t multimodal_client_connect(multimodal_client_t* c)
{
    if (!c || strlen(c->api_key) == 0 || strlen(c->app_id) == 0)
        return ESP_ERR_INVALID_ARG;

    if (c->tls) {
        ESP_LOGW(TAG, "已连接, 先断开");
        multimodal_client_disconnect(c);
    }

    c->ws_connected = false;
    c->recv_buf_len = 0;
    set_state(c, MM_STATE_CONNECTING);
    clear_ring_buffer(c);

    do_connect(c);

    return c->ws_connected ? ESP_OK : ESP_FAIL;
}

void multimodal_client_disconnect(multimodal_client_t* c)
{
    if (!c) return;

    c->stop_requested = true;
    xEventGroupSetBits(c->event_group, BIT_STOP_REQUEST);

    /* 发送 Stop 消息 */
    if (c->tls && c->ws_connected) {
        char json[256];
        int n = snprintf(json, sizeof(json),
            "{"
            "\"header\":{"
                "\"action\":\"finish-task\","
                "\"task_id\":\"%s\","
                "\"streaming\":\"duplex\""
            "},"
            "\"payload\":{"
                "\"input\":{"
                    "\"directive\":\"Stop\""
                "}"
            "}"
            "}", c->task_id);
        if (n > 0 && n < (int)sizeof(json)) {
            ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
        }
        ws_send_frame(c, WS_OPCODE_CLOSE, NULL, 0);
    }

    /* 两个任务都自删 (vTaskDelete(NULL)), 不可对其调用 vTaskDelete().
       顺序关键: 先终止心跳 (可能在 ws_send_frame 中), 再销毁 TLS
       (唤醒 recv_task), 避免心跳写已销毁的 TLS 连接. */
    if (c->heartbeat_task) {
        xTaskAbortDelay(c->heartbeat_task);
        vTaskDelay(pdMS_TO_TICKS(20));  // 心跳任务应在 abort 后立即退出
        c->heartbeat_task = NULL;
    }
    if (c->tls) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }
    if (c->recv_task) {
        vTaskDelay(pdMS_TO_TICKS(50));  // TLS 已销毁, read 应立即返回错误
        c->recv_task = NULL;
    }

    c->ws_connected = false;
    c->audio_responding = false;
    set_state(c, MM_STATE_DISCONNECTED);
    xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
    ESP_LOGI(TAG, "已断开连接");
}

esp_err_t multimodal_client_reconnect(multimodal_client_t* c)
{
    if (!c) return ESP_ERR_INVALID_ARG;

    ESP_LOGI(TAG, "正在重连...");

    c->stop_requested = true;
    xEventGroupSetBits(c->event_group, BIT_STOP_REQUEST);

    /* 先销毁 TLS 唤醒阻塞在 esp_tls_conn_read 中的 recv_task */
    if (c->tls) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }

    /* heartbeat_task 自删, 用 xTaskAbortDelay 唤醒后用 delay 等它退出.
       避免 vTaskDelete() 双重删除. */
    if (c->heartbeat_task) {
        xTaskAbortDelay(c->heartbeat_task);
        vTaskDelay(pdMS_TO_TICKS(20));
        c->heartbeat_task = NULL;
    }

    /* 等待旧 recv_task 退出 (TLS 已销毁, read 应立即返回错误) */
    if (c->recv_task) {
        vTaskDelay(pdMS_TO_TICKS(100));
        c->recv_task = NULL;
    }

    c->ws_connected = false;
    c->audio_responding = false;
    clear_ring_buffer(c);
    xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY | BIT_DISCONNECTED | BIT_STOP_REQUEST);

    do_connect(c);

    return c->ws_connected ? ESP_OK : ESP_FAIL;
}

bool multimodal_client_is_ready(multimodal_client_t* c)
{
    if (!c) return false;
    EventBits_t bits = xEventGroupGetBits(c->event_group);
    return (bits & BIT_SESSION_READY) != 0;
}

multimodal_state_t multimodal_client_get_state(multimodal_client_t* c)
{
    multimodal_state_t s = MM_STATE_DISCONNECTED;
    if (c && xSemaphoreTake(c->state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s = c->state;
        xSemaphoreGive(c->state_mutex);
    }
    return s;
}

const char* multimodal_client_get_last_error(multimodal_client_t* c)
{
    return c ? c->last_error : "";
}

/* ═══════════════════════════════════════════════════════════════
 * 会话管理 — Start 消息
 * ═══════════════════════════════════════════════════════════════ */

static esp_err_t send_start(multimodal_client_t* c)
{
    char json[JSON_BUF_SIZE];
    int n;

    if (c->pending_input_text[0]) {
        n = snprintf(json, sizeof(json),
            "{"
            "\"header\":{"
                "\"action\":\"run-task\","
                "\"task_id\":\"%s\","
                "\"streaming\":\"duplex\""
            "},"
            "\"payload\":{"
                "\"task_group\":\"aigc\","
                "\"task\":\"multimodal-generation\","
                "\"function\":\"generation\","
                "\"model\":\"multimodal-dialog\","
                "\"input\":{"
                    "\"directive\":\"Start\","
                    "\"workspace_id\":\"%s\","
                    "\"app_id\":\"%s\","
                    "\"input_text\":\"%s\""
                "},"
                "\"parameters\":{"
                    "\"upstream\":{"
                        "\"type\":\"AudioOnly\","
                        "\"mode\":\"duplex\","
                        "\"audio_format\":\"pcm\","
                        "\"sample_rate\":%d"
                    "},"
                    "\"downstream\":{"
                        "\"voice\":\"%s\","
                        "\"sample_rate\":%d,"
                        "\"audio_format\":\"pcm\""
                    "},"
                    "\"client_info\":{"
                        "\"user_id\":\"%s\","
                        "\"device\":{"
                            "\"uuid\":\"%s\""
                        "}"
                    "}"
                "}"
            "}"
            "}",
            c->task_id,
            c->workspace_id,
            c->app_id,
            c->pending_input_text,
            c->input_rate,
            c->voice,
            c->output_rate,
            c->device_id,
            c->device_id
        );
        ESP_LOGI(TAG, "发送 Start (带文本输入): \"%s\"", c->pending_input_text);
        c->pending_input_text[0] = '\0';
    } else {
        n = snprintf(json, sizeof(json),
            "{"
            "\"header\":{"
                "\"action\":\"run-task\","
                "\"task_id\":\"%s\","
                "\"streaming\":\"duplex\""
            "},"
            "\"payload\":{"
                "\"task_group\":\"aigc\","
                "\"task\":\"multimodal-generation\","
                "\"function\":\"generation\","
                "\"model\":\"multimodal-dialog\","
                "\"input\":{"
                    "\"directive\":\"Start\","
                    "\"workspace_id\":\"%s\","
                    "\"app_id\":\"%s\""
                "},"
                "\"parameters\":{"
                    "\"upstream\":{"
                        "\"type\":\"AudioOnly\","
                        "\"mode\":\"duplex\","
                        "\"audio_format\":\"pcm\","
                        "\"sample_rate\":%d"
                    "},"
                    "\"downstream\":{"
                        "\"voice\":\"%s\","
                        "\"sample_rate\":%d,"
                        "\"audio_format\":\"pcm\""
                    "},"
                    "\"client_info\":{"
                        "\"user_id\":\"%s\","
                        "\"device\":{"
                            "\"uuid\":\"%s\""
                        "}"
                    "}"
                "}"
            "}"
            "}",
            c->task_id,
            c->workspace_id,
            c->app_id,
            c->input_rate,
            c->voice,
            c->output_rate,
            c->device_id,
            c->device_id
        );
    }

    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "Start JSON 过长");
        return ESP_FAIL;
    }

    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
    if (sent < 0) {
        ESP_LOGE(TAG, "发送 Start 失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ═══════════════════════════════════════════════════════════════
 * 控制消息 — 发送 JSON 字符串
 * ═══════════════════════════════════════════════════════════════ */

static esp_err_t ws_send_json(multimodal_client_t* c, const char* json)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, strlen(json));
    return (sent >= 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t multimodal_client_interrupt(multimodal_client_t* c)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    c->discard_audio = true;
    c->audio_responding = false;

    /* ── 快速排空环形缓冲区 ──────────────────────────────────────
       仅在环形缓冲区接近满时等待排空, 避免 TCP 死锁.
       如果缓冲区未满, 直接发送 Stop, 减少延迟. */
    {
        size_t used = 0;
        if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            used = ring_available(c);
            xSemaphoreGive(c->audio_mutex);
        }

        /* 仅当缓冲区使用超过 50% 时才等待排空 */
        if (used > c->ring_size / 2) {
            ESP_LOGI(TAG, "环形缓冲区 %.1f%% 满, 等待排空...", (float)used * 100 / c->ring_size);
            xSemaphoreGive(c->audio_semaphore);  // 唤醒播放任务快速消费

            int64_t drain_start = esp_timer_get_time();
            while (esp_timer_get_time() - drain_start < 200000) {  // 最多等 200ms
                if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    used = ring_available(c);
                    xSemaphoreGive(c->audio_mutex);
                    if (used < c->ring_size / 4) {
                        ESP_LOGI(TAG, "环形缓冲区已排空至 %.1f%%", (float)used * 100 / c->ring_size);
                        break;
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }

    /* 发送 finish-task(Stop) 彻底终止当前任务.
       服务端收到 Stop 后应发送 Stopped 事件, Stopped 处理器自动重启. */
    char json[256];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"header\":{"
            "\"action\":\"finish-task\","
            "\"task_id\":\"%s\","
            "\"streaming\":\"duplex\""
        "},"
        "\"payload\":{"
            "\"input\":{"
                "\"directive\":\"Stop\""
            "}"
        "}"
        "}", c->task_id);
    if (n > 0 && n < (int)sizeof(json)) {
        int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
        if (sent > 0) {
            ESP_LOGI(TAG, "已发送 Stop 指令, 终止当前任务");
        } else {
            ESP_LOGE(TAG, "发送 Stop 失败: %d, 回退到断开重连", sent);
            c->ws_connected = false;
            dispatch_event(c, MM_EVENT_AUDIO_DONE, NULL, 0);
            return ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "Stop JSON 构造失败 (n=%d)", n);
    }

    /* 生成新 task_id, 等待服务端 Stopped 确认后再发 Start.
       必须遵循 Stop → Stopped → Start 协议顺序, 否则服务端拒绝 run-task. */
    generate_uuid(c->task_id, sizeof(c->task_id));
    c->discard_audio = true;
    clear_ring_buffer(c);
    set_state(c, MM_STATE_CONNECTED);
    /* send_start 由 Stopped 处理器在收到服务端确认后调用 */

    dispatch_event(c, MM_EVENT_AUDIO_DONE, NULL, 0);
    ESP_LOGI(TAG, "本地中断完成, 等待 Stopped 后重启, 新 task_id=%s", c->task_id);
    return ESP_OK;
}

esp_err_t multimodal_client_interrupt_with_text(multimodal_client_t* c, const char* text)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    if (!text || !text[0]) return ESP_ERR_INVALID_ARG;

    /* 设置待发送文本, send_start() 消费后自动清空 */
    strncpy(c->pending_input_text, text, sizeof(c->pending_input_text) - 1);
    c->pending_input_text[sizeof(c->pending_input_text) - 1] = '\0';

    ESP_LOGI(TAG, "带文本打断: \"%s\"", c->pending_input_text);

    /* 复用现有 interrupt 流程: Stop → Stopped → send_start(含 input_text) */
    return multimodal_client_interrupt(c);
}

esp_err_t multimodal_client_request_to_respond(multimodal_client_t* c, const char* text)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    if (!text || !text[0]) return ESP_ERR_INVALID_ARG;

    /* RequestToRespond 以 continue-task 发送, 不需要 Stop+Start.
       type=prompt 将文本发送给 LLM (而非命令解析器),
       绕过 general_command(change/resume_play) 导致的静默响应问题. */
    char json[512];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"header\":{"
            "\"action\":\"continue-task\","
            "\"task_id\":\"%s\","
            "\"streaming\":\"duplex\""
        "},"
        "\"payload\":{"
            "\"input\":{"
                "\"directive\":\"RequestToRespond\","
                "\"dialog_id\":\"%s\","
                "\"type\":\"prompt\","
                "\"text\":\"%s\""
            "}"
        "}"
        "}", c->task_id, c->dialog_id, text);

    if (n <= 0 || n >= (int)sizeof(json)) {
        snprintf(c->last_error, sizeof(c->last_error), "RequestToRespond JSON overflow");
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "发送 RequestToRespond (prompt): \"%s\"", text);
    return ws_send_json(c, json);
}

esp_err_t multimodal_client_discard_incoming(multimodal_client_t* c)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    c->discard_audio = true;
    c->audio_responding = false;
    clear_ring_buffer(c);

    /* 唤醒 recv 任务 (可能阻塞在背压信号量上).
       接下来所有二进制帧因 discard_audio=true 被快速丢弃. */
    xSemaphoreGive(c->backpressure_sem);

    /* 全双工模式: 不发送 RequestToSpeak, 避免等待服务端响应.
       服务端 VAD 会自动检测客户端音频并打断 TTS.
       保持音频发送通道开放, VAD 检测到用户语音后自动切换状态. */
    ESP_LOGI(TAG, "本地丢弃模式已开启, VAD 将自动检测打断");

    return ESP_OK;
}

esp_err_t multimodal_client_notify_playback_done(multimodal_client_t* c)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;

    char json[256];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"header\":{"
            "\"action\":\"continue-task\","
            "\"task_id\":\"%s\","
            "\"streaming\":\"duplex\""
        "},"
        "\"payload\":{"
            "\"input\":{"
                "\"directive\":\"LocalRespondingEnded\""
            "}"
        "}"
        "}", c->task_id);

    if (n <= 0 || n >= (int)sizeof(json)) return ESP_FAIL;

    ESP_LOGI(TAG, "发送 LocalRespondingEnded");
    return ws_send_json(c, json);
}

/* ═══════════════════════════════════════════════════════════════
 * 音频发送 — 二进制帧直传 PCM16
 * ═══════════════════════════════════════════════════════════════ */

esp_err_t multimodal_client_send_audio(multimodal_client_t* c,
                                       const int16_t* data, size_t samples)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    if (samples == 0) return ESP_OK;

    size_t pcm_bytes = samples * sizeof(int16_t);

    int sent = ws_send_frame(c, WS_OPCODE_BINARY, (const uint8_t*)data, pcm_bytes);
    if (sent < 0) {
        ESP_LOGW(TAG, "发送音频失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ═══════════════════════════════════════════════════════════════
 * 音频接收 (环形缓冲区 + 重采样)
 * ═══════════════════════════════════════════════════════════════ */

size_t multimodal_client_available_audio(multimodal_client_t* c)
{
    if (!c) return 0;
    size_t avail = 0;
    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        avail = ring_available(c);
        xSemaphoreGive(c->audio_mutex);
    }
    return avail;
}

SemaphoreHandle_t multimodal_client_get_audio_semaphore(multimodal_client_t* c)
{
    if (!c) return NULL;
    return c->audio_semaphore;
}

static size_t resample_24k_to_16k(const int16_t* input, size_t in_len,
                                  int16_t* output, size_t out_max)
{
    size_t out_count = (in_len * 2) / 3;
    if (out_count > out_max) out_count = out_max;

    for (size_t i = 0; i < out_count; i++) {
        float in_pos = (float)i * 1.5f;
        size_t idx = (size_t)in_pos;
        float frac = in_pos - (float)idx;

        if (idx + 1 < in_len) {
            float sample = (float)input[idx] * (1.0f - frac)
                         + (float)input[idx + 1] * frac;
            if (sample > 32767.0f) sample = 32767.0f;
            if (sample < -32768.0f) sample = -32768.0f;
            output[i] = (int16_t)sample;
        } else if (idx < in_len) {
            output[i] = input[idx];
        } else {
            output[i] = 0;
        }
    }
    return out_count;
}

size_t multimodal_client_get_response_audio(multimodal_client_t* c,
                                            int16_t* buffer, size_t max_samples)
{
    if (!c || !buffer || max_samples == 0) return 0;

    size_t read_count = 0;

    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        size_t avail = ring_available(c);
        if (avail == 0) {
            xSemaphoreGive(c->audio_mutex);
            return 0;
        }

        if (c->output_rate == 16000) {
            size_t to_read = avail;
            if (to_read > max_samples) to_read = max_samples;

            size_t first_part = c->ring_size - c->ring_read;
            if (to_read <= first_part) {
                memcpy(buffer, &c->ring_buf[c->ring_read], to_read * sizeof(int16_t));
                c->ring_read += to_read;
                if (c->ring_read >= c->ring_size) c->ring_read = 0;
            } else {
                memcpy(buffer, &c->ring_buf[c->ring_read], first_part * sizeof(int16_t));
                memcpy(buffer + first_part, &c->ring_buf[0],
                       (to_read - first_part) * sizeof(int16_t));
                c->ring_read = to_read - first_part;
            }
            read_count = to_read;
        } else {
            size_t needed_input = ((uint64_t)max_samples * c->output_rate) / 16000;
            size_t to_read = avail;
            if (to_read > needed_input) to_read = needed_input;
            if (to_read == 0) {
                xSemaphoreGive(c->audio_mutex);
                return 0;
            }

            int16_t* tmp_buf = (int16_t*)malloc(to_read * sizeof(int16_t));
            if (!tmp_buf) {
                xSemaphoreGive(c->audio_mutex);
                return 0;
            }
            size_t first_part = c->ring_size - c->ring_read;
            if (to_read <= first_part) {
                memcpy(tmp_buf, &c->ring_buf[c->ring_read], to_read * sizeof(int16_t));
                c->ring_read += to_read;
                if (c->ring_read >= c->ring_size) c->ring_read = 0;
            } else {
                memcpy(tmp_buf, &c->ring_buf[c->ring_read], first_part * sizeof(int16_t));
                memcpy(tmp_buf + first_part, &c->ring_buf[0],
                       (to_read - first_part) * sizeof(int16_t));
                c->ring_read = to_read - first_part;
            }
            xSemaphoreGive(c->audio_mutex);

            read_count = resample_24k_to_16k(tmp_buf, to_read, buffer, max_samples);
            free(tmp_buf);
            if (read_count > 0) xSemaphoreGive(c->backpressure_sem);
            return read_count;
        }
        xSemaphoreGive(c->audio_mutex);
        if (read_count > 0) xSemaphoreGive(c->backpressure_sem);
    }

    return read_count;
}

/* ═══════════════════════════════════════════════════════════════
 * JSON 协议处理 — 解析服务端事件
 * ═══════════════════════════════════════════════════════════════ */

static int find_json_boundary(const char* data, size_t len)
{
    int depth = 0;
    bool in_string = false;

    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch == '"') in_string = !in_string;
        if (in_string) continue;
        if (ch == '{') depth++;
        else if (ch == '}') {
            depth--;
            if (depth == 0) return (int)(i + 1);
        }
    }
    return -1;
}

/* 提取 JSON 字符串中某个字段的值 */
static const char* json_extract_str(const char* json, const char* key,
                                    char* buf, size_t bufsz)
{
    /* 查找 "key":" 模式 */
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* start = strstr(json, search);
    if (!start) {
        /* 尝试 "key": " (带空格) */
        snprintf(search, sizeof(search), "\"%s\": \"", key);
        start = strstr(json, search);
    }
    if (!start) return NULL;

    start += strlen(search);
    const char* end = strchr(start, '"');
    if (!end) return NULL;

    size_t len = end - start;
    if (len >= bufsz) len = bufsz - 1;
    memcpy(buf, start, len);
    buf[len] = '\0';
    return buf;
}

static void process_json_message(multimodal_client_t* c, const char* json, size_t len)
{
    if (json_accum_len + len >= sizeof(json_accum)) {
        ESP_LOGW(TAG, "JSON 接收缓冲区溢出, 重置");
        json_accum_len = 0;
        if (len >= sizeof(json_accum)) {
            ESP_LOGE(TAG, "单条 JSON 消息过大 (%d 字节), 丢弃", (int)len);
            return;
        }
    }

    memcpy(json_accum + json_accum_len, json, len);
    json_accum_len += len;

    int boundary;
    while ((boundary = find_json_boundary(json_accum, json_accum_len)) > 0) {
        char saved = json_accum[boundary];
        json_accum[boundary] = '\0';

        ESP_LOGI(TAG, "收到 JSON: %.600s", json_accum);

        /* 提取 payload.output 中的 event (服务端) 或 directive (客户端) */
        char evt[64] = {0};
        const char* output = strstr(json_accum, "\"output\":{");
        if (!output) output = strstr(json_accum, "\"output\": {");
        const char* subj = output ? output : json_accum;

        /* 先尝试 event (服务端推送用)，再尝试 directive */
        json_extract_str(subj, "event", evt, sizeof(evt));
        if (evt[0] == '\0') {
            json_extract_str(subj, "directive", evt, sizeof(evt));
        }

        /* ── 先处理 header.event 级别的事件 ───────────── */

        char hdr_event[64] = {0};
        json_extract_str(json_accum, "event", hdr_event, sizeof(hdr_event));

        if (strcmp(hdr_event, "task-failed") == 0) {
            char err_code[64] = {0};
            char err_msg[256] = {0};
            json_extract_str(json_accum, "error_code", err_code, sizeof(err_code));
            json_extract_str(json_accum, "error_message", err_msg, sizeof(err_msg));

            /* 检查 task_id: 如果与当前 task_id 不同, 说明是已被中断的旧任务,
               忽略此错误, 避免干扰新任务的正常运行. */
            char fail_task_id[40] = {0};
            json_extract_str(json_accum, "task_id", fail_task_id, sizeof(fail_task_id));
            if (fail_task_id[0] && strcmp(fail_task_id, c->task_id) != 0) {
                ESP_LOGI(TAG, ">> task-failed 属于旧任务 %s, 忽略", fail_task_id);
                json_accum[boundary] = saved;
                size_t remaining = json_accum_len - boundary;
                if (remaining > 0) memmove(json_accum, json_accum + boundary, remaining);
                json_accum_len = remaining;
                vTaskDelay(1);
                continue;
            }

            ESP_LOGE(TAG, ">> task-failed: %s — %s", err_code, err_msg);
            snprintf(c->last_error, sizeof(c->last_error), "%.63s: %.190s", err_code, err_msg);
            dispatch_event(c, MM_EVENT_ERROR, (const uint8_t*)c->last_error,
                          strlen(c->last_error));
            /* 跳过后面的 directive 处理 */
            json_accum[boundary] = saved;
            size_t remaining = json_accum_len - boundary;
            if (remaining > 0) memmove(json_accum, json_accum + boundary, remaining);
            json_accum_len = remaining;
            vTaskDelay(1);
            continue;
        }

        if (strcmp(hdr_event, "task-started") == 0) {
            ESP_LOGI(TAG, ">> task-started — 任务已启动");
            /* 跳过后面的 directive 处理 */
            json_accum[boundary] = saved;
            size_t remaining = json_accum_len - boundary;
            if (remaining > 0) memmove(json_accum, json_accum + boundary, remaining);
            json_accum_len = remaining;
            vTaskDelay(1);
            continue;
        }

        if (strcmp(hdr_event, "task-finished") == 0) {
            /* 检查 payload 是否包含 Stopped (服务端对 Stop 的响应).
               如果包含 Stopped, 则不在此断开连接, 而是交由下方的 Stopped
               处理器发送等待中的新 Start, 维持当前 WebSocket 连接. */
            char stop_check[64] = {0};
            json_extract_str(subj, "event", stop_check, sizeof(stop_check));
            if (strcmp(stop_check, "Stopped") == 0) {
                ESP_LOGI(TAG, ">> task-finished (含 Stopped), 交由 Stopped 处理器重启");
                /* 不 continue, 继续执行到 payload 事件处理 (Stopped → send_start) */
            } else {
                ESP_LOGI(TAG, ">> task-finished — 任务结束");
                set_state(c, MM_STATE_DISCONNECTED);
                dispatch_event(c, MM_EVENT_DISCONNECTED, NULL, 0);
                json_accum[boundary] = saved;
                size_t remaining = json_accum_len - boundary;
                if (remaining > 0) memmove(json_accum, json_accum + boundary, remaining);
                json_accum_len = remaining;
                vTaskDelay(1);
                continue;
            }
        }

        /* ── 处理 payload.output 中的 event ─────────────── */

        if (strcmp(evt, "Started") == 0) {
            json_extract_str(subj, "dialog_id", c->dialog_id, sizeof(c->dialog_id));
            ESP_LOGI(TAG, ">> Started — 会话创建成功, dialog_id=%s", c->dialog_id);
            /* 等待 DialogStateChanged(Listening) 再标记就绪 */
        }
        else if (strcmp(evt, "DialogStateChanged") == 0) {
            char state[32] = {0};
            json_extract_str(subj, "state", state, sizeof(state));

            ESP_LOGI(TAG, ">> DialogStateChanged: %s", state);

            if (strcmp(state, "Listening") == 0) {
                if (c->state != MM_STATE_SESSION_READY) {
                    xEventGroupSetBits(c->event_group, BIT_SESSION_READY);
                    set_state(c, MM_STATE_SESSION_READY);
                    dispatch_event(c, MM_EVENT_SESSION_READY, NULL, 0);
                }
                set_state(c, MM_STATE_LISTENING);
            } else if (strcmp(state, "Thinking") == 0) {
                set_state(c, MM_STATE_THINKING);
            } else if (strcmp(state, "Responding") == 0) {
                /* Responding 状态, 等待 RespondingStarted 或二进制音频 */
            }
        }
        else if (strcmp(evt, "RespondingStarted") == 0) {
            ESP_LOGI(TAG, ">> RespondingStarted — TTS 音频开始");
            if (!c->audio_responding) {
                clear_ring_buffer(c);
            }
            c->audio_responding = true;
            c->discard_audio = false;
            set_state(c, MM_STATE_RESPONDING);
            dispatch_event(c, MM_EVENT_RESPONDING_STARTED, NULL, 0);
        }
        else if (strcmp(evt, "RespondingEnded") == 0) {
            ESP_LOGI(TAG, ">> RespondingEnded — TTS 音频结束");
            c->audio_responding = false;
            /* 中断流程中不改变状态, 保持 MM_STATE_CONNECTED 以便 Stopped 处理器识别 */
            if (!c->discard_audio) {
                set_state(c, MM_STATE_SESSION_READY);
            }
            dispatch_event(c, MM_EVENT_AUDIO_DONE, NULL, 0);
            dispatch_event(c, MM_EVENT_RESPONDING_ENDED, NULL, 0);
        }
        else if (strcmp(evt, "RequestAccepted") == 0) {
            ESP_LOGI(TAG, ">> RequestAccepted — 服务端同意打断, 即将进入倾听");
            set_state(c, MM_STATE_LISTENING);
        }
        else if (strcmp(evt, "SpeechStarted") == 0) {
            ESP_LOGI(TAG, ">> SpeechStarted — 用户开始说话");
            c->discard_audio = false;  /* VAD 已检测到用户语音, 恢复正常音频接收 */
            c->audio_responding = false;
            set_state(c, MM_STATE_SESSION_READY);
            dispatch_event(c, MM_EVENT_SPEECH_STARTED, NULL, 0);
        }
        else if (strcmp(evt, "SpeechEnded") == 0) {
            ESP_LOGI(TAG, ">> SpeechEnded — 用户停止说话");
            set_state(c, MM_STATE_LISTENING);
            dispatch_event(c, MM_EVENT_SPEECH_STOPPED, NULL, 0);
        }
        else if (strcmp(evt, "SpeechContent") == 0) {
            char text[512] = {0};
            json_extract_str(subj, "text", text, sizeof(text));
            if (text[0]) {
                ESP_LOGI(TAG, ">> ASR增量: %s", text);
                dispatch_event(c, MM_EVENT_TRANSCRIPTION,
                             (const uint8_t*)text, strlen(text));
            }
        }
        else if (strcmp(evt, "TranscriptionResult") == 0 ||
                 strcmp(evt, "TranscribedText") == 0) {
            char text[512] = {0};
            json_extract_str(subj, "text", text, sizeof(text));
            if (text[0]) {
                ESP_LOGI(TAG, ">> 转写: %s", text);
                dispatch_event(c, MM_EVENT_TRANSCRIPTION,
                             (const uint8_t*)text, strlen(text));
            }
        }
        else if (strcmp(evt, "OutputText") == 0 ||
                 strcmp(evt, "ResponseGenerated") == 0) {
            char text[512] = {0};
            json_extract_str(subj, "text", text, sizeof(text));
            if (text[0]) {
                ESP_LOGI(TAG, ">> LLM 文本: %s", text);
                dispatch_event(c, MM_EVENT_RESPONSE_TEXT,
                             (const uint8_t*)text, strlen(text));
            }
        }
        else if (strcmp(evt, "Stopped") == 0) {
            ESP_LOGI(TAG, ">> Stopped — 会话结束, state=%d, discard=%d", c->state, c->discard_audio);
            /* interrupt() 已准备好新 task_id, 在此发送 Start.
               检查 discard_audio 标志识别中断流程, 避免被中间事件(RespondingEnded)改变状态影响 */
            if (c->state == MM_STATE_CONNECTED || c->discard_audio) {
                ESP_LOGI(TAG, ">> 中断后的 Stopped, 发送等待中的 Start, task_id=%s", c->task_id);
                c->discard_audio = false;
                c->audio_responding = false;
                set_state(c, MM_STATE_CONNECTED);
                /* 等待服务端处理 Stopped 事件, 避免立即发送 Start 导致参数解析错误 */
                vTaskDelay(pdMS_TO_TICKS(200));
                send_start(c);
            } else {
                /* 其他原因导致的 Stop, 自动重启 */
                ESP_LOGI(TAG, ">> 非中断的 Stopped, 生成新 task_id 并重启");
                generate_uuid(c->task_id, sizeof(c->task_id));
                c->audio_responding = false;
                c->discard_audio = false;
                clear_ring_buffer(c);
                set_state(c, MM_STATE_CONNECTED);
                /* 等待服务端处理 Stopped 事件 */
                vTaskDelay(pdMS_TO_TICKS(200));
                send_start(c);
            }
        }
        else if (strcmp(evt, "Error") == 0) {
            char msg[256] = {0};
            json_extract_str(subj, "error_message", msg, sizeof(msg));
            if (!msg[0]) json_extract_str(subj, "error_code", msg, sizeof(msg));
            if (!msg[0]) json_extract_str(subj, "message", msg, sizeof(msg));
            if (!msg[0]) json_extract_str(subj, "code", msg, sizeof(msg));
            ESP_LOGE(TAG, ">> 错误: %s", msg[0] ? msg : "未知");
            /* 打印完整 JSON 300 字符供调试 */
            if (!msg[0]) {
                ESP_LOGE(TAG, ">> 完整 Error JSON: %.500s",
                         subj && strlen(subj) > 10 ? subj : json_accum);
            }
            snprintf(c->last_error, sizeof(c->last_error), "%s", msg[0] ? msg : "未知错误");
            dispatch_event(c, MM_EVENT_ERROR, (const uint8_t*)c->last_error,
                          strlen(c->last_error));
        }
        else if (strcmp(evt, "RespondingContent") == 0) {
            ESP_LOGI(TAG, ">> RespondingContent — agent 内容");
            dispatch_event(c, MM_EVENT_RESPONDING_CONTENT,
                           (const uint8_t*)json_accum, strlen(json_accum));
        }
        else {
            ESP_LOGD(TAG, "未处理的指令: %s (header.event=%s)",
                     evt[0] ? evt : "(none)",
                     hdr_event[0] ? hdr_event : "(none)");
        }

        json_accum[boundary] = saved;

        size_t remaining = json_accum_len - boundary;
        if (remaining > 0) {
            memmove(json_accum, json_accum + boundary, remaining);
        }
        json_accum_len = remaining;

        vTaskDelay(1);
    }
}

/* ── 回调设置 ────────────────────────────────────────────────── */

void multimodal_client_set_callback(multimodal_client_t* c,
                                    multimodal_event_callback_t callback,
                                    void* user_data)
{
    if (!c) return;
    c->event_cb       = callback;
    c->event_user_data = user_data;
}
