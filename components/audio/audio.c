#include <string.h>
#include "esp_log.h"
#include "esp_err.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"

#include "tone.h"
#include "audio.h"
#include "internet.h"

// 选择位深
#ifdef VALID_DATA_WIDTH_16
#define VALID_DATA_WIDTH 16
#elifdef VALID_DATA_WIDTH_24
#define VALID_DATA_WIDTH 24
#else
#define VALID_DATA_WIDTH 16
#endif

// 选择采样率
#ifdef MIC_SAMPLE_RATE_48000
#define MIC_SAMPLE_RATE 48000
#elifdef MIC_SAMPLE_RATE_16000
#define MIC_SAMPLE_RATE 16000
#else
#define MIC_SAMPLE_RATE 16000
#endif

#ifdef MAX98357_SAMPLE_RATE_48000
#define MAX98357_SAMPLE_RATE 48000
#elifdef MAX98357_SAMPLE_RATE_16000
#define MAX98357_SAMPLE_RATE 16000
#elifdef MAX98357_SAMPLE_RATE_24000
#define MAX98357_SAMPLE_RATE 24000
#else
#define MAX98357_SAMPLE_RATE 24000
#endif

/*
 * DMA 参数（48 kHz / 24 bit / 单声道 → 每帧 3 字节）
 * DMA 参数（48 kHz / 16 bit / 单声道 → 每帧 2 字节）
 *   dma_buffer_size = DMA_FRAME_NUM * 3 = 960 * 3 = 2880 B  (<= 4092 上限)
 *   dma_buffer_size = DMA_FRAME_NUM * 2 = 960 * 2 = 1920 B  (<= 4092 上限)
 *   I2S 中断间隔     = DMA_FRAME_NUM / 48000 = 20 ms
 *   总 DMA 大小     = DMA_DESC_NUM * dma_buffer_size = 4 * 2880 = 11520 B (80 ms 音频)
 *   接收缓冲区      = (DMA_DESC_NUM + 1) * dma_buffer_size = 14400 B (> 11520 B)
 * 注意：24 bit 数据宽度下，MCLK、DMA_FRAME_NUM 和缓冲区大小必须是 3 的倍数。MCLK默认是256
 * 
 */
#define FRAME_DATA_BYTES (VALID_DATA_WIDTH / 8)            // 单声道下每帧（每个采样点）的字节数
#define DMA_FRAME_NUM 960                                  // 单个 DMA 缓冲区的总采样数。采样率 48000 时，960 帧对应 20 ms；16000 时对应 60 ms
#define DMA_BUFFER_SIZE (DMA_FRAME_NUM * FRAME_DATA_BYTES) // 单个 DMA 缓冲区的总字节
#define DMA_DESC_NUM 4                                     // I2S协议中，设置多少个 DMA 缓冲区

#define MIC_WS_PIN GPIO_NUM_4
#define MIC_SCK_PIN GPIO_NUM_5
#define MIC_SDOUT_PIN GPIO_NUM_6

#define MAX98357_SDIN_PIN GPIO_NUM_7
#define MAX98357_BCLK_PIN GPIO_NUM_15
#define MAX98357_LRCLK_PIN GPIO_NUM_16

// 用于 MAX98357 的 I2S 发送句柄
#ifdef AUDIO_ENABLE_MAX98357
i2s_chan_handle_t tx_handle;
#endif
// 用于 MIC 的 I2S 接收句柄
#ifdef AUDIO_ENABLE_MIC
i2s_chan_handle_t rx_handle;
#endif

/* 队列（接收者） */
// 接收者 MAX98357 的队列
#ifdef AUDIO_ENABLE_MAX98357
QueueHandle_t queue_max98357;
#endif

// 接收者 usb_serial 的队列，数据发送到电脑
#ifdef AUDIO_ENABLE_USB
QueueHandle_t queue_usb;
#endif

// 接收者 WAV文件转换 的队列
#ifdef AUDIO_ENABLE_WAV
QueueHandle_t queue_wav;
#endif

// 队列项结构体。所有队列共用此结构体，存放一帧 DMA_BUFFER_SIZE 大小的数据
typedef struct queue_item_t
{
    uint8_t data[DMA_BUFFER_SIZE];
} queue_item_t;
queue_item_t queue_buffer;

