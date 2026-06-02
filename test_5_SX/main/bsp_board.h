/**
 * @file bsp_board.h
 * @brief BSP 板级支持包 - 硬件抽象层
 *
 * 支持的硬件:
 * - 麦克风: SPH0645LM4H (I2S, MSB-justified, 32bit)
 * - 功放: MAX98357A (I2S, 无硬件音量控制)
 * - 主控: ESP32-S3
 *
 * 线程安全: 所有 TX 操作通过互斥锁保护
 */

#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化麦克风 (SPH0645LM4H)
 *
 * @param sample_rate 采样率 (推荐16000Hz)
 * @param channel_format 声道数 (1=单声道)
 * @param bits_per_chan 采样位数 (16)
 * @return ESP_OK=成功
 */
esp_err_t bsp_board_init(uint32_t sample_rate, int channel_format, int bits_per_chan);

/**
 * @brief 🎤 从麦克风获取声音数据
 *
 * 这个函数就像“录音”，让您能够：
 * - 读取麦克风捕捉到的声音
 * - 获得可以用于语音识别的数据
 * - 按照需要的长度读取数据
 *
 * @param is_get_raw_channel 是否获取原始数据（true=不处理，false=经过优化）
 * @param buffer 存储音频数据的数组（您提供的“录音带”）
 * @param buffer_len 数组大小（字节数）
 * @return
 *    - ESP_OK: ✅ 读取成功
 *    - 其他值: ❌ 读取失败
 */
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len);

/**
 * @brief 清空I2S接收缓冲区
 * 
 * 用于在播放提示音后，清空由于没有及时读取而积压在DMA缓冲区中的旧音频（包括提示音本身的录音），
 * 避免这些旧音频被当作用户的语音发送给服务器，或者导致真正的用户语音被丢弃。
 */
void bsp_i2s_flush_rx(void);

/**
 * @brief 🎵 获取音频输入的声道数
 *
 * 告诉您麦克风是单声道还是立体声。
 * 目前我们使用单声道，节省内存和处理时间。
 *
 * @return 声道数（1=单声道，2=立体声）
 */
int bsp_get_feed_channel(void);

/**
 * @brief 初始化扬声器功放 (MAX98357A)
 *
 * @param sample_rate 采样率 (推荐16000Hz)
 * @param channel_format 声道数 (1=单声道)
 * @param bits_per_chan 采样位数 (16)
 * @return ESP_OK=成功
 */
esp_err_t bsp_audio_init(uint32_t sample_rate, int channel_format, int bits_per_chan);

/**
 * @brief 🎵 播放音频数据
 *
 * 这个函数就像“播放器”，它会：
 * - 把您提供的音频数据发送给扬声器
 * - 播放完后自动停止（避免噪音）
 * - 适合播放完整的音频文件
 *
 * @param audio_data 音频数据的内存地址（PCM格式）
 * @param data_len 音频数据的大小（字节数）
 * @return
 *    - ESP_OK: ✅ 播放成功
 *    - 其他值: ❌ 播放失败
 */
esp_err_t bsp_play_audio(const uint8_t *audio_data, size_t data_len);

/**
 * @brief 🌊 流式播放音频数据
 *
 * 这个函数特别为“边下载边播放”设计：
 * - 播放完后不会停止I2S
 * - 可以连续播放多个音频片段
 * - 适合实时流媒体场景
 *
 * @param audio_data 音频数据的内存地址（PCM格式）
 * @param data_len 音频数据的大小（字节数）
 * @return
 *    - ESP_OK: ✅ 播放成功
 *    - 其他值: ❌ 播放失败
 */
esp_err_t bsp_play_audio_stream(const uint8_t *audio_data, size_t data_len);

/**
 * @brief 🛑️ 停止音频输出
 *
 * 这个函数可以：
 * - 立即停止音频播放
 * - 消除扬声器的噪音
 * - 关闭功放节省电量
 *
 * @return
 *    - ESP_OK: ✅ 停止成功
 *    - 其他值: ❌ 停止失败
 */
esp_err_t bsp_audio_stop(void);
esp_err_t bsp_audio_stop_immediate(void);

/**
 * @brief 清空 I2S TX DMA 缓冲区
 *
 * 通过短暂禁用再启用 TX 通道，利用 auto_clear=true 瞬间清空 DMA 中残留的旧音频，
 * 防止新旧响应音频混合重叠。
 * 比 bsp_audio_stop_immediate() 更快（无需填充静音），适用于正常响应切换场景。
 *
 * @return ESP_OK=成功
 */
esp_err_t bsp_audio_flush_tx_dma(void);

/**
 * @brief 获取 DMA 最大缓冲时长 (毫秒)
 *
 * 根据当前 DMA 配置 (desc数量 × 每块帧数 / 采样率) 计算 DMA 能缓冲的最大时长。
 * 用于播放完毕后等待 DMA 排空的延时计算。
 */
uint32_t bsp_audio_get_dma_depth_ms(void);

/**
 * @brief 设置扬声器播放音量
 *
 * 通过软件PCM衰减调节输出音量（MAX98357A无硬件音量控制）。
 *
 * @param volume 音量等级 0-100 (0=静音, 100=最大)
 * @return ESP_OK=成功, ESP_ERR_INVALID_ARG=参数越界
 */
esp_err_t bsp_set_play_volume(int volume);

/**
 * @brief 获取当前扬声器播放音量
 *
 * @param[out] volume 当前音量等级 0-100
 * @return ESP_OK=成功, ESP_ERR_INVALID_STATE=未初始化
 */
esp_err_t bsp_get_play_volume(int *volume);

#ifdef __cplusplus
}
#endif
