
extern "C"
{
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_system.h"
}

#include "audio_manager.h"
#include "wifi_manager.h"
#include "keyWeakUp.h"
#include "config_server.h"
#include "device_id_manager.h"
#include "ble_adv.h"
#include "bsp_board.h"
#include "multimodal_client.h"
/* 音乐播放已禁用, 释放内存给对话 */
/* #include "music_player.h" */
#include "cJSON.h"
static const char *TAG = "全双工语音";

/* ── 音频提示文件 ───────────────────────────────────────────────── */
#include "mock_voices/Power_on.h"
#include "mock_voices/wifi_Successe.h"
#include "mock_voices/wifi_Failure.h"
#include "mock_voices/Shut_down.h"
#include "mock_voices/Hello_Hi.h"
#include "mock_voices/custom.h"
/* #include "mock_voices/music_pop.h" */
/* #include "mock_voices/music_lullaby.h" */
/* #include "mock_voices/music_cheerful.h" */

/* ── 阿里云 API Key ─────────────────────────────────────────── */
#ifndef ALIYUN_API_KEY
#define ALIYUN_API_KEY ""
#endif

/* ── 硬件引脚 ───────────────────────────────────────────────── */
#define LED_GPIO GPIO_NUM_21
#define KEY_GPIO GPIO_NUM_11

/* ── 音频参数 ───────────────────────────────────────────────── */
#define SAMPLE_RATE      16000  // 输入采样率 (发送给 API)
#define OUTPUT_RATE      24000  // 多模态 TTS 原生输出 24kHz
#define AUDIO_CHUNK_MS   20     // 每次读取 20ms 的音频 (小 chunk 更可靠)
/* I2S RX 配置为 mono 模式, 直接读取 mono 数据 */
#define AUDIO_MONO_SAMPLES   ((SAMPLE_RATE * AUDIO_CHUNK_MS) / 1000)      // 320
#define AUDIO_CHUNK_BYTES    (AUDIO_MONO_SAMPLES * sizeof(int16_t))        // 640

/* ── 系统状态 ───────────────────────────────────────────────── */
typedef enum {
    STATE_WAITING_WAKEUP = 0,  // 休眠: 等待长按唤醒
    STATE_ACTIVE,              // 激活: 全双工语音互动
} system_state_t;

/* ── 全局变量 ───────────────────────────────────────────────── */
static volatile system_state_t current_state = STATE_WAITING_WAKEUP;
static WiFiManager*      wifi_manager = nullptr;
static AudioManager*     audio_manager = nullptr;
static multimodal_client_t* multimodal = nullptr;
static bool              wifi_connected = false;
static bool              has_wifi_config = false;  // NVS 中有 WiFi 凭据
static bool              audio_hw_ready  = false;  // 音频硬件已初始化
static char              saved_ssid[33] = {0};
static char              saved_pass[65] = {0};

/* 对话状态追踪 */
static volatile bool ai_is_responding = false;     // AI 正在回复中
static volatile bool session_ready    = false;     // API 会话就绪
static volatile bool is_recording     = false;     // 正在发送音频到服务端 (VAD 倾听中)
static int64_t recording_start_us = 0;    // 录音开始时间
#define MAX_RECORDING_SEC   15            // 最长录音 15 秒后自动提交
static volatile int response_generation = 0;       // 当前响应代次
static volatile int last_started_generation = 0;  // 最近一次 RESPONSE_STARTED 的代次

static volatile bool need_audio_reset = false;            // 新回复到来时, 主循环需重置音频管理器
static volatile bool wait_for_listening = false;          // 等待服务端 DialogStateChanged(Listening) 后才能发送音频
static volatile bool play_wifi_success_on_ready = false;  // 延后到 SESSION_READY 播放 WiFi 成功音频
static volatile bool pending_wifi_success_audio = false;  // 主循环待播放的 WiFi 成功音频
/* 音乐播放已禁用, 释放内存给屏幕和对话 */
/* static volatile bool music_is_playing = false; */
/* static bool music_deferred = false; */
/* static int64_t music_deferred_at = 0; */
/* static char music_deferred_url[512] = ""; */
/* static char music_deferred_name[128] = ""; */
/* 静默响应自动恢复: 服务端下发空 spoken/text 的 RespondingContent 时,
 * 自动发送 "继续" 触发真正的 TTS 回复, 限重试 1 次防止无限循环 */
static volatile bool silent_response_detected = false;    // 本轮回复 spoken+text 均为空
static volatile bool had_audio_this_round = false;        // 本轮回复出现了 RespondingStarted (有 TTS)
static volatile int  auto_retry_count = 0;                // 连续自动重试计数, 收到用户语音后清零

static volatile int64_t responding_ended_at_us = 0;       // AI 回复结束时刻 (用于超时强制停止播放)
static volatile int64_t interrupt_at_us = 0;              // 中断请求时刻 (用于 Stopped 超时兜底)
static volatile int64_t session_lost_at_us = 0;           // 中断后等待 SESSION_READY 的开始时刻 (超时兜底重连)

/* 重连相关 */
static volatile bool need_reconnect = false;       // WebSocket 掉线,需要重连
static volatile int64_t last_disconnect_us = 0;    // 上次断线时间 (用于重连延时)

/* LED 控制 */
static void led_on(void)  { gpio_set_level(LED_GPIO, 1); }
static void led_off(void) { gpio_set_level(LED_GPIO, 0); }

/* 播放 mono PCM 音频 (I2S 配置为 mono 模式, 直接播放) */
static esp_err_t play_mono_audio(const unsigned char* mono_data, size_t mono_len)
{
    return bsp_play_audio(mono_data, mono_len);
}

/* ── 前向声明 ───────────────────────────────────────────────── */
static void enter_sleep_mode(void);
static void wake_up_and_connect(void);
static void configure_runtime_log_levels(void);
static void init_led(void);
/* 音乐播放已禁用 */
/* static void on_music_event(music_player_state_t state, const char* detail, void* user_data); */

/* ═══════════════════════════════════════════════════════════════
 * 多模态交互事件回调
 * ═══════════════════════════════════════════════════════════════ */