/* 接收者缓冲区，仅接收一 DMA 帧 DMA_BUFFER_SIZE 大小的数据 */
// 接收者 MAX98357 的缓冲区
#ifdef AUDIO_ENABLE_MAX98357
uint8_t tx_max98357_buffer[DMA_BUFFER_SIZE];
#endif
// 接收者 usb_serial 的缓冲区。加 9 是方便存储帧头和帧尾
#ifdef AUDIO_ENABLE_USB
uint8_t tx_usb_buffer[DMA_BUFFER_SIZE + 9];
#endif
// 接收者 WAV文件转换 的缓冲区
#ifdef AUDIO_ENABLE_WAV
uint8_t tx_wav_buffer[DMA_BUFFER_SIZE];
#endif

// 回调函数声明，用于 MIC 接收音频
bool i2s_on_recv_callback(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx);
bool i2s_on_recv_q_ovf_callback(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx);
bool audio_is_playing();
// 播放时，时钟回调函数声明
void playing_timer_callback(void* arg);

esp_timer_handle_t playing_timer_handler;

// 断句函数的返回值定义和函数声明
#ifdef AUDIO_ENABLE_VAD
/* audio_vad 的返回值。调用者根据这些状态判断一句话从哪里开始、到哪里结束。 */
typedef enum
{
    AUDIO_VAD_SILENCE = 0, /* 当前帧是静音 */
    AUDIO_VAD_START,       /* 当前帧确认一句话开始 */
    AUDIO_VAD_SPEECH,      /* 当前帧处于一句话中间 */
    AUDIO_VAD_END,         /* 当前帧确认一句话结束 */
} audio_vad_state_t;

// 调用断句函数，需要各自管理一个结构体
typedef struct audio_vad_t
{
    float noise_dbfs; // 当前估计的底噪电平，单位 dBFS
    int speech_run;   // 连续高于起始阈值的帧数
    int silence_run;  // 连续低于结束阈值的帧数
    int speech_frames; // 当前这句话已经持续的帧数
    bool in_speech;   // 是否处在一句话中间
} audio_vad_t;

// 结构体应传入以下默认值
// float noise_dbfs = -50.0f;
// int speech_run = 0;
// int silence_run = 0;
// int speech_frames = 0;
// bool in_speech = false;

// 断句函数声明
audio_vad_state_t audio_vad(const uint8_t *pcm, size_t len, audio_vad_t *vad_structure);
#endif

#ifdef AUDIO_ENABLE_MAX98357
esp_err_t MAX98357_Init()
{   
    /* 1. 创建通道，发送通道发送到 MAX98357 */
    // I2S_CHANNEL_DEFAULT_CONFIG 宏函数是用于给结构体赋部分默认值的，下面这些宏函数同理
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // 设置 DMA 缓冲区数
    chan_cfg.dma_desc_num = DMA_DESC_NUM;
    // 设置帧数
    chan_cfg.dma_frame_num = DMA_FRAME_NUM;
    // 分配新的 TX 通道并获取该通道的句柄
    int ret = i2s_new_channel(&chan_cfg, &tx_handle, NULL);
    if (ret != ESP_OK)
    {
        return ret;
    }

    /* 2. 配置通道为 STD 模式 */
    i2s_std_config_t std_cfg = {
        // 采样率
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MAX98357_SAMPLE_RATE),
        // 配置 I2S 协议为飞利浦模式，16位深，单声道，使用双槽（默认配置）
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        // 相关引脚配置。主模式下，MCLK、BCLK、WS、DOUT 为输出，DIN 为输入；从模式下，MCLK、BCLK、WS 为输入，DOUT 为输出，DIN 为输入
        // 不使用的引脚可以设置为 I2S_GPIO_UNUSED
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MAX98357_BCLK_PIN,
            .ws = MAX98357_LRCLK_PIN,
            .dout = MAX98357_SDIN_PIN,
            .din = I2S_GPIO_UNUSED,
        },
    };
    // 选择时钟源为 PLL 240M 作为 MCLK
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_PLL_240M;
    // 选择 24位深 或 16位深。位宽与位深相同
    if (VALID_DATA_WIDTH == 16) 
    {
        std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
        // 16位宽
        std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_16BIT;
    }
    else if (VALID_DATA_WIDTH == 24)
    {
        std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_24BIT;
        // 24位宽
        std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_24BIT;
        // 若要使用 24 位数据宽度，MCLK 必须是采样率的 3 的倍数，这里选择 384 倍
        std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
    }

    // 初始化发送通道
    ret = i2s_channel_init_std_mode(tx_handle, &std_cfg);
    if (ret != ESP_OK)
    {
        return ret;
    }

    /* 3. 启用通道 */
    i2s_channel_enable(tx_handle);

    ESP_LOGI("MAX98357", "MAX98357 initialized successfully");

    return ESP_OK;
}
#endif

