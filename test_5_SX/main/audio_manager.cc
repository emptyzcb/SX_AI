extern "C" {
#include <string.h>
#include "esp_log.h"
#include "bsp_board.h"
#include "esp_timer.h"
}

#include "audio_manager.h"
#include "multimodal_client.h"

const char* AudioManager::TAG = "AudioManager";

AudioManager::AudioManager(uint32_t sample_rate, uint32_t recording_duration_sec, uint32_t response_duration_sec)
    : sample_rate(sample_rate)
    , recording_duration_sec(recording_duration_sec)
    , response_duration_sec(response_duration_sec)
    , recording_buffer(nullptr), recording_buffer_size(0), recording_length(0), is_recording(false)
    , response_buffer(nullptr), response_buffer_size(0), response_length(0), response_played(false)
    , is_streaming(false), playback_task(nullptr), multimodal_client(nullptr)
{
    recording_buffer_size = sample_rate * recording_duration_sec;
    response_buffer_size = 0;  // 流式播放使用 multimodal 环形缓冲区, 不需要此缓冲区
}

AudioManager::~AudioManager() { deinit(); }

esp_err_t AudioManager::init() {
    // 只分配录音缓冲区 (~320KB for 10s @ 16kHz)
    recording_buffer = (int16_t*)malloc(recording_buffer_size * sizeof(int16_t));
    if (!recording_buffer) return ESP_ERR_NO_MEM;
    // response_buffer 不分配 (节省 3.8MB, 流式播放使用 multimodal 环形缓冲区)
    return ESP_OK;
}

void AudioManager::deinit() {
    emergencyStopAudio();
    free(recording_buffer); recording_buffer = nullptr;
    response_buffer = nullptr;  // 未分配, 无需 free
    is_streaming = false;
    playback_task = nullptr;
    multimodal_client = nullptr;
}

// ── 录音 ──────────────────────────────────────────
void AudioManager::startRecording() { is_recording = true; recording_length = 0; }
void AudioManager::stopRecording() { is_recording = false; }

bool AudioManager::addRecordingData(const int16_t* data, size_t samples) {
    if (!is_recording || !recording_buffer) return false;
    if (recording_length + samples > recording_buffer_size) return false;
    memcpy(&recording_buffer[recording_length], data, samples * sizeof(int16_t));
    recording_length += samples;
    return true;
}

const int16_t* AudioManager::getRecordingBuffer(size_t& length) const {
    length = recording_length;
    return recording_buffer;
}

void AudioManager::clearRecordingBuffer() { recording_length = 0; }
float AudioManager::getRecordingDuration() const { return (float)recording_length / sample_rate; }
bool AudioManager::isRecordingBufferFull() const { return recording_length >= recording_buffer_size; }

// ── 非流式播放 (本地音频) ─────────────────────────
void AudioManager::startReceivingResponse() { response_length = 0; response_played = false; }

bool AudioManager::addResponseData(const uint8_t* data, size_t size) {
    size_t samples = size / sizeof(int16_t);
    if (samples * sizeof(int16_t) > response_buffer_size) return false;
    memcpy(response_buffer, data, size);
    response_length = samples;
    return true;
}

esp_err_t AudioManager::finishResponseAndPlay() {
    if (response_length == 0) return ESP_ERR_INVALID_STATE;
    return bsp_play_audio((const uint8_t*)response_buffer, response_length * sizeof(int16_t));
}

esp_err_t AudioManager::playAudio(const uint8_t* audio_data, size_t data_len, const char* description) {
    return bsp_play_audio(audio_data, data_len);
}

// ── 流式播放任务 ──────────────────────────────────
//
//  信号量驱动架构: 播放任务阻塞在信号量上等待数据,
//  multimodal 接收线程写入数据时给出信号量唤醒播放.
//  播放任务持续运行直到 is_streaming=false, 不会因数据不足而退出.
//
//  重采样: 24kHz → 16kHz (multimodal_client_get_response_audio 内部处理)
//  I2S: 16kHz stereo 输出, DMA 缓冲 ~192ms (6 desc × 512 frames)

