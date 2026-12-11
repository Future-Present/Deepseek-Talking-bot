#ifndef TONE_H
#define TONE_H  

esp_err_t tone_change_sample_rate(uint32_t sample_rate);
esp_err_t tone_generate(uint8_t* buf, uint16_t size, float freq);

#endif // TONE_H