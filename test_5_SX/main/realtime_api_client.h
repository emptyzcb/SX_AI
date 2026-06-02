/**
 * @file realtime_api_client.h
 * @brief 阿里云百炼 Realtime API 全双工语音客户端
 *
 * 基于 Qwen-Omni 实时模型 (qwen3-omni-flash-realtime)，
 * 实现端到端的全双工语音互动：ASR + LLM + TTS 一体化。
 *
 * 协议文档: https://help.aliyun.com/zh/model-studio/realtime
 *
 * 特性:
 * - WebSocket 全双工通信
 * - 服务端 VAD (语音活动检测)
 * - 语音打断 (barge-in)
 * - 流式音频播放
 * - 自动重连 (针对瞬时断网)
 */
#ifndef REALTIME_API_CLIENT_H
#define REALTIME_API_CLIENT_H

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
 * @brief Realtime API 客户端状态
 */
typedef enum {
    REALTIME_STATE_DISCONNECTED = 0,  // 未连接
    REALTIME_STATE_CONNECTING,        // 正在连接
    REALTIME_STATE_CONNECTED,         // 已连接 (WebSocket 握手完成)
    REALTIME_STATE_SESSION_READY,     // 会话就绪 (session.created + session.updated)
    REALTIME_STATE_LISTENING,         // 聆听中 (服务端 VAD 检测中)
    REALTIME_STATE_SPEECH_ACTIVE,     // 用户说话中 (speech_started)
    REALTIME_STATE_RESPONDING,        // AI 回复中
    REALTIME_STATE_ERROR              // 错误状态
} realtime_state_t;

/**
 * @brief Realtime API 事件类型
 */
typedef enum {
    REALTIME_EVENT_CONNECTED = 0,           // WebSocket 已连接
    REALTIME_EVENT_DISCONNECTED,            // WebSocket 已断开
    REALTIME_EVENT_SESSION_READY,           // 会话就绪
    REALTIME_EVENT_SPEECH_STARTED,          // 检测到用户开始说话
    REALTIME_EVENT_SPEECH_STOPPED,          // 检测到用户停止说话
    REALTIME_EVENT_RESPONSE_STARTED,        // AI 开始回复
    REALTIME_EVENT_RESPONSE_DONE,           // AI 回复完成
    REALTIME_EVENT_AUDIO_DELTA,             // 收到 AI 回复音频块
    REALTIME_EVENT_AUDIO_DONE,              // AI 回复音频结束
    REALTIME_EVENT_TRANSCRIPTION,           // AI 回复文本增量 (用于调试日志)
    REALTIME_EVENT_USER_TRANSCRIPTION,      // 用户语音识别最终结果 (用于音量关键词)
    REALTIME_EVENT_FUNCTION_CALL,           // 模型调用函数 (function calling)
    REALTIME_EVENT_ERROR                    // 发生错误
} realtime_event_t;

/**
 * @brief Realtime API 事件回调
 * @param event 事件类型
 * @param data  事件数据 (文本或音频)
 * @param len   数据长度 (字节)
 * @param user_data 用户自定义数据
 */
typedef void (*realtime_event_callback_t)(
    realtime_event_t event,
    const uint8_t* data,
    size_t len,
    void* user_data
);

/**
 * @brief Realtime API 客户端配置
 */
typedef struct {
    const char* api_key;           // 阿里云 API Key (必填)
    const char* model;             // 模型名 (默认 qwen3-omni-flash-realtime)
    const char* voice;             // 音色 (默认 Cherry)
    const char* instructions;      // 系统提示词 (可选)
    const char* url;               // WebSocket URL (可选，默认阿里云北京节点)
    int input_sample_rate;         // 输入音频采样率 (默认 16000)
    int output_sample_rate;        // 输出音频采样率 (默认 24000)
    float vad_threshold;           // VAD 阈值 (默认 0.2)
    int vad_silence_duration_ms;   // 静音检测时长 (默认 800)
} realtime_config_t;

/**
 * @brief Realtime API 客户端句柄 (不透明指针)
 */
typedef struct realtime_client realtime_client_t;

/**
 * @brief 创建 Realtime API 客户端
 *
 * @param config 配置参数
 * @return 客户端句柄, NULL 表示失败
 */
realtime_client_t* realtime_client_create(const realtime_config_t* config);

/**
 * @brief 销毁客户端,释放所有资源
 */
void realtime_client_destroy(realtime_client_t* client);

