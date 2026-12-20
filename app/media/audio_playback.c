#include "audio_playback.h"
#include "storage/fs.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include "stdio.h"

#include "stm32f4xx.h"

#include "audio_pcm.h"
#include "wav_decoder.h"
#include "mp3_decoder.h"
#include "siren_pcm.h"

#include "i2s/i2s2.h"
#include "circular/ring.h"

#define AUDIO_READ_BLOCKS       4U
#define AUDIO_PREFILL_BLOCKS    4U
#define AUDIO_PCM_FRAME_BYTES   4U

extern ring_t audio_ring;

_Static_assert(
    I2S_AUDIO_BLOCK_BYTES % AUDIO_PCM_FRAME_BYTES == 0U,
    "Audio block must contain complete PCM frames"
);

_Static_assert(
    AUDIO_READ_BLOCKS <= I2S_AUDIO_BLOCK_COUNT,
    "Read batch exceeds ring capacity"
);

_Static_assert(
    AUDIO_PREFILL_BLOCKS >= 2U &&
    AUDIO_PREFILL_BLOCKS <= I2S_AUDIO_BLOCK_COUNT,
    "Invalid prefill size"
);

typedef struct
{
    FIL file;

    bool file_open;
    bool owns_i2s;
    bool decoder_active;
    bool siren_mode;
    bool loop_has_pcm;
    uint32_t sample_rate;

    audio_format_t format;
    audio_playback_state_t state;
    FRESULT error;

    uint8_t *destination;
    uint32_t reserved_bytes;
    uint32_t written_bytes;
} audio_playback_context_t;

static audio_playback_context_t playback;


static uint32_t irq_lock(void)
{
    uint32_t key = __get_PRIMASK();

    __disable_irq();
    __DMB();

    return key;
}


static void irq_unlock(uint32_t key)
{
    __DMB();
    __set_PRIMASK(key);
}


static FRESULT decoder_prepare(void)
{
    switch (playback.format)
    {
        case AUDIO_FORMAT_WAV:
            return wav_decoder_prepare(&playback.file);

        case AUDIO_FORMAT_MP3:
            return mp3_decoder_prepare(&playback.file);

        default:
            return FR_INVALID_PARAMETER;
    }
}


/* Моно PCM16 -> одинаковые левый и правый каналы I2S.
 * Один шаг генератора на кадр. Большой промежуточный буфер не нужен. */
static void siren_read_pcm(uint8_t *dst, uint32_t capacity, audio_pcm_result_t *pcm)
{
    int16_t mono[64];
    uint32_t frames = capacity / AUDIO_PCM_FRAME_BYTES;
    while (frames != 0U)
    {
        uint32_t count = frames > 64U ? 64U : frames;
        siren_generate(mono, count);
        for (uint32_t i = 0U; i < count; ++i)
        {
            int16_t stereo[2] = {mono[i], mono[i]};
            memcpy(dst, stereo, sizeof(stereo));
            dst += sizeof(stereo);
        }
        frames -= count;
    }
    pcm->bytes = capacity;
    pcm->end = false;
}

static FRESULT decoder_read_pcm(
    uint8_t *destination,
    uint32_t capacity,
    audio_pcm_result_t *result
)
{
    switch (playback.format)
    {
        case AUDIO_FORMAT_SIREN:
            siren_read_pcm(destination, capacity, result);
            return FR_OK;

        case AUDIO_FORMAT_WAV:
            return wav_decoder_read_pcm(
                destination,
                capacity,
                result
            );

        case AUDIO_FORMAT_MP3:
            return mp3_decoder_read_pcm(
                destination,
                capacity,
                result
            );

        default:
            return FR_INVALID_PARAMETER;
    }
}


static void decoder_close(void)
{
    switch (playback.format)
    {
        case AUDIO_FORMAT_WAV:
            wav_decoder_close();
            break;

        case AUDIO_FORMAT_MP3:
            mp3_decoder_close();
            break;

        default:
            break;
    }
}


static void reset_reservation(void)
{
    playback.destination = NULL;
    playback.reserved_bytes = 0U;
    playback.written_bytes = 0U;
}


/* Освобождение файла отдельно от остановки TX. При переходе на генератор
 * резерв кольца, опубликованные блоки и работа DMA остаются нетронутыми. */
