#ifndef AUDIO_MANAGER_H
#define AUDIO_MANAGER_H

#include <stdint.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"

class AudioManager {
public:
    AudioManager(uint32_t sample_rate = 16000,
                 uint32_t recording_duration_sec = 10,
                 uint32_t response_duration_sec = 32);
    ~AudioManager();

    esp_err_t init();
    void deinit();

    // 录音
    void startRecording();
    void stopRecording();
    bool isRecording() const { return is_recording; }
    bool addRecordingData(const int16_t* data, size_t samples);
    const int16_t* getRecordingBuffer(size_t& length) const;
    void clearRecordingBuffer();
    float getRecordingDuration() const;
    bool isRecordingBufferFull() const;

    // 非流式播放 (本地音频)
    void startReceivingResponse();
    bool addResponseData(const uint8_t* data, size_t size);
    esp_err_t finishResponseAndPlay();
    esp_err_t playAudio(const uint8_t* audio_data, size_t data_len, const char* description);

    // 流式播放 — 播放任务直接从 multimodal 环形缓冲区读取+重采样+写 I2S
    void startStreamingPlayback();
    void finishStreamingPlayback();
    void emergencyStopAudio();
    bool isStreamingActive() const { return is_streaming; }
    void setStreamingComplete() { response_played = true; }
    bool isResponsePlayed() const { return response_played; }
    void resetResponsePlayedFlag() { response_played = false; }

    // 设置 multimodal 客户端指针 (播放任务从此读取音频)
    void setMultimodalClient(void* client) { multimodal_client = client; }

    uint32_t getSampleRate() const { return sample_rate; }
    size_t getRecordingBufferSize() const { return recording_buffer_size; }
    size_t getResponseBufferSize() const { return response_buffer_size; }

private:
    uint32_t sample_rate;
    uint32_t recording_duration_sec;
    uint32_t response_duration_sec;

    int16_t* recording_buffer;
    size_t recording_buffer_size;
    size_t recording_length;
    bool is_recording;

    int16_t* response_buffer;
    size_t response_buffer_size;
    size_t response_length;
    bool response_played;

    // 流式播放 — 信号量驱动, 数据在 multimodal 环形缓冲区中
    volatile bool is_streaming;
    TaskHandle_t playback_task;
    void* multimodal_client;  // multimodal_client_t* (opaque to avoid circular include)

    static const size_t I2S_CHUNK_SIZE = 1024;  // 每次写 I2S 的 16kHz 输出样本数 (~64ms)
    static const size_t READ_BUF_SIZE = 2048;   // 24kHz 读缓冲区 (比需要的大, 用于重采样)

    static const char* TAG;
    static void playback_task_func(void* arg);
};

#endif // AUDIO_MANAGER_H