static void on_multimodal_event(multimodal_event_t event,
                                const uint8_t* data, size_t len,
                                void* user_data)
{
    switch (event) {

    case MM_EVENT_CONNECTED:
        ESP_LOGI(TAG, ">>> WebSocket 已连接,等待会话就绪...");
        wait_for_listening = true;  /* 需要等待 DialogStateChanged(Listening) */
        led_on();
        break;

    case MM_EVENT_SESSION_READY:
        /* WiFi成功音频设标志, 主循环播放 (不在回调中阻塞recv_task) */
        if (play_wifi_success_on_ready) {
            play_wifi_success_on_ready = false;
            pending_wifi_success_audio = true;
        }
        ESP_LOGI(TAG, ">>> 会话就绪,短按按键开始倾听");
        session_ready = true;
        wait_for_listening = false;  /* DialogStateChanged(Listening) 已到达, 允许发送音频 */
        interrupt_at_us = 0;         /* 中断已完成, 清除超时计时器 */
        session_lost_at_us = 0;      /* 会话已恢复, 清除兜底计时器 */
        ai_is_responding = false;
        /* 注意: 不清除 silent_response_detected 和 had_audio_this_round!
         * SESSION_READY 在每轮 Thinking→Listening 转换时都可能触发,
         * 清除这些 flag 会导致 auto-retry 永远无法触发 */
        /* 仅在初始连接时重置录音状态 */
        if (/* 初始连接 */ current_state == STATE_WAITING_WAKEUP) {
            is_recording = false;
        }
        break;

    case MM_EVENT_SPEECH_STARTED:
        ESP_LOGI(TAG, ">>> 检测到用户开始说话");
        interrupt_at_us = 0;  /* VAD 自动打断成功, 清除兜底超时 */
        silent_response_detected = false;
        had_audio_this_round = false;
        /* 注意: 不重置 auto_retry_count!
         * 用户催促性发言不应让静默响应计数器归零,
         * 否则会形成 "静默→重试→用户说话→清零→又静默→又重试" 的死循环.
         * auto_retry_count 只在 RESPONDING_STARTED (真正的 TTS 响应) 时重置. */
        break;

    case MM_EVENT_SPEECH_STOPPED:
        ESP_LOGI(TAG, ">>> 检测到用户停止说话,服务端自动处理中...");
        /* VAD 模式: 不停止发送音频, 服务端自动 commit+create_response,
           响应完成后继续监听下一轮说话 */
        break;

    case MM_EVENT_RESPONDING_STARTED:
        ESP_LOGI(TAG, ">>> AI 开始回复");
        response_generation = response_generation + 1;
        last_started_generation = response_generation;
        ai_is_responding = true;
        had_audio_this_round = true;
        silent_response_detected = false;  /* 有 TTS 则不是静默响应 */
        auto_retry_count = 0;             /* 成功触发 TTS → 重置静默计数器 */
        is_recording = false;  /* 停止发送音频, 防止扬声器回声被 ASR 误识别 */
        interrupt_at_us = 0;  /* 新回复已开始, 清除打断兜底超时 */
        responding_ended_at_us = 0;  /* 清除上轮回复的结束时间戳, 防止误触发超时清理 */
        /* 通知主循环在下次迭代时重置音频管理器, 避免新旧音频重叠 */
        need_audio_reset = true;
        break;

    case MM_EVENT_AUDIO_DELTA:
        /* 音频已自动存入 multimodal 客户端环形缓冲区 (24kHz) */
        /* 主循环中会读取、重采样并播放 */
        break;

    case MM_EVENT_AUDIO_DONE:
        ESP_LOGI(TAG, ">>> AI 音频输出结束");
        if (response_generation == last_started_generation) {
            ai_is_responding = false;
            /* finishStreamingPlayback 由主循环统一调用, 避免跨任务 I2S 争抢 */
        }
        break;

    case MM_EVENT_RESPONDING_ENDED:
        ESP_LOGI(TAG, ">>> AI 回复完成");
        if (response_generation == last_started_generation) {
            ai_is_responding = false;
            responding_ended_at_us = esp_timer_get_time();
            interrupt_at_us = 0;
            if (!is_recording) led_on();
        }
        break;

    case MM_EVENT_RESPONSE_TEXT:
        /* AI 回复文本增量, 仅用于调试日志 */
        if (data && len > 0) {
            ESP_LOGI(TAG, ">>> AI: %.*s", (int)len, (const char*)data);
        }
        break;

    case MM_EVENT_TRANSCRIPTION:
        if (data && len > 0) {
            ESP_LOGI(TAG, ">>> 用户: %.*s", (int)len, (const char*)data);
            /* 本地音量关键词检测 (仅用户语音, 避免 AI 回复自触发) */
            const char* text = (const char*)data;
            int target_volume = -1;

            /* ── 百分比指令: "百分之五十"、"音量调到80%"、"音量50" ── */
            const char* pct_key = strstr(text, "百分之");
            if (pct_key) {
                const char* num_str = pct_key + strlen("百分之");
                /* 先尝试阿拉伯数字: "百分之50" */
                target_volume = atoi(num_str);
                /* 如果 atoi 失败 (如 "五十"), 尝试中文数字 */
                if (target_volume == 0 && *num_str != '\0' && *num_str != '0') {
                    if (strstr(num_str, "百")) {
                        target_volume = 100;
                    } else if (strstr(num_str, "九十")) {
                        target_volume = 90;
                    } else if (strstr(num_str, "八十")) {
                        target_volume = 80;
                    } else if (strstr(num_str, "七十")) {
                        target_volume = 70;
                    } else if (strstr(num_str, "六十")) {
                        target_volume = 60;
                    } else if (strstr(num_str, "五十")) {
                        target_volume = 50;
                    } else if (strstr(num_str, "四十")) {
                        target_volume = 40;
                    } else if (strstr(num_str, "三十")) {
                        target_volume = 30;
                    } else if (strstr(num_str, "二十")) {
                        target_volume = 20;
                    } else if (strstr(num_str, "十")) {
                        target_volume = 10;
                    }
                }
            } else {
                /* "音量调到 80 %" / "调到 80%" / "音量 80" */
                const char* vol = strstr(text, "音量");
                if (!vol) vol = strstr(text, "调到");
                if (vol) {
                    const char* num = vol;
                    while (*num && !(*num >= '0' && *num <= '9')) num++;
                    if (*num >= '0' && *num <= '9') {
                        int val = atoi(num);
                        if (val >= 1 && val <= 100) {
                            const char* before = num;
                            while (before > vol && before[-1] == ' ') before--;
                            if (strstr(vol, "调到") || strstr(vol, "设为")
                                || strstr(vol, "设置") || strstr(vol, "改成")
                                || strstr(vol, "调整到") || strstr(vol, "调节到")) {
                                target_volume = val;
                            } else if (num - vol > 0) {
                                target_volume = val;
                            }
                        }
                    }
                }
            }

            /* ── 静音/最大音量 ── */
            if (target_volume < 0) {
                if (strstr(text, "静音") || strstr(text, "关闭声音")
                    || strstr(text, "关掉声音") || strstr(text, "别出声")) {
                    target_volume = 0;
                } else if (strstr(text, "最大音量") || strstr(text, "音量最大")
                          || strstr(text, "最大声") || strstr(text, "开到最大")) {
                    target_volume = 100;
                }
            }

            /* ── 相对调节: "音量调大"、"声音大一点"等 ── */
            if (target_volume < 0) {
                if (strstr(text, "音量调大") || strstr(text, "声音大一点")
                    || strstr(text, "大点声") || strstr(text, "音量加大")
                    || strstr(text, "太轻了") || strstr(text, "听不清")
                    || strstr(text, "听不见") || strstr(text, "声音太小")
                    || strstr(text, "调大音量") || strstr(text, "大一点声")) {
                    int cur;
                    if (bsp_get_play_volume(&cur) == ESP_OK) {
                        target_volume = (cur + 20 > 100) ? 100 : cur + 20;
                    }
                } else if (strstr(text, "音量调小") || strstr(text, "声音小一点")
                          || strstr(text, "小点声") || strstr(text, "音量减小")
                          || strstr(text, "太吵了") || strstr(text, "太大声")
                          || strstr(text, "声音太大") || strstr(text, "震耳朵")
                          || strstr(text, "调小音量") || strstr(text, "小一点声")
                          || strstr(text, "降低音量") || strstr(text, "声音轻一点")) {
                    int cur;
                    if (bsp_get_play_volume(&cur) == ESP_OK) {
                        target_volume = (cur - 20 < 0) ? 0 : cur - 20;
                    }
                }
            }

            if (target_volume >= 0) {
                esp_err_t ret = bsp_set_play_volume(target_volume);
                ESP_LOGI(TAG, "本地音量调节: %d, 结果: %s", target_volume,
                         ret == ESP_OK ? "成功" : "失败");
            }

            /* ── 本地音乐关键词检测 → 已禁用, 由服务器 MCP 服务处理音乐 ── */
#if 0
            {
                bool music_triggered = false;
                if (strstr(text, "放首歌") || strstr(text, "放音乐") || strstr(text, "放点音乐")
                    || strstr(text, "来首歌") || strstr(text, "来首音乐") || strstr(text, "来一首")
                    || strstr(text, "播首歌") || strstr(text, "播音乐") || strstr(text, "放首")
                    || strstr(text, "播首") || strstr(text, "放点歌") || strstr(text, "来点音乐")
                    || strstr(text, "来段音乐") || strstr(text, "播放首歌") || strstr(text, "给我放首")
                    || strstr(text, "给我来首") || strstr(text, "帮我放首") || strstr(text, "帮我播放")
                    || strstr(text, "唱首歌") || strstr(text, "唱支歌") || strstr(text, "唱个歌")
                    || strstr(text, "唱一首") || strstr(text, "唱歌") || strstr(text, "来段")) {
                    music_triggered = true;
                } else if ((strstr(text, "播放") || strstr(text, "放"))
                           && (strstr(text, "歌") || strstr(text, "音乐") || strstr(text, "曲"))) {
                    music_triggered = true;
                } else if ((strstr(text, "听") || strstr(text, "想听") || strstr(text, "来"))
                           && (strstr(text, "首歌") || strstr(text, "音乐") || strstr(text, "曲子"))) {
                    music_triggered = true;
                }

                if (music_triggered && multimodal) {
                    ESP_LOGI(TAG, "🎵 检测到音乐请求, 准备播放嵌入式音乐");
                    music_play_pending = true;
                }
            }
#endif
        }
        break;

    case MM_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, ">>> WebSocket 断开");
        session_ready = false;
        ai_is_responding = false;
        is_recording = false;
        need_reconnect = true;
        /* 立即重连, 不等待延迟 */
        last_disconnect_us = esp_timer_get_time() - 2500000;
        break;

    case MM_EVENT_RESPONDING_CONTENT:
        /* 解析 RespondingContent 中的 music URL
         * 服务端可能通过以下字段下发:
         *   extra_info.tool_calls[]  — 标准 function call 格式
         *   extra_info.commands      — JSON 字符串数组 (百炼音乐电台 MCP)
         *   extra_info.tool_infos    — 另一 MCP 返回格式              */
        if (data && len > 0) {
            const char* json_str = (const char*)data;
            ESP_LOGI(TAG, ">>> RespondingContent: %.*s", (int)len, json_str);

            cJSON* root = cJSON_ParseWithLength(json_str, (int)len);
            if (!root) {
                ESP_LOGE(TAG, "cJSON 解析失败! len=%d, free_heap=%lu, min_heap=%lu",
                         (int)len, (unsigned long)esp_get_free_heap_size(),
                         (unsigned long)esp_get_minimum_free_heap_size());
                break;
            }

            cJSON* payload = cJSON_GetObjectItem(root, "payload");
            cJSON* output = payload ? cJSON_GetObjectItem(payload, "output") : NULL;
            cJSON* subj = output ? output : root;

            /* ── 静默响应检测: spoken+text 均为空且 finished=true ── */
            cJSON* spoken_json  = cJSON_GetObjectItem(subj, "spoken");
            cJSON* text_json    = cJSON_GetObjectItem(subj, "text");
            cJSON* finished_json = cJSON_GetObjectItem(subj, "finished");
            if (finished_json && cJSON_IsTrue(finished_json)) {
                const char* sv = (spoken_json && cJSON_IsString(spoken_json))
                                 ? cJSON_GetStringValue(spoken_json) : "";
                const char* tv = (text_json && cJSON_IsString(text_json))
                                 ? cJSON_GetStringValue(text_json) : "";
                if (sv[0] == '\0' && tv[0] == '\0') {
                    silent_response_detected = true;
                    ESP_LOGW(TAG, ">>> 检测到静默响应 (spoken/text 均为空, finished=true)");
                }
            }

            cJSON* extra_info = cJSON_GetObjectItem(subj, "extra_info");

            if (!extra_info) { cJSON_Delete(root); break; }

            char music_url[512] = "";
            char music_name[128] = "未知歌曲";

            /* Helper: safely copy cJSON string value to local buffer */
            #define COPY_JSON_STR(dst, cjson_obj, field) do { \
                cJSON* _item = cJSON_GetObjectItem((cjson_obj), (field)); \
                if (_item && cJSON_IsString(_item)) \
                    strncpy((dst), cJSON_GetStringValue(_item), sizeof(dst) - 1); \
            } while(0)

            /* ── 格式1: tool_calls (标准 function call) ── */
            cJSON* tool_calls = cJSON_GetObjectItem(extra_info, "tool_calls");
            if (tool_calls && cJSON_IsArray(tool_calls) && cJSON_GetArraySize(tool_calls) > 0) {
                cJSON* first_call = cJSON_GetArrayItem(tool_calls, 0);
                cJSON* function = cJSON_GetObjectItem(first_call, "function");
                cJSON* func_name = cJSON_GetObjectItem(function, "name");
                cJSON* arguments = cJSON_GetObjectItem(function, "arguments");

                if (func_name && cJSON_IsString(func_name)
                    && strcmp(cJSON_GetStringValue(func_name), "play_music") == 0
                    && arguments && cJSON_IsArray(arguments)
                    && cJSON_GetArraySize(arguments) > 0) {
                    cJSON* arg0 = cJSON_GetArrayItem(arguments, 0);
                    cJSON* music_info_json = cJSON_GetObjectItem(arg0, "music_info");
                    if (music_info_json && cJSON_IsString(music_info_json)) {
                        cJSON* music_info = cJSON_Parse(cJSON_GetStringValue(music_info_json));
                        if (music_info) {
                            COPY_JSON_STR(music_url, music_info, "audios");
                            COPY_JSON_STR(music_name, music_info, "songName");
                            cJSON_Delete(music_info);
                        }
                    }
                }
            }

            /* ── 格式2: commands — JSON 字符串数组 (百炼音乐电台 MCP) ── */
            if (!music_url[0]) {
                cJSON* commands = cJSON_GetObjectItem(extra_info, "commands");
                if (commands && cJSON_IsString(commands)) {
                    cJSON* cmds_array = cJSON_Parse(cJSON_GetStringValue(commands));
                    if (cmds_array && cJSON_IsArray(cmds_array)) {
                        int cmd_count = cJSON_GetArraySize(cmds_array);
                        for (int ci = 0; ci < cmd_count && !music_url[0]; ci++) {
                            cJSON* cmd = cJSON_GetArrayItem(cmds_array, ci);
                            cJSON* cmd_name = cJSON_GetObjectItem(cmd, "name");
                            if (!cmd_name || !cJSON_IsString(cmd_name)) continue;
                            if (strcmp(cJSON_GetStringValue(cmd_name), "play_music") != 0) continue;

                            cJSON* params = cJSON_GetObjectItem(cmd, "params");
                            if (!params || !cJSON_IsArray(params)) continue;

                            /* Also try top-level music_info directly on command */
                            cJSON* direct_mi = cJSON_GetObjectItem(cmd, "music_info");
                            if (direct_mi && cJSON_IsString(direct_mi)) {
                                cJSON* mi = cJSON_Parse(cJSON_GetStringValue(direct_mi));
                                if (mi) {
                                    COPY_JSON_STR(music_url, mi, "audios");
                                    cJSON_Delete(mi);
                                }
                            }

                            /* Scan params[] for music_info */
                            int pcount = cJSON_GetArraySize(params);
                            for (int pi = 0; pi < pcount && !music_url[0]; pi++) {
                                cJSON* param = cJSON_GetArrayItem(params, pi);
                                cJSON* pn = cJSON_GetObjectItem(param, "name");
                                if (!pn || !cJSON_IsString(pn)) continue;
                                const char* pname = cJSON_GetStringValue(pn);

                                if (strcmp(pname, "music_info") == 0) {
                                    /* Try normValue first (MCP agent format) */
                                    cJSON* nv = cJSON_GetObjectItem(param, "normValue");
                                    if (nv && cJSON_IsString(nv)) {
                                        cJSON* mi = cJSON_Parse(cJSON_GetStringValue(nv));
                                        if (mi) {
                                            COPY_JSON_STR(music_url, mi, "audios");
                                            COPY_JSON_STR(music_name, mi, "songName");
                                            cJSON_Delete(mi);
                                        }
                                    }
                                    /* Also try value field directly */
                                    if (!music_url[0]) {
                                        cJSON* v = cJSON_GetObjectItem(param, "value");
                                        if (v && cJSON_IsString(v)) {
                                            cJSON* mi = cJSON_Parse(cJSON_GetStringValue(v));
                                            if (mi) {
                                                COPY_JSON_STR(music_url, mi, "audios");
                                                cJSON_Delete(mi);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        cJSON_Delete(cmds_array);
                    }
                }
            }

            /* ── 格式3: tool_infos ── */
            if (!music_url[0]) {
                cJSON* tool_infos = cJSON_GetObjectItem(extra_info, "tool_infos");
                if (tool_infos && cJSON_IsString(tool_infos)) {
                    cJSON* ti_array = cJSON_Parse(cJSON_GetStringValue(tool_infos));
                    if (ti_array && cJSON_IsArray(ti_array)) {
                        int ti_count = cJSON_GetArraySize(ti_array);
                        for (int i = 0; i < ti_count && !music_url[0]; i++) {
                            cJSON* ti = cJSON_GetArrayItem(ti_array, i);
                            cJSON* outputs = cJSON_GetObjectItem(ti, "outputs");
                            if (!outputs || !cJSON_IsArray(outputs)) continue;
                            int ocount = cJSON_GetArraySize(outputs);
                            for (int j = 0; j < ocount && !music_url[0]; j++) {
                                cJSON* out = cJSON_GetArrayItem(outputs, j);
                                COPY_JSON_STR(music_url, out, "audios");
                            }
                        }
                        cJSON_Delete(ti_array);
                    }
                }
            }

            /* 音乐播放已禁用 — music URL 解析结果被忽略 */
            if (music_url[0]) {
                ESP_LOGI(TAG, ">>> 收到音乐URL (已禁用播放): %s -> %s", music_name, music_url);
            }

            cJSON_Delete(root);
        }
        #undef COPY_JSON_STR
        break;

    case MM_EVENT_ERROR:
        if (data && len > 0) {
            ESP_LOGE(TAG, ">>> 错误: %.*s", (int)len, (const char*)data);
        } else {
            ESP_LOGE(TAG, ">>> 未知错误");
        }
        /* "Conversation has none active response" 是 cancel 正常响应, 不触发重连 */
        if (data && len > 0 && strstr((const char*)data, "none active response")) {
            break;
        }
        session_ready = false;
        ai_is_responding = false;
        is_recording = false;
        need_reconnect = true;
        last_disconnect_us = esp_timer_get_time();
        break;

    default:
        break;
    }
}

/* ═══════════════════════════════════════════════════════════════
 * 音乐播放事件回调 — 已禁用
 * ═══════════════════════════════════════════════════════════════ */
#if 0
static void on_music_event(music_player_state_t state, const char* detail, void* user_data)
{
    switch (state) {
    case MUSIC_STATE_DOWNLOADING:
        ESP_LOGI(TAG, ">>> 音乐下载中...");
        led_on();
        break;
    case MUSIC_STATE_PLAYING:
        ESP_LOGI(TAG, ">>> 音乐播放中");
        led_on();
        break;
    case MUSIC_STATE_FINISHED:
        ESP_LOGI(TAG, ">>> 音乐播放完毕, 返回倾听模式");
        music_is_playing = false;
        led_on();
        bsp_i2s_flush_rx();
        is_recording = true;
        recording_start_us = esp_timer_get_time();
        break;
    case MUSIC_STATE_ERROR:
        ESP_LOGE(TAG, ">>> 音乐播放错误: %s", detail ? detail : "未知");
        music_is_playing = false;
        led_on();
        bsp_i2s_flush_rx();
        is_recording = true;
        recording_start_us = esp_timer_get_time();
        break;
    default:
        break;
    }
}
#endif

/* ═══════════════════════════════════════════════════════════════
 * 进入休眠模式
 * ═══════════════════════════════════════════════════════════════ */

static void enter_sleep_mode(void)
{
    ESP_LOGI(TAG, "进入休眠模式");

    /* 1. 停止流式播放和录音 */
    if (audio_manager) {
        audio_manager->emergencyStopAudio();
        audio_manager->stopRecording();
    }
    bsp_audio_stop_immediate();

    /* 2. 清空麦克风缓冲区 (防止回声) */
    bsp_i2s_flush_rx();

    /* 3. 播放关机音 */
    play_mono_audio(Shut_down, Shut_down_len);

    /* 4. 断开网络连接 */
    if (multimodal) {
        multimodal_client_disconnect(multimodal);
    }

    /* 5. 释放音频管理器 (防止内存泄漏) */
    if (audio_manager) {
        delete audio_manager;
        audio_manager = nullptr;
    }

    /* 6. 断开 WiFi (省电) */
    if (wifi_manager && wifi_connected) {
        wifi_manager->disconnect();
        wifi_connected = false;
    }

    /* 7. 重置所有状态 */
    current_state    = STATE_WAITING_WAKEUP;
    session_ready    = false;
    ai_is_responding = false;
    is_recording     = false;
    need_reconnect   = false;
    wait_for_listening = false;
    need_audio_reset = false;
    silent_response_detected = false;
    play_wifi_success_on_ready = false;
    pending_wifi_success_audio = false;
    responding_ended_at_us = 0;
    session_lost_at_us = 0;
    last_disconnect_us = 0;
    auto_retry_count = 0;

    led_off();
    ESP_LOGI(TAG, "已进入休眠,长按按键唤醒");
}

/* ═══════════════════════════════════════════════════════════════
 * 唤醒并连接
 * ═══════════════════════════════════════════════════════════════ */

static void wake_up_and_connect(void)
{
    ESP_LOGI(TAG, "══════════════════════════════");
    ESP_LOGI(TAG, "  设备唤醒,正在开机...");
    ESP_LOGI(TAG, "══════════════════════════════");

    /* 清除按键标志, 防止唤醒过程中残留按键触发立即休眠 */
    key_flag = 0;
    key_short_press = 0;

    current_state = STATE_ACTIVE;
    led_on();

    /* ── 1. 初始化音频硬件 (首次唤醒时) ── */
    esp_err_t ret = ESP_OK;
    if (!audio_hw_ready) {
        ret = bsp_board_init(SAMPLE_RATE, 1, 16);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "麦克风初始化失败");
            enter_sleep_mode();
            return;
        }

        ret = bsp_audio_init(SAMPLE_RATE, 1, 16);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "扬声器功放初始化失败");
            enter_sleep_mode();
            return;
        }

        audio_hw_ready = true;
        ESP_LOGI(TAG, "音频硬件初始化完成 (麦克风+MAX98357A功放)");
    }

    /* ── 2. 初始化音频管理器 ── */
    if (!audio_manager) {
        audio_manager = new AudioManager(SAMPLE_RATE, 10, 120);
        ret = audio_manager->init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "音频管理器初始化失败");
            delete audio_manager;
            audio_manager = nullptr;
            enter_sleep_mode();
            return;
        }
    }

    /* ── 3. 播放开机音频 ── */
    ESP_LOGI(TAG, "播放开机音频...");
    play_mono_audio(Power_on, Power_on_len);

    /* ── 4. 连接 WiFi (重试 3 次, 不轻易擦除凭据) ── */
    if (has_wifi_config) {
        ESP_LOGI(TAG, "连接 WiFi: %s", saved_ssid);
        if (!wifi_manager) {
            wifi_manager = new WiFiManager(saved_ssid, saved_pass);
        }

        bool wifi_ok = false;
        for (int retry = 0; retry < 3; retry++) {
            ret = wifi_manager->connect();
            if (ret == ESP_OK) {
                wifi_ok = true;
                break;
            }
            ESP_LOGW(TAG, "WiFi 连接失败 (第%d次), 2秒后重试...", retry + 1);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }

        if (wifi_ok) {
            wifi_connected = true;
            esp_wifi_set_ps(WIFI_PS_NONE);
            ESP_LOGI(TAG, "WiFi 连接成功");
            play_wifi_success_on_ready = true;
        } else {
            ESP_LOGW(TAG, "WiFi 连接失败 (3次), 清除凭据并重启");
            wifi_connected = false;
            nvs_handle_t nvs;
            if (nvs_open("wifi_config", NVS_READWRITE, &nvs) == ESP_OK) {
                nvs_erase_all(nvs);
                nvs_commit(nvs);
                nvs_close(nvs);
            }
            play_mono_audio(wifi_Failure, wifi_Failure_len);
            vTaskDelay(pdMS_TO_TICKS(2500));
            esp_restart();
            return;
        }
    } else {
        ESP_LOGW(TAG, "未配置 WiFi, 重启进入配网模式");
        play_mono_audio(wifi_Failure, wifi_Failure_len);
        vTaskDelay(pdMS_TO_TICKS(2500));
        esp_restart();
        return;
    }

    /* ── 6. 创建多模态客户端并连接 ── */
    multimodal_config_t cfg = {};
    cfg.api_key            = ALIYUN_API_KEY;
    cfg.app_id             = "mm_ed76f9a966374a3e92d525117600";
    cfg.workspace_id       = "llm-0b4q26xi0iwy41y5";
    cfg.voice              = "longxing_v3";
    cfg.input_sample_rate  = SAMPLE_RATE;
    cfg.output_sample_rate = OUTPUT_RATE;

    if (!multimodal) {
        multimodal = multimodal_client_create(&cfg);
        if (!multimodal) {
            ESP_LOGE(TAG, "创建多模态客户端失败");
            enter_sleep_mode();
            return;
        }
        multimodal_client_set_callback(multimodal, on_multimodal_event, NULL);
    }

    /* 无论 multimodal 是新创建还是已存在, 都要关联到 audio_manager */
    if (audio_manager && multimodal) {
        audio_manager->setMultimodalClient(multimodal);
    }

    ret = multimodal_client_connect(multimodal);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "连接多模态 API 失败");
        enter_sleep_mode();
        return;
    }

    wait_for_listening = true;  /* 等待首个 DialogStateChanged(Listening) */
    ESP_LOGI(TAG, "等待会话就绪...");
}