#ifdef AUDIO_ENABLE_MIC
esp_err_t MIC_Init()
{   
    /* 1. 创建通道，接收通道接收 MIC(INMP441) */
    // I2S_CHANNEL_DEFAULT_CONFIG 宏函数是用于给结构体赋部分默认值的，下面这些宏函数同理
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    // 设置 DMA 缓冲区数
    chan_cfg.dma_desc_num = DMA_DESC_NUM;
    // 设置帧数
    chan_cfg.dma_frame_num = DMA_FRAME_NUM;
    // 分配新的 RX 通道并获取该通道的句柄
    int ret = i2s_new_channel(&chan_cfg, NULL, &rx_handle);
    if (ret != ESP_OK)
    {
        return ret;
    }

    /* 2. 配置通道为 STD 模式。INMP441 只允许 24 位深和 32 位宽，但可以用 16 位深的I2S协议拿到高 16 位 */
    i2s_std_config_t std_cfg = {
        // 采样率
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        // 配置 I2S 协议为飞利浦模式，16位深，32位宽（下面有设置，不在宏函数的参数里），单声道
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        // 相关引脚配置。主模式下，MCLK、BCLK、WS、DOUT 为输出，DIN 为输入；从模式下，MCLK、BCLK、WS 为输入，DOUT 为输出，DIN 为输入
        // 不使用的引脚可以设置为 I2S_GPIO_UNUSED
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_SCK_PIN,
            .ws = MIC_WS_PIN,
            .dout = I2S_GPIO_UNUSED,
            .din = MIC_SDOUT_PIN,
        },
    };
    // 选择时钟源为 PLL 240M 作为 MCLK
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_PLL_240M;
    // 选择接收 WS 左槽数据，因为芯片的 L/R 引脚接地，表示选择左槽
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    // 选择 24位深 或 16位深
    if (VALID_DATA_WIDTH == 16) std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    else if (VALID_DATA_WIDTH == 24) std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_24BIT;
    // 32位宽，INMP441 必须32位宽
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.ws_width = 32;

    // 初始化接收通道的配置
    ret = i2s_channel_init_std_mode(rx_handle, &std_cfg);
    if (ret != ESP_OK)
    {
        return ret;
    }

    /* 3. 注册回调函数 */
    i2s_event_callbacks_t callbacks = {
        .on_recv = i2s_on_recv_callback,
        .on_recv_q_ovf = i2s_on_recv_q_ovf_callback,
        .on_sent = NULL,
        .on_send_q_ovf = NULL,
    };
    i2s_channel_register_event_callback(rx_handle, &callbacks, NULL);

    /* 4. 启用通道 */
    i2s_channel_enable(rx_handle);

    ESP_LOGI("MIC", "MIC initialized successfully");

    return ESP_OK;
}
#endif

esp_err_t audio_init()
{
    esp_err_t ret;

    // 创建发送队列，第二个参数为一份数据的字节数
    #ifdef AUDIO_ENABLE_MAX98357
    queue_max98357 = xQueueCreate(DMA_DESC_NUM + 2, sizeof(queue_item_t));
    if (queue_max98357 == NULL)
    {
        ESP_LOGE("audio_init", "Failed to create queue_max98357");
        return ESP_FAIL;
    }
    #endif
    #ifdef AUDIO_ENABLE_USB
    queue_usb = xQueueCreate(DMA_DESC_NUM + 2, sizeof(queue_item_t));
    if (queue_usb == NULL)
    {
        ESP_LOGE("audio_init", "Failed to create queue_usb");
        return ESP_FAIL;
    }
    #endif
    #ifdef AUDIO_ENABLE_WAV
    queue_wav = xQueueCreate(DMA_DESC_NUM + 2, sizeof(queue_item_t));
    if (queue_wav == NULL)
    {
        ESP_LOGE("audio_init", "Failed to create queue_wav");
        return ESP_FAIL;
    }
    #endif

    // 初始化 MAX98357
    #ifdef AUDIO_ENABLE_MAX98357
    ret = MAX98357_Init();
    if (ret != ESP_OK)
    {
        ESP_LOGE("audio_init", "Failed to initialize MAX98357: %s", esp_err_to_name(ret));
        return ret;
    }
    #endif

    // 初始化 MIC
    #ifdef AUDIO_ENABLE_MIC
    ret = MIC_Init();
    if (ret != ESP_OK)
    {
        ESP_LOGE("audio_init", "Failed to initialize MIC: %s", esp_err_to_name(ret));
        return ret;
    }
    #endif

    // 创建一个播放时的定时器，播放时禁用 MIC
    esp_timer_create_args_t args = {
        .arg = NULL,
        .callback = playing_timer_callback,
        .name = "t",
    };    
    esp_timer_create(&args, &playing_timer_handler);    

    ESP_LOGI("audio_init", "Audio initialized successfully");
    return ESP_OK;
}

