#include "settings.h"
#include "storage/fs.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define SETTINGS_LINE_SIZE      128U
#define SETTINGS_MAX_FILE_SIZE  4096U

/* Резервные настройки при недоступном или некорректном settings.ini. */
static const settings_t defaults =
{
    .alarm_volume = 100U,
    .fire_volume = 100U,
    .linein_volume = 0U,
    .receive_time = 1U, /* секунды */
    .alarm_file = "/alarm.mp3",
    .fire_file = "/fire.mp3"
};

typedef enum
{
    SECTION_NONE,
    SECTION_MAIN,
    SECTION_FILES
} section_t;

enum
{
    KEY_ALARM_VOLUME = 1U << 0,
    KEY_FIRE_VOLUME  = 1U << 1,
    KEY_LINEIN       = 1U << 2,
    KEY_RECEIVE_TIME = 1U << 3,
    KEY_ALARM_FILE   = 1U << 4,
    KEY_FIRE_FILE    = 1U << 5
};

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r') ++s;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
        --end;
    *end = '\0';
    return s;
}

/* Только десятичные целые, без знака, дробей и переполнения. */
static bool read_number(const char *s, unsigned min, unsigned max, unsigned *out)
{
    unsigned value = 0U;
    if (*s == '\0') return false;

    while (*s != '\0')
    {
        if (*s < '0' || *s > '9') return false;
        value = value * 10U + (unsigned)(*s++ - '0');
        if (value > max) return false;
    }

    if (value < min) return false;
    *out = value;
    return true;
}

/* Только абсолютный путь к файлу в корне текущего тома FatFs. */
static bool read_path(const char *s, char out[SETTINGS_PATH_SIZE])
{
    size_t len = strlen(s);
    if (len < 2U || len >= SETTINGS_PATH_SIZE || s[0] != '/') return false;
    if (s[1] == ' ' || s[len - 1U] == '.' || s[len - 1U] == ' ') return false;

    for (size_t i = 1U; i < len; ++i)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 32U || c == 127U || strchr("/\\:*?\"<>|", c) != NULL)
            return false;
    }

    memcpy(out, s, len + 1U);
    return true;
}

/* Возвращает false только для некорректной строки или известного ключа.
 * Неизвестные секции и ключи игнорируются для расширения INI в будущем. */
static bool parse_line(char *line, section_t *section, settings_t *cfg,
                       unsigned *seen)
{
    char *s = trim(line);
    if (*s == '\0' || *s == ';' || *s == '#') return true;

    if (*s == '[')
    {
        *section = SECTION_NONE;
        size_t len = strlen(s);
        if (len < 2U || s[len - 1U] != ']') return false;
        s[len - 1U] = '\0';
        s = trim(s + 1);
        if (strcmp(s, "main") == 0) *section = SECTION_MAIN;
        else if (strcmp(s, "files") == 0) *section = SECTION_FILES;
        return true;
    }

    char *eq = strchr(s, '=');
    if (eq == NULL) return *section == SECTION_FILES;
    *eq = '\0';
    char *key = trim(s);
    char *value = trim(eq + 1);
    if (*key == '\0') return false;
    if (*section == SECTION_NONE) return true;
    unsigned number;
    unsigned bit;
    bool valid;

    if (*section == SECTION_MAIN)
    {
        if (strcmp(key, "alarm_volume") == 0)
        {
            bit = KEY_ALARM_VOLUME;
            valid = read_number(value, 50U, 110U, &number);
            if (valid) cfg->alarm_volume = (uint8_t)number;
        }
        else if (strcmp(key, "fire_volume") == 0)
        {
            bit = KEY_FIRE_VOLUME;
            valid = read_number(value, 50U, 110U, &number);
            if (valid) cfg->fire_volume = (uint8_t)number;
        }
        else if (strcmp(key, "linein_volume") == 0)
        {
            bit = KEY_LINEIN;
            valid = read_number(value, 0U, 100U, &number);
            if (valid) cfg->linein_volume = (uint8_t)number;
        }
        else if (strcmp(key, "RECEIVE_TIME") == 0)
        {
            bit = KEY_RECEIVE_TIME;
            valid = read_number(value, 0U, 200U, &number);
            if (valid) cfg->receive_time = (uint16_t)number;
        }
        else return true;
    }
    else
    {
        char *path;
        if (strcmp(key, "ALARM_FILE") == 0)
        {
            bit = KEY_ALARM_FILE;
            path = cfg->alarm_file;
        }
        else if (strcmp(key, "FIRE_FILE") == 0)
        {
            bit = KEY_FIRE_FILE;
            path = cfg->fire_file;
        }
        else return true;

        /* Отсутствующий, повторный или неверный путь включает синтез
         * только для данной тревоги. Остальные настройки сохраняются. */
        if ((*seen & bit) || !read_path(value, path)) path[0] = '\0';
        *seen |= bit;
        return true;
    }

    if (!valid || (*seen & bit)) return false;
    *seen |= bit;
    return true;
}

/* Если INI отсутствует, используем штатные имена файлов из defaults. */
settings_t settings_read(void)
{
    FIL file;
    if (!sd_is_available() ||
        fs_check_result(f_open(&file, SETTINGS_INI_PATH, FA_READ)) != FR_OK)
        return defaults;

    /* Каждый пропущенный параметр сохраняет собственное значение по умолчанию.
     * Пути в существующем INI обязательны только для файловой сирены. */
    settings_t cfg = defaults;
    cfg.alarm_file[0] = cfg.fire_file[0] = '\0';
    section_t section = SECTION_NONE;
    unsigned seen = 0U;
    unsigned total = 0U;
    bool ok = true;
    bool first = true;
    size_t len = 0U;
    char line[SETTINGS_LINE_SIZE];
    char buf[128];

    while (ok)
    {
        UINT count = 0U;
        if (fs_check_result(f_read(&file, buf, sizeof(buf), &count)) != FR_OK)
        {
            ok = false;
            break;
        }
        if (count == 0U) break;
        total += count;
        if (total > SETTINGS_MAX_FILE_SIZE)
        {
            ok = false;
            break;
        }

        for (UINT i = 0U; i < count && ok; ++i)
        {
            char c = buf[i];
            if (c == '\n')
            {
                line[len] = '\0';
                char *s = line;
                if (first && len >= 3U && memcmp(line, "\xEF\xBB\xBF", 3U) == 0)
                    s += 3;
                ok = parse_line(s, &section, &cfg, &seen);
                first = false;
                len = 0U;
            }
            else if (c == '\0' || len >= sizeof(line) - 1U)
                ok = false;
            else
                line[len++] = c;
        }
    }

    if (ok && len != 0U)
    {
        line[len] = '\0';
        char *s = line;
        if (first && len >= 3U && memcmp(line, "\xEF\xBB\xBF", 3U) == 0)
            s += 3;
        ok = parse_line(s, &section, &cfg, &seen);
    }

    if (!sd_is_available() || fs_check_result(f_close(&file)) != FR_OK) ok = false;
    if (!ok)
    {
        /* Повреждённый INI не должен молча подменять пути к тревогам. */
        cfg = defaults;
        cfg.alarm_file[0] = cfg.fire_file[0] = '\0';
    }
    return cfg;
}