static FRESULT release_file(FRESULT result)
{
    if (playback.decoder_active)
    {
        decoder_close();
        playback.decoder_active = false;
    }

    /* Декодеры передают FR_DISK_ERR от FatFs. FR_NOT_READY возможен и у I2S. */
    if (result == FR_DISK_ERR && sd_is_available())
        sd_mark_unavailable();

    if (playback.file_open)
    {
        FRESULT close_result = sd_is_available()
            ? fs_check_result(f_close(&playback.file)) : FR_NOT_READY;

        if (close_result == FR_OK || !sd_is_available())
        {
            playback.file_open = false;
            playback.file.obj.fs = NULL;
        }

        if (result == FR_OK)
        {
            result = close_result;
        }
    }

    return result;
}

static void switch_to_siren(FRESULT reason)
{
    (void)release_file(reason);
    playback.format = AUDIO_FORMAT_SIREN;
    siren_init(playback.sample_rate);
    printf("SIREN: PCM fallback, reason=%d, rate=%lu\r\n",
           (int)reason, (unsigned long)playback.sample_rate);
}

static FRESULT finish_playback(
    FRESULT result,
    audio_playback_state_t final_state
)
{
    /*
     * Сначала прекращаем доступ IRQ к кольцу.
     */
    if (playback.owns_i2s)
    {
        i2s_stop();

        if (result == FR_OK && i2s_tx_has_error())
        {
            result = FR_INT_ERR;
        }

        if (playback.destination != NULL)
        {
            if (!ring_cancel_reserve(&audio_ring) &&
                result == FR_OK)
            {
                result = FR_INT_ERR;
            }
        }

        reset_reservation();

        if (!ring_clear(&audio_ring) && result == FR_OK)
        {
            result = FR_INT_ERR;
        }

        playback.owns_i2s = false;
    }

    result = release_file(result);
    playback.error = result;

    playback.state = result == FR_OK
        ? final_state
        : AUDIO_PLAYBACK_ERROR;

    return result;
}


/*
 * Получает новый резерв либо сообщает, что пока
 * недостаточно свободного места.
 *
 * Индекс записи меняет только audio_playback.
 * IRQ извлекает опубликованные блоки.
 */
static FRESULT reserve_batch(bool *available)
{
    *available = false;

    if (playback.destination != NULL)
    {
        *available = true;
        return FR_OK;
    }

    uint32_t key = irq_lock();

    if (ring_free_count(&audio_ring) < AUDIO_READ_BLOCKS)
    {
        irq_unlock(key);
        return FR_OK;
    }

    if (audio_ring.write_index >= audio_ring.block_count)
    {
        irq_unlock(key);
        return FR_INT_ERR;
    }

    uint32_t contiguous =
        audio_ring.block_count - audio_ring.write_index;

    uint32_t blocks = AUDIO_READ_BLOCKS;

    if (blocks > contiguous)
    {
        blocks = contiguous;
    }

    uint8_t *destination = NULL;

    bool reserved = ring_reserve(
        &audio_ring,
        blocks,
        &destination
    );

    irq_unlock(key);

    if (!reserved)
    {
        return FR_INT_ERR;
    }

    playback.destination = destination;
    playback.reserved_bytes =
        blocks * I2S_AUDIO_BLOCK_BYTES;
    playback.written_bytes = 0U;

    *available = true;
    return FR_OK;
}


/*
 * Публикует полностью заполненный резерв.
 * При end публикует только необходимые блоки.
 */
static FRESULT publish_batch(bool end)
{
    uint32_t bytes = playback.written_bytes;

    uint32_t blocks = bytes / I2S_AUDIO_BLOCK_BYTES;

    if (bytes % I2S_AUDIO_BLOCK_BYTES != 0U)
    {
        blocks++;
    }

    uint32_t published_bytes =
        blocks * I2S_AUDIO_BLOCK_BYTES;

    if (published_bytes > bytes)
    {
        memset(
            playback.destination + bytes,
            0,
            published_bytes - bytes
        );
    }

    /*
     * Публикация последней порции и флаг EOF должны
     * быть видны IRQ как одно изменение.
     *
     * Здесь нет чтения SD, декодирования или memset.
     */
    uint32_t key = irq_lock();

    bool committed = ring_commit(&audio_ring, blocks);

    if (committed && end)
    {
        i2s_tx_finish();
    }

    irq_unlock(key);

    if (!committed)
    {
        return FR_INT_ERR;
    }

    reset_reservation();
    return FR_OK;
}


