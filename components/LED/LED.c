#include "LED.h"

void LED_Init(gpio_num_t gpio)
{
    gpio_config_t GPIOConfig;
    GPIOConfig.mode = GPIO_MODE_INPUT_OUTPUT;        // 输出输入模式
    GPIOConfig.pin_bit_mask = 1ULL << gpio;       // 掩码移位的方式选择引脚，1 << n 即为 IOn 引脚
    GPIOConfig.intr_type = GPIO_INTR_DISABLE;        // 关闭GPIO外部中断
    GPIOConfig.pull_down_en = GPIO_PULLDOWN_DISABLE; // 关闭下拉
    GPIOConfig.pull_up_en = GPIO_PULLUP_ENABLE;      // 上拉输出
    gpio_config(&GPIOConfig);
}

void LED_Toggle(gpio_num_t gpio)
{
    if(gpio_get_level(gpio)) gpio_set_level(gpio, 0);
    else gpio_set_level(gpio, 1);
}
