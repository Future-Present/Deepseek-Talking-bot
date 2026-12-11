#ifndef INTERNET_H
#define INTERNET_H

/* 使能 */
// 是否启用 deepseek 的语音合成
#define INTERNET_ENABLE_DEEPSEEK_TTS

// 响应正文的枚举量，区分是哪种业务的响应
typedef enum {
    RESPONSE_NONE = 0,
    RESPONSE_ASR,
    RESPONSE_CHAT,
    RESPONSE_TTS,
    RESPONSE_MAX
} response_type_t;

esp_err_t internet_http_init(response_type_t response_type);
esp_err_t internet_send_recv_asr();
esp_err_t internet_send_recv_chat();
esp_err_t internet_send_recv_tts();

/* 对响应正文的处理程序，可以在任务中使用，但不可过长 */
esp_err_t internet_response_send_USB(response_type_t response_type);
esp_err_t internet_response_parse_asr();
esp_err_t internet_response_parse_chat();
esp_err_t internet_response_tts_send_max98357();

#endif