/* ═══════════════════════════════════════════════════════════════
 * LED 初始化
 * ═══════════════════════════════════════════════════════════════ */

static void init_led(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << LED_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);
    gpio_set_level(LED_GPIO, 0);
}

/* ═══════════════════════════════════════════════════════════════
 * 日志级别
 * ═══════════════════════════════════════════════════════════════ */

static void configure_runtime_log_levels(void)
{
    esp_log_level_set("wifi", ESP_LOG_WARN);
    esp_log_level_set("wifi_init", ESP_LOG_WARN);
    esp_log_level_set("phy_init", ESP_LOG_WARN);
    esp_log_level_set("net80211", ESP_LOG_WARN);
    esp_log_level_set("pp", ESP_LOG_WARN);
    esp_log_level_set("BLE_INIT", ESP_LOG_WARN);
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_log_level_set("httpd", ESP_LOG_WARN);
    esp_log_level_set("httpd_txrx", ESP_LOG_WARN);
}

/* ═══════════════════════════════════════════════════════════════
 * 配网 AP SSID 构建
 * ═══════════════════════════════════════════════════════════════ */

static std::string build_provisioning_ap_ssid(void)
{
    uint8_t mac[6] = {0};
    esp_err_t ret = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (ret != ESP_OK) return "ESP_Config";
    char ssid[20];
    snprintf(ssid, sizeof(ssid), "ESP_%02X%02X", mac[4], mac[5]);
    return std::string(ssid);
}

