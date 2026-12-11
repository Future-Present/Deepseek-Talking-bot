#include "esp_log.h"
#include "esp_err.h"

#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "UART.h"
#include "audio.h"
#include "internet.h"

#define INTERNET_ASR_URL "https://api.deepseek.com/v1/tools/asr"
#define INTERNET_CHAT_URL "https://api.deepseek.com/chat/completions"
#define INTERNET_TTS_URL "https://api.deepseek.com/v1/tools/tts"
// 请填写自己的 deepseek api
#define INTERNET_API_KEY "sk-xxxx"

/* ASR 正文需要使用 */
/* multipart 的分界字符串。它出现在三处：
 *   1. Content-Type 头里写成 boundary=----esp32s3boundary
 *   2. 正文里每一段前面写成 ----esp32s3boundary（比头里多两个连字符）
 *   3. 正文最后一行写成 ----esp32s3boundary--（再多两个连字符）
 */
#define INTERNET_BOUNDARY "----espBoundary7M4YWxTu0g"
/* multipart 请求数据前导段：分界行、两个头字段、一个空行。
 * 每行末尾都是回车符加换行符（\r\n），不是单独一个换行符（\n）。
 * \" 是转义字符，表示一个双引号。
 */
#define INTERNET_MULTIPART_PRE                     \
    "--" INTERNET_BOUNDARY "\r\n"                  \
    "Content-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n" \
    "Content-Type: audio/wav\r\n"                  \
    "\r\n"
/* multipart 请求数据结尾段：一个回车换行、结束分界行、一个回车换行 */
#define INTERNET_MULTIPART_EPI "\r\n--" INTERNET_BOUNDARY "--\r\n"

/* ASR 事件位定义 */
// 第 0 位表示"语音识别接收数据完成，通知 USB"
#define BIT_ASR_READY_TO_USB  (1U << 0)
// 第 1 位表示"USB 任务已完成对语音识别接收数据的处理"
#define BIT_ASR_USB_FINISH   (1U << 1)
// 第 2 位表示"语音识别接收数据完成，通知解析"
#define BIT_ASR_READY_TO_PARSE   (1U << 2)
// 第 3 位表示"JSON 解析任务已完成对语音识别接收数据的处理"
#define BIT_ASR_PARSE_FINISH   (1U << 3)
// 第 4 位表示"语音识别接收数据完成，通知 chat"
#define BIT_ASR_READY_TO_CHAT   (1U << 4)

/* CHAT 事件位定义 */
// 第 0 位表示"对话接收数据完成，通知 USB"
#define BIT_CHAT_READY_TO_USB  (1U << 0)
// 第 1 位表示"USB 任务已完成对对话接收数据的处理"
#define BIT_CHAT_USB_FINISH   (1U << 1)
// 第 2 位表示"对话接收数据完成，通知解析"
#define BIT_CHAT_READY_TO_PARSE   (1U << 2)
// 第 3 位表示"JSON 解析任务已完成对对话接收数据的处理"
#define BIT_CHAT_PARSE_FINISH   (1U << 3)
// 第 4 位表示"对话接收数据完成，通知 tts"
#define BIT_CHAT_READY_TO_TTS   (1U << 4)

/* TTS 事件位定义 */
// 第 0 位表示"对话接收数据完成，通知 USB"
#define BIT_TTS_READY_TO_USB  (1U << 0)
// 第 1 位表示"USB 任务已完成对对话接收数据的处理"
#define BIT_TTS_USB_FINISH   (1U << 1)
// 第 2 位表示"对话接收数据完成，通知 MAX98357 播放"
#define BIT_TTS_READY_TO_MAX98357   (1U << 2)
// 第 3 位表示"MAX98357 已完成对对话接收数据的处理"
#define BIT_TTS_MAX98357_FINISH   (1U << 3)

// 存放音频文件的缓冲区，用于发送
uint8_t* wav_buf = NULL;

// 对话记录文件的路径
#define IT_CHAT_FILE_PATH "/storage/chat.txt"

/* 保护对话记录文件的互斥量。
 * 会有多个任务访问同一个文件，不可使用全局的文件指针，而是使用互斥量保证同一时间内只有一个任务访问文件。任务自行创建文件指针
 * 所以每个任务都用 chat_file_open 打开自己的文件，用完调用 chat_file_close 关闭
 */
static SemaphoreHandle_t chat_file_mutex = NULL;
/* 打开对话记录文件。
 * 返回非空指针时，互斥量已经被本函数取得，调用者用完必须调用 chat_file_close。
 * 返回空指针时，互斥量已经释放（或者根本没有创建），调用者不需要再做任何清理。
 */
