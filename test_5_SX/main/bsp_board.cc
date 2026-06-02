/**
 * ESP32-S3-DevKitC-1 board support - SPH0645LM4H mic + MAX98357A amp
 *
 * 音频输出: MAX98357A 数字功放 (I2S, 无硬件音量控制)
 * 音频输入: SPH0645LM4H 数字麦克风 (I2S, MSB-justified, 32bit)
 *
 * 线程安全: 所有 TX 操作通过 s_audio_mutex 保护
 */

#include <string.h>
#include <stdlib.h>
#include "bsp_board.h"
#include "driver/i2s_std.h"
#include "soc/soc_caps.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// SPH0645LM4H I2S 引脚配置
#define I2S_WS_PIN GPIO_NUM_4
#define I2S_SCK_PIN GPIO_NUM_5
#define I2S_SD_PIN GPIO_NUM_6

// MAX98357A I2S 输出引脚配置
#define I2S_OUT_BCLK_PIN GPIO_NUM_15
#define I2S_OUT_LRC_PIN GPIO_NUM_16
#define I2S_OUT_DIN_PIN GPIO_NUM_7
#define I2S_OUT_SD_PIN GPIO_NUM_8

// I2S 配置参数
#define I2S_PORT_RX I2S_NUM_0
#define I2S_PORT_TX I2S_NUM_1
#define CHANNELS 1

/* DMA 配置: 4×256 = ~64ms @ 16kHz mono (低延迟) */
#define TX_DMA_DESC_NUM    4
#define TX_DMA_FRAME_NUM   256

static const char *TAG = "bsp_board";

static i2s_chan_handle_t rx_handle = nullptr;
static i2s_chan_handle_t tx_handle = nullptr;
static volatile bool tx_channel_enabled = false;

/* 互斥锁: 在 bsp_audio_init 中一次性创建, 之后不再变化 */
static SemaphoreHandle_t s_audio_mutex = nullptr;

static volatile int s_current_volume = 60;

static uint32_t s_sample_rate = 16000;
static int s_channel_format = 1;
static int s_bits_per_chan = 16;

/* 安全获取锁 (mutex 在 bsp_audio_init 中已创建) */
static inline void take_tx_lock(void) {
    if (s_audio_mutex) xSemaphoreTakeRecursive(s_audio_mutex, portMAX_DELAY);
}
static inline void give_tx_lock(void) {
    if (s_audio_mutex) xSemaphoreGiveRecursive(s_audio_mutex);
}

/**
 * @brief 初始化 I2S 接口用于 SPH0645LM4H 麦克风
 */
static esp_err_t bsp_i2s_init(uint32_t sample_rate, int channel_format, int bits_per_chan)
{
    esp_err_t ret = ESP_OK;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT_RX, I2S_ROLE_MASTER);
    ret = i2s_new_channel(&chan_cfg, nullptr, &rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "创建 I2S RX 通道失败: %s", esp_err_to_name(ret));
        return ret;
    }

    // SPH0645LM4H: MSB-justified, 32bit, BCLK inverted
    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = sample_rate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256},
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_SCK_PIN,
            .ws = I2S_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = I2S_SD_PIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = true,    // SPH0645: 下降沿采样
                .ws_inv = false,
            },
        },
    };
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_MONO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    ret = i2s_channel_init_std_mode(rx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "初始化 I2S RX 标准模式失败: %s", esp_err_to_name(ret));
        i2s_del_channel(rx_handle);
        rx_handle = nullptr;
        return ret;
    }

    ret = i2s_channel_enable(rx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "启用 I2S RX 通道失败: %s", esp_err_to_name(ret));
        i2s_del_channel(rx_handle);
        rx_handle = nullptr;
        return ret;
    }

    // 丢弃初始噪音
    {
        uint8_t *discard = (uint8_t *)malloc(4096);
        if (discard) {
            size_t br;
            for (int i = 0; i < 3; i++) {
                i2s_channel_read(rx_handle, discard, 4096, &br, pdMS_TO_TICKS(100));
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            free(discard);
        }
    }

    ESP_LOGI(TAG, "I2S RX 初始化成功 (SPH0645LM4H)");
    return ESP_OK;
}

esp_err_t bsp_board_init(uint32_t sample_rate, int channel_format, int bits_per_chan)
{
    ESP_LOGI(TAG, "初始化麦克风: %ldHz, %d声道, %d位", sample_rate, channel_format, bits_per_chan);
    return bsp_i2s_init(sample_rate, channel_format, bits_per_chan);
}

/**
 * @brief 从麦克风获取音频数据 (32bit → 16bit 转换)
 */