static FRESULT start_output(bool end)
{
    if (ring_count(&audio_ring) == 0U)
    {
        if (end)
        {
            return finish_playback(
                FR_OK,
                AUDIO_PLAYBACK_DONE
            );
        }

        return FR_OK;
    }

    if (!end &&
        ring_count(&audio_ring) < AUDIO_PREFILL_BLOCKS)
    {
        return FR_OK;
    }

    if (i2s_tx_init() != 0 || i2s_start() != 0)
    {
        return finish_playback(
            FR_INT_ERR,
            AUDIO_PLAYBACK_ERROR
        );
    }

    playback.state = end
        ? AUDIO_PLAYBACK_DRAINING
        : AUDIO_PLAYBACK_PLAYING;

    return FR_OK;
}


static uint32_t decoder_sample_rate(void)
{
    return playback.format == AUDIO_FORMAT_MP3
        ? mp3_decoder_get_sample_rate() : wav_decoder_get_sample_rate();
}

static FRESULT open_audio_file(const TCHAR *filename)
{
    if (!sd_is_available()) return FR_NOT_READY;
    if (playback.file_open) return FR_DENIED;
    if (filename == NULL || filename[0] == 0) return FR_INVALID_NAME;

    const char *ext = strrchr(filename, '.');
    if (ext == NULL) return FR_INVALID_NAME;
    if (strcasecmp(ext, ".wav") == 0) playback.format = AUDIO_FORMAT_WAV;
    else if (strcasecmp(ext, ".mp3") == 0) playback.format = AUDIO_FORMAT_MP3;
    else return FR_INVALID_PARAMETER;

    FRESULT result = fs_check_result(f_open(&playback.file, filename, FA_READ));
    if (result != FR_OK) return result;

    playback.file_open = true;
    playback.decoder_active = true; /* Очистить и частично подготовленный декодер. */
    result = decoder_prepare();
    if (result != FR_OK) return result;

    uint32_t rate = decoder_sample_rate();
    /* Неподдерживаемая частота файла не является ошибкой карты или I2S. */
    if (rate != 32000U && rate != 44100U && rate != 48000U)
        return FR_INVALID_PARAMETER;

    playback.sample_rate = rate;
    return FR_OK;
}

static FRESULT start_playback(const TCHAR *filename, bool siren_mode)
{
    if (audio_playback_is_active() || playback.owns_i2s || i2s_is_busy() ||
        (playback.file_open && !siren_mode))
        return FR_DENIED;

    if (audio_ring.storage == NULL ||
        audio_ring.block_size != I2S_AUDIO_BLOCK_BYTES ||
        audio_ring.block_count != I2S_AUDIO_BLOCK_COUNT)
        return FR_INVALID_PARAMETER;

    playback.state = AUDIO_PLAYBACK_IDLE;
    playback.error = FR_OK;
    playback.siren_mode = siren_mode;
    playback.loop_has_pcm = false;
    playback.sample_rate = SINE_SAMPLE_RATE;
    reset_reservation();

    FRESULT result = open_audio_file(filename);
    if (result != FR_OK)
    {
        if (!siren_mode) return finish_playback(result, AUDIO_PLAYBACK_ERROR);
        switch_to_siren(result);
    }

    /* Ошибки самого тракта нельзя исправить заменой источника PCM. */
    if (i2s_set_sample_rate(playback.sample_rate) != 0 || i2s_tx_prepare() != 0)
        return finish_playback(FR_NOT_READY, AUDIO_PLAYBACK_ERROR);

    playback.owns_i2s = true;
    playback.state = AUDIO_PLAYBACK_PREFILL;
    return FR_OK;
}

FRESULT audio_playback_start(const TCHAR *filename)
{
    if (!sd_is_available()) return FR_NOT_READY;
    return start_playback(filename, false);
}

FRESULT audio_playback_start_siren(const TCHAR *filename)
{
    return start_playback(filename, true);
}