// 接收者 MAX98357 
// 麦克风输入音频回传至喇叭输出的测试代码，用于给 main.c 内 audio_test_task 任务调用
#ifdef AUDIO_MAX98357_MIC
esp_err_t audio_test_loop()
{
    if (xQueueReceive(queue_max98357, tx_max98357_buffer, portMAX_DELAY) != pdTRUE)
    {
        ESP_LOGE("audio_test_loop", "Failed to receive data from queue_max98357");
        return ESP_FAIL;
    }

    #ifdef AUDIO_ENABLE_HIGHPASS
    #endif

    if (i2s_channel_write(tx_handle, tx_max98357_buffer, DMA_BUFFER_SIZE, NULL, portMAX_DELAY) != ESP_OK)
    {
        ESP_LOGE("audio_test_loop", "Failed to write data to I2S");
        return ESP_FAIL;
    }

    return ESP_OK;
}
#endif

// 语音合成得到的PCM数据输出至喇叭的代码，在函数中使用，如 internet.c 中的 internet_response_tts_send_max98357
#ifdef AUDIO_MAX98357_TTS
esp_err_t audio_play_tts(uint8_t* p_tts_buf, uint32_t tts_len)
{
    // tts_len 是字节数。deepseek tts 下发的音频是 24kHz 16位 单声道。一字节时长为 20.0833 us
    // 即将播放，定时关闭麦克风输入
    esp_timer_start_once(playing_timer_handler, (float)tts_len * 20.0833f + 1e5f);
    // internet.c 中的接收者中使用，不能长期阻塞！
    if (i2s_channel_write(tx_handle, p_tts_buf, tts_len, NULL, 20000) != ESP_OK)
    {
        ESP_LOGE("audio_play_tts", "Failed to write data to I2S");
        return ESP_FAIL;
    }

    return ESP_OK;
}
#endif

// 接收者 USB_Serial
// 麦克风输入音频的直接由 usb 发送的测试代码，用于给 main.c 内 audio_transmit_task 任务调用
#ifdef AUDIO_ENABLE_USB
esp_err_t audio_test_transmit()
{
    // 帧头。前4个字节用于帧头
    tx_usb_buffer[0] = 0xAA;
    tx_usb_buffer[1] = 0xAA;
    tx_usb_buffer[2] = 0xAA;
    tx_usb_buffer[3] = 0xAA;
    // 第5个字节用于表示语音断句。0x11 表示断句不启用
    tx_usb_buffer[4] = 0x11;
    // 帧尾。后4个字节用于帧尾
    tx_usb_buffer[DMA_BUFFER_SIZE + 5] = 0x55;
    tx_usb_buffer[DMA_BUFFER_SIZE + 6] = 0x55;
    tx_usb_buffer[DMA_BUFFER_SIZE + 7] = 0x55;
    tx_usb_buffer[DMA_BUFFER_SIZE + 8] = 0x55;

    if (xQueueReceive(queue_usb, tx_usb_buffer + 5, portMAX_DELAY) != pdTRUE)
    {
        ESP_LOGE("audio_test_transmit", "Failed to receive data from queue_usb");
        return ESP_FAIL;
    }

    #ifdef AUDIO_ENABLE_VAD
    audio_vad_t usb_vad_structure = {
        .noise_dbfs = -50.0f,
        .speech_run = 0,
        .silence_run = 0,
        .speech_frames = 0,
        .in_speech = false
    };
    
    /* 对刚取到的一帧做断句判断。pcm 指向帧头后面的 16 位 PCM 数据，长度是一帧的字节数。 */
    audio_vad_state_t vad_state = audio_vad(tx_usb_buffer + 5, DMA_BUFFER_SIZE, &usb_vad_structure);

    /* 只在句子开始和结束时打印日志，避免每 60 ms 刷一行 */
    if (vad_state == AUDIO_VAD_START)
    {
        // 语音的起点
        ESP_LOGI("audio_vad", "speech start");
        // 第5个字节为 0x3C 表示当前 DMA 帧为语音的起点
        tx_usb_buffer[4] = 0x3C;
    }
    else if (vad_state == AUDIO_VAD_END)
    {
        // 语音的终点
        ESP_LOGI("audio_vad", "speech end");
        // 第5个字节为 0x66 表示当前 DMA 帧为语音的终点
        tx_usb_buffer[4] = 0x66;
    }
    else if (vad_state == AUDIO_VAD_SPEECH)
    {
        // 第5个字节为 0x44 表示当前 DMA 帧为语音的中间
        tx_usb_buffer[4] = 0x44;
    }
    else if (vad_state == AUDIO_VAD_SILENCE)
    {
        // 第5个字节为 0x99 表示当前 DMA 帧没有人说话
        tx_usb_buffer[4] = 0x99;
    }
    #endif

    usb_serial_jtag_write_bytes(tx_usb_buffer, DMA_BUFFER_SIZE + 9, portMAX_DELAY);

    return ESP_OK;
}
#endif

