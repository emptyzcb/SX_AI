/**
 * @file minimax_music.cc
 * @brief Minimax Music Generation API 客户端
 *
 * 调用 Minimax /v1/music_generation 接口生成音乐,
 * 返回二进制音频数据供 I2S 播放。
 */

extern "C" {
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
}

static const char* TAG = "MinimaxMusic";

/* ── HTTP 响应累积缓冲区 ── */
#define HTTP_RESP_BUF_SIZE  (512 * 1024)  // 512KB (含 JSON + hex 音频)
#define AUDIO_BUF_SIZE      (256 * 1024)  // 256KB 解码后音频

typedef struct {
    uint8_t* data;
    size_t   len;
    size_t   cap;
} resp_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t* evt)
{
    resp_buf_t* buf = (resp_buf_t*)evt->user_data;
    switch (evt->event_id) {
    case HTTP_EVENT_ON_DATA:
        if (buf->len + evt->data_len <= buf->cap) {
            memcpy(buf->data + buf->len, evt->data, evt->data_len);
            buf->len += evt->data_len;
        } else {
            ESP_LOGW(TAG, "HTTP body 超过缓冲区上限 %zu", buf->cap);
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

/* ── 简单的 hex 解码: "1a2b3c" → {0x1a,0x2b,0x3c} ── */
static size_t hex_decode(const char* hex, uint8_t* out, size_t out_cap)
{
    size_t len = strlen(hex);
    if (len % 2) len--;
    size_t out_len = 0;
    for (size_t i = 0; i < len && out_len < out_cap; i += 2) {
        char h = hex[i], l = hex[i + 1];
        uint8_t b = 0;
        if (h >= '0' && h <= '9') b = (h - '0') << 4;
        else if (h >= 'a' && h <= 'f') b = (h - 'a' + 10) << 4;
        else if (h >= 'A' && h <= 'F') b = (h - 'A' + 10) << 4;
        else continue;
        if (l >= '0' && l <= '9') b |= (l - '0');
        else if (l >= 'a' && l <= 'f') b |= (l - 'a' + 10);
        else if (l >= 'A' && l <= 'F') b |= (l - 'A' + 10);
        else continue;
        out[out_len++] = b;
    }
    return out_len;
}

/* ── 从 JSON 中提取字符串值: "audio":"..." → 返回值的起始指针和长度 ── */
static bool json_extract_string(const char* json, const char* key,
                                const char** val_start, size_t* val_len)
{
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* p = strstr(json, search);
    if (!p) return false;
    p += strlen(search);
    *val_start = p;
    const char* end = strchr(p, '"');
    if (!end) return false;
    *val_len = end - p;
    return true;
}

extern "C" esp_err_t minimax_generate_music(const char* api_key, const char* prompt,
                                 uint8_t** audio_out, size_t* audio_len)
{
    *audio_out = nullptr;
    *audio_len = 0;

    /* ── 分配响应缓冲区 ── */
    resp_buf_t rbuf;
    rbuf.data = (uint8_t*)malloc(HTTP_RESP_BUF_SIZE);
    if (!rbuf.data) {
        ESP_LOGE(TAG, "分配响应缓冲区失败");
        return ESP_ERR_NO_MEM;
    }
    rbuf.cap = HTTP_RESP_BUF_SIZE;

    /* ═══════════════════════════════════════════════════
     * Step 1: POST /v1/music_generation 生成音乐
     * ═══════════════════════════════════════════════════ */
    ESP_LOGI(TAG, "请求 Minimax 音乐生成: %s", prompt);

    esp_http_client_config_t cfg = {};
    cfg.url = "https://47.100.184.181/v1/music_generation";
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 90000;  // 音乐生成最长 90 秒
    cfg.event_handler = http_event_handler;
    cfg.user_data = &rbuf;
    cfg.buffer_size = 4096;
    cfg.disable_auto_redirect = false;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.skip_cert_common_name_check = true;  // IP 直连跳过 CN 检查

    esp_http_client_handle_t client = esp_http_client_init(&cfg);

    /* 设置请求头 */
    char auth[256];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    esp_http_client_set_header(client, "Host", "api.minimaxi.com");
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", "application/json");

    /* 构建请求体: instrumental mode, 输出 URL */
    char req_body[1024];
    snprintf(req_body, sizeof(req_body),
        "{"
        "\"model\":\"music-2.6\","
        "\"prompt\":\"%s\","
        "\"is_instrumental\":true,"
        "\"output_format\":\"url\","
        "\"audio_setting\":{"
            "\"sample_rate\":24000,"
            "\"bitrate\":128000,"
            "\"format\":\"pcm\""
        "}"
        "}", prompt);

    esp_http_client_set_post_field(client, req_body, strlen(req_body));
    ESP_LOGI(TAG, "发送请求: %s", req_body);

    rbuf.len = 0;
    esp_err_t ret = esp_http_client_perform(client);

    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP %d, 响应长度: %zu", status, rbuf.len);

    if (ret != ESP_OK || status != 200) {
        ESP_LOGE(TAG, "音乐生成失败: ret=%d (%s), status=%d", ret, esp_err_to_name(ret), status);
        if (rbuf.len > 0 && rbuf.len < 2048) {
            ESP_LOGE(TAG, "响应: %.*s", (int)rbuf.len, (const char*)rbuf.data);
        }
        esp_http_client_cleanup(client);
        free(rbuf.data);
        return ESP_FAIL;
    }

    /* ── 解析 JSON, 提取 audio URL ── */
    rbuf.data[rbuf.len] = '\0';
    const char* json = (const char*)rbuf.data;

    const char* audio_url = nullptr;
    size_t url_len = 0;

    /* 先尝试提取 URL (output_format: url) */
    if (!json_extract_string(json, "audio", &audio_url, &url_len)) {
        /* 尝试 hex 模式 */
        if (!json_extract_string(json, "audio", &audio_url, &url_len)) {
            ESP_LOGE(TAG, "JSON 中未找到 audio 字段");
            ESP_LOGE(TAG, "响应: %s", json);
            esp_http_client_cleanup(client);
            free(rbuf.data);
            return ESP_FAIL;
        }
    }

    ESP_LOGI(TAG, "音频 URL: %.*s", (int)url_len, audio_url);

    /* 检查是否为 hex 数据 (不以 http 开头) */
    bool is_hex = (url_len < 7 || memcmp(audio_url, "http", 4) != 0);

    uint8_t* audio_buf = (uint8_t*)malloc(AUDIO_BUF_SIZE);
    if (!audio_buf) {
        ESP_LOGE(TAG, "分配音频缓冲区失败");
        esp_http_client_cleanup(client);
        free(rbuf.data);
        return ESP_ERR_NO_MEM;
    }

    if (is_hex) {
        /* ── 直接解码 hex 数据 ── */
        char* hex_str = (char*)malloc(url_len + 1);
        if (!hex_str) {
            free(audio_buf);
            esp_http_client_cleanup(client);
            free(rbuf.data);
            return ESP_ERR_NO_MEM;
        }
        memcpy(hex_str, audio_url, url_len);
        hex_str[url_len] = '\0';
        *audio_len = hex_decode(hex_str, audio_buf, AUDIO_BUF_SIZE);
        free(hex_str);
        ESP_LOGI(TAG, "Hex 解码完成: %zu 字节音频", *audio_len);
    } else {
        /* ── 下载 URL 中的音频 ── */
        char* url_buf = (char*)malloc(url_len + 1);
        if (!url_buf) {
            free(audio_buf);
            esp_http_client_cleanup(client);
            free(rbuf.data);
            return ESP_ERR_NO_MEM;
        }
        memcpy(url_buf, audio_url, url_len);
        url_buf[url_len] = '\0';

        ESP_LOGI(TAG, "下载音频: %s", url_buf);

        /* 重新初始化 HTTP client 下载音频 */
        esp_http_client_cleanup(client);

        resp_buf_t dbuf;
        dbuf.data = audio_buf;
        dbuf.len = 0;
        dbuf.cap = AUDIO_BUF_SIZE;

        esp_http_client_config_t dcfg = {};
        dcfg.url = url_buf;
        dcfg.method = HTTP_METHOD_GET;
        dcfg.timeout_ms = 30000;
        dcfg.event_handler = http_event_handler;
        dcfg.user_data = &dbuf;
        dcfg.buffer_size = 4096;
        dcfg.crt_bundle_attach = esp_crt_bundle_attach;

        client = esp_http_client_init(&dcfg);
        ret = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "下载 HTTP %d, 大小: %zu", status, dbuf.len);

        if (ret != ESP_OK || status != 200) {
            ESP_LOGE(TAG, "下载音频失败");
            free(url_buf);
            free(audio_buf);
            esp_http_client_cleanup(client);
            free(rbuf.data);
            return ESP_FAIL;
        }

        *audio_len = dbuf.len;
        free(url_buf);
    }

    esp_http_client_cleanup(client);
    free(rbuf.data);

    if (*audio_len == 0) {
        ESP_LOGE(TAG, "生成的音频为空");
        free(audio_buf);
        return ESP_FAIL;
    }

    *audio_out = audio_buf;
    ESP_LOGI(TAG, "音乐生成成功: %zu 字节", *audio_len);
    return ESP_OK;
}