esp_err_t bsp_get_feed_data(bool is_get_raw_channel, int16_t *buffer, int buffer_len)
{
    if (rx_handle == nullptr || buffer == nullptr || buffer_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t samples_needed = buffer_len / sizeof(int16_t);
    size_t raw_bytes = samples_needed * sizeof(int32_t);

    // 栈上分配临时缓冲区 (320 samples × 4B = 1280B, 栈安全)
    int32_t raw_buf[320];
    if (samples_needed > 320) {
        samples_needed = 320;
        raw_bytes = 320 * sizeof(int32_t);
    }

    size_t bytes_read = 0;
    esp_err_t ret = i2s_channel_read(rx_handle, raw_buf, raw_bytes, &bytes_read, portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "读取I2S数据失败: %s", esp_err_to_name(ret));
        return ret;
    }

    // 32bit → 16bit: 取高16位
    for (size_t i = 0; i < samples_needed; i++) {
        buffer[i] = (int16_t)(raw_buf[i] >> 16);
    }

    return ESP_OK;
}

void bsp_i2s_flush_rx(void)
{
    if (rx_handle != nullptr) {
        i2s_channel_disable(rx_handle);
        i2s_channel_enable(rx_handle);
        ESP_LOGD(TAG, "I2S RX DMA 已清空");
    }
}

int bsp_get_feed_channel(void) { return CHANNELS; }

/**
 * @brief 初始化 MAX98357A 功放 (I2S TX)
 */
esp_err_t bsp_audio_init(uint32_t sample_rate, int channel_format, int bits_per_chan)
{
    // 一次性创建互斥锁
    if (s_audio_mutex == nullptr) {
        s_audio_mutex = xSemaphoreCreateRecursiveMutex();
        if (s_audio_mutex == nullptr) {
            ESP_LOGE(TAG, "创建音频互斥锁失败");
            return ESP_ERR_NO_MEM;
        }
    }

    s_sample_rate = sample_rate;
    s_channel_format = channel_format;
    s_bits_per_chan = bits_per_chan;

    // 清理旧通道 (防止重复初始化泄漏)
    if (tx_handle != nullptr) {
        i2s_channel_disable(tx_handle);
        i2s_del_channel(tx_handle);
        tx_handle = nullptr;
        tx_channel_enabled = false;
    }

    // SD 引脚: 功放使能
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << I2S_OUT_SD_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);
    gpio_set_level(I2S_OUT_SD_PIN, 1);

    // 创建 TX 通道
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT_TX, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = TX_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = TX_DMA_FRAME_NUM;
    chan_cfg.auto_clear = true;

    esp_err_t ret = i2s_new_channel(&chan_cfg, &tx_handle, nullptr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "创建I2S TX通道失败: %s", esp_err_to_name(ret));
        gpio_set_level(I2S_OUT_SD_PIN, 0);
        return ret;
    }

    i2s_data_bit_width_t bit_width = (bits_per_chan == 32) ? I2S_DATA_BIT_WIDTH_32BIT : I2S_DATA_BIT_WIDTH_16BIT;

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = sample_rate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bit_width,
            (channel_format == 1) ? I2S_SLOT_MODE_MONO : I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_OUT_BCLK_PIN,
            .ws = I2S_OUT_LRC_PIN,
            .dout = I2S_OUT_DIN_PIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { false, false, false },
        },
    };

    ret = i2s_channel_init_std_mode(tx_handle, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "初始化I2S TX标准模式失败: %s", esp_err_to_name(ret));
        i2s_del_channel(tx_handle);
        tx_handle = nullptr;
        gpio_set_level(I2S_OUT_SD_PIN, 0);
        return ret;
    }

    ret = i2s_channel_enable(tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "启用I2S TX通道失败: %s", esp_err_to_name(ret));
        i2s_del_channel(tx_handle);
        tx_handle = nullptr;
        gpio_set_level(I2S_OUT_SD_PIN, 0);
        return ret;
    }

    tx_channel_enabled = true;
    ESP_LOGI(TAG, "I2S TX 初始化成功 (MAX98357A, DMA=%d×%d)", TX_DMA_DESC_NUM, TX_DMA_FRAME_NUM);
    return ESP_OK;
}

/**
 * @brief 确保 TX 通道已启用 (持锁调用)
 */
static esp_err_t ensure_tx_enabled(void)
{
    if (tx_channel_enabled) return ESP_OK;

    gpio_set_level(I2S_OUT_SD_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_err_t ret = i2s_channel_enable(tx_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "启用TX通道失败: %s", esp_err_to_name(ret));
        gpio_set_level(I2S_OUT_SD_PIN, 0);
        return ret;
    }
    tx_channel_enabled = true;

    // 发送静音初始化通道
    static const uint8_t silence[256] = {0};
    size_t bw = 0;
    i2s_channel_write(tx_handle, silence, sizeof(silence), &bw, pdMS_TO_TICKS(10));
    return ESP_OK;
}

/**
 * @brief 播放完整音频 (阻塞, 播放后停止TX)
 */