// 生产者 MIC 接收音频
#ifdef AUDIO_ENABLE_MIC
// 接收完一块缓冲区的中断回调函数，在此中断回调函数中拷贝一个缓冲区大小的数据
bool i2s_on_recv_callback(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx)
{
    // event->dma_buf 是新接收到的 DMA 缓冲区的首地址，event->size 是 DMA 缓冲区的数据大小
    if (event->size == DMA_BUFFER_SIZE && audio_is_playing() == false)
    {
        memcpy(queue_buffer.data, event->dma_buf, DMA_BUFFER_SIZE);

        // 将接收到的数据转移到发送缓冲区。
        #ifdef AUDIO_MAX98357_MIC
        xQueueSendToBackFromISR(queue_max98357, &queue_buffer, NULL);
        #endif
        #ifdef AUDIO_USB_MIC
        xQueueSendToBackFromISR(queue_usb, &queue_buffer, NULL);
        #endif
        #ifdef AUDIO_WAV_MIC
        xQueueSendToBackFromISR(queue_wav, &queue_buffer, NULL);
        #endif
    }
    return false; // 返回 false 表示没有高优先级任务被唤醒
}

// 缓冲区满溢出的中断回调函数
bool i2s_on_recv_q_ovf_callback(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx)
{
    return false; // 返回 false 表示没有高优先级任务被唤醒
}
#endif

// 生产者单音正弦波，应在 main.c 内 audio_tone_generate_task 任务调用
#ifdef AUDIO_ENABLE_TONE
esp_err_t audio_test_tone_generate()
{
    // 生成 1kHz 的正弦波
    tone_generate(queue_buffer.data, DMA_FRAME_NUM, 5000.0f);

    // 将生成到的数据转移到发送缓冲区。
    #ifdef AUDIO_MAX98357_TONE
    xQueueSend(queue_max98357, &queue_buffer, 0);
    #endif
    #ifdef AUDIO_USB_TONE
    xQueueSend(queue_usb, &queue_buffer, 0);
    #endif
    #ifdef AUDIO_WAV_TONE
    xQueueSend(queue_wav, &queue_buffer, 0);
    #endif

    // 强制进入阻塞模式。I2S 发送完一帧的时长比 20ms 长。
    vTaskDelay(pdMS_TO_TICKS(10));

    return ESP_OK;
}
#endif

/* 接收者 WAV 文件转换，实时将读取到的语音转为 .wav 文件，会阻塞直到接收到人声。只支持 16 位音频，16000 采样率
 * pbuffer 调用者存储 .wav 文件的内存
 * max_len 缓冲区最大的大小（字节），建议是 DMA_BUFFER_SIZE 的倍数 + 44，一个 DMA_BUFFER_SIZE 大小的数据是 60 ms
 * p_data_len 实际文件的大小（含 .wav 文件头和音频数据）
*/ 
#ifdef AUDIO_ENABLE_WAV
static void put_le16(uint8_t *p, uint16_t v);
static void put_le32(uint8_t *p, uint32_t v);

