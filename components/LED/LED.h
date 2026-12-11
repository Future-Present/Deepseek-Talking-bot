#ifndef LED_H
#define LED_H

#include "driver/gpio.h"

void LED_Init(gpio_num_t gpio);
void LED_Toggle(gpio_num_t gpio);

#endif // LED_H