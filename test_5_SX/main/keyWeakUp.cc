/**
 * @file keyWeakUp.cc
 * @brief 按键驱动 - GPIO11 低电平有效
 *
 * 优化点:
 * - SHORT_PRESS_MIN_MS 80ms (减少误触发)
 * - 长按释放等待加 10 秒超时 (防卡死)
 * - 移除未使用的变量
 * - 使用传入的 pin 参数
 */

#include "keyWeakUp.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define KEY_PIN               GPIO_NUM_11
#define DEBOUNCE_MS           30
#define LONG_PRESS_MS         1500
#define SHORT_PRESS_MIN_MS    80        // 商业级: 80ms 防误触
#define POLL_INTERVAL_MS      10
#define RELEASE_TIMEOUT_MS    10000     // 长按释放超时 10 秒

volatile int key_flag = 0;
volatile int key_short_press = 0;
volatile int key_triple_press = 0;
volatile int key_allow_triple_press = 0;
volatile int key_triple_press_active = 0;

static const char *TAG = "KEY";

void keyweakup_init(gpio_num_t pin)
{
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = 1ULL << pin;  // 使用传入的 pin 参数
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_conf);
    ESP_LOGI(TAG, "按键GPIO%d初始化 (低电平有效, 去抖%dms, 短按>=%dms, 长按>=%dms)",
             pin, DEBOUNCE_MS, SHORT_PRESS_MIN_MS, LONG_PRESS_MS);
}

void keyweakup_task(void *pvParameters)
{
    int click_count = 0;
    TickType_t last_click_tick = 0;
    const TickType_t triple_click_window = pdMS_TO_TICKS(1500);

    while (1)
    {
        /* 三击窗口超时管理 */
        if (key_allow_triple_press && click_count > 0) {
            key_triple_press_active = 1;
            if ((xTaskGetTickCount() - last_click_tick) > triple_click_window) {
                click_count = 0;
                last_click_tick = 0;
                key_triple_press_active = 0;
            }
        } else if (!key_allow_triple_press) {
            click_count = 0;
            last_click_tick = 0;
            key_triple_press_active = 0;
        } else {
            key_triple_press_active = 0;
        }

        /* 等待按键按下 (低电平) */
        if (gpio_get_level(KEY_PIN) != 0) {
            vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
            continue;
        }

        /* 去抖 */
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        if (gpio_get_level(KEY_PIN) != 0) {
            // 去抖后恢复 → 噪声
            vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
            continue;
        }

        /* 按下计时 */
        TickType_t start_tick = xTaskGetTickCount();
        bool is_long_press = false;

        while (gpio_get_level(KEY_PIN) == 0) {
            vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));

            int elapsed_ms = (xTaskGetTickCount() - start_tick) * portTICK_PERIOD_MS;

            if (elapsed_ms >= LONG_PRESS_MS) {
                /* 长按触发 */
                ESP_LOGI(TAG, "长按 (%dms)", elapsed_ms);
                key_flag = 1;
                is_long_press = true;

                /* 等待释放 (带超时防卡死) */
                TickType_t release_start = xTaskGetTickCount();
                while (gpio_get_level(KEY_PIN) == 0) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                    if ((xTaskGetTickCount() - release_start) * portTICK_PERIOD_MS > RELEASE_TIMEOUT_MS) {
                        ESP_LOGW(TAG, "按键释放超时, 强制退出");
                        break;
                    }
                }
                break;
            }
        }

        if (is_long_press) {
            vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
            continue;
        }

        /* 释放后精确计算时长 */
        int press_duration = (xTaskGetTickCount() - start_tick) * portTICK_PERIOD_MS;

        /* 短按判定 */
        if (press_duration >= SHORT_PRESS_MIN_MS && press_duration < LONG_PRESS_MS) {
            if (key_allow_triple_press) {
                TickType_t now = xTaskGetTickCount();
                if (click_count == 0 || (now - last_click_tick) > triple_click_window) {
                    click_count = 1;
                } else {
                    click_count++;
                }
                last_click_tick = now;

                if (click_count >= 3) {
                    ESP_LOGI(TAG, "三击 → 配网模式");
                    key_triple_press = 1;
                    click_count = 0;
                    last_click_tick = 0;
                    key_triple_press_active = 0;
                }
            } else {
                ESP_LOGI(TAG, "短按 (%dms)", press_duration);
                key_short_press = 1;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }
}
