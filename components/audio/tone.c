#include <math.h>
#include "esp_log.h"
#include "esp_err.h"

#include "esp_dsp.h"

#define TWO_PI 6.2831853f
// 单音幅度，相对最大幅度1（24位时是2^13-1）的比值。建议幅度比 0.05
#define TONE_AMP 0.05f
// 默认采样率为 48kHz
#define TONE_DEFAULT_FREQ 48000
// 生成单帧正弦音频最大缓冲区大小，即单帧包含最大多少个数，一般为 DMA_FRAME_NUM
#define TONE_MAX_SIZE 960

/* 全局变量 参数 */
static uint32_t tone_sample_rate = TONE_DEFAULT_FREQ;

// 上一次生成时（频率改变前）指定的频率
static float last_freq = 0.0f;

// static 第一次生成后结束的相位会一直保存，下一次生成时继续累加，保证相位连续性。 
static float phase = 0.0f;

// 步长，取决于要生成的正弦波的频率和采样率 step = freq / tone_sample_rate
static float step = 0.0f;

// 当前相位对应的正弦表的索引
static uint16_t phase_index = 0;

// 存储一个周期的正弦值（最终发给I2S的数据，不是 float），如果频率不变，就不必重复生成数据。下面的限定使得 TONE_MAX_SIZE 个数据点至少可以刚好覆盖一个周期
static int32_t f_sin[TONE_MAX_SIZE] = {0};
// 正弦表实际大小（只存储一个周期）
static uint16_t f_sin_size = 0;

/* 
 * 生成不同频率的单音正弦波进行测试。使用相位累加器的思路。
 * 这个相位不是 rad，而是 0~1 的归一化相位，是对 2pi 的分割。最小相位差（分割区间） step = freq / sample_rate ，sinf(2 * pi * phase) 得到正弦波的值。
 * 每次应传入大小为一帧 size = DMA_FRAME_NUM 的缓冲区，生成如此大小的缓冲区后一次性传入函数 i2s_channel_write
 * 一帧的数据深度必须是 24 位（3字节）
*/
esp_err_t tone_generate(uint8_t* buf, uint16_t buf_size, float freq)
{
    if (freq > tone_sample_rate / 4.0f) {
        ESP_LOGE("tone_generate", "Frequency nearly exceeds Nyquist limit");
        return ESP_ERR_INVALID_ARG;
    }
    // 如果频率太低，会导致一帧内无法生成一个完整的波形，即 buf_size * step < 1 ，虽然一帧内无法生成一个完整的波形影响不大，但是就是不想
    if (freq < tone_sample_rate / buf_size) {
        ESP_LOGE("tone_generate", "Frequency too low");
        return ESP_ERR_INVALID_ARG;
    }
    if (buf_size > TONE_MAX_SIZE)
    {
        ESP_LOGE("tone_generate", "Size exceeds maximum buffer size");
        return ESP_ERR_INVALID_ARG;
    }

    // 记录当前存储到缓冲区的哪个索引
    uint16_t buf_index = 0;
    
    // 如果频率不变，就不必重复生成数据
    if (freq != last_freq) {
        // 更新步长和频率
        step = freq / tone_sample_rate;
        last_freq = freq;

        float new_phase = 0.0f;

        // 生成一周期正弦值，理论上一个周期包含的数据数 <= buf_size
        for (; buf_index < buf_size; buf_index++) {
            // 生成的正弦值，认为 1 对应满刻度（24位时是2^13-1）。
            // 选择 TONE_AMP = 0.25f 即为最大幅度的 1/4
            // 相位在原来 phase 的基础上增加，保证相位连续性
            float s = TONE_AMP * sinf(TWO_PI * new_phase + phase);
            // 24 位满刻度即为 8388607 。这里得到具体发给 MAX98357 的 24 位数据
            int32_t v = (int32_t)(s * 8388607.0f);
            // 重新生成表，相位索引从 0 开始
            f_sin[buf_index] = v;

            // 生成的值顺便传入缓冲区
            buf[3 * buf_index]     = (uint8_t)(v & 0xFF);
            buf[3 * buf_index + 1] = (uint8_t)((v >> 8) & 0xFF);
            buf[3 * buf_index + 2] = (uint8_t)((v >> 16) & 0xFF);

            // 相位累加。不论频率是否改变，都要累加相位，保证相位连续性。
            new_phase += step;
            // 如果 new_phase >= 1.0f 说明已经完整生成了一个周期，可以停止生成开始查表
            // 存在临界情况，同时满足 buf_index == buf_size - 1 且 new_phase + step >= 1 。已经限定使得 TONE_MAX_SIZE 个数据点至少可以刚好覆盖一个周期
            if (new_phase >= 1.0f || buf_index == buf_size - 1)
            {
                // 得到正弦表实际大小
                f_sin_size = buf_index + 1;

                // 更新当前相位
                phase += new_phase;
                if (phase >= 1.0f) phase -= 1.0f;
                // 重新生成表后，相位索引更新为 0 ，重新建立 phase 与 phase_index 对应关系
                phase_index = 0;

                break;
            }
        }
    }

    // 频率不变，或者已生成完一周期数据，则开始查表
    for (; buf_index < buf_size; buf_index++) {
        // 查表
        int32_t v = f_sin[phase_index];

        // 相位索引累加。
        phase_index++;
        if (phase_index >= f_sin_size) phase_index = 0;
        // 相位累加。不论频率是否改变，都要累加相位，保证相位连续性。
        phase += step;
        if (phase >= 1.0f) phase -= 1.0f;

        buf[3 * buf_index]     = (uint8_t)(v & 0xFF);
        buf[3 * buf_index + 1] = (uint8_t)((v >> 8) & 0xFF);
        buf[3 * buf_index + 2] = (uint8_t)((v >> 16) & 0xFF);
    }

    return ESP_OK;
}

// 修改采样率
esp_err_t tone_change_sample_rate(uint32_t sample_rate)
{
    tone_sample_rate = sample_rate;
    return ESP_OK;
}