static FILE* chat_file_open(const char* mode)
{
    // 互斥量还没有创建，说明 internet_http_init 没有执行成功
    if (chat_file_mutex == NULL)
    {
        return NULL;
    }
    // 最多等 5 秒，避免某个任务异常时把其它任务永久卡死
    if (xSemaphoreTake(chat_file_mutex, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return NULL;
    }
    // 打开文件。mode 为 "w+" 时清空内容，为 "a+" 时在文件末尾追加
    FILE* fp = fopen(IT_CHAT_FILE_PATH, mode);
    if (fp == NULL)
    {
        // 打开失败，把互斥量还回去，否则其它任务再也拿不到
        xSemaphoreGive(chat_file_mutex);
    }
    return fp;
}

/* 关闭对话记录文件，并释放互斥量。fp 必须是 chat_file_open 返回的非空指针。绝对不能连续调用 fclose 关闭同一个文件 */
static void chat_file_close(FILE** fp)
{
    if (*fp == NULL) return;
    fclose(*fp);
    *fp = NULL;
    // 整个访问过程结束，释放互斥量
    xSemaphoreGive(chat_file_mutex);
}

// 响应结构体。有多个响应，各自的缓冲区、长度、HTTP客户端配置和句柄、标志位等等要进行区分
typedef struct {
    // 响应类型
    response_type_t response_type;

    // 指向响应正文的缓冲区，在请求发送与响应接收函数中才分配
    uint8_t* response_buf;
    // 响应正文的长度
    size_t response_len;

    // 事件组
    EventGroupHandle_t event_group_handler;

    esp_http_client_config_t http_client_config;
    esp_http_client_handle_t http_client_handler;
} response_struct;
response_struct asr_response;
response_struct chat_response;
response_struct tts_response;

// 声明回调函数
static esp_err_t internet_http_event(esp_http_client_event_t* evt);

// 初始化
esp_err_t internet_http_init(response_type_t response_type)
{
    /* 0. 响应结构体、文件初始化 */
    response_struct* p_response_structure = NULL;
    // 根据响应类型选择相应的结构体
    switch (response_type)
    {
        case RESPONSE_ASR:
            p_response_structure = &asr_response;
            break;
        case RESPONSE_CHAT:
            p_response_structure = &chat_response;
            break;
        case RESPONSE_TTS:
            p_response_structure = &tts_response;
            break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return ESP_FAIL;
    }    
    p_response_structure->response_type = response_type;
    p_response_structure->response_buf = NULL;
    p_response_structure->response_len = 0;

    // 创建事件组
    p_response_structure->event_group_handler = xEventGroupCreate();
    if (p_response_structure->event_group_handler == NULL)
    {
        ESP_LOGE("internet", "create event group failed");
        return ESP_FAIL;
    }

    // 创建保护对话记录文件的互斥量，只创建一次
    if (chat_file_mutex == NULL)
    {
        chat_file_mutex = xSemaphoreCreateMutex();
        if (chat_file_mutex == NULL)
        {
            ESP_LOGE("internet", "create chat file mutex failed");
            return ESP_FAIL;
        }
    }

    // 创建文件或打开文件并清空内容
    FILE* chat_fp = chat_file_open("w+");
    if (chat_fp == NULL)
    {
        ESP_LOGE("internet", "create or open file failed");
        return ESP_FAIL;
    }
    // 暂时关闭文件，同时释放互斥量
    chat_file_close(&chat_fp);

    /* 1. 根据 HTTP 通用的参数创建 HTTP 客户端句柄 */
    // 先任意给一个初始 URL
    p_response_structure->http_client_config.url = INTERNET_CHAT_URL;
    // 显式指定请求方式为 POST
    p_response_structure->http_client_config.method = HTTP_METHOD_POST;
    // 用内置根证书校验服务器
    p_response_structure->http_client_config.crt_bundle_attach = esp_crt_bundle_attach;
    // 单次读写的超时时间，30 秒
    p_response_structure->http_client_config.timeout_ms = 30000;
    // 设置响应头和响应数据的缓冲区 4 KB
    p_response_structure->http_client_config.buffer_size = 4096;
    // 设置请求行与请求头的缓冲区 2 KB
    p_response_structure->http_client_config.buffer_size_tx = 2048;
    // 注册事件回调函数
    p_response_structure->http_client_config.event_handler = internet_http_event;
    // 传入事件回调函数的用户数据，存储响应类型
    p_response_structure->http_client_config.user_data = &(p_response_structure->response_type);
    // 打开长连接功能
    p_response_structure->http_client_config.keep_alive_enable = true;

    p_response_structure->http_client_handler = esp_http_client_init(&(p_response_structure->http_client_config));
    if (p_response_structure->http_client_handler == NULL)
    {
        ESP_LOGE("internet", "创建 HTTP 客户端失败");
        return ESP_FAIL;
    }

    /* 2. 设置通用的请求头 */
    // 带上客户端标识，部分站点缺这个会拒绝
    esp_http_client_set_header(p_response_structure->http_client_handler, "User-Agent", "ESP32S3-IDF/1.0");    
    // 设置鉴权头 Authorization
    char auth[75];
    snprintf(auth, sizeof(auth), "Bearer %s", INTERNET_API_KEY);
    esp_http_client_set_header(p_response_structure->http_client_handler, "Authorization", auth);

    ESP_LOGI("HTTP", "HTTP init done");
    return ESP_OK;
}

/* 阻塞等待语音，发送音频数据到服务器，同时接收响应，完成后关闭连接。要在任务中调用
 * response_buf 存放语音识别响应正文，数据可能很大
 * response_len 存放语音识别响应正文的字节数
*/
const uint8_t* internet_response_get_pdata(response_type_t response_type);
uint32_t internet_response_get_len(response_type_t response_type);
esp_err_t internet_send_recv_last(response_type_t response_type);

// 以下三个函数在任务中使用
esp_err_t internet_send_recv_asr()
{
    /* 获取音频数据。144044 = 960 * 150 + 44 即 150 个 DMA_BUFFER_SIZE + 44 字节 WAV 头，一个 DMA_BUFFER 60ms*/
    #define wav_max_size 144044
    uint32_t wav_real_size = 0;
    wav_buf = (uint8_t*)heap_caps_malloc(wav_max_size, MALLOC_CAP_SPIRAM);
    if (wav_buf == NULL)
    {
        ESP_LOGE("it_asr", "wav malloc failed");
        return ESP_FAIL;
    }
    else
    {
        ESP_LOGI("it_asr", "wav malloc succeeded");
        esp_err_t ret = audio_write_wav(wav_buf, wav_max_size, &wav_real_size);
        if (ret != ESP_OK)
        {
            ESP_LOGE("it_asr", "audio_write_wav failed");
            heap_caps_free(wav_buf);
            // 指针置空，防止后面的代码把已经释放的内存再释放一次
            wav_buf = NULL;
            return ESP_FAIL;
        }
        else
        {
            ESP_LOGI("it_asr", "audio_write_wav succeeded, wav_real_size = %d, all_size = %d", wav_real_size, strlen(INTERNET_MULTIPART_PRE) + wav_real_size + strlen(INTERNET_MULTIPART_EPI));
        }
    }

    // 设置 URL
    esp_http_client_set_url(asr_response.http_client_handler, INTERNET_ASR_URL);

    // 设置正文类型的请求头
    esp_http_client_set_header(asr_response.http_client_handler, "Content-Type", "multipart/form-data; boundary=" INTERNET_BOUNDARY);

    /* 3. 打开连接，发送请求行和请求头 */
    esp_http_client_open(asr_response.http_client_handler, strlen(INTERNET_MULTIPART_PRE) + wav_real_size + strlen(INTERNET_MULTIPART_EPI));

    /* 4 .写数据 */
    // 发送前导段
    int n = esp_http_client_write(asr_response.http_client_handler, INTERNET_MULTIPART_PRE, strlen(INTERNET_MULTIPART_PRE));
    if (n != strlen(INTERNET_MULTIPART_PRE))
    {
        ESP_LOGE("it_asr", "write PRE %d failed", n);
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }
    // 分多次发送音频数据，每次发送 k 个字节
    uint16_t k = 4096;
    uint16_t counts = wav_real_size / k;
    if (counts > 0)
    {
        for (uint16_t i = 0; i < counts; i++)
        {
            int n = esp_http_client_write(asr_response.http_client_handler, (const char*)wav_buf + i * k, k);
            // 任何一块写失败都要中止
            if (n != k) {
                ESP_LOGE("it_asr", "write chunk %d failed", i);
                internet_send_recv_last(RESPONSE_ASR);
                return ESP_FAIL;
            }
        }
    }
    // 发送剩余的不足 k KB 的数据
    uint16_t remain = wav_real_size % k;
    if (remain > 0)
    {
        int n = esp_http_client_write(asr_response.http_client_handler, (const char*)wav_buf + counts * k, remain);
        if (n != remain)
        {
            ESP_LOGE("it_asr", "write remain %d failed", n);
            internet_send_recv_last(RESPONSE_ASR);
            return ESP_FAIL;
        }
    }
    // 发送结尾段
    n = esp_http_client_write(asr_response.http_client_handler, INTERNET_MULTIPART_EPI, strlen(INTERNET_MULTIPART_EPI));
    if (n != strlen(INTERNET_MULTIPART_EPI))
    {
        ESP_LOGE("it_asr", "write EPI %d failed", n);
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }

    /* 5. 等待接收并解析响应头 */
    int content_len = esp_http_client_fetch_headers(asr_response.http_client_handler);
    if (content_len < 0)
    {
        ESP_LOGE("it_asr", "esp_http_client_fetch_headers failed");
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }
    else if (content_len == 0)
    {
        ESP_LOGE("it_asr", "esp_http_client_fetch_headers get 0");
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }
    else
    {
        ESP_LOGI("it_asr", "esp_http_client_fetch_headers succeeded, content_len = %d", content_len);
    }

    // 为语音识别响应正文分配缓冲区
    asr_response.response_buf = heap_caps_malloc(content_len, MALLOC_CAP_SPIRAM);
    if (asr_response.response_buf == NULL)
    {
        ESP_LOGE("it_asr", "Failed to allocate memory for response buffer");
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }
    // 记录语音识别响应正文的字节数
    asr_response.response_len = content_len;
    
    /* 6. 读取正文 */
    int len = esp_http_client_read_response(asr_response.http_client_handler, (char*)(asr_response.response_buf), content_len);
    if (len != content_len)
    {
        ESP_LOGE("it_asr", "Failed to read complete response");
        internet_send_recv_last(RESPONSE_ASR);
        return ESP_FAIL;
    }

    // 生产者置位“接收完语音识别响应正文”事件，等待其它任务处理
    // 通知对话任务 send_recv_chat 不能在这里通知。要等到解析完成之后再通知！
    xEventGroupSync(asr_response.event_group_handler,
                    BIT_ASR_READY_TO_USB | BIT_ASR_READY_TO_PARSE,
                    BIT_ASR_PARSE_FINISH,
                    pdMS_TO_TICKS(20000));

    // 收尾工作：释放缓冲区，关闭连接
    internet_send_recv_last(RESPONSE_ASR);
    ESP_LOGI("it_asr", "quit");
    return ESP_OK;    
}

esp_err_t internet_send_recv_chat()
{    
    // 等待语音识别完成。注意是 asr_response 不是 chat_response
    xEventGroupWaitBits(asr_response.event_group_handler, BIT_ASR_READY_TO_CHAT, pdTRUE, pdTRUE, portMAX_DELAY);

    // 设置 URL
    esp_http_client_set_url(chat_response.http_client_handler, INTERNET_CHAT_URL);

    // 设置正文类型的请求头
    esp_http_client_set_header(chat_response.http_client_handler, "Content-Type", "application/json");

    // 打开连接，发送请求行和请求头。使用分块传输
    esp_http_client_open(chat_response.http_client_handler, -1);

    /* 发送数据 */
    char* buf = NULL;
    /* 第一个块：发送对话记录前面的JSON部分 */
    // 块正文内容。中文会被转为3字节存储的UTF-8编码。
    #define IT_CHAT_JSON_PRE "{\"model\":\"deepseek-flash\",\"messages\":[{\"role\":\"system\",\"content\":\"你是一个语音助手,用于ESP32,回答要简短\"},"
    // 块长度
    int IT_CHAT_JSON_PRE_len = strlen(IT_CHAT_JSON_PRE);
    // 分配存储整个块的缓冲区
    uint32_t buf_max_size = IT_CHAT_JSON_PRE_len*2+48;
    buf = (char*)heap_caps_calloc(buf_max_size, sizeof(char), MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        return ESP_FAIL;
    }
    // 将所有数据写入到缓冲区
    snprintf(buf, buf_max_size, "%x\r\n"IT_CHAT_JSON_PRE"\r\n", IT_CHAT_JSON_PRE_len);
    // 发送。缓冲区里除了块正文，还有分块头 "%x\r\n" 和正文后面的回车换行符，
    // 分块传输要求这三部分一起发出去，所以第二个参数传 buf，长度按 strlen(buf) 计算
    int frame_len = (int)strlen(buf);
    int n = esp_http_client_write(chat_response.http_client_handler, buf, frame_len);
    if (n != frame_len)
    {
        ESP_LOGE("it_chat", "write PRE %d failed", n);
        heap_caps_free(buf);buf = NULL;
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    heap_caps_free(buf);
    buf = NULL;

    /* 中间块：对话记录 */
    // 打开文件，追加模式，可读。打开成功时同时取得互斥量
    FILE* chat_fp = chat_file_open("a+");
    if (chat_fp == NULL)
    {
        ESP_LOGE("it_chat", "open file failed");
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }

    // 允许发送的历史对话最大条数 k。一条记录对应 /storage/chat.txt 里的一行
    #define IT_CHAT_HISTORY_MSG_MAX 6
    /* k 至少要等于 1，否则下面找不出要发送的行，会把整个文件都发出去 */
    #if (IT_CHAT_HISTORY_MSG_MAX < 1)
        #error "IT_CHAT_HISTORY_MSG_MAX 至少要等于 1"
    #endif
    /* chat.txt 里 user 那一行的行首文字 */
    #define IT_CHAT_FILE_USER_PRE  "user: "
    /* chat.txt 里 assistant 那一行的行首文字 */
    #define IT_CHAT_FILE_ASSIS_PRE "assistant: "
    /* 拼 JSON 时，一条 user 消息的开头部分 */
    #define IT_CHAT_JSON_USER_PRE  "{\"role\": \"user\", \"content\": \""
    /* 拼 JSON 时，一条 assistant 消息的开头部分 */
    #define IT_CHAT_JSON_ASSIS_PRE "{\"role\": \"assistant\", \"content\": \""
    /* 拼 JSON 时，一条消息的结尾部分。最后一个字符是逗号，用来分隔前后两条消息；
     * 最后一条消息要把这个逗号去掉，因为 JSON 数组的最后一个元素后面不能带逗号 */
    #define IT_CHAT_JSON_MSG_END   "\"},"
    /* 从文件尾部向前搜索时，每一次读入的字节数 */
    #define IT_CHAT_SCAN_BLOCK     256
    /* 缓冲区开头先空出来的字节数，留给后面回填的分块头（十六进制的正文长度行） */
    #define IT_CHAT_HEX_RESERVE    8

    // 文件的总字节数
    long file_size = 0;
    // 要发送的这一段历史记录在文件里的起始偏移量，单位是字节，0 表示文件开头
    long region_start = 0;
    // 这一段历史记录的字节数
    long region_size = 0;
    // 暂存这一段历史记录的缓冲区，末尾多留 1 个字节放字符串结束符
    char* hist_buf = NULL;
    // 这一段历史记录在内存里的结束位置，指向最后一个字节的下一个位置
    char* hist_end = NULL;
    // 需要保留的行数：一条记录占一行，最多保留 k 行
    int line_keep = IT_CHAT_HISTORY_MSG_MAX;
    // 已经从文件尾部向前越过的行尾数量
    int line_passed = 0;
    // 当前扫描块的结束位置，不包含这个位置的字节
    long scan_end = 0;
    // 每一次从文件里读入的字节数组，放在栈上，占用 256 字节
    uint8_t scan_block[IT_CHAT_SCAN_BLOCK];
    // 指向当前处理的那一行的第一个字节
    char* line_pos = NULL;
    // 缓冲区里已经写入的字节数
    uint32_t mid_offset = 0;
    // 这一段消息拼成的 JSON 正文的字节数
    uint32_t payload_len = 0;
    // 分块头的字节数
    int mid_hex_len = 0;
    // 已经处理的消息条数
    uint32_t msg_count = 0;
    // 一条消息结尾固定部分的字节数
    uint32_t json_end_len = strlen(IT_CHAT_JSON_MSG_END);
    // 分块头先写进这个临时数组，再拷贝到缓冲区开头，12 个字节够放 8 位十六进制数、两个回车换行符和结束符
    char hex_header[12];

    /* 一、把读写位置移回文件开头，再量出文件的总字节数 */
    // fseek 的第三个参数 SEEK_SET 表示以文件开头为基准，第二个参数 0 表示偏移 0 字节
    if (fseek(chat_fp, 0, SEEK_SET) != 0)
    {
        ESP_LOGE("it_chat", "seek to file begin failed");
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // SEEK_END 表示以文件末尾为基准，偏移 0 字节就停在文件末尾
    if (fseek(chat_fp, 0, SEEK_END) != 0)
    {
        ESP_LOGE("it_chat", "seek to file end failed");
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // ftell 返回当前读写位置相对于文件开头的字节数，此时它就是文件的总字节数
    file_size = ftell(chat_fp);
    // 文件为空或者 ftell 失败时，没有提问可以发送，直接报错
    if (file_size <= 0)
    {
        ESP_LOGE("it_chat", "file size is %ld, nothing to send", file_size);
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }

    /* 二、从文件尾部向前数，找出最后 k 行的起始偏移量
     * 只保留最近的 k 行，也就是最近的 k 条记录；文件不足 k 行时，就从文件开头发送。
     * 这里不检查 user 和 assistant 是否成对，每一行按自己的行首决定角色。
     */
    // 扫描块的结束位置先设在文件末尾
    scan_end = file_size;
    // 还没越过足够的行尾，并且文件还没扫描到开头，就继续向前扫描
    while (scan_end > 0 && line_passed < line_keep)
    {
        // 这一块的起始位置。最前面一块可能不足 256 字节，所以要判断是否小于 0
        long scan_start = scan_end - IT_CHAT_SCAN_BLOCK;
        if (scan_start < 0)
        {
            scan_start = 0;
        }
        // 把读写位置定位到这一块的开头
        if (fseek(chat_fp, scan_start, SEEK_SET) != 0)
        {
            ESP_LOGE("it_chat", "seek to %ld failed", scan_start);
            chat_file_close(&chat_fp);
            internet_send_recv_last(RESPONSE_CHAT);
            return ESP_FAIL;
        }
        // 读出这一块。第一个参数是每个元素的字节数，第二个参数是元素个数，这里按字节读
        size_t scan_read = fread(scan_block, 1, scan_end - scan_start, chat_fp);
        if (scan_read != (size_t)(scan_end - scan_start))
        {
            ESP_LOGE("it_chat", "read block failed, %u bytes", (unsigned)scan_read);
            chat_file_close(&chat_fp);
            internet_send_recv_last(RESPONSE_CHAT);
            return ESP_FAIL;
        }
        // 从这一块的最后一个字节开始，向前逐个字节检查
        for (long i = (long)scan_read - 1; i >= 0; i--)
        {
            // 不是换行符的字节直接跳过
            if (scan_block[i] != '\n')
            {
                continue;
            }
            // 文件最后一个字节如果是换行符，它只是最后一条记录的结束符，
            // 它后面没有新的记录，不能算作越过了一行
            if (scan_start + i == file_size - 1)
            {
                continue;
            }
            // 越过了一个行尾
            line_passed++;
            // 越过的行数够了，这一行后面的第一个字节就是最早要发送的那一行的开头
            if (line_passed >= line_keep)
            {
                region_start = scan_start + i + 1;
                break;
            }
        }
        // 这一块检查完了，继续向前读上一块
        scan_end = scan_start;
    }
    // 这一段历史记录的字节数
    region_size = file_size - region_start;
    ESP_LOGI("it_chat", "file_size = %ld, region_start = %ld, region_size = %ld", file_size, region_start, region_size);

    /* 三、把这一段历史记录整体读入内存 */
    // 分配缓冲区，末尾多留 1 个字节放字符串结束符 '\0'
    hist_buf = (char*)heap_caps_calloc(region_size + 1, sizeof(char), MALLOC_CAP_SPIRAM);
    if (hist_buf == NULL)
    {
        ESP_LOGE("it_chat", "hist_buf malloc %ld bytes failed", region_size + 1);
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // 把读写位置定位到这一段的开头
    if (fseek(chat_fp, region_start, SEEK_SET) != 0)
    {
        ESP_LOGE("it_chat", "seek to region start failed");
        heap_caps_free(hist_buf);
        hist_buf = NULL;
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // 把这一段全部读进缓冲区
    size_t hist_read = fread(hist_buf, 1, region_size, chat_fp);
    if (hist_read != (size_t)region_size)
    {
        ESP_LOGE("it_chat", "read history failed, %u bytes", (unsigned)hist_read);
        heap_caps_free(hist_buf);
        hist_buf = NULL;
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // 文件读完了，关闭文件并释放互斥量。函数开头打开的文件必须在这里关闭，
    // 而且只能关闭一次：后面的 internet_send_recv_last 不会再关闭任何文件
    chat_file_close(&chat_fp);
    // 这一段在内存里的结束位置
    hist_end = hist_buf + region_size;

    /* 四、分配存储整个块的缓冲区
     * 缓冲区大小的上界：文件里每个字节转成 JSON 之后最多变成 2 个字节（双引号和反斜杠要转义），
     * 每一条消息最多再多出「开头部分 + 结尾部分」的固定字节，再加上分块头、分块尾和字符串结束符。
     * 段内的行数不会超过 line_keep，所以按 line_keep 计算每行的固定开销。
     */
    buf_max_size = region_size * 2 + line_keep * (strlen(IT_CHAT_JSON_ASSIS_PRE) + json_end_len) + 16;
    // 分配缓冲区，第一个参数是元素个数
    buf = (char*)heap_caps_calloc(buf_max_size, sizeof(char), MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        ESP_LOGE("it_chat", "chat block buf malloc %u bytes failed", (unsigned)buf_max_size);
        heap_caps_free(hist_buf);
        hist_buf = NULL;
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }

    /* 五、逐行把记录拼成 JSON 消息，写进缓冲区。缓冲区开头先空出 8 个字节，最后再回填分块头 */
    // 已写入的字节数从预留的 8 个字节之后开始算
    mid_offset = IT_CHAT_HEX_RESERVE;
    // 从段头开始处理
    line_pos = hist_buf;
    // 一直处理到段尾
    while (line_pos < hist_end)
    {
        // 在本行里找换行符，找不到说明本行是文件的最后一行，它后面没有换行符
        char* newline = memchr(line_pos, '\n', hist_end - line_pos);
        // 本行的结束位置：找到换行符就是它的位置，没找到就是段尾
        char* line_end = (newline != NULL) ? newline : hist_end;
        // 本行的字节数
        long line_len = line_end - line_pos;
        // 行尾的换行符 '\n' 上面已经用来切行了，剩下的字节里还可能有一个回车符 '\r'：
        // "文字\r\n"和"文字\n"，两种写法都要能处理；
        // 只有行尾确实是 '\r' 时才减掉这 1 个字节，正文不会被多切一个字符
        if (line_len > 0 && line_pos[line_len - 1] == '\r')
        {
            line_len--;
        }
        // 下一行的起始位置
        char* next_line = (newline != NULL) ? newline + 1 : hist_end;
        // 空行既没有角色也没有正文，跳过
        if (line_len <= 0)
        {
            line_pos = next_line;
            continue;
        }
        // 这一行是不是 user。先假定不是，再看行首
        bool is_user = false;
        // 行首文字占的字节数
        uint32_t file_pre_len = 0;
        // 行首是 "user: " 时，正文从这 6 个字节后面开始
        if ((long)strlen(IT_CHAT_FILE_USER_PRE) <= line_len && strncmp(line_pos, IT_CHAT_FILE_USER_PRE, strlen(IT_CHAT_FILE_USER_PRE)) == 0)
        {
            is_user = true;
            file_pre_len = strlen(IT_CHAT_FILE_USER_PRE);
        }
        // 行首是 "assistant: " 时，正文从这 11 个字节后面开始
        else if ((long)strlen(IT_CHAT_FILE_ASSIS_PRE) <= line_len && strncmp(line_pos, IT_CHAT_FILE_ASSIS_PRE, strlen(IT_CHAT_FILE_ASSIS_PRE)) == 0)
        {
            is_user = false;
            file_pre_len = strlen(IT_CHAT_FILE_ASSIS_PRE);
        }
        // 两种行首都不是，说明这一行不是对话记录，跳过
        else
        {
            ESP_LOGW("it_chat", "unknown line in chat.txt, skipped");
            line_pos = next_line;
            continue;
        }
        // 正文的起始位置：行首加上行首文字的字节数
        const char* msg_text = line_pos + file_pre_len;
        // 正文的字节数：本行的字节数减去行首文字的字节数
        long msg_text_len = line_len - (long)file_pre_len;
        // 这条消息在 JSON 里的开头部分
        const char* json_pre = is_user ? IT_CHAT_JSON_USER_PRE : IT_CHAT_JSON_ASSIS_PRE;
        // 开头部分的字节数
        uint32_t json_pre_len = strlen(json_pre);
        // 写这条消息的开头部分
        memcpy(buf + mid_offset, json_pre, json_pre_len);
        mid_offset += json_pre_len;
        // 逐字节写正文，同时处理需要在 JSON 里转义的字节
        for (long j = 0; j < msg_text_len; j++)
        {
            // 取出一个字节。用 unsigned char 存放，避免汉字的高位字节被当成负数
            unsigned char c = (unsigned char)msg_text[j];
            // 双引号和反斜杠在 JSON 字符串里必须写成反斜杠加原字符
            if (c == '"' || c == '\\')
            {
                buf[mid_offset] = '\\';
                mid_offset++;
                buf[mid_offset] = (char)c;
                mid_offset++;
            }
            // 其它字节原样写入。UTF-8 汉字的三个字节逐个写入，不需要额外处理
            else
            {
                buf[mid_offset] = (char)c;
                mid_offset++;
            }
        }
        // 写这条消息的结尾部分，最后一个字符是逗号
        memcpy(buf + mid_offset, IT_CHAT_JSON_MSG_END, json_end_len);
        mid_offset += json_end_len;
        // 消息条数加一
        msg_count++;
        // 换到下一行
        line_pos = next_line;
    }
    // 一条消息也没有，说明文件里没有对话记录，拼出来的 JSON 不合法，直接报错
    if (msg_count == 0)
    {
        ESP_LOGE("it_chat", "no chat record in file");
        heap_caps_free(hist_buf);
        hist_buf = NULL;
        heap_caps_free(buf);
        buf = NULL;
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // 最后一条消息后面不能带逗号，把最后写入的那个逗号退回去
    mid_offset--;
    // 正文的字节数
    payload_len = mid_offset - IT_CHAT_HEX_RESERVE;
    // 正文后面补一个回车换行符，表示这一块的内容到此结束
    buf[mid_offset] = '\r';
    mid_offset++;
    buf[mid_offset] = '\n';
    mid_offset++;
    // 把分块头写进临时数组：%x 把正文的字节数打印成十六进制，后面跟回车换行符
    mid_hex_len = snprintf(hex_header, sizeof(hex_header), "%x\r\n", (unsigned)payload_len);
    // 把正文整体向后挪 mid_hex_len 个字节，给分块头腾出位置。memmove 允许源和目的重叠
    memmove(buf + mid_hex_len, buf + IT_CHAT_HEX_RESERVE, payload_len + 2);
    // 分块头写到缓冲区的开头
    memcpy(buf, hex_header, mid_hex_len);
    // 本块的字节数 = 分块头 + 正文 + 正文后面的回车换行符
    uint32_t mid_chunk_len = mid_hex_len + payload_len + 2;
    // 调试时可以打开下面这一行，把整块内容打印到日志里检查拼出来的 JSON 是否正确
    // ESP_LOGI("it_chat", "chat block: %s", buf);

    /* 六、发送 */
    // esp_http_client_write 返回实际写入的字节数，和本块的字节数不一致就说明发送失败
    int mid_written = esp_http_client_write(chat_response.http_client_handler, buf, mid_chunk_len);
    if (mid_written != (int)mid_chunk_len)
    {
        ESP_LOGE("it_chat", "write history %d of %u failed", mid_written, (unsigned)mid_chunk_len);
        heap_caps_free(hist_buf);
        hist_buf = NULL;
        heap_caps_free(buf);
        buf = NULL;
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    // 释放暂存历史记录的缓冲区，后面的代码不需要它了
    heap_caps_free(hist_buf);
    hist_buf = NULL;
    ESP_LOGI("it_chat", "history sent, messages = %u, block bytes = %u", (unsigned)msg_count, (unsigned)mid_chunk_len);

    heap_caps_free(buf);
    buf = NULL;

    /* 最后一个块：发送对话记录后面的JSON部分 */
    // 块正文内容
    #define IT_CHAT_JSON_EPI "],\"thinking\":{\"type\":\"disabled\"},\"tools\":[{\"type\": \"deepseek_web_search\"}],\"stream\": false,\"max_tokens\": 1024}"
    // 块长度
    int IT_CHAT_JSON_EPI_len = strlen(IT_CHAT_JSON_EPI);
    // 分配存储整个块的缓冲区
    buf_max_size = IT_CHAT_JSON_EPI_len*2+48;
    buf = (char*)heap_caps_calloc(buf_max_size, sizeof(char), MALLOC_CAP_SPIRAM);    
    if (buf == NULL)
    {
        return ESP_FAIL;
    }
    // 将所有数据写入到缓冲区，包括结束块
    snprintf(buf, buf_max_size, "%x\r\n"IT_CHAT_JSON_EPI"\r\n0\r\n\r\n", IT_CHAT_JSON_EPI_len);
    // 发送。缓冲区里除了块正文，还有分块头、正文后面的回车换行符和结束块 "0\r\n\r\n"，
    // 分块传输要求这些内容按顺序发出去，所以第二个参数传 buf，长度按 strlen(buf) 计算
    frame_len = (int)strlen(buf);
    n = esp_http_client_write(chat_response.http_client_handler, buf, frame_len);
    if (n != frame_len)
    {
        ESP_LOGE("it_chat", "write EPI %d failed", n);
        heap_caps_free(buf);buf = NULL;
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    heap_caps_free(buf);
    buf = NULL;

    /* 等待接收并解析响应头 */
    int content_len = esp_http_client_fetch_headers(chat_response.http_client_handler);
    if (content_len < 0)
    {
        ESP_LOGE("it_chat", "esp_http_client_fetch_headers failed");
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }
    else
    {
        ESP_LOGI("it_chat", "esp_http_client_fetch_headers succeeded, content_len = %d", content_len);
    }

    // 为对话响应正文分配缓冲区
    chat_response.response_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (chat_response.response_buf == NULL)
    {
        ESP_LOGE("it_chat", "Failed to allocate memory for response buffer");
        internet_send_recv_last(RESPONSE_CHAT);
        return ESP_FAIL;
    }

    /* 读取正文。
     * esp_http_client_read 每次最多读 1024 字节，实际返回的字节数可能少于 1024，
     * 所以要在每次读之前先确认剩余容量，读完再累加长度，返回 0 表示正文已经读完。。
     */
    size_t response_capacity = 4096;
    chat_response.response_len = 0;
    while (1)
    {
        // 剩余容量不够再读 1024 字节时扩容，末尾多留 1 个字节给字符串结束符
        if (chat_response.response_len + 1024 + 1 > response_capacity)
        {
            size_t new_capacity = response_capacity + 4096;
            uint8_t* new_buf = heap_caps_realloc(chat_response.response_buf, new_capacity, MALLOC_CAP_SPIRAM);
            if (new_buf == NULL)
            {
                ESP_LOGE("it_chat", "Failed to reallocate memory for response buffer");
                internet_send_recv_last(RESPONSE_CHAT);
                return ESP_FAIL;
            }
            chat_response.response_buf = new_buf;
            response_capacity = new_capacity;
        }
        // 从正文已经读到的位置继续写
        int read_return = esp_http_client_read(chat_response.http_client_handler,
                                               (char*)chat_response.response_buf + chat_response.response_len,
                                               1024);
        // 负数表示读出错
        if (read_return < 0)
        {
            ESP_LOGE("it_chat", "read response failed");
            internet_send_recv_last(RESPONSE_CHAT);
            return ESP_FAIL;
        }
        // 0 表示正文读完，连接上没有更多数据
        if (read_return == 0)
        {
            break;
        }
        chat_response.response_len += read_return;
    }
    ESP_LOGI("it_chat", "response len = %u", (unsigned)chat_response.response_len);

    /* 生产者置位“接收完对话响应正文”事件，等待解析任务把回答写进对话记录文件。
     * 同样只置位 USB 的就绪位，不等待 USB 的完成位：本工程当前没有创建
     * 调用 internet_response_send_USB 的任务，等这一位只会白等 20 秒。
     */
    xEventGroupSync(chat_response.event_group_handler,
                    BIT_CHAT_READY_TO_USB | BIT_CHAT_READY_TO_PARSE,
                    BIT_CHAT_PARSE_FINISH,
                    pdMS_TO_TICKS(20000));

    // 收尾工作：释放缓冲区，关闭连接
    internet_send_recv_last(RESPONSE_CHAT);
    ESP_LOGI("it_chat", "quit");
    return ESP_OK;
}

#ifdef INTERNET_ENABLE_DEEPSEEK_TTS
esp_err_t internet_send_recv_tts()
{
    // 等待回复完成
    xEventGroupWaitBits(chat_response.event_group_handler, BIT_CHAT_READY_TO_TTS, pdTRUE, pdTRUE, portMAX_DELAY);

    // 设置 URL
    esp_http_client_set_url(tts_response.http_client_handler, INTERNET_TTS_URL);

    // 设置正文类型的请求头
    esp_http_client_set_header(tts_response.http_client_handler, "Content-Type", "application/json");    
    
    /* 唯一一个块：发送最后一句 assistant */
    char* buf = NULL;
    // 块正文内容。中文会被转为3字节存储的UTF-8编码。
    #define IT_TTS_JSON_PRE "{\"text\":\""
    #define IT_TTS_JSON_EPI "\",\"format\":\"pcm\"}"
    // 打开文件，追加模式，可读。打开成功时同时取得互斥量
    FILE* chat_fp = chat_file_open("a+");
    if (chat_fp == NULL)
    {
        ESP_LOGE("it_tts", "open file failed");
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // 读取最后一个 assistant 的内容
    /* 做法参考 internet_send_recv_chat：先用一个小数组从文件尾部向前按块扫描，
     * 找出最后一条 assistant 记录的行首偏移量；再按这个偏移量分配内存，只读取这一行。
     * 整个过程不把整个文件读进内存。 */
    /* 对话记录文件里 assistant 那一行的行首文字 */
    #define IT_TTS_FILE_ASSIS_PRE "assistant: "
    /* 从文件尾部向前搜索时，每一次从文件里读入的字节数 */
    #define IT_TTS_SCAN_BLOCK     256
    // 行首文字的字节数
    const long tts_pre_len = (long)strlen(IT_TTS_FILE_ASSIS_PRE);
    // 文件的总字节数
    long tts_file_size = 0;
    // 最后一条 assistant 记录的行首在文件里的偏移量，-1 表示还没有找到
    long tts_line_start = -1;
    // 扫描块的结束位置，不包含这个位置上的字节
    long tts_scan_end = 0;
    // 每一次从文件里读入的字节数组，放在栈上。
    // 数组比一个块多留 sizeof(IT_TTS_FILE_ASSIS_PRE) 个字节：
    // 前 11 个字节让块末尾那个换行符后面的行首文字也能一起读进来比较，
    // 最后 1 个字节用来判断行首文字后面是不是紧跟着换行符，也就是判断正文是不是空的
    uint8_t tts_scan_block[IT_TTS_SCAN_BLOCK + sizeof(IT_TTS_FILE_ASSIS_PRE)];

    // 把读写位置移到文件末尾。文件以追加模式打开，读写位置本来就在末尾，这里显式定位一次，保证后面量出的字节数是文件的总字节数
    if (fseek(chat_fp, 0, SEEK_END) != 0)
    {
        // 定位失败，打印日志后关闭文件、释放互斥量、关闭连接，再返回
        ESP_LOGE("it_tts", "seek to file end failed");
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // ftell 返回读写位置相对于文件开头的字节数，此时它等于文件的总字节数
    tts_file_size = ftell(chat_fp);
    // 文件为空或者 ftell 失败时，没有回答可以送去合成语音
    if (tts_file_size <= 0)
    {
        // 打印文件的总字节数，方便判断是文件没有写成功还是读取失败
        ESP_LOGE("it_tts", "file size is %ld, nothing to send", tts_file_size);
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }

    /* 一、从文件尾部向前按块扫描，找出最后一条 assistant 记录的行首偏移量 */
    // 扫描块的结束位置先设在文件末尾
    tts_scan_end = tts_file_size;
    // 还没有找到行首，并且文件还没有扫描到开头，就继续向前扫描
    while (tts_scan_end > 0 && tts_line_start < 0)
    {
        // 这一块的起始位置。最前面一块可能不足 256 字节，所以要判断是否小于 0
        long tts_scan_start = tts_scan_end - IT_TTS_SCAN_BLOCK;
        if (tts_scan_start < 0)
        {
            tts_scan_start = 0;
        }
        // 这一块里负责检查的字节数
        long tts_scan_len = tts_scan_end - tts_scan_start;
        // 实际读入的字节数：检查范围再加上行首文字的字节数，再多 1 个字节。
        // 多读的这几个字节，让块末尾那个换行符后面的行首文字和它后面的 1 个字节也能一起读进来检查
        long tts_scan_want = tts_scan_len + tts_pre_len + 1;
        // 读入的字节数不能超过文件末尾
        if (tts_scan_start + tts_scan_want > tts_file_size)
        {
            tts_scan_want = tts_file_size - tts_scan_start;
        }
        // 把读写位置定位到这一块的开头
        if (fseek(chat_fp, tts_scan_start, SEEK_SET) != 0)
        {
            ESP_LOGE("it_tts", "seek to %ld failed", tts_scan_start);
            chat_file_close(&chat_fp);
            internet_send_recv_last(RESPONSE_TTS);
            return ESP_FAIL;
        }
        // 读出这一块。第一个参数是目的地址，第二个参数是每个元素的字节数，第三个参数是元素个数
        size_t tts_scan_read = fread(tts_scan_block, 1, tts_scan_want, chat_fp);
        // 读到的字节数和要读的字节数不相等，说明文件被截断或读出错
        if (tts_scan_read != (size_t)tts_scan_want)
        {
            ESP_LOGE("it_tts", "read block failed, %u bytes", (unsigned)tts_scan_read);
            chat_file_close(&chat_fp);
            internet_send_recv_last(RESPONSE_TTS);
            return ESP_FAIL;
        }
        // 从这一块负责检查的最后一个字节开始，向前逐个字节检查
        for (long i = tts_scan_len - 1; i >= 0; i--)
        {
            // 只关心换行符：换行符后面的第一个字节就是一个行首
            if (tts_scan_block[i] != '\n')
            {
                continue;
            }
            // 这个换行符后面的行首在文件里的偏移量
            long tts_cand = tts_scan_start + i + 1;
            // 行首落在文件末尾之外，说明这个换行符是文件的最后一个字节，它后面没有记录
            if (tts_cand >= tts_file_size)
            {
                continue;
            }
            // 行首文字必须完整地落在读入的数据里，否则没法比较
            if (tts_cand - tts_scan_start + tts_pre_len > (long)tts_scan_read)
            {
                continue;
            }
            // 行首文字不相等，说明这一行不是 assistant 记录
            if (memcmp(tts_scan_block + (tts_cand - tts_scan_start), IT_TTS_FILE_ASSIS_PRE, tts_pre_len) != 0)
            {
                continue;
            }
            // 行首文字后面已经没有字节，说明这一行正好在文件末尾结束，正文是空的
            long tts_text_off = tts_cand - tts_scan_start + tts_pre_len;
            if (tts_text_off >= (long)tts_scan_read)
            {
                continue;
            }
            // 行首文字后面紧跟着换行符或者回车符，说明这一行的正文也是空的。
            // 正文为空的行没法送去合成语音，跳过它，继续向前找上一条记录
            if (tts_scan_block[tts_text_off] == '\n' || tts_scan_block[tts_text_off] == '\r')
            {
                continue;
            }
            // 找到最后一条有正文的 assistant 记录，记下行首偏移量，跳出这一块的检查
            tts_line_start = tts_cand;
            break;
        }
        // 这一块检查完了，把扫描范围的结束位置移到这一块的开头，继续向前读上一块
        tts_scan_end = tts_scan_start;
    }
    // 文件的第一行前面没有换行符，上面的循环找不到它，这里单独比较一次
    if (tts_line_start < 0)
    {
        // 把读写位置定位到文件开头
        if (fseek(chat_fp, 0, SEEK_SET) != 0)
        {
            ESP_LOGE("it_tts", "seek to file begin failed");
            chat_file_close(&chat_fp);
            internet_send_recv_last(RESPONSE_TTS);
            return ESP_FAIL;
        }
        // 读出文件开头和行首文字一样多的字节
        size_t tts_first_read = fread(tts_scan_block, 1, tts_pre_len, chat_fp);
        // 读够字节并且内容和行首文字相等时，第一行就是最后一条 assistant 记录
        if (tts_first_read == (size_t)tts_pre_len &&
            memcmp(tts_scan_block, IT_TTS_FILE_ASSIS_PRE, tts_pre_len) == 0)
        {
            tts_line_start = 0;
        }
    }
    // 整个文件里没有 assistant 行，无法送去合成语音
    if (tts_line_start < 0)
    {
        ESP_LOGE("it_tts", "no assistant line in chat.txt");
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }

    /* 二、按行首偏移量分配内存，只读取这一行 */
    // 从这一行的行首到文件末尾的字节数。回答是文件里最后一条记录，这个长度通常就是这一行本身的字节数
    long tts_line_size = tts_file_size - tts_line_start;
    // 分配读取这一行的缓冲区，末尾多申请 1 个字节放字符串结束符
    char* tts_line_buf = (char*)heap_caps_calloc(tts_line_size + 1, sizeof(char), MALLOC_CAP_SPIRAM);
    if (tts_line_buf == NULL)
    {
        ESP_LOGE("it_tts", "line buf malloc %ld bytes failed", tts_line_size + 1);
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // 把读写位置定位到这一行的行首
    if (fseek(chat_fp, tts_line_start, SEEK_SET) != 0)
    {
        ESP_LOGE("it_tts", "seek to line start failed");
        heap_caps_free(tts_line_buf);
        tts_line_buf = NULL;
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // 只读这一行，它前面的记录不进入内存
    size_t tts_line_read = fread(tts_line_buf, 1, tts_line_size, chat_fp);
    // 读到的字节数和这一行的字节数不相等，说明读出错
    if (tts_line_read != (size_t)tts_line_size)
    {
        ESP_LOGE("it_tts", "read line failed, %u bytes", (unsigned)tts_line_read);
        heap_caps_free(tts_line_buf);
        tts_line_buf = NULL;
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // 这一行已经读到内存里，文件到这里用完，关闭文件并释放互斥量。
    // 函数后面还有一次 chat_file_close，那时 chat_fp 已经是空指针，它直接返回，不会重复关闭
    chat_file_close(&chat_fp);

    /* 三、从这一行里截出正文 */
    // 正文的起始位置：跳过行首文字，assistant 和它后面的空格都不进入正文
    char* tts_text = tts_line_buf + tts_pre_len;
    // 正文的结束位置：从正文起始位置向后找换行符，找不到说明这一行后面没有换行符
    char* tts_text_end = memchr(tts_text, '\n', tts_line_size - tts_pre_len);
    // 这一行后面没有换行符时，正文到这一行的最后一个字节结束
    if (tts_text_end == NULL)
    {
        tts_text_end = tts_line_buf + tts_line_size;
    }
    // 行尾可能还有一个回车符 '\r'，它不是正文，把它排除在正文之外
    if (tts_text_end > tts_text && tts_text_end[-1] == '\r')
    {
        tts_text_end--;
    }
    // 正文的字节数
    int tts_text_len = (int)(tts_text_end - tts_text);
    // 正文是空的，语音合成接口没有内容可以合成，按错误处理
    if (tts_text_len <= 0)
    {
        ESP_LOGE("it_tts", "assistant text is empty");
        heap_caps_free(tts_line_buf);
        tts_line_buf = NULL;
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    // 在正文的结束位置写入字符串结束符，正文到这里就是一条独立的字符串，调试打印时能看清它的边界。
    // 这个位置一定在缓冲区之内：要么是原来 '\r' 或 '\n' 所占的位置，要么是这一行末尾多申请的那 1 个字节
    *tts_text_end = '\0';

    /* 四、拼出要发送的 JSON 正文。
     * 正文里可能出现双引号和反斜杠，这两个字节在 JSON 字符串里必须写成反斜杠加原字符，
     * 直接拷贝过去会让服务器收到不合法的 JSON，所以这里逐字节判断并加转义。
     * 宏 IT_TTS_JSON_PRE 和 IT_TTS_JSON_EPI 里写的 \" 是 C 语言的转义写法，
     * 编译之后字符串里是真正的双引号，不带反斜杠，所以 strlen 量出的长度就是它们实际的字节数。
     */
    // 前导部分的字节数
    uint32_t tts_json_pre_len = (uint32_t)strlen(IT_TTS_JSON_PRE);
    // 结尾部分的字节数
    uint32_t tts_json_epi_len = (uint32_t)strlen(IT_TTS_JSON_EPI);
    /* 缓冲区大小的上界：前导部分 + 正文 + 结尾部分 + 字符串结束符。
     * 正文里只有双引号和反斜杠会多占 1 个字节，所以正文按 2 倍长度预留，这个上界一定够用 */
    uint32_t buf_max_size = tts_json_pre_len + (uint32_t)tts_text_len * 2 + tts_json_epi_len + 1;
    // 分配存储整个 JSON 正文的缓冲区
    buf = (char*)heap_caps_calloc(buf_max_size, sizeof(char), MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        // 申请失败时把读取那一行用的缓冲区释放掉，再把指针置空
        ESP_LOGE("it_tts", "json buf malloc %u bytes failed", (unsigned)buf_max_size);
        heap_caps_free(tts_line_buf);
        tts_line_buf = NULL;
        return ESP_FAIL;
    }
    // 缓冲区里已经写入的字节数。前导部分先拷进去，所以计数从它的长度开始
    uint32_t tts_offset = tts_json_pre_len;
    // 把前导部分原样拷贝到缓冲区开头
    memcpy(buf, IT_TTS_JSON_PRE, tts_json_pre_len);
    // 逐字节把正文写进缓冲区，同时处理需要在 JSON 里转义的字节
    for (int j = 0; j < tts_text_len; j++)
    {
        // 取出一个字节。用 unsigned char 存放，避免汉字的高位字节被当成负数
        unsigned char c = (unsigned char)tts_text[j];
        // 双引号和反斜杠在 JSON 字符串里必须写成反斜杠加原字符
        if (c == '"' || c == '\\')
        {
            // 先写入一个反斜杠。它是 JSON 的转义字符，不是 C 语言的转义写法
            buf[tts_offset] = '\\';
            // 写入位置后移一个字节
            tts_offset++;
        }
        // 再写入这个字节本身。其它字节（含 UTF-8 汉字的三个字节）原样写入，不需要转义
        buf[tts_offset] = (char)c;
        // 写入位置后移一个字节
        tts_offset++;
    }
    // 把结尾部分拷贝到正文后面
    memcpy(buf + tts_offset, IT_TTS_JSON_EPI, tts_json_epi_len);
    // 写入位置后移结尾部分的长度
    tts_offset += tts_json_epi_len;
    // 在最后写一个字符串结束符，调试打印时字符串才能正常结束
    buf[tts_offset] = '\0';
    // json 长度就是实际写进缓冲区的字节数，转义多出来的反斜杠已经计算在内
    int json_len = (int)tts_offset;
    // 调试时可以打开下面这一行，把拼好的 JSON 正文打印到日志里检查
    ESP_LOGI("it_tts", "tts json: %s", buf);
    // 正文已经拷贝进 buf，这一行的缓冲区到这里用完，把它释放掉
    heap_caps_free(tts_line_buf);
    tts_line_buf = NULL;

    // 打开连接，发送请求行和请求头。不使用分块传输
    esp_http_client_open(tts_response.http_client_handler, json_len);

    // 发送
    int n = esp_http_client_write(tts_response.http_client_handler, buf, json_len);
    if (n != json_len)
    {
        ESP_LOGE("it_tts", "write PRE %d failed", n);
        heap_caps_free(buf);buf = NULL;
        chat_file_close(&chat_fp);
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    heap_caps_free(buf);
    buf = NULL;
    chat_file_close(&chat_fp);

    /* 等待接收并解析响应头 */
    int content_len = esp_http_client_fetch_headers(tts_response.http_client_handler);
    // 只处理分块传输
    if (content_len != 0)
    {
        ESP_LOGE("it_tts", "esp_http_client_fetch_headers failed");
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    else
    {
        ESP_LOGI("it_tts", "response chunked");
    }

    // 为对话响应正文分配缓冲区
    tts_response.response_buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (tts_response.response_buf == NULL)
    {
        ESP_LOGE("it_tts", "Failed to allocate memory for response buffer");
        internet_send_recv_last(RESPONSE_TTS);
        return ESP_FAIL;
    }
    tts_response.response_len = 0;
    size_t response_capacity = 4096;
    // 读取完所有数据
    while (1)
    {
        // 剩余容量不够再读 1024 字节时扩容
        if (tts_response.response_len + 1024 > response_capacity)
        {
            size_t new_capacity = response_capacity + 4096;
            uint8_t* new_buf = heap_caps_realloc(tts_response.response_buf, new_capacity, MALLOC_CAP_SPIRAM);
            if (new_buf == NULL)
            {
                ESP_LOGE("it_chat", "Failed to reallocate memory for response buffer");
                internet_send_recv_last(RESPONSE_CHAT);
                return ESP_FAIL;
            }
            tts_response.response_buf = new_buf;
            response_capacity = new_capacity;
        }
        // 从正文已经读到的位置继续写
        int read_return = esp_http_client_read(tts_response.http_client_handler,
                                               (char*)tts_response.response_buf + tts_response.response_len,
                                               1024);
        // 负数表示读出错
        if (read_return < 0)
        {
            ESP_LOGE("it_chat", "read response failed");
            internet_send_recv_last(RESPONSE_CHAT);
            return ESP_FAIL;
        }
        // 0 表示正文读完，连接上没有更多数据
        else if (read_return == 0)
        {
            break;
        }
        tts_response.response_len += read_return;
    }
    ESP_LOGI("it_tts", "response len = %u", (unsigned)tts_response.response_len);

    // 生产者置位“接收完语音识别响应正文”事件，等待其它任务处理
    // 通知对话任务 send_recv_chat 不能在这里通知。要等到解析完成之后再通知！
    xEventGroupSync(tts_response.event_group_handler,
                    BIT_TTS_READY_TO_USB | BIT_TTS_READY_TO_MAX98357,
                    BIT_TTS_MAX98357_FINISH,
                    pdMS_TO_TICKS(30000));

    // 收尾工作：释放缓冲区，关闭连接
    internet_send_recv_last(RESPONSE_TTS);
    ESP_LOGI("it_tts", "quit");
    return ESP_OK;
}
#endif

// 返回响应正文缓冲区的只读首地址
const uint8_t* internet_response_get_pdata(response_type_t response_type)
{
    response_struct* p_response_structure;
    switch (response_type)
    {
        case RESPONSE_ASR:
            p_response_structure = &asr_response;
            break;
        case RESPONSE_CHAT:
            p_response_structure = &chat_response;
            break;
        case RESPONSE_TTS:
            p_response_structure = &tts_response;
            break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return NULL;
    }
    return p_response_structure->response_buf;
}

// 返回响应正文的字节数
uint32_t internet_response_get_len(response_type_t response_type)
{
    response_struct* p_response_structure;
    switch (response_type)
    {
        case RESPONSE_ASR:
            p_response_structure = &asr_response;
            break;
        case RESPONSE_CHAT:
            p_response_structure = &chat_response;
            break;
        case RESPONSE_TTS:
            p_response_structure = &tts_response;
            break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return -1;
    }
    return p_response_structure->response_len;
}

// 收尾工作：关闭连接，释放响应正文缓冲区或其它缓冲区，清除标志位
esp_err_t internet_send_recv_last(response_type_t response_type)
{
    response_struct* p_response_structure;
    switch (response_type)
    {
        case RESPONSE_ASR:
            p_response_structure = &asr_response;
            break;
        case RESPONSE_CHAT:
            p_response_structure = &chat_response;
            break;
        case RESPONSE_TTS:
            p_response_structure = &tts_response;
            break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return ESP_FAIL;
    }

    // 关闭连接
    esp_http_client_close(p_response_structure->http_client_handler);
    // 清除传输层残留的响应正文
    esp_http_client_clear_response_buffer(p_response_structure->http_client_handler);
    // 释放缓冲区
    if (response_type == RESPONSE_ASR)
    {
        // 释放音频缓冲区     
        if (wav_buf != NULL)
        {
            heap_caps_free(wav_buf);
            // 指针置空，防止后续误用
            wav_buf = NULL;
        }
    }

    if (p_response_structure->response_buf != NULL)
    {
        heap_caps_free(p_response_structure->response_buf);
        p_response_structure->response_buf = NULL;
    }
    // 只清除 read_recv 函数中置位的位和等待的位
    if (response_type == RESPONSE_ASR)
    {
        xEventGroupClearBits(p_response_structure->event_group_handler,
                             BIT_ASR_USB_FINISH | BIT_ASR_PARSE_FINISH | BIT_ASR_READY_TO_USB | BIT_ASR_READY_TO_PARSE);
    }
    else if (response_type == RESPONSE_CHAT)
    {
        xEventGroupClearBits(p_response_structure->event_group_handler,
                             BIT_CHAT_USB_FINISH | BIT_CHAT_PARSE_FINISH | BIT_CHAT_READY_TO_USB | BIT_CHAT_READY_TO_PARSE);
    }
    return ESP_OK;
}

/* 对响应正文的处理程序，在任务中使用。除了等待事件组外，不能长时间阻塞！ */
// 将响应正文发送到 USB
esp_err_t internet_response_send_USB(response_type_t response_type)
{
    response_struct* p_response_structure;
    switch (response_type)
    {
        case RESPONSE_ASR:
            p_response_structure = &asr_response;
            // 等待生产者获取完语音识别的文本。
            xEventGroupWaitBits(asr_response.event_group_handler, BIT_ASR_READY_TO_USB, pdTRUE, pdTRUE, portMAX_DELAY);
            break;
        case RESPONSE_CHAT:
            p_response_structure = &chat_response;
            // 等待生产者接收完对话响应正文
            xEventGroupWaitBits(chat_response.event_group_handler, BIT_CHAT_READY_TO_USB, pdTRUE, pdTRUE, portMAX_DELAY);
            break;
        case RESPONSE_TTS:
            p_response_structure = &tts_response;
            // break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return ESP_FAIL;
    }

    size_t content_len = internet_response_get_len(response_type);

    // 发送帧头
    int n = usb_serial_jtag_write_bytes("qwer72", 6, pdMS_TO_TICKS(2000));
    if (n != 6)
    {
        ESP_LOGE("HTTP", "write usb tail %d failed", n);
        return ESP_FAIL;
    }
    // 分多次发送音频数据，每次发送 k 个字节
    uint16_t k = 1024;
    uint16_t counts = content_len / k;
    if (counts > 0)
    {
        for (uint16_t i = 0; i < counts; i++)
        {
            int n = usb_serial_jtag_write_bytes(p_response_structure->response_buf + i * k, k, pdMS_TO_TICKS(2000));
            // 任何一块写失败都要中止
            if (n != k) {
                ESP_LOGE("HTTP", "write usb data %d failed", i);
                return ESP_FAIL;
            }
        }
    }
    // 发送剩余的不足 k KB 的数据
    uint16_t remain = content_len % k;
    if (remain > 0)
    {
        int n = usb_serial_jtag_write_bytes(p_response_structure->response_buf + counts * k, remain, pdMS_TO_TICKS(2000));
        if (n != remain)
        {
            ESP_LOGE("HTTP", "write usb remain %d failed", n);
            return ESP_FAIL;
        }
    }
    // 发送帧尾
    n = usb_serial_jtag_write_bytes("uiop68", 6, pdMS_TO_TICKS(2000));
    if (n != 6)
    {
        ESP_LOGE("HTTP", "write usb tail %d failed", n);
        return ESP_FAIL;
    }
    
    // 接收者处理完响应正文
    switch (response_type)
    {
        case RESPONSE_ASR:
            xEventGroupSetBits(asr_response.event_group_handler, BIT_ASR_USB_FINISH);
            break;
        case RESPONSE_CHAT:
            // 对话正文也发送完了，置位对应的完成位
            xEventGroupSetBits(chat_response.event_group_handler, BIT_CHAT_USB_FINISH);
            break;
        case RESPONSE_TTS:
            // 语音合成暂时没有定义完成位，这里直接结束
            break;
        default:
            ESP_LOGE("internet", "未知的响应类型");
            return ESP_FAIL;
    }    

    ESP_LOGI("HTTP", "write usb succeeded");
    return ESP_OK;
}

// 解析语音响应正文
esp_err_t internet_response_parse_asr()
{
    // 等待生产者置位“接收完语音识别响应正文”。pdTRUE 表示等待成功后自动清除这一位
    xEventGroupWaitBits(asr_response.event_group_handler, BIT_ASR_READY_TO_PARSE, pdTRUE, pdTRUE, portMAX_DELAY);

    // 解析结果，默认按失败处理
    esp_err_t ret = ESP_FAIL;
    // 解析树的根节点，出错时也要释放
    cJSON * root_base = NULL;
    // 对话记录文件，打开成功时同时取得互斥量
    FILE* chat_fp = NULL;

    /* 正文缓冲区必须有效。为空说明生产者已经把它释放了 */
    if (asr_response.response_buf == NULL || asr_response.response_len == 0)
    {
        ESP_LOGE("it_parse_asr", "response buffer is null");
    }

    /* 解析响应正文。response_buf 里只有正文的字节，末尾没有写入结束符 '\0'，
     * 所以必须用带长度的解析函数，不能让 cJSON 自己去寻找结束符。
     */
    root_base = cJSON_ParseWithLength((const char*)asr_response.response_buf, asr_response.response_len);
    if (root_base == NULL)
    {
        ESP_LOGE("it_parse_asr", "response_buf without json root");
        return ESP_FAIL;
    }

    // 打开文件，追加模式，可读
    chat_fp = chat_file_open("a+");
    if (chat_fp == NULL)
    {
        ESP_LOGE("it_parse_asr", "open file failed");
        cJSON_Delete(root_base);
    }

    // 用一次循环包住所有检查，任何一项不通过都跳到循环外，统一释放解析树并更新计数量
    do
    {
        /* 根键为 error：服务端返回了错误 */
        cJSON * error_item = cJSON_GetObjectItemCaseSensitive(root_base, "error");
        if (error_item != NULL)
        {
            ESP_LOGE("it_parse_asr", "response is error");
            break;
        }

        /* 取出 text 键。它必须是字符串，否则说明正文里没有识别结果 */
        cJSON * text_item = cJSON_GetObjectItemCaseSensitive(root_base, "text");
        if (!cJSON_IsString(text_item) || text_item->valuestring == NULL)
        {
            ESP_LOGE("it_parse_asr", "response without text");
            break;
        }

        ESP_LOGI("it_parse_asr", "%s", text_item->valuestring);

        // 写入文本
        /* 先写入前缀 "user: "，fputs 成功时返回非负值，失败时返回 EOF */
        if (fputs("user: ", chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_asr", "write \"user\" to file failed");
            break;
        }
        /* 再写入本次识别到的文字，text_item->valuestring 指向 JSON 里的 text 字符串 */
        if (fputs(text_item->valuestring, chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_asr", "write text to file failed");
            break;
        }
        /* 再写入一个换行符，一条记录占一行 */
        if (fputs("\n", chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_asr", "write \"\\n\" to file failed");
            break;
        }

        ESP_LOGI("it_parse_asr", "asr text succeeded");
        
        ret = ESP_OK;
    } while (0);

    // 释放解析树占用的内存，无论成功还是失败都要释放
    if (root_base != NULL)
    {
        cJSON_Delete(root_base);
    }
    
    chat_file_close(&chat_fp);

    // 无论成功还是失败都要通知生产者，否则生产者会一直等到 20 秒超时
    xEventGroupSetBits(asr_response.event_group_handler, BIT_ASR_PARSE_FINISH);

    // 解析完成之后再通知对话任务
    xEventGroupSetBits(asr_response.event_group_handler, BIT_ASR_READY_TO_CHAT);

    return ret;
}

// 解析对话响应正文
esp_err_t internet_response_parse_chat()
{
    // 等待生产者置位“接收完对话响应正文”。pdTRUE 表示等待成功后自动清除这一位
    xEventGroupWaitBits(chat_response.event_group_handler, BIT_CHAT_READY_TO_PARSE, pdTRUE, pdTRUE, portMAX_DELAY);

    // 解析结果，默认按失败处理
    esp_err_t ret = ESP_FAIL;

    /* 正文缓冲区必须有效。为空说明生产者已经把它释放了 */
    if (chat_response.response_buf == NULL || chat_response.response_len == 0)
    {
        ESP_LOGE("it_parse_chat", "response buffer is null");
        return ESP_FAIL;
    }

    /* 解析响应正文。response_buf 里只有正文的字节，末尾没有写入结束符 '\0'，
     * 所以必须用带长度的解析函数，不能让 cJSON 自己去寻找结束符。
     */
    cJSON * root_base = cJSON_ParseWithLength((const char*)chat_response.response_buf, chat_response.response_len);
    if (root_base == NULL)
    {
        ESP_LOGE("it_parse_chat", "response_buf without json root");
        return ESP_FAIL;
    }

    // 文件指针
    FILE* chat_fp = NULL; 
    // 打开文件，追加模式，可读               
    chat_fp = chat_file_open("a+");
    if (chat_fp == NULL)
    {
        ESP_LOGE("it_parse_chat", "open file failed");
        cJSON_Delete(root_base);
        return ESP_FAIL;
    }
    // 用一次循环包住所有检查，任何一项不通过都跳到循环外，统一释放解析树并更新计数量
    do
    {
        /* 根键为 error：服务端返回了错误 */
        cJSON * error_item = cJSON_GetObjectItemCaseSensitive(root_base, "error");
        if (error_item != NULL)
        {
            ESP_LOGE("it_parse_chat", "response is error");
            break;
        }

        /* 取出 content 键。它必须是字符串，否则说明正文里没有识别结果 */
        /* 回答文本的路径是 choices[0].message.content，从内到外分四层取值：
         * 第 1 层 cJSON_GetObjectItemCaseSensitive(root_base, "choices")：在根对象里取 choices，得到数组；
         * 第 2 层 cJSON_GetArrayItem(..., 0)：取数组的第 0 个元素，得到 choice 对象；
         * 第 3 层 cJSON_GetObjectItemCaseSensitive(..., "message")：在 choice 对象里取 message，得到 message 对象；
         * 第 4 层 cJSON_GetObjectItemCaseSensitive(..., "content")：在 message 对象里取 content，得到回答文本。
         * 这几个取值函数遇到空指针都直接返回 NULL，所以任何一层缺键都不会崩溃，
         * text_item 最终为 NULL，由下面的 if 打印错误。
         */
        cJSON * text_item = cJSON_GetObjectItemCaseSensitive(
                                cJSON_GetObjectItemCaseSensitive(
                                    cJSON_GetArrayItem(
                                        cJSON_GetObjectItemCaseSensitive(root_base, "choices"),
                                        0),
                                    "message"),
                                "content");
        if (!cJSON_IsString(text_item) || text_item->valuestring == NULL)
        {
            ESP_LOGE("it_parse_chat", "response without text");
            break;
        }

        ESP_LOGI("it_parse_chat", "%s", text_item->valuestring);        

        // 写入文本
        /* 先写入前缀 "assistant: "，fputs 成功时返回非负值，失败时返回 EOF */
        if (fputs("assistant: ", chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_chat", "write \"assistant\" to file failed");
            break;
        }
        /* 再写入本次识别到的文字，text_item->valuestring 指向 JSON 里的 text 字符串 */
        if (fputs(text_item->valuestring, chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_chat", "write text to file failed");
            break;
        }
        /* 再写入一个换行符，一条记录占一行 */
        if (fputs("\n", chat_fp) == EOF)
        {
            ESP_LOGE("it_parse_chat", "write \"\\n\" to file failed");
            break;
        }

        ESP_LOGI("it_parse_chat", "chat parse succeeded");
        #ifdef BIT_CHAT_READY_TO_TTS
        // 通知 TTS
        xEventGroupSetBits(chat_response.event_group_handler, BIT_CHAT_READY_TO_TTS);
        #endif
        
        ret = ESP_OK;
    } while (0);

    // 释放解析树占用的内存，无论成功还是失败都要释放
    if (root_base != NULL)
    {
        cJSON_Delete(root_base);
    }

    // 关闭文件
    chat_file_close(&chat_fp);

    // 通知生产者，已处理完成数据
    xEventGroupSetBits(chat_response.event_group_handler, BIT_CHAT_PARSE_FINISH);

    // 解析完成之后再通知语音合成任务
    // xEventGroupSetBits(chat_response.event_group_handler, BIT_CHAT_READY_TO_TTS);

    return ret;
}

// 将响应正文送给音频播放
#ifdef INTERNET_ENABLE_DEEPSEEK_TTS
esp_err_t internet_response_tts_send_max98357()
{
    // 等待生产者置位“接收完对话响应正文”。pdTRUE 表示等待成功后自动清除这一位
    xEventGroupWaitBits(tts_response.event_group_handler, BIT_TTS_READY_TO_MAX98357, pdTRUE, pdTRUE, portMAX_DELAY);

    audio_play_tts(tts_response.response_buf, tts_response.response_len);

    // 通知生产者，已处理完成数据
    xEventGroupSetBits(tts_response.event_group_handler, BIT_TTS_MAX98357_FINISH);

    ESP_LOGI("play tts", "succeeded");

    return ESP_OK;
}
#endif
// HTTP 客户端的事件回调
static esp_err_t internet_http_event(esp_http_client_event_t* evt)
{
    switch (evt->event_id)
    {
    case HTTP_EVENT_ERROR:
        ESP_LOGE("HTTP", "HTTP_EVENT_ERROR");
        return ESP_FAIL;
        break;

    case HTTP_EVENT_ON_CONNECTED:
        ESP_LOGI("HTTP", "HTTP_EVENT_ON_CONNECTED");
        return ESP_OK;
        break;

    case HTTP_EVENT_HEADERS_SENT:
        ESP_LOGI("HTTP", "HTTP_EVENT_HEADERS_SENT");
        return ESP_OK;
        break;

    case HTTP_EVENT_ON_HEADER:
        return ESP_OK;
        break;
    
    default:
        return ESP_OK;
        break;
    }
}
