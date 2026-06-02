/**
 * @file multimodal_client.h
 * @brief 阿里云百炼多模态交互协议全双工语音客户端
 *
 * 使用阿里云 multimodal-interaction 协议 (非 OpenAI Realtime 兼容)，
 * 实现端到端的全双工语音互动：ASR + LLM + TTS 一体化。
 *
 * 协议文档: https://help.aliyun.com/zh/model-studio/multimodal-interaction-protocol
 *
 * 特性:
 * - WebSocket 全双工通信，duplex 模式
 * - 服务端 VAD (语音活动检测)
 * - 语音打断 (barge-in)
 * - 流式音频播放
 * - 二进制帧传输音频 (PCM16)，不再使用 Base64
 * - 自动心跳保活
 * - 自动重连
 */
#ifndef MULTIMODAL_CLIENT_H
#define MULTIMODAL_CLIENT_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
}
#endif

/**
 * @brief 多模态客户端状态
 */
typedef enum {
    MM_STATE_DISCONNECTED = 0,  // 未连接
    MM_STATE_CONNECTING,        // 正在连接 (TCP + TLS + WS Upgrade)
    MM_STATE_CONNECTED,         // WebSocket 已连接 (等待 Started)
    MM_STATE_SESSION_READY,     // 会话就绪 (收到 Started + DialogStateChanged(Listening))
    MM_STATE_LISTENING,         // 聆听中 (服务端 VAD 检测中)
    MM_STATE_THINKING,          // AI 思考中
    MM_STATE_RESPONDING,        // AI 回复中 (TTS 音频下发中)
    MM_STATE_ERROR              // 错误状态
} multimodal_state_t;

/**
 * @brief 多模态客户端事件类型
 */
typedef enum {
    MM_EVENT_CONNECTED = 0,         // WebSocket 已连接
    MM_EVENT_DISCONNECTED,          // WebSocket 已断开
    MM_EVENT_SESSION_READY,         // 会话就绪 (可以开始发送音频)
    MM_EVENT_SPEECH_STARTED,        // VAD 检测到用户开始说话
    MM_EVENT_SPEECH_STOPPED,        // VAD 检测到用户停止说话
    MM_EVENT_RESPONDING_STARTED,    // AI 开始回复 (RespondingStarted, TTS 音频即将下发)
    MM_EVENT_RESPONDING_ENDED,      // AI TTS 音频下发结束 (RespondingEnded)
    MM_EVENT_AUDIO_DELTA,           // 收到 AI 回复音频块 (二进制 PCM)
    MM_EVENT_AUDIO_DONE,            // AI 回复音频结束 (本地通知播放系统)
    MM_EVENT_TRANSCRIPTION,         // ASR 转写文本 (TranscriptionResult)
    MM_EVENT_RESPONSE_TEXT,         // LLM 文本回复 (OutputText, 流式增量)
    MM_EVENT_RESPONDING_CONTENT,    // RespondingContent (agent 内容,含 tool_calls/commands)
    MM_EVENT_ERROR                  // 发生错误
} multimodal_event_t;

/**
 * @brief 多模态客户端事件回调
 */
typedef void (*multimodal_event_callback_t)(
    multimodal_event_t event,
    const uint8_t* data,
    size_t len,
    void* user_data
);

/**
 * @brief 多模态客户端配置
 */
typedef struct {
    const char* api_key;           // 阿里云 API Key (必填)
    const char* app_id;            // 百炼应用 ID (必填)
    const char* workspace_id;      // 百炼业务空间 ID (可选，默认空间可不填)
    const char* voice;             // TTS 音色 (默认 longxiaochun_v2)
    const char* url;               // WebSocket URL (可选，默认阿里云北京节点)
    int input_sample_rate;         // 输入音频采样率 (默认 16000)
    int output_sample_rate;        // 输出音频采样率 (默认 24000)
} multimodal_config_t;

/**
 * @brief 多模态客户端句柄 (不透明指针)
 */
typedef struct multimodal_client multimodal_client_t;

/**
 * @brief 创建多模态客户端
 */
multimodal_client_t* multimodal_client_create(const multimodal_config_t* config);

/**
 * @brief 销毁客户端，释放所有资源
 */
void multimodal_client_destroy(multimodal_client_t* client);