void AudioManager::playback_task_func(void* arg)
{
    AudioManager* self = static_cast<AudioManager*>(arg);
    multimodal_client_t* mc = static_cast<multimodal_client_t*>(self->multimodal_client);
    SemaphoreHandle_t sem = multimodal_client_get_audio_semaphore(mc);

    ESP_LOGI(TAG, "播放任务启动 (内循环消费模式)");

    static int16_t raw[READ_BUF_SIZE];  // 16kHz mono 读缓冲区 (最大 2048 samples)

    while (self->is_streaming && mc) {
        // 信号量主要用于快速响应新数据到达, 超时后仍进入内循环掏空残留数据.
        if (sem) {
            xSemaphoreTake(sem, pdMS_TO_TICKS(50));
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        if (!self->is_streaming) break;

        // 内循环: 一次性掏空环形缓冲区, 不依赖重复的信号量唤醒
        for (;;) {
            if (!self->is_streaming) break;

            size_t got = multimodal_client_get_response_audio(mc, raw, I2S_CHUNK_SIZE);
            if (got == 0) break;  // 缓冲区空, 回到信号量等待

            // I2S 配置为 mono 模式, 直接播放 mono 数据
            bsp_play_audio_stream((const uint8_t*)raw, got * sizeof(int16_t));
        }
    }

    ESP_LOGI(TAG, "播放任务退出");
    self->playback_task = nullptr;
    vTaskDelete(NULL);
}

void AudioManager::startStreamingPlayback() {
    if (is_streaming) return;

    if (multimodal_client == nullptr) {
        ESP_LOGE(TAG, "multimodal_client 未设置, 无法启动流式播放");
        return;
    }

    ESP_LOGI(TAG, "启动流式播放");
    bsp_audio_flush_tx_dma();
    is_streaming = true;

    if (playback_task == nullptr) {
        if (xTaskCreate(playback_task_func, "audio_play", 8192, this, 11, &playback_task) != pdPASS) {
            ESP_LOGE(TAG, "创建播放任务失败");
            playback_task = nullptr;
            is_streaming = false;
        }
    }
}

void AudioManager::finishStreamingPlayback() {
    if (!is_streaming) return;

    ESP_LOGI(TAG, "结束流式播放");
    is_streaming = false;

    // 唤醒播放任务使其检查 is_streaming 并退出
    if (multimodal_client) {
        SemaphoreHandle_t sem = multimodal_client_get_audio_semaphore(
            static_cast<multimodal_client_t*>(multimodal_client));
        if (sem) xSemaphoreGive(sem);
    }

    // 等待播放任务退出 (最多 1000ms)
    for (int i = 0; i < 100 && playback_task != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (playback_task != nullptr) {
        ESP_LOGW(TAG, "播放任务未在1秒内退出, 强制继续");
    }
    playback_task = nullptr;

    // 等待 DMA 排空
    uint32_t dma_ms = bsp_audio_get_dma_depth_ms();
    vTaskDelay(pdMS_TO_TICKS(dma_ms + 50));

    bsp_audio_flush_tx_dma();
    ESP_LOGI(TAG, "流式播放已停止");
}

void AudioManager::emergencyStopAudio() {
    is_streaming = false;
    // 唤醒播放任务使其立即检查 is_streaming 并退出
    if (multimodal_client) {
        SemaphoreHandle_t sem = multimodal_client_get_audio_semaphore(
            static_cast<multimodal_client_t*>(multimodal_client));
        if (sem) xSemaphoreGive(sem);
    }
    // 等待播放任务退出 (最多 1000ms, I2S write 超时 200ms + 余量)
    for (int i = 0; i < 100 && playback_task != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (playback_task != nullptr) {
        ESP_LOGW(TAG, "播放任务未在1秒内退出");
    }
    playback_task = nullptr;
}
