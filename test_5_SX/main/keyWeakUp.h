#ifndef KEYWEAKUP_H
#define KEYWEAKUP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "driver/gpio.h"

extern volatile int key_flag;
extern volatile int key_short_press;
extern volatile int key_triple_press;
extern volatile int key_allow_triple_press;
extern volatile int key_triple_press_active;

void keyweakup_init(gpio_num_t pin);
void keyweakup_task(void *pvParameters);

#ifdef __cplusplus
}
#endif

#endif
