#pragma once

#include <stdint.h>
#include "ff.h"
#include "../lib/FatFs/src/diskio.h"
#include "string.h"
#include "stdbool.h"

extern FATFS fs;

/* Инициализация карты и монтирование при включении. */
FRESULT fs_unit(bool allow_format);
/* Вызывать в простое, когда нет открытых файлов воспроизведения и записи. */
void fs_poll(uint32_t now_ms);

/* Последнее известное состояние карты. Запрос не обращается к SDIO. */
bool sd_is_available(void);
void sd_mark_unavailable(void);

/* Только для результатов операций FatFs. Возвращает исходный код ошибки. */
FRESULT fs_check_result(FRESULT result);