esp_err_t audio_write_wav(uint8_t *pbuffer, uint32_t max_len, uint32_t* p_data_len)
{
    if (pbuffer == NULL || p_data_len == NULL)
    {
        ESP_LOGE("audio_write_wav", "ESP_ERR_INVALID_ARG");
        // 返回参数错误
        return ESP_ERR_INVALID_ARG;
    }

    // 初始化
    *p_data_len = max_len;

    // WAV 文件头大小
    #define wav_head_len 44

    /* .wav文件头 */
    // 偏移 0：容器标识
    memcpy(pbuffer + 0, "RIFF", 4);
    // 偏移 4：文件长度减 8，先写成最大长度，后面再改
    put_le32(pbuffer + 4, max_len - 8);
    // 偏移 8：格式标识
    memcpy(pbuffer + 8, "WAVE", 4);
    // 偏移 12：格式子块标识，第四字节是空格
    memcpy(pbuffer + 12, "fmt ", 4);
    // 偏移 16：格式子块长度，PCM 固定为 16
    put_le32(pbuffer + 16, 16);
    // 偏移 20：编码格式，1 表示 PCM
    put_le16(pbuffer + 20, 1);
    // 偏移 22：声道数。默认单声道
    put_le16(pbuffer + 22, 1);
    // 偏移 24：采样率
    put_le32(pbuffer + 24, MIC_SAMPLE_RATE);
    // 偏移 28：字节率，不是比特率。等于 采样率 乘 声道数 再乘 每个采样点的字节数
    put_le32(pbuffer + 28, MIC_SAMPLE_RATE * FRAME_DATA_BYTES);
    // 偏移 32：块对齐
    put_le16(pbuffer + 32, FRAME_DATA_BYTES);
    // 偏移 34：位宽
    put_le16(pbuffer + 34, VALID_DATA_WIDTH);
    // 偏移 36：数据子块标识
    memcpy(pbuffer + 36, "data", 4);
    // 偏移 40：不含文件头的数据长度，先写成最大长度，后面再改
    put_le32(pbuffer + 40, max_len - wav_head_len);

    // 不带音频断句，数据全接收
    #ifndef AUDIO_ENABLE_VAD
    uint32_t index = wav_head_len;
    for (; index < max_len; index += DMA_BUFFER_SIZE)
    {
        // 接收数据
        if (xQueueReceive(queue_wav, pbuffer + index, portMAX_DELAY) != pdTRUE)
        {
            ESP_LOGE("audio_write_wav", "Failed to receive data from queue_wav");
            return ESP_FAIL;
        }
    }
    *p_data_len = index;
    #endif

    // 带音频断句的数据接收
    #ifdef AUDIO_ENABLE_VAD
    /* 创建软件定时器以监控是否一直没有声音 */
    // esp_timer_create_args_t timer_silence_args;
    // timer_silence_args.arg = NULL;
    // timer_silence_args.name = "s";
    // timer_silence_args.skip_unhandled_events = ;
    // esp_timer_handle_t timer_silence_handler = esp_timer_create()

    // 断句结构体
    audio_vad_t wav_vad_structure = {
        .noise_dbfs = -50.0f,
        .speech_run = 0,
        .silence_run = 0,
        .speech_frames = 0,
        .in_speech = false
    };

    /* 当前可写入的 pbuffer 尾指针 */
    uint32_t index = wav_head_len;

    ESP_LOGI("audio_write_wav", "get start");

    while (index < max_len)
    {
        // 接收数据
        if (xQueueReceive(queue_wav, tx_wav_buffer, portMAX_DELAY) != pdTRUE)
        {
            ESP_LOGE("audio_write_wav", "Failed to receive data from queue_wav");
            return ESP_FAIL;
        }

         // 音频断句
        audio_vad_state_t vad_state = audio_vad(tx_wav_buffer, DMA_BUFFER_SIZE, &wav_vad_structure);

        /* 只在句子开始和结束时打印日志，避免每 60 ms 刷一行 */
        if (vad_state == AUDIO_VAD_START)
        {
            // 语音的起点
            ESP_LOGI("audio_write_wav", "speech start");
            memcpy(pbuffer+index, tx_wav_buffer, DMA_BUFFER_SIZE);
        }
        else if (vad_state == AUDIO_VAD_END)
        {
            // 语音的终点。当前帧的数据可以不拷贝，因为无声一段时间后才认为结束
            ESP_LOGI("audio_write_wav", "speech end");
            break;
        }
        else if (vad_state == AUDIO_VAD_SPEECH)
        {
            memcpy(pbuffer+index, tx_wav_buffer, DMA_BUFFER_SIZE);
        }
        else if (vad_state == AUDIO_VAD_SILENCE)
        {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        else return ESP_FAIL;

        index += DMA_BUFFER_SIZE;
    }
    // 有效载荷的长度
    *p_data_len = index;

    ESP_LOGI("audio_write_wav", "get end");
    #endif

    // 更改文件头中的文件大小字段
    put_le32(pbuffer + 4, *p_data_len - 8);
    put_le32(pbuffer + 40, *p_data_len - wav_head_len);

    return ESP_OK;
}

/* 小端序将 16 位整数写入 8 位的数组中 */
static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0x00FF);          /* 低 8 位写到第一个字节 */
    p[1] = (uint8_t)((v >> 8) & 0x00FF);   /* 高 8 位写到第二个字节 */
}

