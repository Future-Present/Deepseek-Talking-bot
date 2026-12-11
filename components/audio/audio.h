#ifndef audio_H
#define audio_H

/* 参数的使能开关 */
// 选择 24 位深还是 16 位深
// #define VALID_DATA_WIDTH_24
#define VALID_DATA_WIDTH_16

// 为 MAX98357 设置采样率
#define MAX98357_SAMPLE_RATE_24000
// #define MAX98357_SAMPLE_RATE_48000
// #define MAX98357_SAMPLE_RATE_16000
// 为 MIC 设置采样率
// #define MIC_SAMPLE_RATE_48000
#define MIC_SAMPLE_RATE_16000

/* 接收者选择对应的生产者。一个接收者只能接收一个生产者发送的数据。
 * 生产者：麦克风、单音生成器、deepseek语音合成tts
 * 接收者：MAX98357、USB_Serial、WAV文件转换
*/
// 是否启用 MAX98357
#define AUDIO_ENABLE_MAX98357
// 选择接收者 MAX98357 对应的生产者。三个至多启用一个。
#ifdef AUDIO_ENABLE_MAX98357
// #define AUDIO_MAX98357_MIC
// #define AUDIO_MAX98357_TONE
#define AUDIO_MAX98357_TTS
#endif

// 是否启用 USB_Serial
// #define AUDIO_ENABLE_USB
// 选择接收者 USB_Serial 对应的生产者。三个至多启用一个。
#ifdef AUDIO_ENABLE_USB
// #define AUDIO_USB_MIC
// #define AUDIO_USB_TONE
// #define AUDIO_USB_TTS
#endif

// 是否启用 WAV文件转换
#define AUDIO_ENABLE_WAV
// 选择接收者 WAV文件转换 对应的生产者。三个至多启用一个。
#ifdef AUDIO_ENABLE_WAV
// WAV文件转换 只支持 16000 采样率，16位音频
#if defined(VALID_DATA_WIDTH_16) && defined(MIC_SAMPLE_RATE_16000)
#define AUDIO_WAV_MIC
// #define AUDIO_WAV_TONE
// #define AUDIO_WAV_TTS
#endif
#endif

// 根据上述，判断是否启用生产者 麦克风
#if defined(AUDIO_MAX98357_MIC) || defined(AUDIO_USB_MIC) || defined(AUDIO_WAV_MIC)
#define AUDIO_ENABLE_MIC
#endif
// 根据上述，判断是否启用生产者 单音生成器
#if defined(AUDIO_MAX98357_TONE) || defined(AUDIO_USB_TONE) || defined(AUDIO_WAV_TONE)
#define AUDIO_ENABLE_TONE
#endif
// 根据上述，判断是否启用生产者 语音合成TTS
#if defined(AUDIO_MAX98357_TTS) || defined(AUDIO_USB_TTS) || defined(AUDIO_WAV_TTS)
#define AUDIO_ENABLE_TTS
#endif

// 选择是否断句以判定语音。只支持 16000 采样率，16位音频
#if defined(VALID_DATA_WIDTH_16) && defined(MIC_SAMPLE_RATE_16000)
#define AUDIO_ENABLE_VAD
#endif

// 选择使用高通滤波器
// #define AUDIO_ENABLE_HIGHPASS

esp_err_t audio_init();

#ifdef AUDIO_MAX98357_MIC
esp_err_t audio_test_loop();
#endif

#ifdef AUDIO_ENABLE_USB
esp_err_t audio_test_transmit();
#endif

esp_err_t audio_test_tone_generate();

#ifdef AUDIO_ENABLE_WAV
esp_err_t audio_write_wav(uint8_t *pbuffer, uint32_t max_len, uint32_t* p_data_len);
#endif

esp_err_t audio_play_tts(uint8_t* p_tts_buf, uint32_t tts_len);

#endif // audio_H