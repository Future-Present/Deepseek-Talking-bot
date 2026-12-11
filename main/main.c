#include <stdio.h>
#include "esp_log.h"
#include "esp_err.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "LED.h"
#include "audio.h"
#include "UART.h"
#include "WIFI.h"
#include "internet.h"
#include "files.h"

/*
任务函数原型声明必须和函数定义、任务创建三处使用完全相同的条件编译开关。
audio_test_task 的函数体在 AUDIO_ENABLE_LOOP 关闭时会被预处理器删除，
audio_tone_generate_task 的函数体在 AUDIO_ENABLE_TONE_TEST 关闭时会被预处理器删除。
如果这里不加同样的开关，app_main 就会去引用一个根本不存在的函数，链接阶段报 undefined reference。
*/
void LED_Task(void *pvParameters);
#ifdef AUDIO_ENABLE_LOOP
void audio_test_task(void *pvParameters);
#endif
#ifdef AUDIO_ENABLE_TRANS_USB
void audio_transmit_task(void *pvParameters);
#endif
#ifdef AUDIO_ENABLE_TONE_TEST 
void audio_tone_generate_task(void *pvParameters);
#endif                                                    
void internet_send_recv_asr_task(void *pvParameters);
void internet_parse_asr_task(void *pvParameters);
void internet_send_recv_chat_task(void *pvParameters);
void internet_parse_chat_task(void *pvParameters);
void internet_send_recv_tts_task(void *pvParameters);
void internet_play_tts_task(void *pvParameters);

