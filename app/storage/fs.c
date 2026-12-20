#include "fs.h"
#include "sdio/sdio.h"
#include <stdio.h>

#define SD_IDLE_POLL_MS 1000U

extern void diskio_set_sd_card(sd_card_info_t *info);

sd_card_info_t card_info;
static bool sd_available;
static BYTE work[FF_MAX_SS];
FATFS fs;

bool sd_is_available(void)
{
    return sd_available;
}

void sd_mark_unavailable(void)
{
    sd_available = false;
    diskio_set_sd_card(NULL);
    /* Снять регистрацию тома без обращения к носителю. */
    f_mount(NULL, "", 0);
}

FRESULT fs_check_result(FRESULT result)
{
    if (sd_available && (result == FR_DISK_ERR || result == FR_NOT_READY ||
                         result == FR_NOT_ENABLED))
    {
        sd_mark_unavailable();
    }
    return result;
}

static FRESULT mount_volume(bool allow_format)
{
    if (disk_initialize(0) & STA_NOINIT) {
        return FR_NOT_READY;
    }

    FRESULT res = f_mount(&fs, "", 1);

    if (res == FR_OK) {
        return FR_OK;
    }

    /*
     * Форматируем только если файловая система не найдена.
     * Другие ошибки не считаем доказательством отсутствия ФС.
     */
    if (res != FR_NO_FILESYSTEM || !allow_format) {
        return res;
    }

    /* Снимаем регистрацию файловой системы перед форматированием. */
    f_mount(NULL, "", 0);

    MKFS_PARM opt = {
        .fmt = FM_ANY | FM_SFD,
        .n_fat = 0,
        .au_size = 0,
        .n_root = 0
    };

    res = f_mkfs("", &opt, work, sizeof(work));

    if (res != FR_OK) {
        return res;
    }

    return f_mount(&fs, "", 1);
}

FRESULT fs_unit(bool allow_format)
{
    sd_status_t status = sd_init(&card_info);
    if (status != SD_OK)
    {
        printf("SD init error: %d\r\n", (int)status);
        sd_mark_unavailable();
        return FR_NOT_READY;
    }

    diskio_set_sd_card(&card_info);
    FRESULT result = mount_volume(allow_format);
    if (result == FR_OK)
        sd_available = true;
    else
    {
        printf("SD mount error: %d\r\n", (int)result);
        sd_mark_unavailable();
    }
    return result;
}

void fs_poll(uint32_t now_ms)
{
    static uint32_t last_poll_ms;
    if (!sd_available || (uint32_t)(now_ms - last_poll_ms) < SD_IDLE_POLL_MS)
        return;

    last_poll_ms = now_ms;
    if (sdio_ll_cmd(SD_CMD13, card_info.rca << 16, SD_RESP_SHORT_CRC) != SD_OK)
        sd_mark_unavailable();
}