/**
 * @brief 连接到阿里云 Realtime API 服务
 *
 * 异步操作: 连接成功后会通过回调通知 REALTIME_EVENT_CONNECTED,
 * 会话就绪后通知 REALTIME_EVENT_SESSION_READY。
 *
 * @return ESP_OK=启动连接成功, 其他=失败
 */
esp_err_t realtime_client_connect(realtime_client_t* client);

/**
 * @brief 断开连接
 */
void realtime_client_disconnect(realtime_client_t* client);

/**
 * @brief 重新连接 (完全清理后重建 WebSocket)
 *
 * 应在 WEBSOCKET_EVENT_DISCONNECTED 事件后由外部任务调用。
 * 内部会 stop + destroy 旧的 websocket, 然后 init + start 新的。
 *
 * @return ESP_OK=重连启动成功
 */
esp_err_t realtime_client_reconnect(realtime_client_t* client);

/**
 * @brief 查询连接状态
 * @return true=已连接且会话就绪
 */
bool realtime_client_is_ready(realtime_client_t* client);

/**
 * @brief 获取当前状态
 */
realtime_state_t realtime_client_get_state(realtime_client_t* client);

/**
 * @brief 发送音频数据 (PCM 16bit mono little-endian)
 *
 * 在全双工模式下,应持续调用此函数发送麦克风音频。
 * 建议每 60-100ms 发送一次,即每次 1920-3200 字节 (16kHz).
 *
 * @param data  PCM 16bit mono 音频
 * @param bytes 字节数
 * @return ESP_OK=成功
 */
esp_err_t realtime_client_send_audio(realtime_client_t* client,
                                     const int16_t* data, size_t samples);

/**
 * @brief 取消当前 AI 回复 (打断/抢话)
 *
 * 用户开始说话或按下按键时调用。
 * 发送 response.cancel 到服务端。
 */
esp_err_t realtime_client_cancel_response(realtime_client_t* client);

/**
 * @brief 清空服务端音频输入缓冲区
 */
esp_err_t realtime_client_clear_audio_buffer(realtime_client_t* client);

/**
 * @brief 提交音频缓冲区 (手动模式)
 *
 * 在手动模式下, 录音结束后调用此函数通知服务端音频已就绪。
 */
esp_err_t realtime_client_commit_audio(realtime_client_t* client);

/**
 * @brief 请求 AI 生成回复 (手动模式)
 *
 * 在提交音频缓冲区后调用, 触发服务端进行推理并返回 TTS 音频。
 */
esp_err_t realtime_client_create_response(realtime_client_t* client);

/**
 * @brief 获取 AI 回复音频数据 (非阻塞)
 *
 * 从内部环形缓冲区读取 AI 回复的 PCM 音频。
 *
 * @param buffer     输出缓冲区
 * @param max_samples 最大样本数
 * @return 实际读取的样本数, 0 表示无数据
 */
size_t realtime_client_get_response_audio(realtime_client_t* client,
                                          int16_t* buffer, size_t max_samples);

/**
 * @brief 获取内部播放缓冲区可用数据量 (样本数)
 */
size_t realtime_client_available_audio(realtime_client_t* client);

/**
 * @brief 设置事件回调
 */
void realtime_client_set_callback(realtime_client_t* client,
                                  realtime_event_callback_t callback,
                                  void* user_data);

/**
 * @brief 获取最后一条错误信息
 */
const char* realtime_client_get_last_error(realtime_client_t* client);

/**
 * @brief 发送函数调用结果 (function calling)
 *
 * 在收到 REALTIME_EVENT_FUNCTION_CALL 事件后,
 * 调用此函数将函数的执行结果返回给服务端。
 *
 * @param call_id  函数调用 ID (从事件中获取)
 * @param output   函数输出 JSON 字符串
 * @return ESP_OK=成功
 */
esp_err_t realtime_client_send_function_call_output(realtime_client_t* client,
                                                     const char* call_id,
                                                     const char* output);

/**
 * @brief 注入用户文本消息并请求回复 (用于 trigger 模型唱歌等场景)
 *
 * 发送 conversation.item.create (role=user, type=message),
 * 然后发送 response.create 触发模型生成回复。
 *
 * @param text  用户消息文本
 * @return ESP_OK=成功
 */
esp_err_t realtime_client_inject_user_message(realtime_client_t* client,
                                               const char* text);

#endif // REALTIME_API_CLIENT_H