/* 小端序将 32 位整数写入 8 位的数组中 */
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0x000000FF);          /* 最低 8 位 */
    p[1] = (uint8_t)((v >> 8) & 0x000000FF);   /* 次低 8 位 */
    p[2] = (uint8_t)((v >> 16) & 0x000000FF);  /* 次高 8 位 */
    p[3] = (uint8_t)((v >> 24) & 0x000000FF);  /* 最高 8 位 */
}
#endif

// 离线断句函数。只支持 16 位音频，16000 采样率
#ifdef AUDIO_ENABLE_VAD
#include <math.h>
/* 下面所提到的“帧”指一个DMA缓冲区的数据；I2S协议中的“一帧”，即一个LRCLK的周期，用“一个采样点”代替
 *
 * pcm 指向一段 16 位、单声道、16 kHz 的 PCM 数据，每个采样点 2 字节，小端序，和 audio.c 中 I2S 接收缓冲区的布局一致。
 * len 是这段数据的字节数，通常是一帧的字节数 DMA_BUFFER_SIZE，也就是 960 个采样点、60 ms。
 * vad_state 是调用者维护的断句状态结构体，必须在外部初始化为
 *
 * 函数内部用静态变量保存底噪、连续语音帧数、连续静音帧数等状态，
 * 必须按时间顺序逐帧调用，不能跳帧，也不能用两路数据同时调用。
 *
 * 返回值只表示“当前这一DMA帧”的状态：
 *   AUDIO_VAD_SILENCE：静音帧，或者还处在确认语音开始的阶段；
 *   AUDIO_VAD_START：这一帧刚刚确认一句话开始；
 *   AUDIO_VAD_SPEECH：这句话还在继续；
 *   AUDIO_VAD_END：这一帧确认一句话结束。
 *
 * 函数不缓存整句音频。调用者如果要把一句话完整地保存下来，
 * 需要在外部维护一个环形缓冲区，并在收到 AUDIO_VAD_START 时把最近几帧一起取出。
 */