static FRESULT read_source_pcm(uint8_t *dst, uint32_t capacity, audio_pcm_result_t *pcm)
{
    FRESULT result = decoder_read_pcm(dst, capacity, pcm);

    if (result == FR_OK &&
        (pcm->bytes > capacity || pcm->bytes % AUDIO_PCM_FRAME_BYTES != 0U))
        result = FR_INT_ERR;

    if (!playback.siren_mode || playback.format == AUDIO_FORMAT_SIREN) return result;

    if (result != FR_OK)
    {
        /* Декодер мог частично записать данные до возврата ошибки.
         * Перезаписываем только текущую порцию, ранее готовый PCM оставляем. */
        switch_to_siren(result);
        siren_read_pcm(dst, capacity, pcm);
        return FR_OK;
    }

    if (pcm->bytes != 0U) playback.loop_has_pcm = true;
    if (!pcm->end) return FR_OK;

    /* Оба декодера при prepare возвращаются к началу файла.
     * Для тревоги не передаём EOF в I2S и не перезапускаем кодек.
     * Пустой файл не должен зациклить предварительное заполнение. */
    pcm->end = false;
    result = playback.loop_has_pcm ? decoder_prepare() : FR_INVALID_PARAMETER;
    playback.loop_has_pcm = false;
    if (result == FR_OK && decoder_sample_rate() != playback.sample_rate)
        result = FR_INVALID_PARAMETER;

    if (result != FR_OK)
    {
        switch_to_siren(result);
        audio_pcm_result_t tail;
        siren_read_pcm(dst + pcm->bytes, capacity - pcm->bytes, &tail);
        pcm->bytes += tail.bytes;
    }
    return FR_OK;
}

FRESULT audio_playback_task(void)
{
    if (playback.state == AUDIO_PLAYBACK_ERROR)
    {
        return playback.error;
    }

    if (!audio_playback_is_active())
    {
        return FR_OK;
    }

    if (playback.format != AUDIO_FORMAT_SIREN && !sd_is_available())
    {
        if (!playback.siren_mode)
            return finish_playback(FR_NOT_READY, AUDIO_PLAYBACK_ERROR);
        switch_to_siren(FR_NOT_READY);
    }

    if (i2s_tx_has_error())
    {
        return finish_playback(
            FR_INT_ERR,
            AUDIO_PLAYBACK_ERROR
        );
    }

    if (playback.state == AUDIO_PLAYBACK_DRAINING)
    {
        if (i2s_tx_is_done())
        {
            return finish_playback(
                FR_OK,
                AUDIO_PLAYBACK_DONE
            );
        }

        return FR_OK;
    }

    bool available = false;

    FRESULT result = reserve_batch(&available);

    if (result != FR_OK)
    {
        return finish_playback(
            result,
            AUDIO_PLAYBACK_ERROR
        );
    }

    if (!available)
    {
        return FR_OK;
    }

    uint32_t capacity =
        playback.reserved_bytes - playback.written_bytes;

    audio_pcm_result_t pcm = {0};

    result = read_source_pcm(
        playback.destination + playback.written_bytes,
        capacity,
        &pcm
    );

    if (result != FR_OK)
    {
        return finish_playback(
            result,
            AUDIO_PLAYBACK_ERROR
        );
    }

    if (i2s_tx_has_error())
    {
        return finish_playback(
            FR_INT_ERR,
            AUDIO_PLAYBACK_ERROR
        );
    }

    playback.written_bytes += pcm.bytes;

    bool batch_full =
        playback.written_bytes == playback.reserved_bytes;

    if (!batch_full && !pcm.end)
    {
        return FR_OK;
    }

    result = publish_batch(pcm.end);

    if (result != FR_OK)
    {
        return finish_playback(
            result,
            AUDIO_PLAYBACK_ERROR
        );
    }

    if (playback.state == AUDIO_PLAYBACK_PREFILL)
    {
        return start_output(pcm.end);
    }

    if (pcm.end)
    {
        playback.state = AUDIO_PLAYBACK_DRAINING;
    }

    return FR_OK;
}


FRESULT audio_playback_stop(void)
{
    return finish_playback(
        playback.error,
        AUDIO_PLAYBACK_STOPPED
    );
}


bool audio_playback_is_active(void)
{
    return playback.state == AUDIO_PLAYBACK_PREFILL ||
           playback.state == AUDIO_PLAYBACK_PLAYING ||
           playback.state == AUDIO_PLAYBACK_DRAINING;
}

bool audio_playback_is_file_open(void)
{
    return playback.file_open;
}


audio_playback_state_t audio_playback_get_state(void)
{
    return playback.state;
}


FRESULT audio_playback_get_error(void)
{
    return playback.error;
}
