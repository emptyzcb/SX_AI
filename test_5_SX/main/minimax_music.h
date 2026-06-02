#ifndef MINIMAX_MUSIC_H
#define MINIMAX_MUSIC_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 调用 Minimax Music API 生成音乐
 * @param api_key  Minimax API Key
 * @param prompt   音乐描述 (风格/情绪/场景), 如 "Pop music, upbeat"
 * @param audio_out 输出: 二进制音频数据 (调用者需 free)
 * @param audio_len 输出: 音频数据长度 (字节)
 * @return ESP_OK 成功, 其他值失败
 */
esp_err_t minimax_generate_music(const char* api_key, const char* prompt,
                                 uint8_t** audio_out, size_t* audio_len);

#ifdef __cplusplus
}
#endif

#endif