audio_vad_state_t audio_vad(const uint8_t *pcm, size_t len, audio_vad_t *vad_structure)
{
    /* 常量 */
    // 连续 2 帧超过起始阈值才确认一句话开始，2 帧 × 60 ms = 120 ms
    #define start_frames 2

    // 连续 30 帧低于结束阈值才确认一句话结束，30 帧 × 60 ms = 1.8s
    #define end_frames 30

    // 一句话最长 250 帧，250 帧 × 60 ms = 15 秒
    #define max_speech_frames 250

    // 识别为语音的起始阈值比底噪高 8 dB
    #define start_margin_db 8.0f

    // 识别为语音的结束阈值比底噪高 5 dB，比起始阈值低，形成迟滞，避免一句话被切碎
    #define end_margin_db 5.0f

    // 识别为语音的起始阈值的绝对下限，避免把很轻的底噪当成语音
    #define min_start_db -48.0f

    // 识别为语音的结束阈值的绝对下限
    #define min_end_db -51.0f

    // 底噪向下跟踪的系数，值越大跟得越快
    #define noise_down_alpha 0.25f

    // 底噪向上跟踪的系数，值越小跟得越慢，避免语音把底噪抬高
    #define noise_up_alpha 0.02f

    // 16 位有符号数的满量程，用来把采样值归一化到 -1 到 1
    #define full_scale 32768.0f   

    // 指针为空，或者长度不足两个采样点，无法计算，按静音处理
    if (pcm == NULL || len < FRAME_DATA_BYTES * 2)
    {
        return AUDIO_VAD_SILENCE;
    }

    // 这一帧的采样点个数
    size_t sample_count = len / FRAME_DATA_BYTES;

    /* 第一遍遍历：求这一帧所有采样点的和，用来算直流分量 */
    float sum = 0.0f;
    for (size_t i = 0; i < sample_count; i++)
    {
        // 小端序：低字节在前，把两个字节拼成 16 位有符号数
        int16_t sample = (int16_t)((uint16_t)pcm[i * 2] | ((uint16_t)pcm[i * 2 + 1] << 8));

        // 累加采样值 
        sum += (float)sample;
    }
    // 这一帧的直流分量
    float mean = sum / (float)sample_count;

    /* 第二遍遍历：求去掉直流分量之后的平方和 */
    float sum_sq = 0.0f;
    for (size_t i = 0; i < sample_count; i++)
    {
        // 用同样的方法取出 16 位有符号采样值
        int16_t sample = (int16_t)((uint16_t)pcm[i * 2] | ((uint16_t)pcm[i * 2 + 1] << 8));

        // 减去直流分量，得到交流分量
        float ac = (float)sample - mean;

        // 累加交流分量的平方
        sum_sq += ac * ac;
    }

    // 均方根，单位仍然是 16 位整数
    float rms = sqrtf(sum_sq / (float)sample_count);

    // 归一化后转成分贝，0 dBFS 表示满量程
    float frame_dbfs = 20.0f * log10f(rms / full_scale + 1e-9f);

    /* 根据上一帧底噪计算这一帧使用的起始阈值和结束阈值 */
    float start_db = fmaxf(vad_structure->noise_dbfs + start_margin_db, min_start_db);
    float end_db = fmaxf(vad_structure->noise_dbfs + end_margin_db, min_end_db);

    /* 如果还没进入语音状态 */
    if (!vad_structure->in_speech)
    {
        // 这一帧低于起始阈值，认为它属于底噪，更新底噪估计
        if (frame_dbfs < start_db)
        {
            // 低于当前底噪时跟得快，高于当前底噪时跟得慢
            float alpha = (frame_dbfs < vad_structure->noise_dbfs) ? noise_down_alpha : noise_up_alpha;

            // 一阶平滑，让底噪慢慢接近这一帧的电平
            vad_structure->noise_dbfs += alpha * (frame_dbfs - vad_structure->noise_dbfs);

            // 底噪限制在 -80 dBFS 到 -30 dBFS 之间，防止跑飞
            if (vad_structure->noise_dbfs < -80.0f)
            {
                vad_structure->noise_dbfs = -80.0f;
            }
            if (vad_structure->noise_dbfs > -30.0f)
            {
                vad_structure->noise_dbfs = -30.0f;
            }
        }

        // 这一帧高于起始阈值，累计连续语音帧数
        if (frame_dbfs > start_db)
        {
            /* 语音帧数加一 */
            vad_structure->speech_run++;

            /* 连续够 3 帧，确认一句话开始 */
            if (vad_structure->speech_run >= start_frames)
            {
                /* 进入语音状态 */
                vad_structure->in_speech = true;

                /* 清空静音计数 */
                vad_structure->silence_run = 0;

                // 这句话的长度从 0 开始计。因为 vad_structure->in_speech == false ，所以不会判定成说话间的停顿，从 0 开始计是对的
                vad_structure->speech_frames = 0;

                /* 告诉调用者这一帧是起点 */
                return AUDIO_VAD_START;
            }
        }
        else
        {
            /* 中间有一帧没到阈值，连续计数重新开始 */
            vad_structure->speech_run = 0;
        }

        /* 还在静音状态，或者还在确认阶段 */
        return AUDIO_VAD_SILENCE;
    }

    /* 已经处于一句话中间，这句话的长度加一 */
    vad_structure->speech_frames++;

    /* 这一帧低于结束阈值，累计连续静音帧数 */
    if (frame_dbfs < end_db)
    {
        /* 静音帧数加一 */
        vad_structure->silence_run++;
    }
    else
    {
        /* 这一帧还有声音，静音计数清零 */
        vad_structure->silence_run = 0;
    }

    /* 连续静音够 25 帧，也就是 500 ms，确认一句话结束 */
    if (vad_structure->silence_run >= end_frames)
    {
        /* 回到静音状态 */
        vad_structure->in_speech = false;

        /* 清空两个计数器，为下一句话做准备 */
        vad_structure->speech_run = 0;
        vad_structure->silence_run = 0;

        return AUDIO_VAD_END;
    }

    /* 超过最长句长，强制结束，防止调用者的缓冲区无限增长 */
    if (vad_structure->speech_frames >= max_speech_frames)
    {
        /* 回到静音状态 */
        vad_structure->in_speech = false;

        /* 清空计数器 */
        vad_structure->speech_run = 0;
        vad_structure->silence_run = 0;

        return AUDIO_VAD_END;
    }

    // 其余情况视为静音
    return AUDIO_VAD_SPEECH;
}
#endif

// 是否正在播放？是的话要关闭麦克风输入
bool audio_is_playing()
{
    return esp_timer_is_active(playing_timer_handler);
    // return false;
}

void playing_timer_callback(void* arg)
{
}
