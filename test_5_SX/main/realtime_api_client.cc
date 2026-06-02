/**
 * @file realtime_api_client.cc
 * @brief 阿里云百炼 Realtime API 全双工语音客户端实现
 *
 * 使用原生 lwip socket + mbedtls TLS + 手动 WebSocket 帧编解码
 * 替代 ESP-IDF 的 esp_websocket_client，解决音频传输中的 TCP 断连问题。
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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "mbedtls/base64.h"
}

#include "realtime_api_client.h"

static const char* TAG = "RealtimeAPI";

/* ── 默认配置 ───────────────────────────────────────────────── */
#define DEFAULT_MODEL          "qwen3-omni-flash-realtime"
#define DEFAULT_VOICE          "Cherry"
#define DEFAULT_HOST           "dashscope.aliyuncs.com"
#define DEFAULT_PORT           443
#define DEFAULT_PATH           "/api-ws/v1/realtime"
#define DEFAULT_INPUT_RATE     16000
#define DEFAULT_OUTPUT_RATE    24000

/* ── 缓冲区常量 ─────────────────────────────────────────────── */
#define RING_BUF_SIZE          131072   // 播放环形缓冲区 128KB
#define JSON_BUF_SIZE          4096     // JSON 构建缓冲区
#define RECV_BUF_SIZE          65536    // TLS 接收缓冲区 (需容纳最大音频帧)
#define SEND_FRAME_BUF_SIZE    3000     // WebSocket 帧发送缓冲区
#define RECV_TASK_STACK        10240    // 接收任务栈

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

/* ── 内部结构体定义 ─────────────────────────────────────────── */

struct realtime_client {
    /* 配置 */
    realtime_config_t config;
    char api_key[128];
    char model[64];
    char voice[32];
    char instructions[512];
    char ws_host[64];
    int input_rate;
    int output_rate;
    float vad_threshold;
    int vad_silence_duration_ms;

    /* 原生 TLS 连接 */
    esp_tls_t* tls;
    TaskHandle_t recv_task;
    volatile bool ws_connected;
    volatile bool stop_requested;
    volatile bool discard_audio;     // 取消后丢弃残留音频 delta

    /* 发送帧缓冲区 */
    uint8_t* send_frame_buf;
    SemaphoreHandle_t send_mutex;     // 保护发送 (帧不能交错)

    /* 状态 */
    volatile realtime_state_t state;
    char last_error[256];
    char last_call_id[64];    // 最近一次 function call 的 call_id

    /* 同步 */
    EventGroupHandle_t event_group;
    SemaphoreHandle_t audio_mutex;     // 保护音频环形缓冲区
    SemaphoreHandle_t state_mutex;     // 保护状态变量

    /* 音频输出环形缓冲区 */
    int16_t* ring_buf;
    volatile size_t ring_write;
    volatile size_t ring_read;
    size_t ring_size;

    /* 接收缓冲区 (WebSocket 帧解析) */
    uint8_t recv_buf[RECV_BUF_SIZE];
    size_t recv_buf_len;

    /* 回调 */
    realtime_event_callback_t event_cb;
    void* event_user_data;
};

/* ── 前向声明 ───────────────────────────────────────────────── */
static void recv_task_func(void* arg);
static esp_err_t send_session_update(realtime_client_t* c);
static void process_json_message(realtime_client_t* c, const char* json, size_t len);
static void dispatch_event(realtime_client_t* c, realtime_event_t event,
                           const uint8_t* data, size_t len);
static void clear_ring_buffer(realtime_client_t* c);
static int ws_send_frame(realtime_client_t* c, int opcode, const uint8_t* data, size_t len);

/* ── 工具函数 ────────────────────────────────────────────────── */

static void set_state(realtime_client_t* c, realtime_state_t new_state)
{
    if (xSemaphoreTake(c->state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        c->state = new_state;
        xSemaphoreGive(c->state_mutex);
    }
}

static void dispatch_event(realtime_client_t* c, realtime_event_t event,
                           const uint8_t* data, size_t len)
{
    if (c->event_cb) {
        c->event_cb(event, data, len, c->event_user_data);
    }
}

static void clear_ring_buffer(realtime_client_t* c)
{
    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        c->ring_write = 0;
        c->ring_read  = 0;
        if (c->ring_buf) memset(c->ring_buf, 0, c->ring_size * sizeof(int16_t));
        xSemaphoreGive(c->audio_mutex);
    }
}

/* ── 创建 / 销毁 ─────────────────────────────────────────────── */

realtime_client_t* realtime_client_create(const realtime_config_t* config)
{
    realtime_client_t* c = (realtime_client_t*)calloc(1, sizeof(realtime_client_t));
    if (!c) return NULL;

    c->input_rate  = config->input_sample_rate  ? config->input_sample_rate  : DEFAULT_INPUT_RATE;
    c->output_rate = config->output_sample_rate ? config->output_sample_rate : DEFAULT_OUTPUT_RATE;
    c->vad_threshold = config->vad_threshold > 0 ? config->vad_threshold : 0.2f;
    c->vad_silence_duration_ms = config->vad_silence_duration_ms > 0 ? config->vad_silence_duration_ms : 800;

    snprintf(c->api_key, sizeof(c->api_key), "%s",
             config->api_key ? config->api_key : "");
    snprintf(c->model, sizeof(c->model), "%s",
             config->model ? config->model : DEFAULT_MODEL);
    snprintf(c->voice, sizeof(c->voice), "%s",
             config->voice ? config->voice : DEFAULT_VOICE);
    if (config->instructions && strlen(config->instructions) > 0) {
        snprintf(c->instructions, sizeof(c->instructions), "%s", config->instructions);
    }
    snprintf(c->ws_host, sizeof(c->ws_host), "%s",
             config->url ? config->url : DEFAULT_HOST);

    c->event_group = xEventGroupCreate();
    c->audio_mutex = xSemaphoreCreateMutex();
    c->state_mutex = xSemaphoreCreateMutex();
    c->send_mutex  = xSemaphoreCreateMutex();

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

    c->state = REALTIME_STATE_DISCONNECTED;

    ESP_LOGI(TAG, "客户端创建成功 model=%s voice=%s", c->model, c->voice);
    return c;
}

