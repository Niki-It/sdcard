#pragma once

#include <stdbool.h>
#include "ff.h"

typedef struct
{
    const char *filename;
    const char *temporary;
    const char *backup;
} record_file_paths_t;

extern const record_file_paths_t record_files[2];

bool record_files_recover(void);
bool record_phrase_available(const char *filename);
FRESULT record_recover_file(const record_file_paths_t *paths);
FRESULT record_discard_file(const record_file_paths_t *paths);
/* При неудачной замене восстанавливает прежнюю запись.
 * Возвращает ошибку, если состояние файлов осталось неопределённым. */
FRESULT record_finish_file(const record_file_paths_t *paths, bool *invalid);