esp_err_t bsp_play_audio(const uint8_t *audio_data, size_t data_len)
{
    if (audio_data == nullptr || data_len == 0) return ESP_ERR_INVALID_ARG;

    take_tx_lock();

    if (tx_handle == nullptr) {
        give_tx_lock();
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ensure_tx_enabled();
    if (ret != ESP_OK) {
        give_tx_lock();
        return ret;
    }

    size_t total_written = 0;
    while (total_written < data_len) {
        size_t bw = 0;
        ret = i2s_channel_write(tx_handle, audio_data + total_written,
                                data_len - total_written, &bw, pdMS_TO_TICKS(5000));  // 5秒超时防挂死
        if (ret != ESP_OK) break;
        total_written += bw;
    }

    give_tx_lock();

    if (total_written != data_len) {
        ESP_LOGW(TAG, "播放不完整: %zu/%zu 字节", total_written, data_len);
        return ESP_FAIL;
    }

    return ESP_OK;
}

/**
 * @brief 流式播放音频块 (不停止TX, 持锁保护)
 */
esp_err_t bsp_play_audio_stream(const uint8_t *audio_data, size_t data_len)
{
    if (audio_data == nullptr || data_len == 0) return ESP_ERR_INVALID_ARG;

    take_tx_lock();

    if (tx_handle == nullptr) {
        give_tx_lock();
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ensure_tx_enabled();
    if (ret != ESP_OK) {
        give_tx_lock();
        return ret;
    }

    size_t total_written = 0;
    while (total_written < data_len) {
        size_t bw = 0;
        ret = i2s_channel_write(tx_handle, audio_data + total_written,
                                data_len - total_written, &bw, pdMS_TO_TICKS(200));
        if (ret != ESP_OK) break;
        total_written += bw;
    }

    give_tx_lock();

    if (total_written != data_len) {
        ESP_LOGW(TAG, "流式播放不完整: %zu/%zu", total_written, data_len);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/**
 * @brief 停止音频输出 (静音排空 + 关闭功放)
 */
esp_err_t bsp_audio_stop(void)
{
    take_tx_lock();

    if (tx_handle == nullptr || !tx_channel_enabled) {
        give_tx_lock();
        return ESP_OK;
    }

    // 发送静音排空DMA
    uint8_t *silence = (uint8_t *)calloc(4096, 1);
    if (silence) {
        size_t bw = 0;
        i2s_channel_write(tx_handle, silence, 4096, &bw, pdMS_TO_TICKS(500));
        free(silence);
    }

    // 等待DMA播放完 (根据实际DMA深度)
    uint32_t dma_ms = (uint32_t)((uint64_t)TX_DMA_DESC_NUM * TX_DMA_FRAME_NUM * 1000 / s_sample_rate);
    vTaskDelay(pdMS_TO_TICKS(dma_ms + 50));

    gpio_set_level(I2S_OUT_SD_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(10));

    i2s_channel_disable(tx_handle);
    tx_channel_enabled = false;

    give_tx_lock();

    ESP_LOGD(TAG, "I2S TX 已停止");
    return ESP_OK;
}

/**
 * @brief 紧急停止音频 (删除重建通道, 持锁保护)
 */
esp_err_t bsp_audio_stop_immediate(void)
{
    take_tx_lock();

    if (tx_handle == nullptr) {
        give_tx_lock();
        return ESP_OK;
    }

    gpio_set_level(I2S_OUT_SD_PIN, 0);

    // 删除并重建通道 (清空底层队列)
    i2s_channel_disable(tx_handle);
    i2s_del_channel(tx_handle);
    tx_handle = nullptr;
    tx_channel_enabled = false;

    // 重建通道
    bsp_audio_init(s_sample_rate, s_channel_format, s_bits_per_chan);

    give_tx_lock();

    ESP_LOGD(TAG, "I2S TX 紧急停止并重建");
    return ESP_OK;
}

/**
 * @brief 清空 TX DMA (持锁保护)
 */
esp_err_t bsp_audio_flush_tx_dma(void)
{
    take_tx_lock();

    if (tx_handle == nullptr || !tx_channel_enabled) {
        give_tx_lock();
        return ESP_OK;
    }

    i2s_channel_disable(tx_handle);
    i2s_channel_enable(tx_handle);

    give_tx_lock();
    return ESP_OK;
}

uint32_t bsp_audio_get_dma_depth_ms(void)
{
    return (uint32_t)((uint64_t)TX_DMA_DESC_NUM * TX_DMA_FRAME_NUM * 1000 / s_sample_rate);
}

esp_err_t bsp_set_play_volume(int volume)
{
    if (volume < 0 || volume > 100) return ESP_ERR_INVALID_ARG;
    s_current_volume = volume;
    return ESP_OK;
}

esp_err_t bsp_get_play_volume(int *volume)
{
    if (volume == nullptr) return ESP_ERR_INVALID_ARG;
    *volume = s_current_volume;
    return ESP_OK;
}