void realtime_client_destroy(realtime_client_t* c)
{
    if (!c) return;
    realtime_client_disconnect(c);

    if (c->ring_buf)       free(c->ring_buf);
    if (c->send_frame_buf) free(c->send_frame_buf);
    if (c->event_group)    vEventGroupDelete(c->event_group);
    if (c->audio_mutex)    vSemaphoreDelete(c->audio_mutex);
    if (c->state_mutex)    vSemaphoreDelete(c->state_mutex);
    if (c->send_mutex)     vSemaphoreDelete(c->send_mutex);

    free(c);
    ESP_LOGI(TAG, "客户端已销毁");
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket 帧发送
 * ═══════════════════════════════════════════════════════════════ */

static int ws_send_frame(realtime_client_t* c, int opcode, const uint8_t* data, size_t len)
{
    if (!c || !c->tls || !c->ws_connected) return -1;
    if (len + 10 > SEND_FRAME_BUF_SIZE) return -1;  /* 帧太大 */

    if (xSemaphoreTake(c->send_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "获取发送锁超时");
        return -1;
    }

    uint8_t* buf = c->send_frame_buf;
    size_t pos = 0;

    /* 帧头 */
    buf[pos++] = WS_FIN_BIT | (opcode & 0x0F);

    /* 负载长度 + MASK 位 (客户端必须 mask) */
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

    /* Mask key */
    memcpy(buf + pos, mask_key, 4);
    pos += 4;

    /* 负载 (masked) */
    for (size_t i = 0; i < len; i++) {
        buf[pos++] = data[i] ^ mask_key[i % 4];
    }

    /* 写入 TLS */
    int total = pos;
    int written = 0;
    while (written < total) {
        int ret = esp_tls_conn_write(c->tls, buf + written, total - written);
        if (ret <= 0) {
            ESP_LOGE(TAG, "TLS 写入失败: %d", ret);
            c->ws_connected = false;
            xSemaphoreGive(c->send_mutex);
            return -1;
        }
        written += ret;
    }

    xSemaphoreGive(c->send_mutex);
    return total;
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket 帧解析 (在接收任务中调用)
 * ═══════════════════════════════════════════════════════════════ */

static void handle_ws_frame(realtime_client_t* c, const uint8_t* data, size_t len)
{
    /* 至少需要 2 字节帧头 */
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

    /* 限制最大帧大小 */
    if (payload_len > RECV_BUF_SIZE) {
        ESP_LOGW(TAG, "WebSocket 帧过大: %d 字节, 已跳过", (int)payload_len);
        return;
    }

    size_t mask_offset = header_len;
    if (masked) header_len += 4;

    if (len < header_len + payload_len) return;  /* 数据不完整 */

    const uint8_t* payload = data + header_len;

    /* unmask (服务端帧通常不需要, 但兼容处理) — 原地修改 */
    if (masked) {
        uint8_t* payload_mut = (uint8_t*)payload;
        const uint8_t* mask_key = data + mask_offset;
        for (size_t i = 0; i < payload_len; i++) {
            payload_mut[i] ^= mask_key[i % 4];
        }
    }

    switch (opcode) {
    case WS_OPCODE_TEXT:
        /* JSON 文本帧 */
        if (fin) {
            ESP_LOGD(TAG, "收到文本帧: %.*s", (int)payload_len, (const char*)payload);
            process_json_message(c, (const char*)payload, payload_len);
        } else {
            /* 分片文本帧: 追加到缓冲区 */
            if (c->recv_buf_len + payload_len < sizeof(c->recv_buf)) {
                memcpy(c->recv_buf + c->recv_buf_len, payload, payload_len);
                c->recv_buf_len += payload_len;
            }
        }
        break;

    case WS_OPCODE_BINARY:
        /* 二进制帧: 服务端音频 (24kHz PCM16) */
        {
            size_t samples = payload_len / sizeof(int16_t);
            ESP_LOGD(TAG, "收到二进制音频: %d 字节 (%d samples)", (int)payload_len, (int)samples);

            if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                const int16_t* pcm = (const int16_t*)payload;
                for (size_t i = 0; i < samples; i++) {
                    c->ring_buf[c->ring_write] = pcm[i];
                    c->ring_write = (c->ring_write + 1) % c->ring_size;
                    if (c->ring_write == c->ring_read) {
                        c->ring_read = (c->ring_read + 1) % c->ring_size;
                    }
                }
                xSemaphoreGive(c->audio_mutex);
            }

            dispatch_event(c, REALTIME_EVENT_AUDIO_DELTA, payload, payload_len);
        }
        break;

    case WS_OPCODE_CLOSE:
        ESP_LOGI(TAG, "收到 WebSocket Close 帧");
        /* 回复 Close 帧 */
        ws_send_frame(c, WS_OPCODE_CLOSE, NULL, 0);
        c->ws_connected = false;
        xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
        xEventGroupSetBits(c->event_group, BIT_DISCONNECTED);
        set_state(c, REALTIME_STATE_DISCONNECTED);
        dispatch_event(c, REALTIME_EVENT_DISCONNECTED, NULL, 0);
        break;

    case WS_OPCODE_PING:
        /* 回复 Pong */
        ws_send_frame(c, WS_OPCODE_PONG, payload, payload_len);
        break;

    case WS_OPCODE_PONG:
        /* 忽略 */
        break;

    case 0x0:
        /* 分片延续帧: 追加文本数据 */
        if (c->recv_buf_len + payload_len < sizeof(c->recv_buf)) {
            memcpy(c->recv_buf + c->recv_buf_len, payload, payload_len);
            c->recv_buf_len += payload_len;
        }
        if (fin) {
            /* 分片完成, 处理完整消息 */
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
 * TLS 接收数据 → WebSocket 帧解析循环
 * ═══════════════════════════════════════════════════════════════ */

static int ws_read_and_parse(realtime_client_t* c)
{
    uint8_t buf[1024];
    int ret = esp_tls_conn_read(c->tls, buf, sizeof(buf));
    if (ret <= 0) {
        return ret;
    }

    /* 追加到接收缓冲区 */
    if (c->recv_buf_len + (size_t)ret > sizeof(c->recv_buf)) {
        ESP_LOGE(TAG, "接收缓冲区溢出");
        c->recv_buf_len = 0;
        return -1;
    }
    memcpy(c->recv_buf + c->recv_buf_len, buf, ret);
    c->recv_buf_len += ret;

    /* 尝试解析 WebSocket 帧 */
    while (c->recv_buf_len >= 2) {
        /* 计算帧长度 */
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

        if (c->recv_buf[1] & 0x80) header_len += 4;  /* mask */
        if (payload_len > RECV_BUF_SIZE) {
            ESP_LOGW(TAG, "帧过大: %d 字节, 已跳过", (int)payload_len);
            c->recv_buf_len = 0;
            return 1;  /* 不中断连接 */
        }

        size_t frame_len = header_len + payload_len;
        if (c->recv_buf_len < frame_len) break;  /* 数据不完整, 等待更多 */

        /* 解析完整帧 */
        handle_ws_frame(c, c->recv_buf, frame_len);

        /* 从缓冲区移除已处理的帧 */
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
    realtime_client_t* c = (realtime_client_t*)arg;
    ESP_LOGI(TAG, "接收任务启动");

    while (!c->stop_requested) {
        int ret = ws_read_and_parse(c);
        if (ret < 0) {
            /* TLS 读取失败 — 连接断开 */
            if (!c->stop_requested) {
                ESP_LOGI(TAG, "TLS 读取失败, 连接断开");
                c->ws_connected = false;
                xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
                xEventGroupSetBits(c->event_group, BIT_DISCONNECTED);
                set_state(c, REALTIME_STATE_DISCONNECTED);
                dispatch_event(c, REALTIME_EVENT_DISCONNECTED, NULL, 0);
            }
            break;
        }
    }

    ESP_LOGI(TAG, "接收任务退出");
    vTaskDelete(NULL);
}

/* ═══════════════════════════════════════════════════════════════
 * WebSocket HTTP Upgrade
 * ═══════════════════════════════════════════════════════════════ */

static esp_err_t ws_http_upgrade(realtime_client_t* c)
{
    /* 生成随机 WebSocket Key (16字节 → base64) */
    uint8_t rnd[16];
    esp_fill_random(rnd, 16);
    unsigned char ws_key_b64[32];
    size_t b64_len = 0;
    mbedtls_base64_encode(ws_key_b64, sizeof(ws_key_b64), &b64_len, rnd, 16);

    /* 构建 HTTP Upgrade 请求 */
    char req[1024];
    int req_len = snprintf(req, sizeof(req),
        "GET %s?model=%s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Bearer %s\r\n"
        "OpenAI-Beta: realtime=v1\r\n"
        "User-Agent: ESP32-S3-RealtimeClient/1.0\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        DEFAULT_PATH, c->model, c->ws_host,
        c->api_key, (const char*)ws_key_b64);

    if (req_len < 0 || req_len >= (int)sizeof(req)) {
        ESP_LOGE(TAG, "HTTP 请求过长");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "发送 HTTP Upgrade: %s...", req);

    /* 发送请求 */
    int written = 0;
    while (written < req_len) {
        int ret = esp_tls_conn_write(c->tls, req + written, req_len - written);
        if (ret <= 0) {
            ESP_LOGE(TAG, "发送 HTTP Upgrade 失败: %d", ret);
            return ESP_FAIL;
        }
        written += ret;
    }

    /* 读取响应 */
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
            /* 超时 */
            if (esp_timer_get_time() - start > 10000000) {
                ESP_LOGE(TAG, "HTTP 响应超时");
                return ESP_FAIL;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        resp_len += ret;
        resp[resp_len] = '\0';

        /* 检查是否收到完整响应头 (以 \r\n\r\n 结束) */
        if (strstr(resp, "\r\n\r\n")) break;
    }

    ESP_LOGI(TAG, "HTTP 响应: %.200s", resp);

    /* 检查 101 状态码 */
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

static void do_connect(realtime_client_t* c)
{
    if (!c || strlen(c->api_key) == 0) return;

    /* TLS 配置 */
    esp_tls_cfg_t tls_cfg = {};
    tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    tls_cfg.timeout_ms = 15000;
    tls_cfg.non_block = false;

    ESP_LOGI(TAG, "正在连接 %s:%d...", c->ws_host, DEFAULT_PORT);

    /* TCP 连接 + TLS 握手 */
    c->tls = esp_tls_init();
    if (!c->tls) {
        ESP_LOGE(TAG, "esp_tls_init 失败");
        dispatch_event(c, REALTIME_EVENT_ERROR,
                      (const uint8_t*)"TLS init failed", 14);
        return;
    }
    int tls_ret = esp_tls_conn_new_sync(c->ws_host, strlen(c->ws_host),
                                         DEFAULT_PORT, &tls_cfg, c->tls);
    if (tls_ret != 1) {
        ESP_LOGE(TAG, "TLS 连接失败: %d", tls_ret);
        snprintf(c->last_error, sizeof(c->last_error), "TLS connection failed: %d", tls_ret);
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        dispatch_event(c, REALTIME_EVENT_ERROR,
                      (const uint8_t*)"TLS connection failed", 20);
        return;
    }

    ESP_LOGI(TAG, "TLS 握手成功");

    /* WebSocket HTTP Upgrade */
    if (ws_http_upgrade(c) != ESP_OK) {
        ESP_LOGE(TAG, "WebSocket Upgrade 失败");
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        snprintf(c->last_error, sizeof(c->last_error), "WebSocket upgrade failed");
        dispatch_event(c, REALTIME_EVENT_ERROR,
                      (const uint8_t*)"WebSocket upgrade failed", 23);
        return;
    }

    /* 标记连接成功 */
    c->ws_connected = true;
    c->stop_requested = false;
    c->recv_buf_len = 0;
    xEventGroupSetBits(c->event_group, BIT_CONNECTED);
    set_state(c, REALTIME_STATE_CONNECTED);
    dispatch_event(c, REALTIME_EVENT_CONNECTED, NULL, 0);

    /* 创建接收任务 */
    if (xTaskCreate(recv_task_func, "ws_recv", RECV_TASK_STACK,
                    c, 10, &c->recv_task) != pdPASS) {
        ESP_LOGE(TAG, "创建接收任务失败");
        c->ws_connected = false;
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
        return;
    }

    /* 发送 session.update */
    send_session_update(c);
}

esp_err_t realtime_client_connect(realtime_client_t* c)
{
    if (!c || strlen(c->api_key) == 0) return ESP_ERR_INVALID_ARG;

    if (c->tls) {
        ESP_LOGW(TAG, "已连接, 先断开");
        realtime_client_disconnect(c);
    }

    c->ws_connected = false;
    c->recv_buf_len = 0;
    set_state(c, REALTIME_STATE_CONNECTING);
    clear_ring_buffer(c);

    do_connect(c);

    return c->ws_connected ? ESP_OK : ESP_FAIL;
}

void realtime_client_disconnect(realtime_client_t* c)
{
    if (!c) return;

    c->stop_requested = true;
    xEventGroupSetBits(c->event_group, BIT_STOP_REQUEST);

    /* 发 Close 帧 */
    if (c->tls && c->ws_connected) {
        ws_send_frame(c, WS_OPCODE_CLOSE, NULL, 0);
    }

    /* 等接收任务退出 */
    if (c->recv_task) {
        vTaskDelay(pdMS_TO_TICKS(200));
        c->recv_task = NULL;
    }

    /* 关闭 TLS */
    if (c->tls) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }

    c->ws_connected = false;
    c->recv_buf_len = 0;
    set_state(c, REALTIME_STATE_DISCONNECTED);
    xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY);
    ESP_LOGI(TAG, "已断开连接");
}

esp_err_t realtime_client_reconnect(realtime_client_t* c)
{
    if (!c) return ESP_ERR_INVALID_ARG;

    ESP_LOGI(TAG, "正在重连...");

    /* 完全清理旧连接 */
    c->stop_requested = true;
    xEventGroupSetBits(c->event_group, BIT_STOP_REQUEST);

    if (c->recv_task) {
        vTaskDelay(pdMS_TO_TICKS(200));
        c->recv_task = NULL;
    }

    if (c->tls) {
        esp_tls_conn_destroy(c->tls);
        c->tls = NULL;
    }

    c->ws_connected = false;
    c->recv_buf_len = 0;
    clear_ring_buffer(c);
    xEventGroupClearBits(c->event_group, BIT_CONNECTED | BIT_SESSION_READY | BIT_DISCONNECTED | BIT_STOP_REQUEST);

    /* 重新连接 */
    do_connect(c);

    return c->ws_connected ? ESP_OK : ESP_FAIL;
}

bool realtime_client_is_ready(realtime_client_t* c)
{
    if (!c) return false;
    EventBits_t bits = xEventGroupGetBits(c->event_group);
    return (bits & BIT_SESSION_READY) != 0;
}

realtime_state_t realtime_client_get_state(realtime_client_t* c)
{
    realtime_state_t s = REALTIME_STATE_DISCONNECTED;
    if (c && xSemaphoreTake(c->state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s = c->state;
        xSemaphoreGive(c->state_mutex);
    }
    return s;
}

const char* realtime_client_get_last_error(realtime_client_t* c)
{
    return c ? c->last_error : "";
}

/* ── 会话配置 ────────────────────────────────────────────────── */

static esp_err_t send_session_update(realtime_client_t* c)
{
    char json[JSON_BUF_SIZE];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"event_id\":\"evt_session_update\","
        "\"type\":\"session.update\","
        "\"session\":{"
            "\"modalities\":[\"text\",\"audio\"],"
            "\"input_audio_format\":\"pcm16\","
            "\"output_audio_format\":\"pcm24\","
            "\"voice\":\"%s\","
            "\"instructions\":\"%s\","
            "\"turn_detection\":{"
                "\"type\":\"server_vad\","
                "\"threshold\":%.2f,"
                "\"silence_duration_ms\":%d"
            "},"
            "\"tools\":[{"
                "\"type\":\"function\","
                "\"name\":\"set_volume\","
                "\"description\":\"设置设备扬声器音量\","
                "\"parameters\":{"
                    "\"type\":\"object\","
                    "\"properties\":{"
                        "\"level\":{"
                            "\"type\":\"integer\","
                            "\"description\":\"音量等级，0-100，其中0是静音，100是最大音量\""
                        "}"
                    "},"
                    "\"required\":[\"level\"]"
                "}"
            "}],"
            "\"tool_choice\":\"auto\""
        "}"
        "}",
        c->voice,
        c->instructions[0] ? c->instructions : "你是一个有用的语音助手,用中文回答问题,回答简洁明了。",
        c->vad_threshold,
        c->vad_silence_duration_ms
    );

    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "session.update JSON 过长");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "发送 session.update: %s", json);
    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
    if (sent < 0) {
        ESP_LOGE(TAG, "发送 session.update 失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ── 音频发送 ────────────────────────────────────────────────── */

#define AUDIO_SEND_BUF_SIZE  2000
#define AUDIO_B64_BUF_SIZE   1500

esp_err_t realtime_client_send_audio(realtime_client_t* c,
                                     const int16_t* data, size_t samples)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    if (samples == 0) return ESP_OK;

    size_t pcm_bytes = samples * sizeof(int16_t);
    if (pcm_bytes > 2000) return ESP_ERR_INVALID_ARG;

    static unsigned char b64_buf[AUDIO_B64_BUF_SIZE];
    size_t b64_len = 0;

    int b64_ret = mbedtls_base64_encode(b64_buf, sizeof(b64_buf), &b64_len,
                                        (const unsigned char*)data, pcm_bytes);
    if (b64_ret != 0) {
        ESP_LOGE(TAG, "base64 编码失败: %d", b64_ret);
        return ESP_FAIL;
    }

    static int audio_event_seq = 0;
    static char json_buf[AUDIO_SEND_BUF_SIZE];
    int n = snprintf(json_buf, sizeof(json_buf),
                     "{\"event_id\":\"evt_audio_%d\",\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}",
                     audio_event_seq++, (const char*)b64_buf);

    if (n < 0 || n >= (int)sizeof(json_buf)) {
        ESP_LOGE(TAG, "音频 JSON 过长 (%d), 需要 %d 字节", (int)sizeof(json_buf), n);
        return ESP_FAIL;
    }

    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json_buf, n);
    if (sent < 0) {
        ESP_LOGW(TAG, "发送音频失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ── 控制命令 ────────────────────────────────────────────────── */

static esp_err_t ws_send_json(realtime_client_t* c, const char* json)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, strlen(json));
    return (sent >= 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t realtime_client_cancel_response(realtime_client_t* c)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;
    c->discard_audio = true;  /* 丢弃后续残留音频 delta, 直到新回复开始 */
    ws_send_json(c, "{\"type\":\"response.cancel\"}");
    clear_ring_buffer(c);
    set_state(c, REALTIME_STATE_LISTENING);
    dispatch_event(c, REALTIME_EVENT_AUDIO_DONE, NULL, 0);
    ESP_LOGI(TAG, "发送 response.cancel (打断 AI)");
    return ESP_OK;
}

esp_err_t realtime_client_clear_audio_buffer(realtime_client_t* c)
{
    esp_err_t ret = ws_send_json(c, "{\"event_id\":\"evt_clear\",\"type\":\"input_audio_buffer.clear\"}");
    ESP_LOGI(TAG, "清空服务端音频缓冲区");
    return ret;
}

esp_err_t realtime_client_commit_audio(realtime_client_t* c)
{
    esp_err_t ret = ws_send_json(c, "{\"event_id\":\"evt_commit\",\"type\":\"input_audio_buffer.commit\"}");
    ESP_LOGI(TAG, "提交音频缓冲区 (commit)");
    return ret;
}

esp_err_t realtime_client_create_response(realtime_client_t* c)
{
    esp_err_t ret = ws_send_json(c, "{\"event_id\":\"evt_response_create\",\"type\":\"response.create\"}");
    ESP_LOGI(TAG, "请求 AI 回复 (response.create)");
    return ret;
}

/* ── 音频接收 (环形缓冲区) ────────────────────────────────────── */

static size_t ring_available(realtime_client_t* c)
{
    if (c->ring_write >= c->ring_read) {
        return c->ring_write - c->ring_read;
    }
    return c->ring_size - c->ring_read + c->ring_write;
}

size_t realtime_client_available_audio(realtime_client_t* c)
{
    if (!c) return 0;
    size_t avail = 0;
    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        avail = ring_available(c);
        xSemaphoreGive(c->audio_mutex);
    }
    return avail;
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

size_t realtime_client_get_response_audio(realtime_client_t* c,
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
            /* 无需重采样: 直接从环形缓冲区 memcpy 到输出 */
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
            /* 需要重采样: 根据期望输出量反算需要读取的输入量, 避免过度读取浪费数据 */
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
            return read_count;
        }
        xSemaphoreGive(c->audio_mutex);
    }

    return read_count;
}

/* ── JSON 协议处理 ───────────────────────────────────────────── */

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

/* 用于 process_json_message 的静态缓冲区 */
static char json_accum[65536];
static size_t json_accum_len = 0;

static void process_json_message(realtime_client_t* c, const char* json, size_t len)
{
    /* 追加到累积缓冲区 */
    if (json_accum_len + len >= sizeof(json_accum)) {
        ESP_LOGW(TAG, "JSON 接收缓冲区溢出, 重置 (%d + %d >= %d)",
                 (int)json_accum_len, (int)len, (int)sizeof(json_accum));
        json_accum_len = 0;
        /* 如果单条消息超过缓冲区大小, 直接丢弃 */
        if (len >= sizeof(json_accum)) {
            ESP_LOGE(TAG, "单条 JSON 消息过大 (%d 字节), 丢弃", (int)len);
            return;
        }
    }

    memcpy(json_accum + json_accum_len, json, len);
    json_accum_len += len;

    /* 尝试提取完整的 JSON 对象 */
    int boundary;
    while ((boundary = find_json_boundary(json_accum, json_accum_len)) > 0) {
        char saved = json_accum[boundary];
        json_accum[boundary] = '\0';

        ESP_LOGI(TAG, "收到 JSON: %.200s", json_accum);

        /* 提取 type 字段 */
        const char* type_start = strstr(json_accum, "\"type\":\"");
        if (type_start) {
            type_start += 8;
            const char* type_end = strchr(type_start, '"');
            if (type_end) {
                size_t type_len = type_end - type_start;
                char type_str[64] = {0};
                if (type_len < sizeof(type_str)) {
                    memcpy(type_str, type_start, type_len);

                    if (strcmp(type_str, "session.created") == 0) {
                        ESP_LOGI(TAG, ">> session.created");
                    }
                    else if (strcmp(type_str, "session.updated") == 0) {
                        ESP_LOGI(TAG, ">> session.updated - 会话就绪");
                        xEventGroupSetBits(c->event_group, BIT_SESSION_READY);
                        set_state(c, REALTIME_STATE_SESSION_READY);
                        dispatch_event(c, REALTIME_EVENT_SESSION_READY, NULL, 0);
                    }
                    else if (strcmp(type_str, "input_audio_buffer.speech_started") == 0) {
                        ESP_LOGI(TAG, ">> speech_started");
                        set_state(c, REALTIME_STATE_SPEECH_ACTIVE);
                        dispatch_event(c, REALTIME_EVENT_SPEECH_STARTED, NULL, 0);
                    }
                    else if (strcmp(type_str, "input_audio_buffer.speech_stopped") == 0) {
                        ESP_LOGI(TAG, ">> speech_stopped");
                        set_state(c, REALTIME_STATE_LISTENING);
                        dispatch_event(c, REALTIME_EVENT_SPEECH_STOPPED, NULL, 0);
                    }
                    else if (strcmp(type_str, "input_audio_buffer.cleared") == 0) {
                        ESP_LOGI(TAG, ">> audio cleared");
                    }
                    else if (strcmp(type_str, "input_audio_buffer.committed") == 0) {
                        ESP_LOGI(TAG, ">> audio committed");
                    }
                    else if (strcmp(type_str, "response.created") == 0) {
                        ESP_LOGI(TAG, ">> response.created");
                        c->discard_audio = false;  /* 新回复开始, 接受音频 delta */
                    }
                    else if (strcmp(type_str, "response.output_audio.started") == 0 ||
                             strcmp(type_str, "response.audio.started") == 0 ||
                             strcmp(type_str, "response.audio_transcript.started") == 0) {
                        ESP_LOGI(TAG, ">> 响应音频开始");
                        clear_ring_buffer(c);
                        set_state(c, REALTIME_STATE_RESPONDING);
                        dispatch_event(c, REALTIME_EVENT_RESPONSE_STARTED, NULL, 0);
                    }
                    else if (strcmp(type_str, "response.audio_transcript.delta") == 0) {
                        /* 首条 delta 自动触发 RESPONSE_STARTED (服务端可能不发送 started 事件) */
                        if (c->state != REALTIME_STATE_RESPONDING) {
                            ESP_LOGI(TAG, ">> 首条转录 delta, 自动开始响应");
                            clear_ring_buffer(c);
                            set_state(c, REALTIME_STATE_RESPONDING);
                            dispatch_event(c, REALTIME_EVENT_RESPONSE_STARTED, NULL, 0);
                        }
                        /* 提取 transcript delta 文本 */
                        const char* td = strstr(json_accum, "\"delta\":\"");
                        if (td) {
                            td += 9;
                            const char* tde = strchr(td, '"');
                            if (tde && (tde - td) < 512) {
                                size_t tl = tde - td;
                                char tbuf[512];
                                memcpy(tbuf, td, tl);
                                tbuf[tl] = '\0';
                                dispatch_event(c, REALTIME_EVENT_TRANSCRIPTION,
                                             (const uint8_t*)tbuf, tl);
                            }
                        }
                    }
                    else if (strcmp(type_str, "response.audio.delta") == 0 ||
                             strcmp(type_str, "response.output_audio.delta") == 0) {
                        /* 丢弃取消后残留的音频 delta, 避免 CPU 被无效解码占用 */
                        if (c->discard_audio) {
                            /* 跳过, 不处理 */
                        }
                        else {
                        /* 首条音频 delta 自动触发 RESPONSE_STARTED */
                        if (c->state != REALTIME_STATE_RESPONDING) {
                            ESP_LOGI(TAG, ">> 首条音频 delta, 自动开始响应");
                            clear_ring_buffer(c);
                            set_state(c, REALTIME_STATE_RESPONDING);
                            dispatch_event(c, REALTIME_EVENT_RESPONSE_STARTED, NULL, 0);
                        }
                        /* 提取 base64 delta 字段, 解码为 PCM 并存入环形缓冲区 */
                        const char* d = strstr(json_accum, "\"delta\":\"");
                        if (d) {
                            d += 9;
                            const char* de = strchr(d, '"');
                            if (de && (de - d) < 22000) {
                                size_t b64_len = de - d;
                                static unsigned char pcm_buf[16384];
                                size_t pcm_len = 0;
                                int b64_ret = mbedtls_base64_decode(pcm_buf, sizeof(pcm_buf), &pcm_len,
                                                                    (const unsigned char*)d, b64_len);
                                if (b64_ret == 0 && pcm_len > 0) {
                                    size_t samples = pcm_len / sizeof(int16_t);
                                    if (xSemaphoreTake(c->audio_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                                        /* memcpy 批量写入环形缓冲区, 大幅减少持锁时间 */
                                        const int16_t* pcm = (const int16_t*)pcm_buf;
                                        size_t first_part = c->ring_size - c->ring_write;
                                        if (samples <= first_part) {
                                            memcpy(&c->ring_buf[c->ring_write], pcm,
                                                   samples * sizeof(int16_t));
                                            c->ring_write += samples;
                                            if (c->ring_write >= c->ring_size) c->ring_write = 0;
                                        } else {
                                            memcpy(&c->ring_buf[c->ring_write], pcm,
                                                   first_part * sizeof(int16_t));
                                            memcpy(&c->ring_buf[0], pcm + first_part,
                                                   (samples - first_part) * sizeof(int16_t));
                                            c->ring_write = samples - first_part;
                                        }
                                        /* 检测并处理溢出 (新数据覆盖了未读数据) */
                                        size_t avail = ring_available(c);
                                        if (avail > c->ring_size - samples) {
                                            /* 发生溢出, 丢弃最旧数据 */
                                            size_t overflow = samples - (c->ring_size - avail);
                                            c->ring_read = (c->ring_read + overflow) % c->ring_size;
                                        }
                                        xSemaphoreGive(c->audio_mutex);
                                    }
                                    dispatch_event(c, REALTIME_EVENT_AUDIO_DELTA, pcm_buf, pcm_len);
                                }
                            }
                        }
                        }  /* end !discard_audio */
                    }
                    else if (strcmp(type_str, "response.output_audio.done") == 0 ||
                             strcmp(type_str, "response.audio.done") == 0 ||
                             strcmp(type_str, "response.audio_transcript.done") == 0) {
                        ESP_LOGI(TAG, ">> 响应音频结束");
                        dispatch_event(c, REALTIME_EVENT_AUDIO_DONE, NULL, 0);
                    }
                    else if (strcmp(type_str, "response.done") == 0) {
                        ESP_LOGI(TAG, ">> 响应完成");
                        set_state(c, REALTIME_STATE_SESSION_READY);
                        dispatch_event(c, REALTIME_EVENT_RESPONSE_DONE, NULL, 0);
                    }
                    else if (strcmp(type_str, "response.function_call_arguments.done") == 0) {
                        /* 提取 call_id */
                        const char* cid = strstr(json_accum, "\"call_id\":\"");
                        if (cid) {
                            cid += 11;
                            const char* cid_end = strchr(cid, '"');
                            if (cid_end && (cid_end - cid) < (int)sizeof(c->last_call_id)) {
                                size_t cl = cid_end - cid;
                                memcpy(c->last_call_id, cid, cl);
                                c->last_call_id[cl] = '\0';
                            }
                        }
                        /* 提取 name */
                        char fname[64] = {0};
                        const char* nm = strstr(json_accum, "\"name\":\"");
                        if (nm) {
                            nm += 8;
                            const char* nm_end = strchr(nm, '"');
                            if (nm_end && (nm_end - nm) < (int)sizeof(fname)) {
                                size_t nl = nm_end - nm;
                                memcpy(fname, nm, nl);
                            }
                        }
                        /* 提取 arguments JSON (是 JSON 字符串值, 内部引号被转义) */
                        const char* arg_start = strstr(json_accum, "\"arguments\":\"");
                        if (arg_start) {
                            arg_start += 13;
                            /* arguments 是 "{\"level\":80}" 格式, 找 }" 确定结束 */
                            const char* arg_end = strstr(arg_start, "}\"");
                            if (arg_end) {
                                size_t arg_len = arg_end - arg_start + 1; /* 包含 } */
                                ESP_LOGI(TAG, ">> function_call: %s, id=%s", fname, c->last_call_id);
                                /* 将 call_id + name + arguments 打包成 JSON 传给回调 */
                                char fc_buf[512];
                                int fc_n = snprintf(fc_buf, sizeof(fc_buf),
                                    "{\"call_id\":\"%s\",\"name\":\"%s\",\"arguments\":%.*s}",
                                    c->last_call_id, fname, (int)arg_len, arg_start);
                                if (fc_n > 0 && fc_n < (int)sizeof(fc_buf)) {
                                    dispatch_event(c, REALTIME_EVENT_FUNCTION_CALL,
                                                 (const uint8_t*)fc_buf, fc_n);
                                }
                            }
                        }
                    }
                    else if (strcmp(type_str, "conversation.item.input_audio_transcription.completed") == 0) {
                        const char* t = strstr(json_accum, "\"transcript\":\"");
                        if (t) {
                            t += 14;
                            const char* te = strchr(t, '"');
                            if (te && te - t < 512) {
                                char transcript[512];
                                size_t tl = te - t;
                                memcpy(transcript, t, tl);
                                transcript[tl] = '\0';
                                ESP_LOGI(TAG, "用户说: %s", transcript);
                                dispatch_event(c, REALTIME_EVENT_USER_TRANSCRIPTION,
                                             (const uint8_t*)transcript, tl);
                            }
                        }
                    }
                    else if (strcmp(type_str, "error") == 0) {
                        /* "none active response" 是 cancel 的正常竞态, 降级为警告 */
                        if (strstr(json_accum, "none active response")) {
                            ESP_LOGW(TAG, ">> 服务端提示: %.200s", json_accum);
                        } else {
                            ESP_LOGE(TAG, ">> 服务端错误: %.200s", json_accum);
                        }
                        /* "none active response" 表示 cancel 时已无活跃回复,
                           服务端已回到 listening 状态, 同步本地状态 */
                        if (strstr(json_accum, "none active response")) {
                            set_state(c, REALTIME_STATE_LISTENING);
                            ESP_LOGI(TAG, ">> 无活跃回复, 状态同步为 LISTENING");
                        }
                        snprintf(c->last_error, sizeof(c->last_error),
                                "Server error: %.200s", json_accum);
                        dispatch_event(c, REALTIME_EVENT_ERROR,
                                      (const uint8_t*)c->last_error,
                                      strlen(c->last_error));
                    }
                    else if (strcmp(type_str, "session.expired") == 0 ||
                             strcmp(type_str, "session.timeout") == 0) {
                        ESP_LOGW(TAG, "会话过期, 需要重连");
                        set_state(c, REALTIME_STATE_DISCONNECTED);
                        dispatch_event(c, REALTIME_EVENT_DISCONNECTED, NULL, 0);
                    }
                }
            }
        }

        json_accum[boundary] = saved;

        /* 从缓冲区移除已处理的消息 */
        size_t remaining = json_accum_len - boundary;
        if (remaining > 0) {
            memmove(json_accum, json_accum + boundary, remaining);
        }
        json_accum_len = remaining;

        /* 让步给其他任务, 防止看门狗超时 */
        vTaskDelay(1);
    }
}

/* ── 回调设置 ────────────────────────────────────────────────── */

void realtime_client_set_callback(realtime_client_t* c,
                                  realtime_event_callback_t callback,
                                  void* user_data)
{
    if (!c) return;
    c->event_cb       = callback;
    c->event_user_data = user_data;
}

esp_err_t realtime_client_send_function_call_output(realtime_client_t* c,
                                                     const char* call_id,
                                                     const char* output)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;

    char json[JSON_BUF_SIZE];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"type\":\"conversation.item.create\","
        "\"item\":{"
            "\"type\":\"function_call_output\","
            "\"call_id\":\"%s\","
            "\"output\":\"%s\""
        "}"
        "}",
        call_id, output);

    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "function_call_output JSON 过长");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "发送 function_call_output: call_id=%s", call_id);
    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
    if (sent < 0) {
        ESP_LOGE(TAG, "发送 function_call_output 失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t realtime_client_inject_user_message(realtime_client_t* c,
                                               const char* text)
{
    if (!c || !c->ws_connected) return ESP_ERR_INVALID_STATE;

    /* JSON 转义 text 中的特殊字符 */
    char escaped[JSON_BUF_SIZE / 2];
    size_t ei = 0;
    for (const char* p = text; *p && ei < sizeof(escaped) - 2; p++) {
        if (*p == '"') { escaped[ei++] = '\\'; escaped[ei++] = '"'; }
        else if (*p == '\\') { escaped[ei++] = '\\'; escaped[ei++] = '\\'; }
        else { escaped[ei++] = *p; }
    }
    escaped[ei] = '\0';

    /* 发送 conversation.item.create (user message) */
    char json[JSON_BUF_SIZE];
    int n = snprintf(json, sizeof(json),
        "{"
        "\"type\":\"conversation.item.create\","
        "\"item\":{"
            "\"type\":\"message\","
            "\"role\":\"user\","
            "\"content\":["
                "{\"type\":\"input_text\",\"text\":\"%s\"}"
            "]"
        "}"
        "}", escaped);

    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "inject_user_message JSON 过长");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "注入用户消息: %s", text);
    int sent = ws_send_frame(c, WS_OPCODE_TEXT, (const uint8_t*)json, n);
    if (sent < 0) {
        ESP_LOGE(TAG, "发送用户消息失败");
        return ESP_FAIL;
    }

    /* 发送 response.create 触发模型回复 */
    sent = ws_send_frame(c, WS_OPCODE_TEXT,
                         (const uint8_t*)"{\"type\":\"response.create\"}", 26);
    if (sent < 0) {
        ESP_LOGE(TAG, "发送 response.create 失败");
        return ESP_FAIL;
    }

    return ESP_OK;
}
