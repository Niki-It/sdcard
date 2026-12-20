#pragma once

#include <stdint.h>

/* Частота при старте без файла. При переключении сохраняется частота I2S. */
#define SINE_SAMPLE_RATE    48000U
#define SINE_TABLE_SIZE     1200U
#define SIREN_FREQ_MIN      600U
#define SIREN_FREQ_MAX      1200U
#define SIREN_RISE_MS       1000U
#define SIREN_FALL_MS       2000U

/* Моно PCM16 без дополнительного ослабления. Уровень ALERT / ACHTUNG
 * задаёт кодек при входе в режим. При смене источника он сохраняется. */
void siren_init(uint32_t sample_rate);
void siren_generate(int16_t *dst, uint32_t count);
void siren_reset(void);