/* 检查堆的函数，损坏时 multi_heap 会打印具体地址 */
static void heap_step_check(const char *step)
{
    /* 检查所有堆区域，参数 true 表示发现问题时打印详细信息 */
    bool ok = heap_caps_check_integrity_all(true);
    /* 打印步骤名、检查结果 */
    ESP_LOGI("HEAP", "step=%-10s integrity=%d", step, ok);
    /* 打印内部 RAM 的总空闲字节数。MALLOC_CAP_INTERNAL 表示只统计芯片内部的 SRAM。 */
    ESP_LOGI("HEAP", "internal free = %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    /* 打印内部 RAM 中最大的连续空闲块。一次性分配能否成功，取决于这个值，不取决于总空闲量。 */
    // ESP_LOGI("MEM", "internal largest = %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    /* 打印 PSRAM 的总空闲字节数。MALLOC_CAP_SPIRAM 表示只统计片外的 PSRAM。 */
    ESP_LOGI("HEAP", "psram free = %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    /* 打印 PSRAM 中最大的连续空闲块。 */
    // ESP_LOGI("MEM", "psram largest = %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

/* 
一般通过 USB 转 TTL 使用 UART0 进行程序的烧录。复位后程序会在 UART0 输出日志，这是 IDF 的源码的内容。
程序加载到这个函数时，系统时钟初始化、FreeRTOS 启动任务调度等都已经完成了。
ESP-IDF 的 FreeRTOSConfig.h 不允许修改，需要通过 menuconfig 来配置。
*/
void app_main(void)
{
    heap_step_check("start");

    /*
    UART0 串口日志打印，需要添加头文件 esp_log.h
    包含 ESP_LOGE ESP_LOGW ESP_LOGI 等宏函数，分别对应错误、警告、信息等级
    ESP-IDF 内的源码也大量使用了日志打印函数
    第一个参数是日志标签，第二个参数是日志内容
    UART0 默认波特率 115200 8 数据位 1 停止位 无校验位 无流控
    */
    ESP_LOGI("main", "Hello world! ESP32S3 START");

    /* 初始化函数 */
    LED_Init(GPIO_NUM_2);
    LED_Init(GPIO_NUM_21);
    
    audio_init();
    USB_Serial_Init();

    files_init();

    WIFI_STA_Init();
    WIFI_Start();

    internet_http_init(RESPONSE_ASR);
    internet_http_init(RESPONSE_CHAT);
    internet_http_init(RESPONSE_TTS);

    TaskHandle_t LED_Task_Handler;
    xTaskCreate(LED_Task, "LED_Task", 2048, NULL, 10, &LED_Task_Handler);

    // 只有在回传喇叭功能打开时才创建该任务
    #ifdef AUDIO_MAX98357_MIC
    TaskHandle_t audio_test_Task_Handler;
    xTaskCreate(audio_test_task, "audio_test", 4096, NULL, 10, &audio_test_Task_Handler);
    #endif

    #ifdef AUDIO_ENABLE_USB
    TaskHandle_t audio_transmit_Task_Handler;
    xTaskCreate(audio_transmit_task, "audio_transmit", 4096, NULL, 11, &audio_transmit_Task_Handler);
    #endif

    // 只有在正弦波测试功能打开时才创建该任务
    #ifdef AUDIO_ENABLE_TONE
    TaskHandle_t audio_tone_generate_Task_Handler;
    xTaskCreate(audio_tone_generate_task, "audio_tone_generate", 4096, NULL, 10, &audio_tone_generate_Task_Handler);
    #endif

    // ASR
    TaskHandle_t internet_send_recv_asr_task_Handler;
    xTaskCreate(internet_send_recv_asr_task, "it_sr_asr", 4096, NULL, 10, &internet_send_recv_asr_task_Handler);

    // 解析 ASR
    TaskHandle_t internet_parse_asr_task_Handler;
    xTaskCreate(internet_parse_asr_task, "it_parse_asr", 4096, NULL, 10, &internet_parse_asr_task_Handler);

    // CHAT
    TaskHandle_t internet_send_recv_chat_task_Handler;
    xTaskCreate(internet_send_recv_chat_task, "it_sr_chat", 4096, NULL, 10, &internet_send_recv_chat_task_Handler);

    // 解析 CHAT
    TaskHandle_t internet_parse_chat_task_Handler;
    xTaskCreate(internet_parse_chat_task, "it_parse_chat", 4096, NULL, 10, &internet_parse_chat_task_Handler);

    // TTS
    TaskHandle_t internet_send_recv_tts_task_Handler;
    xTaskCreate(internet_send_recv_tts_task, "it_sr_tts", 4096, NULL, 10, &internet_send_recv_tts_task_Handler);

    // 播放 TTS
    TaskHandle_t internet_play_tts_task_Handler;
    xTaskCreate(internet_play_tts_task, "it_play_tts", 4096, NULL, 10, &internet_play_tts_task_Handler);
}

void LED_Task(void *pvParameters)
{
    while (1)
    {
        LED_Toggle(GPIO_NUM_2);
        ESP_LOGI("main", "this is LED task");
        vTaskDelay(pdMS_TO_TICKS(1001));
    }
}

#ifdef AUDIO_ENABLE_LOOP
void audio_test_task(void *pvParameters)
{
    /*
    polling_cycle 必须接近 0：i2s_channel_read 是阻塞式的，
    它本身就会等够 RECV_BUFFER_SIZE 个字节才返回（这里约 100 ms），
    如果在这之后再加 vTaskDelay，消费速度就会长期慢于生产速度，
    DMA 环形缓冲区迟早被写满并丢数据（on_recv_q_ovf）。
    所以这里读完立刻读下一次，让 read 的阻塞时间充当唯一的节拍。
    */
    while (1)
    {
        audio_test_loop();
        // LED_Toggle(GPIO_NUM_21);
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

#ifdef AUDIO_ENABLE_TRANS_USB
void audio_transmit_task(void *pvParameters)
{
    while (1)
    {
        audio_test_transmit();
        LED_Toggle(GPIO_NUM_21);
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

#ifdef AUDIO_ENABLE_TONE_TEST
void audio_tone_generate_task(void *pvParameters)
{
    while (1)
    {
        audio_test_tone_generate();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

void internet_send_recv_asr_task(void *pvParameters)
{
    while (1)
    {
        internet_send_recv_asr();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void internet_parse_asr_task(void *pvParameters)
{
    while (1)
    {
        internet_response_parse_asr();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void internet_send_recv_chat_task(void *pvParameters)
{
    while (1)
    {
        internet_send_recv_chat();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void internet_parse_chat_task(void *pvParameters)
{
    while (1)
    {
        internet_response_parse_chat();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void internet_send_recv_tts_task(void *pvParameters)
{
    while (1)
    {
        internet_send_recv_tts();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void internet_play_tts_task(void *pvParameters)
{
    while (1)
    {
        internet_response_tts_send_max98357();
        // vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