/**
 * @brief 连接到阿里云多模态交互服务
 *
 * 异步操作: 连接成功后会通过回调通知 MM_EVENT_CONNECTED,
 * 会话就绪后通知 MM_EVENT_SESSION_READY。
 */
esp_err_t multimodal_client_connect(multimodal_client_t* client);

/**
 * @brief 断开连接
 */
void multimodal_client_disconnect(multimodal_client_t* client);

/**
 * @brief 重新连接
 */
esp_err_t multimodal_client_reconnect(multimodal_client_t* client);

/**
 * @brief 查询连接和会话是否就绪
 */
bool multimodal_client_is_ready(multimodal_client_t* client);

/**
 * @brief 获取当前状态
 */
multimodal_state_t multimodal_client_get_state(multimodal_client_t* client);

/**
 * @brief 发送音频数据 (PCM 16bit mono little-endian，二进制帧)
 *
 * 在 duplex 模式下，应持续调用此函数发送麦克风音频。
 * 建议每 100ms 发送一次，即每次 3200 字节 (16kHz)。
 *
 * @param data    PCM 16bit mono 音频
 * @param samples 样本数
 */
esp_err_t multimodal_client_send_audio(multimodal_client_t* client,
                                       const int16_t* data, size_t samples);

/**
 * @brief 打断当前 AI 回复
 *
 * 发送 Interrupt 消息到服务端，停止当前 TTS 输出。
 */
esp_err_t multimodal_client_interrupt(multimodal_client_t* client);

/**
 * @brief 带文本输入的打断 — 中断当前回复并用指定文本重启会话
 *
 * 设置 pending_input_text 后调用 multimodal_client_interrupt(),
 * send_start() 在重建会话时自动将文本注入 Start 指令的 input_text 字段。
 *
 * @param text   UTF-8 文本 (如 "继续"), 自动复制, 调用后立即返回
 */
esp_err_t multimodal_client_interrupt_with_text(multimodal_client_t* client, const char* text);

/**
 * @brief 发送 RequestToRespond (prompt 类型) — 文本直达 LLM, 绕过命令解析器
 *
 * 与 interrupt_with_text 不同, 此函数无需 Stop+Start 重启会话,
 * 直接以 continue-task 发送, 文本通过 type=prompt 路由到 LLM,
 * 不会被误解析为 general_command(change/resume_play 等).
 * 仅在 Listening 状态下有效.
 *
 * @param text   发送给 LLM 的文本 (如 "给我讲个故事")
 */
esp_err_t multimodal_client_request_to_respond(multimodal_client_t* client, const char* text);

/**
 * @brief 获取 AI 回复音频数据 (非阻塞)
 *
 * 从内部环形缓冲区读取 AI 回复的 PCM 音频 (已重采样为 16kHz)。
 */
size_t multimodal_client_get_response_audio(multimodal_client_t* client,
                                            int16_t* buffer, size_t max_samples);

/**
 * @brief 获取内部音频缓冲区可读样本数
 */
size_t multimodal_client_available_audio(multimodal_client_t* client);

/**
 * @brief 获取音频数据就绪信号量句柄
 *
 * 播放任务可以阻塞在这个信号量上，当接收线程写入音频数据时信号量被给出。
 * 播放任务消费完数据后应重新等待。
 *
 * @return SemaphoreHandle_t 二进制信号量句柄，失败返回 NULL
 */
SemaphoreHandle_t multimodal_client_get_audio_semaphore(multimodal_client_t* client);

/**
 * @brief 设置事件回调
 */
void multimodal_client_set_callback(multimodal_client_t* client,
                                    multimodal_event_callback_t callback,
                                    void* user_data);

/**
 * @brief 获取最后一条错误信息
 */
const char* multimodal_client_get_last_error(multimodal_client_t* client);

/**
 * @brief 通知服务端本地播放完成
 *
 * 在 TTS 音频播放完毕后调用，通知服务端可以继续下一轮。
 */
/**
 * @brief 轻量级本地中断: 丢弃服务端下发的旧音频, 不发送 Stop
 *
 * 用于 duplex 模式: 服务端 VAD 自动检测客户端音频并打断 TTS.
 * 仅设置 discard_audio 标志并清空环形缓冲区, 不发送任何协议消息.
 */
esp_err_t multimodal_client_discard_incoming(multimodal_client_t* client);

esp_err_t multimodal_client_notify_playback_done(multimodal_client_t* client);

#endif // MULTIMODAL_CLIENT_H
