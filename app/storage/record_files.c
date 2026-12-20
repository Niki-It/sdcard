#include "record_files.h"
#include "fs.h"
#include "media/wav_format.h"
#include <stdio.h>
#include <string.h>

#define RECORD_1_FILENAME           "frase1.wav"
#define RECORD_2_FILENAME           "frase2.wav"
#define RECORD_1_TEMP_FILENAME      "FR1TMP.WAV"
#define RECORD_2_TEMP_FILENAME      "FR2TMP.WAV"
#define RECORD_1_BACKUP_FILENAME    "FR1BAK.WAV"
#define RECORD_2_BACKUP_FILENAME    "FR2BAK.WAV"

const record_file_paths_t record_files[2] =
{
    {RECORD_1_FILENAME, RECORD_1_TEMP_FILENAME, RECORD_1_BACKUP_FILENAME},
    {RECORD_2_FILENAME, RECORD_2_TEMP_FILENAME, RECORD_2_BACKUP_FILENAME}
};

bool record_phrase_available(const char *filename)
{
    FILINFO info;
    FRESULT result = fs_check_result(f_stat(filename, &info));
    if (result == FR_OK && !(info.fattrib & AM_DIR) && info.fsize > WAV_PCM_HEADER_BYTES)
        return true;

    printf("PHRASE UNAVAILABLE: %s (%d)\r\n", filename, (int)result);
    return false;
}

static FRESULT record_file_exists(const char *filename, bool *exists)
{
    FILINFO info;
    FRESULT result = fs_check_result(f_stat(filename, &info));

    if (result == FR_NO_FILE)
    {
        *exists = false;
        return FR_OK;
    }

    if (result != FR_OK) return result;
    if ((info.fattrib & AM_DIR) != 0U) return FR_DENIED;

    *exists = true;
    return FR_OK;
}

FRESULT record_discard_file(const record_file_paths_t *paths)
{
    bool exists = false;
    FRESULT result = record_file_exists(paths->temporary, &exists);

    if (result != FR_OK || !exists) return result;

    return fs_check_result(f_unlink(paths->temporary));
}

static FRESULT record_file_complete(const char *filename, bool *complete)
{
    *complete = false;

    FILINFO info;
    FRESULT result = fs_check_result(f_stat(filename, &info));

    if (result != FR_OK) return result;
    if (info.fsize <= WAV_PCM_HEADER_BYTES) return FR_OK;

    FIL file;
    result = fs_check_result(f_open(&file, filename, FA_READ));

    if (result != FR_OK) return result;

    uint8_t header[WAV_PCM_HEADER_BYTES];
    UINT bytes_read = 0U;
    result = fs_check_result(f_read(&file, header, sizeof(header), &bytes_read));

    if (!sd_is_available()) return result;
    FRESULT close_result = fs_check_result(f_close(&file));

    if (result == FR_OK) result = close_result;
    if (result != FR_OK) return result;
    if (bytes_read != sizeof(header)) return FR_OK;

    if (memcmp(&header[0], "RIFF", 4U) != 0 ||
        memcmp(&header[8], "WAVE", 4U) != 0 ||
        memcmp(&header[12], "fmt ", 4U) != 0 ||
        memcmp(&header[36], "data", 4U) != 0) return FR_OK;

    uint32_t data_bytes = (uint32_t)header[40] |
                          ((uint32_t)header[41] << 8U) |
                          ((uint32_t)header[42] << 16U) |
                          ((uint32_t)header[43] << 24U);

    *complete = data_bytes > 0U && (FSIZE_t)data_bytes <= info.fsize - WAV_PCM_HEADER_BYTES;
    return FR_OK;
}

FRESULT record_recover_file(const record_file_paths_t *paths)
{
    bool backup_exists = false;
    bool original_exists = false;
    FRESULT result = record_file_exists(paths->backup, &backup_exists);

    if (result != FR_OK) return result;

    if (backup_exists)
    {
        result = record_file_exists(paths->filename, &original_exists);

        if (result != FR_OK) return result;

        if (!original_exists)
        {
            result = fs_check_result(f_rename(paths->backup, paths->filename));
        }
        else
        {
            bool complete = false;
            result = record_file_complete(paths->filename, &complete);

            if (result != FR_OK) return result;

            if (!complete)
            {
                result = fs_check_result(f_unlink(paths->filename));

                if (result == FR_OK)
                {
                    result = fs_check_result(f_rename(paths->backup, paths->filename));
                }
            }
            else
            {
                result = fs_check_result(f_unlink(paths->backup));
            }
        }

        if (result != FR_OK) return result;

        printf("RECORD RECOVERY: %s\r\n", paths->filename);
    }

    return record_discard_file(paths);
}

bool record_files_recover(void)
{
    bool ok = true;
    for (unsigned i = 0U; i < 2U && sd_is_available(); ++i)
    {
        FRESULT result = record_recover_file(&record_files[i]);
        if (result != FR_OK)
        {
            printf("RECORD RECOVERY ERROR: %s (%d)\r\n", record_files[i].filename, (int)result);
            ok = false;
        }
    }
    return ok;
}

static FRESULT record_commit_file(const record_file_paths_t *paths)
{
    bool original_exists = false;
    bool backup_exists = false;
    bool complete = false;
    FRESULT result = record_file_complete(paths->temporary, &complete);

    if (result != FR_OK) return result;
    if (!complete) return FR_DENIED;

    result = record_file_exists(paths->filename, &original_exists);

    if (result != FR_OK) return result;

    result = record_file_exists(paths->backup, &backup_exists);

    if (result != FR_OK) return result;
    if (backup_exists) return FR_EXIST;

    if (original_exists)
    {
        result = fs_check_result(f_rename(paths->filename, paths->backup));

        if (result != FR_OK) return result;
    }

    result = fs_check_result(f_rename(paths->temporary, paths->filename));

    if (result != FR_OK)
    {
        if (original_exists && sd_is_available())
        {
            FRESULT rollback = fs_check_result(f_rename(paths->backup, paths->filename));

            if (rollback != FR_OK)
            {
                printf("RECORD ROLLBACK ERROR: %d\r\n", (int)rollback);
            }
        }

        return result;
    }

    if (original_exists)
    {
        FRESULT cleanup = fs_check_result(f_unlink(paths->backup));

        if (cleanup != FR_OK)
        {
            printf("RECORD BACKUP CLEANUP ERROR: %d\r\n", (int)cleanup);
            if (!sd_is_available()) return cleanup;
        }
    }

    return FR_OK;
}

FRESULT record_finish_file(const record_file_paths_t *paths, bool *invalid)
{
    if (!sd_is_available()) return FR_NOT_READY;
    if (*invalid) return record_discard_file(paths);

    FRESULT result = record_commit_file(paths);
    if (result == FR_OK) return FR_OK;

    *invalid = true;
    printf("RECORD COMMIT ERROR: %d\r\n", (int)result);
    return sd_is_available() ? record_recover_file(paths) : result;
}
