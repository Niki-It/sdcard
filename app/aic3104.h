#ifndef AIC3104_H
#define AIC3104_H

#include <stdint.h>
#include <stdbool.h>

#define AIC3104_I2C_ADDR    0x18
#define AIC3104_RESET_PORT  GPIOC
#define AIC3104_RESET_PIN   LL_GPIO_PIN_7

/**
 * @brief Инициализация пина RESET и выполнение аппаратного сброса кодека
 */
void aic3104_init(void);
void aic3104_soft_reset();
/**
 * @brief Проверка присутствия кодека на шине I2C
 * @return 0 если кодек ответил, -2 если NACK
 */
int8_t aic3104_ping(void);

/**
 * @brief Запись значения в регистр кодека
 */
void aic3104_write_reg(uint8_t reg, uint8_t val);

/**
 * @brief Чтение значения регистра кодека
 * @return Значение регистра, 0xFF при ошибке
 */
uint8_t aic3104_read_reg(uint8_t reg);

void aic3104_init_clocking(void);
void aic3104_line1lp_hplout_bypass(uint8_t hardware);
void aic3104_line1rp_hprout_bypass(uint8_t hardware);
void aic3104_line1lp_hplout_bypass_stop(void);
void aic3104_line1rp_hprout_bypass_stop(void);
/* false on I2C error: caller must keep OPER muted. */
bool aic3104_line1lp_right_lop_bypass(uint8_t hardware);
void aic3104_line1lp_right_lop_bypass_stop(void);
void aic3104_line1lp_i2s(void);
void aic3104_i2s_hprout(uint8_t hardware);
void aic3104_i2s_hplout(uint8_t hardware);
bool aic3104_i2s_right_lop(uint8_t hardware);
void aic3104_i2s_hprout_stop(void);
void aic3104_i2s_hplout_stop(void);
void aic3104_i2s_right_lop_stop(void);

/* Битовая маска конкретных маршрутов (канал 1 = HPROUT). */
#define AIC3104_VOLUME_BYPASS_1 0x01U
#define AIC3104_VOLUME_BYPASS_2 0x02U
#define AIC3104_VOLUME_I2S_1    0x04U
#define AIC3104_VOLUME_I2S_2    0x08U
#define AIC3104_VOLUME_RECEIVE  0x10U

/* Конфигурация громкости. Один код ослабления = номинально 0,5 дБ.
 * Все значения неотрицательные: код 10 соответствует -5 дБ.
 * 0 ступеней ослабления = максимум, STEP_COUNT = минимум громкости.
 * Коды 118..127 означают Mute и не входят в диапазон регулировки. */
#define AIC3104_VOLUME_MAX_CODE        117U
/* С D7 получается 0xF6. Значение 0xFF оставляем для ошибки чтения. */
#define AIC3104_VOLUME_MUTE_CODE       118U
#ifndef AIC3104_VOLUME_STEP_CODE
#define AIC3104_VOLUME_STEP_CODE       4U  /* 2 дБ */
#endif
#ifndef AIC3104_VOLUME_STEP_COUNT
#define AIC3104_VOLUME_STEP_COUNT      15U
#endif
#ifndef AIC3104_VOLUME_FILE_BASE_CODE
#define AIC3104_VOLUME_FILE_BASE_CODE  10U /* -5 дБ */
#endif
#ifndef AIC3104_VOLUME_BYPASS_BASE_CODE
#define AIC3104_VOLUME_BYPASS_BASE_CODE 0U /* 0 дБ */
#endif

#if AIC3104_VOLUME_STEP_CODE < 1 || AIC3104_VOLUME_STEP_CODE > AIC3104_VOLUME_MAX_CODE || \
    AIC3104_VOLUME_STEP_COUNT < 1 || AIC3104_VOLUME_STEP_COUNT > AIC3104_VOLUME_MAX_CODE
#error "Invalid AIC3104 volume step/count"
#endif
#if AIC3104_VOLUME_FILE_BASE_CODE < 0 || AIC3104_VOLUME_FILE_BASE_CODE > AIC3104_VOLUME_MAX_CODE || \
    AIC3104_VOLUME_BYPASS_BASE_CODE < 0 || AIC3104_VOLUME_BYPASS_BASE_CODE > AIC3104_VOLUME_MAX_CODE
#error "Invalid AIC3104 volume base code"
#endif
#define AIC3104_VOLUME_FILE_MIN_CODE \
    (AIC3104_VOLUME_FILE_BASE_CODE + AIC3104_VOLUME_STEP_CODE * AIC3104_VOLUME_STEP_COUNT)
#define AIC3104_VOLUME_BYPASS_MIN_CODE \
    (AIC3104_VOLUME_BYPASS_BASE_CODE + AIC3104_VOLUME_STEP_CODE * AIC3104_VOLUME_STEP_COUNT)
#if AIC3104_VOLUME_FILE_MIN_CODE > AIC3104_VOLUME_MAX_CODE || \
    AIC3104_VOLUME_BYPASS_MIN_CODE > AIC3104_VOLUME_MAX_CODE
#error "AIC3104 volume range exceeds non-mute codes 0..117"
#endif

/* Преобразование логической ступени в код ослабления без D7.
 * Некорректная ступень ограничивается минимумом громкости. */
uint8_t aic3104_volume_code(bool file_playback, uint8_t attenuation_step);
/* Шаговые функции работают с логической ступенью, I2C не используют.
 * false: граница или неверный аргумент, значение не изменяется. */
bool aic3104_volume_step_up(uint8_t *attenuation_step);
bool aic3104_volume_step_down(uint8_t *attenuation_step);
/* Код 0..117 задаёт ослабление, 118 оставляет маршрут включённым без звука. */
bool aic3104_apply_volume(uint8_t routes, uint8_t hardware);

#endif