/* ═══════════════════════════════════════════════════════════════
 * app_main - 程序入口
 * ═══════════════════════════════════════════════════════════════ */

extern "C" void app_main(void)
{
    /* ── 1. NVS 初始化 ── */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    configure_runtime_log_levels();

    /* ── 2. LED ── */
    init_led();

    /* ── 3. WiFi 配置检查 (仅读取, 不连接) ── */
    ESP_LOGI(TAG, "检查 WiFi 配置...");
    nvs_handle_t nvs_handle;
    wifi_connected  = false;
    has_wifi_config = false;

    ret = nvs_open("wifi_config", NVS_READONLY, &nvs_handle);
    if (ret == ESP_OK) {
        size_t req = sizeof(saved_ssid);
        if (nvs_get_str(nvs_handle, "ssid", saved_ssid, &req) == ESP_OK && strlen(saved_ssid) > 0) {
            req = sizeof(saved_pass);
            if (nvs_get_str(nvs_handle, "password", saved_pass, &req) == ESP_OK) {
                has_wifi_config = true;
                ESP_LOGI(TAG, "找到保存的 WiFi: %s", saved_ssid);
            }
        }
        nvs_close(nvs_handle);
    }

    /* ── 4. 配网模式 (无 WiFi 凭据时) ── */
    if (!has_wifi_config) {
        std::string ap_ssid = build_provisioning_ap_ssid();
        ESP_LOGI(TAG, "进入 AP 配网模式: %s", ap_ssid.c_str());

        WiFiManager* ap_wifi = new WiFiManager("", "");
        if (ap_wifi->start_ap_mode(ap_ssid, "") != ESP_OK) {
            ESP_LOGE(TAG, "启动 AP 模式失败,5s 后重启");
            delete ap_wifi;
            vTaskDelay(pdMS_TO_TICKS(5000));
            esp_restart();
            return;
        }

        if (start_config_server() != ESP_OK) {
            ESP_LOGE(TAG, "启动配网服务器失败,5s 后重启");
            ap_wifi->stop_ap_mode();
            delete ap_wifi;
            vTaskDelay(pdMS_TO_TICKS(5000));
            esp_restart();
            return;
        }

        start_ble_advertising();
        ESP_LOGI(TAG, "热点: %s, 配网页: http://192.168.4.1", ap_ssid.c_str());

        /* 等待配网 */
        std::string new_ssid, new_pass;
        for (int w = 0; w < 300; w++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (get_wifi_config(new_ssid, new_pass)) {
                ESP_LOGI(TAG, "收到配网信息: %s, 重启中...", new_ssid.c_str());
                stop_config_server();
                ap_wifi->stop_ap_mode();
                delete ap_wifi;
                vTaskDelay(pdMS_TO_TICKS(1500));
                esp_restart();
                return;
            }
            if (w % 30 == 0) ESP_LOGI(TAG, "等待配网... (%d/300)", w);
        }
        ESP_LOGW(TAG, "配网超时,继续运行在 AP 模式");
        return;
    }

    /* ── 5. 按键初始化 ── */
    keyweakup_init(KEY_GPIO);
    xTaskCreatePinnedToCore(keyweakup_task, "key_task", 4096, NULL, 5, NULL, 0);

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  设备已就绪 (低功耗待机)");
    ESP_LOGI(TAG, "  - 长按按键: 开机唤醒");
    ESP_LOGI(TAG, "========================================");

    /* ── 6. 音频缓冲区 ── */
    int16_t* audio_buf = (int16_t*)malloc(AUDIO_CHUNK_BYTES);
    if (!audio_buf) {
        ESP_LOGE(TAG, "音频缓冲区分配失败");
        return;
    }

    /* ═══════════════════════════════════════════════════════════
     *  主循环 - 全双工语音互动
     * ═══════════════════════════════════════════════════════════ */

    while (1) {
        /* ═══════════════════════════════════════════════════════════
         * 按键事件处理 (必须在音频读取之前)
         * WAITING_WAKEUP 状态下 I2S 未初始化, 音频读取会失败跳过按键
         * ═══════════════════════════════════════════════════════════ */

        /* 长按: 休眠/唤醒 切换 */
        if (key_flag == 1) {
            key_flag = 0;
            if (current_state == STATE_WAITING_WAKEUP) {
                /* 长按唤醒 */
                wake_up_and_connect();
            } else {
                /* 长按休眠 */
                enter_sleep_mode();
            }
            continue;
        }

        /* ── 短按: 断开重连打断 ── */
        if (key_short_press == 1) {
            key_short_press = 0;
            if (current_state != STATE_ACTIVE) continue;

            ESP_LOGI(TAG, ">>> 按键打断");

            /* 1. 停止本地播放 */
            if (audio_manager) {
                audio_manager->emergencyStopAudio();
            }
            bsp_audio_flush_tx_dma();
            need_audio_reset = false;

            /* 2. 断开 WebSocket 并设置重连 */
            if (multimodal) {
                multimodal_client_disconnect(multimodal);
                response_generation = response_generation + 1;
                need_reconnect = true;
                last_disconnect_us = esp_timer_get_time() - 2000000;  // 立即重连
            }

            /* 3. 重置状态 */
            ai_is_responding = false;
            silent_response_detected = false;
            auto_retry_count = 0;
            responding_ended_at_us = 0;
            interrupt_at_us = 0;
            session_lost_at_us = 0;
            session_ready = false;
            wait_for_listening = true;

            /* 4. 播放打断提示音 (100ms) */
            {
                const int beep_samples = 1600;  /* 16kHz * 0.1s */
                int16_t* beep_gen = (int16_t*)malloc(beep_samples * sizeof(int16_t));
                if (beep_gen) {
                    for (int i = 0; i < beep_samples; i++) {
                        float t = (float)i / 16000.0f;
                        float env = 1.0f - (float)i / (float)beep_samples;
                        beep_gen[i] = (int16_t)(env * 10000.0f * sinf(2.0f * 3.14159f * 800.0f * t));
                    }
                    bsp_play_audio((const uint8_t*)beep_gen, beep_samples * sizeof(int16_t));
                    free(beep_gen);
                }
            }

            /* 5. 清除回声 */
            bsp_i2s_flush_rx();

            /* 6. 立即开始录音 */
            is_recording = true;
            recording_start_us = esp_timer_get_time();
            led_on();

            ESP_LOGI(TAG, "打断完成, 等待重连...");
        }

        /* ── 低功耗待机: 等待按键唤醒, 不操作 I2S ── */
        if (current_state == STATE_WAITING_WAKEUP) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        /* ── 嵌入式音乐播放 (已禁用, 由服务器 MCP 服务处理) ── */
#if 0
        if (music_play_pending) {
            music_play_pending = false;

            is_recording = false;
            ai_is_responding = false;
            if (audio_manager && audio_manager->isStreamingActive()) {
                audio_manager->emergencyStopAudio();
            }
            if (multimodal) {
                multimodal_client_interrupt(multimodal);
            }

            const int16_t* music_tracks[] = { music_pop, music_lullaby, music_cheerful };
            const size_t music_lens[] = { music_pop_len, music_lullaby_len, music_cheerful_len };
            int pick = rand() % 3;
            ESP_LOGI(TAG, "🎵 播放嵌入式音乐 #%d (%zu 采样点, %.1f 秒)",
                     pick, music_lens[pick], (float)music_lens[pick] / 24000.0f);

            play_mono_audio((const unsigned char*)music_tracks[pick],
                           music_lens[pick] * sizeof(int16_t));

            bsp_i2s_flush_rx();
            ESP_LOGI(TAG, "🎵 音乐播放完毕");
            led_on();
            continue;
        }
#endif

        /* 新回复到来时停止旧的播放任务, 清空软件流式缓冲区.
         * DMA 清空由 startStreamingPlayback() 在创建新播放任务前统一处理,
         * 避免同一次循环内多次 disable/enable TX 导致 I2S 时钟中断. */
        if (need_audio_reset) {
            need_audio_reset = false;
            if (audio_manager) {
                audio_manager->emergencyStopAudio();
            }
        }

        /* 音乐播放已禁用 — 延迟启动和音乐跳过逻辑已移除 */

        /* ── ACTIVE 状态: 从麦克风读取音频 (mono) ── */
        esp_err_t read_ret = bsp_get_feed_data(false, audio_buf, AUDIO_CHUNK_BYTES);
        if (read_ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* STATE_ACTIVE: VAD 自动模式 */

        /* ── 重连处理 (网络断开时) ── */
        if (need_reconnect && multimodal) {
            int64_t elapsed = esp_timer_get_time() - last_disconnect_us;
            if (elapsed > 1000000) {  // 1秒延迟 (从2秒减少)
                ESP_LOGI(TAG, "尝试重连...");
                esp_err_t ret = multimodal_client_reconnect(multimodal);
                if (ret == ESP_OK) {
                    ESP_LOGI(TAG, "重连已启动,等待会话就绪...");
                    need_reconnect = false;
                    session_lost_at_us = esp_timer_get_time();
                } else {
                    ESP_LOGW(TAG, "重连失败,1秒后重试");
                    last_disconnect_us = esp_timer_get_time();
                }
            }
        }

        /* WiFi成功音频 (主循环播放, 不阻塞recv_task) */
        if (pending_wifi_success_audio) {
            pending_wifi_success_audio = false;
            play_mono_audio(wifi_Successe, wifi_Successe_len);
            bsp_i2s_flush_rx();
        }

        /* ── 倾听中: 持续发送音频到 API (VAD 自动模式) ──
         * 协议要求必须等待 DialogStateChanged(Listening) 后才能发送音频.
         * 中断后 wait_for_listening=true, 直到服务端确认 Listening 才清除. */
        if (is_recording && session_ready && !wait_for_listening && multimodal) {

            /* 安全上限: 超过最大录音时长自动停止 */
            int64_t elapsed = esp_timer_get_time() - recording_start_us;
            if (elapsed > MAX_RECORDING_SEC * 1000000LL) {
                ESP_LOGI(TAG, "⏰ 倾听已达 %d 秒, 自动停止", MAX_RECORDING_SEC);
                is_recording = false;
                led_on();
                continue;
            }

            /* 每次录音周期开始时打印首帧数据, 确认麦克风有真实信号 */
            static int64_t last_debug_us = 0;
            static int send_chunk_count = 0;
            if (recording_start_us > last_debug_us) {
                last_debug_us = recording_start_us;
                send_chunk_count = 0;
                /* 检查数据是否全为零 (麦克风未工作) */
                int16_t peak = 0;
                for (int i = 0; i < AUDIO_MONO_SAMPLES; i++) {
                    int16_t abs_val = audio_buf[i] > 0 ? audio_buf[i] : (int16_t)(-audio_buf[i]);
                    if (abs_val > peak) peak = abs_val;
                }
                ESP_LOGI(TAG, "🎤 音频首帧: peak=%d (共%d采样), 零=%s",
                         (int)peak, AUDIO_MONO_SAMPLES,
                         peak == 0 ? "⚠️麦克风无声!" : "✓信号正常");
            }
            send_chunk_count = send_chunk_count + 1;
            if (send_chunk_count % 100 == 0) {
                ESP_LOGI(TAG, "🎤 已发送 %d 个音频块 (~%.1f秒)",
                         send_chunk_count,
                         (float)(send_chunk_count * AUDIO_MONO_SAMPLES) / SAMPLE_RATE);
            }

            esp_err_t send_ret = multimodal_client_send_audio(multimodal, audio_buf, AUDIO_MONO_SAMPLES);
            if (send_ret != ESP_OK) {
                ESP_LOGW(TAG, "发送音频失败: %s", esp_err_to_name(send_ret));
                if (send_ret == ESP_ERR_INVALID_STATE) {
                    ESP_LOGW(TAG, "连接已断开, 触发重连");
                    session_ready = false;
                    is_recording = false;
                    need_reconnect = true;
                    last_disconnect_us = esp_timer_get_time();
                }
            }
        }

        /* ── VAD 打断兜底超时: 按键后 5 秒内服务端未检测到语音则尝试 Stop ── */
        if (interrupt_at_us > 0
            && (esp_timer_get_time() - interrupt_at_us > 5000000)) {
            ESP_LOGW(TAG, "VAD 打断超时未生效, 尝试发送 Stop...");
            interrupt_at_us = 0;
            ai_is_responding = false;
            if (multimodal && session_ready) {
                /* VAD 超时, 回退到 Stop 方案 */
                multimodal_client_interrupt(multimodal);
                session_ready = false;
                wait_for_listening = true;
                is_recording = false;
                session_lost_at_us = esp_timer_get_time();  /* 记录等待开始时刻 */
                ESP_LOGI(TAG, "已发送 Stop, 等待服务端重启...");
            } else {
                /* 会话未就绪, 强制重连 */
                need_reconnect = true;
                last_disconnect_us = esp_timer_get_time();
                if (multimodal) {
                    multimodal_client_disconnect(multimodal);
                }
            }
        }

        /* ── SESSION_READY 兜底: 中断后超过 8 秒未恢复则强制重连 ── */
        if (session_lost_at_us > 0
            && (esp_timer_get_time() - session_lost_at_us > 8000000)) {
            ESP_LOGW(TAG, "中断后会话未恢复 (8s 超时), 强制重连...");
            session_lost_at_us = 0;
            session_ready = false;
            wait_for_listening = false;
            ai_is_responding = false;
            is_recording = false;
            need_reconnect = true;
            last_disconnect_us = esp_timer_get_time();
            if (multimodal) {
                multimodal_client_disconnect(multimodal);
            }
        }

        /* ── AI 回复音频: 播放任务直接从环形缓冲区读取, 主循环不参与 ── */

        /* ── 响应播放完毕后清理 ──
         * 条件1: 环形缓冲区空 = 所有数据已被播放任务取走
         * 条件2: 超时 30s = 最后兜底, 正常不应触发 */
        if (!ai_is_responding && audio_manager && audio_manager->isStreamingActive()) {
            bool ring_empty = !multimodal || multimodal_client_available_audio(multimodal) == 0;
            bool timed_out = (responding_ended_at_us > 0)
                          && (esp_timer_get_time() - responding_ended_at_us > 30000000);
            if (ring_empty || timed_out) {
                responding_ended_at_us = 0;
                audio_manager->finishStreamingPlayback();
                audio_manager->setStreamingComplete();
                multimodal_client_notify_playback_done(multimodal); /* 通知服务端本地播放完成 */
                if (session_ready && current_state == STATE_ACTIVE) {
                    is_recording = true;
                    recording_start_us = esp_timer_get_time();
                    bsp_i2s_flush_rx();  /* 丢弃扬声器回声, 确保首帧即为用户语音 */
                    ESP_LOGI(TAG, "播放完毕, 自动恢复倾听");
                }
                led_on();
            }
        }

        /* 兜底: finish 后 isStreamingActive 应为 false, 若仍未被触发则强制恢复 */
        if (session_ready && current_state == STATE_ACTIVE
            && !ai_is_responding && audio_manager && !audio_manager->isStreamingActive()
            && !is_recording) {
            is_recording = true;
            recording_start_us = esp_timer_get_time();
            bsp_i2s_flush_rx();  /* 丢弃残留回声, 确保首帧即为用户语音 */
            ESP_LOGI(TAG, "自动恢复倾听 (兜底)");
        }

        /* 静默响应自动恢复: 使用 RequestToRespond (type=prompt) 直接发送文本
         * 到 LLM, 绕过命令解析器, 避免 "继续/换一个" 被误解为
         * resume_play/change 等无声指令.
         * 无需 Stop+Start, 会话保持活跃. 最多 2 次重试. */
        if (multimodal && silent_response_detected && auto_retry_count < 2
            && multimodal_client_get_state(multimodal) == MM_STATE_LISTENING) {
            /* 避免 "新/换/不一样" 触发 general_command.change 意图.
             * 使用明确的故事主题词, 让 NLP 路由到 text_qa 而非 command. */
            const char* retry_texts[] = {
                "给我讲一个有趣的故事吧",
                "我想听一个关于勇气和冒险的故事"
            };
            const char* text = retry_texts[auto_retry_count];
            ESP_LOGW(TAG, ">>> 静默响应自动恢复: RequestToRespond \"%s\" (第%d次重试)",
                     text, auto_retry_count + 1);
            led_off();
            esp_err_t ret = multimodal_client_request_to_respond(multimodal, text);
            if (ret == ESP_OK) {
                silent_response_detected = false;
                auto_retry_count = auto_retry_count + 1;
            } else {
                ESP_LOGW(TAG, ">>> 自动恢复失败 (%s), 保留下次重试机会",
                         esp_err_to_name(ret));
            }
        }

        /* ai_is_responding=true 时启动流式播放 (播放任务内部处理预缓冲)
         * 音乐播放期间禁止启动 TTS 流, 避免 I2S 冲突 */
        if (ai_is_responding && !need_audio_reset && multimodal && audio_manager
            && !audio_manager->isStreamingActive()) {
            audio_manager->startStreamingPlayback();
        }

        vTaskDelay(pdMS_TO_TICKS(1));
    }

    /* 清理 (不会到这里) */
    free(audio_buf);
    if (multimodal) {
        multimodal_client_destroy(multimodal);
        multimodal = nullptr;
    }
    if (audio_manager) {
        delete audio_manager;
        audio_manager = nullptr;
    }
}
