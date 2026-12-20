#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>

#define SETTINGS_INI_PATH       "/settings/settings.ini"
#define SETTINGS_PATH_SIZE      64U  /* 63 байта пути + '\0'. */

typedef struct
{
    uint8_t alarm_volume;                    /* 50..110 */
    uint8_t fire_volume;                     /* 50..110 */
    uint8_t linein_volume;                   /* 0..100 % */
    uint16_t receive_time;                   /* 0..200 с */
    char alarm_file[SETTINGS_PATH_SIZE];
    char fire_file[SETTINGS_PATH_SIZE];
} settings_t;

/* Все параметры из INI или вся структура по умолчанию.
 * Если SD недоступна, возвращаются настройки по умолчанию без вызовов FatFs. */
settings_t settings_read(void);

#endif
