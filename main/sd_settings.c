#include <stdarg.h>
#include "sd_settings.h"
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "driver/sdspi_host.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "ssh.h"

static esp_err_t read_line(FILE *file, char *out, size_t capacity)
{
    char value[128];
    size_t used = 0;
    bool ended = false;
    int c;
    while ((c = fgetc(file)) != EOF) {
        if (c == '\r' || c == '\n') {
            ended = true;
        } else {
            if (ended || c < 33 || c > 126 || used + 1 >= capacity || used + 1 >= sizeof(value))
                return ESP_ERR_INVALID_ARG;
            value[used++] = (char)c;
        }
    }
    if (ferror(file)) return ESP_FAIL;
    if (!used) return ESP_ERR_INVALID_ARG;
    value[used] = 0;
    memcpy(out, value, used + 1);
    return ESP_OK;
}

bool valid_management_url(const char *url)
{
    if (strncmp(url, "https://", 8) || strlen(url) > 127) return false;
    const char *host = url + 8;
    size_t len = strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._");
    if (!len || len >= 96) return false;
    const char *end = host + len;
    if (*end == ':') {
        const char *port = ++end;
        size_t digits = strspn(port, "0123456789");
        if (!digits || digits > 5) return false;
        long number = strtol(port, NULL, 10);
        if (!number || number > 65535) return false;
        end += digits;
    }
    return !*end || !strcmp(end, "/");
}

static esp_err_t read_setting(const char *path, char *out, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    if (!file) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    esp_err_t err = read_line(file, out, capacity);
    fclose(file);
    return err;
}

// One SSID, a literal tab and its password per line. Spaces are significant.
static esp_err_t read_profiles(FILE *file, netbird_settings_t *s)
{
    char line[101];
    size_t used = 0, count = 0;
    for (;;) {
        int c = fgetc(file);
        if (c != EOF && c != '\n') {
            if (!c || used == sizeof(line) - 1) return ESP_ERR_INVALID_ARG;
            line[used++] = (char)c;
            continue;
        }
        if (used && line[used - 1] == '\r') --used;
        line[used] = 0;
        if (used) {
            char *tab = strchr(line, '\t');
            if (!tab || count == MAX_WIFI_PROFILES) return ESP_ERR_INVALID_ARG;
            *tab++ = 0;
            if (!line[0] || strlen(line) > 32 || strlen(tab) > 64 ||
                strchr(tab, '\t') || strchr(line, '\r') || strchr(tab, '\r')) return ESP_ERR_INVALID_ARG;
            strcpy(s->profiles[count].ssid, line);
            strcpy(s->profiles[count].password, tab);
            ++count;
        }
        used = 0;
        if (c == EOF) break;
    }
    if (ferror(file)) return ESP_FAIL;
    s->profile_count = count;
    return ESP_OK;
}

static esp_err_t read_identity(FILE *file, netbird_settings_t *s)
{
    if (fread(s->sd_identity, 1, 32, file) != 32 || fgetc(file) != EOF || ferror(file))
        return ESP_ERR_INVALID_SIZE;
    // The deploy script writes a clamped, randomly generated X25519 scalar.
    if ((s->sd_identity[0] & 7) || (s->sd_identity[31] & 0xc0) != 0x40)
        return ESP_ERR_INVALID_ARG;
    s->has_sd_identity = true;
    return ESP_OK;
}

// Settings live in their own directory, apart from the files of other M5Launcher apps.
#define DIR "/sd/remotebird"

static esp_err_t sd_mount(sdmmc_card_t **card)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = 10000;
    const spi_bus_config_t bus = {
        .mosi_io_num = 14, .miso_io_num = 39, .sclk_io_num = 40,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
    };
    esp_err_t err = spi_bus_initialize(host.slot, &bus, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) return err;
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.host_id = host.slot;
    dev.gpio_cs = 12;
    const esp_vfs_fat_mount_config_t cfg = {.max_files = 1, .format_if_mount_failed = false};
    err = esp_vfs_fat_sdspi_mount("/sd", &host, &dev, &cfg, card);
    if (err != ESP_OK) spi_bus_free(host.slot);
    else mkdir(DIR, 0775); // fails harmlessly when it exists
    return err;
}

// Earlier versions kept their files in the root of the card: move them (once).
static void migrate_root_files(void)
{
    static const char *const names[] = {"MGMT.TXT", "KEY.TXT", "WIFI.TXT", "WIFI.TMP", "WIFI.BAK", "VNC.TXT",
                                        "SSH.TXT", "SUBPIX.TXT", "ID_ED25519", "KNOWN.TXT", "NBID.BIN",
                                        "PORTAL.HTM", "VNCLOG.TXT"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char from[32], to[48];
        struct stat st;
        snprintf(from, sizeof(from), "/sd/%s", names[i]);
        snprintf(to, sizeof(to), DIR "/%s", strcmp(names[i], "VNCLOG.TXT") ? names[i] : "LOG.TXT");
        if (stat(from, &st) == 0 && stat(to, &st) != 0) rename(from, to);
    }
}

static void sd_unmount(sdmmc_card_t *card)
{
    esp_vfs_fat_sdcard_unmount("/sd", card);
    spi_bus_free(SPI2_HOST);
}

// Appends one line to LOG.TXT; the file restarts when it exceeds 32 KB.
void sd_log(const char *line)
{
    sdmmc_card_t *card;
    if (sd_mount(&card) != ESP_OK) return;
    FILE *file = fopen(DIR "/LOG.TXT", "a");
    if (file && ftell(file) > 32768) {
        fclose(file);
        file = fopen(DIR "/LOG.TXT", "w");
    }
    if (file) {
        fprintf(file, "%s\n", line);
        fclose(file);
    }
    sd_unmount(card);
}

static void b64(const uint8_t *in, size_t n, char *out)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = a[v >> 18 & 63];
        out[o++] = a[v >> 12 & 63];
        out[o++] = i + 1 < n ? a[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? a[v & 63] : '=';
    }
    out[o] = 0;
}

esp_err_t sd_write_setting(const char *name, const char *value)
{
    sdmmc_card_t *card;
    esp_err_t err = sd_mount(&card);
    if (err != ESP_OK) return err;
    char path[48];
    snprintf(path, sizeof(path), DIR "/%s", name);
    FILE *file = fopen(path, "w");
    err = file && fprintf(file, "%s\n", value) >= 0 ? ESP_OK : ESP_FAIL;
    if (file && fclose(file)) err = ESP_FAIL;
    sd_unmount(card);
    return err;
}

// After an interrupted sd_save_wifi(): WIFI.TMP is only renamed once it was written completely,
// so a missing WIFI.TXT is restored from WIFI.TMP, else from the backup WIFI.BAK.
static void wifi_recover(void)
{
    struct stat st;
    if (stat(DIR "/WIFI.TXT", &st) == 0) {
        remove(DIR "/WIFI.TMP"); // leftovers of a save that did not get far
        remove(DIR "/WIFI.BAK");
        return;
    }
    if (stat(DIR "/WIFI.TMP", &st) == 0 && rename(DIR "/WIFI.TMP", DIR "/WIFI.TXT") == 0) {
        remove(DIR "/WIFI.BAK");
        return;
    }
    if (stat(DIR "/WIFI.BAK", &st) == 0) rename(DIR "/WIFI.BAK", DIR "/WIFI.TXT");
}

esp_err_t sd_save_wifi(const wifi_profile_t *profiles, size_t count)
{
    sdmmc_card_t *card;
    esp_err_t err = sd_mount(&card);
    if (err != ESP_OK) return err;
    FILE *file = fopen(DIR "/WIFI.TMP", "w");
    err = file ? ESP_OK : ESP_FAIL;
    for (size_t i = 0; file && i < count; ++i) {
        if (fprintf(file, "%s\t%s\n", profiles[i].ssid, profiles[i].password) < 0) err = ESP_FAIL;
    }
    if (file && fclose(file)) err = ESP_FAIL;
    // FAT cannot rename over an existing file. At every moment either WIFI.TXT or a complete
    // WIFI.TMP / WIFI.BAK exists; wifi_recover() picks it up after an interrupted save.
    if (err == ESP_OK) {
        remove(DIR "/WIFI.BAK");
        struct stat st;
        if (stat(DIR "/WIFI.TXT", &st) == 0 && rename(DIR "/WIFI.TXT", DIR "/WIFI.BAK")) err = ESP_FAIL;
        if (err == ESP_OK && rename(DIR "/WIFI.TMP", DIR "/WIFI.TXT")) {
            rename(DIR "/WIFI.BAK", DIR "/WIFI.TXT"); // put the old list back
            err = ESP_FAIL;
        }
        if (err == ESP_OK) remove(DIR "/WIFI.BAK");
    } else {
        remove(DIR "/WIFI.TMP"); // incomplete: WIFI.TXT is still the valid list
    }
    sd_unmount(card);
    return err;
}

int sd_known_host(const char *hostport, const uint8_t key[32])
{
    char enc[48], line[128];
    b64(key, 32, enc);
    sdmmc_card_t *card;
    if (sd_mount(&card) != ESP_OK) return -2;
    int result = 0;
    FILE *file = fopen(DIR "/KNOWN.TXT", "r");
    if (!file && errno != ENOENT) result = -2; // unreadable: the key cannot be checked
    if (file) {
        size_t hl = strlen(hostport);
        while (fgets(line, sizeof(line), file)) {
            if (strncmp(line, hostport, hl) || line[hl] != ' ') continue;
            line[strcspn(line, "\r\n")] = 0;
            result = strcmp(line + hl + 1, enc) ? -1 : 1;
            break;
        }
        if (ferror(file)) result = -2;
        fclose(file);
    }
    if (result == 0) { // first connection: trust the key only once it is stored
        file = fopen(DIR "/KNOWN.TXT", "a");
        bool ok = file && fprintf(file, "%s %s\n", hostport, enc) > 0;
        if (file && fclose(file)) ok = false;
        if (!ok) result = -2;
    }
    sd_unmount(card);
    return result;
}

// What screenshots and text captures did since the last report (they happen mid-session, when LOG.TXT is
// not written), for the log line at the end of the session.
static char capture_notes[128];

void sd_capture_note(const char *fmt, ...)
{
    size_t n = strlen(capture_notes);
    if (n + 2 + 4 >= sizeof(capture_notes)) { // full: later notes are dropped and the end is marked "..."
        size_t at = n < sizeof(capture_notes) - 4 ? n : sizeof(capture_notes) - 4;
        memcpy(capture_notes + at, "...", 4);
        return;
    }
    va_list args;
    va_start(args, fmt);
    snprintf(capture_notes + n, sizeof(capture_notes) - n, "%s", n ? "; " : "");
    n = strlen(capture_notes);
    vsnprintf(capture_notes + n, sizeof(capture_notes) - n, fmt, args);
    va_end(args);
}

const char *sd_capture_notes(void)
{
    return capture_notes;
}

void sd_capture_notes_clear(void)
{
    capture_notes[0] = 0;
}

struct sd_capture {
    sdmmc_card_t *card;
    FILE *file;
    char path[48];
};

sd_capture_t *sd_capture_open(const char *prefix, const char *ext, char name[16])
{
    sd_capture_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    esp_err_t err = sd_mount(&c->card);
    if (err != ESP_OK) {
        sd_capture_note("%s: SD mount failed (%s)", prefix, esp_err_to_name(err));
        free(c);
        return NULL;
    }
    mkdir(DIR "/SHOTS", 0775); // fails harmlessly when it exists
    for (unsigned n = 1; n <= 9999; ++n) {
        char file[16];
        struct stat st;
        snprintf(file, sizeof(file), "%s%04u.%s", prefix, n, ext);
        snprintf(c->path, sizeof(c->path), DIR "/SHOTS/%s", file);
        if (stat(c->path, &st) == 0) continue;
        c->file = fopen(c->path, "wb");
        if (c->file) memcpy(name, file, strlen(file) + 1);
        break;
    }
    if (!c->file) {
        sd_capture_note("%s: cannot create file (errno %d)", prefix, errno);
        sd_unmount(c->card);
        free(c);
        return NULL;
    }
    return c;
}

FILE *sd_capture_file(sd_capture_t *c)
{
    return c->file;
}

void sd_capture_close(sd_capture_t *c, bool keep)
{
    if (fclose(c->file)) keep = false;
    if (!keep) remove(c->path);
    sd_capture_note("%s %s", c->path + sizeof(DIR "/SHOTS/") - 1, keep ? "saved" : "FAILED");
    sd_unmount(c->card);
    free(c);
}

sd_settings_result_t load_sd_settings(netbird_settings_t *settings)
{
    sdmmc_card_t *card;
    esp_err_t err = sd_mount(&card);
    sd_settings_result_t result = {err, err, err, err};
    if (err == ESP_OK) {
        migrate_root_files();
        if (!settings->management_url[0]) {
            result.url = read_setting(DIR "/MGMT.TXT", settings->management_url, sizeof(settings->management_url));
            if (result.url == ESP_OK && !valid_management_url(settings->management_url)) {
                settings->management_url[0] = 0;
                result.url = ESP_ERR_INVALID_ARG;
            }
        }
        if (!settings->setup_key[0]) {
            result.key = read_setting(DIR "/KEY.TXT", settings->setup_key, sizeof(settings->setup_key));
        }
        if (read_setting(DIR "/VNC.TXT", settings->vnc_host, sizeof(settings->vnc_host)) != ESP_OK)
            settings->vnc_host[0] = 0;
        if (read_setting(DIR "/SSH.TXT", settings->ssh_target, sizeof(settings->ssh_target)) != ESP_OK)
            settings->ssh_target[0] = 0;
        settings->peers[0] = 0;
        FILE *peers = fopen(DIR "/PEERS.TXT", "rb");
        if (peers) {
            size_t n = fread(settings->peers, 1, sizeof(settings->peers) - 1, peers);
            settings->peers[n] = 0;
            if (!strncmp(settings->peers, "\xEF\xBB\xBF", 3)) memmove(settings->peers, settings->peers + 3, n - 2); // BOM
            fclose(peers);
        }
        if (read_setting(DIR "/SUBPIX.TXT", settings->subpixel, sizeof(settings->subpixel)) != ESP_OK)
            settings->subpixel[0] = 0;
        FILE *key = fopen(DIR "/ID_ED25519", "rb");
        if (key) {
            char *text = malloc(2048);
            size_t n = text ? fread(text, 1, 2048, key) : 0;
            settings->has_ssh_key = n && n < 2048 && ssh_parse_private_key(text, n, settings->ssh_key);
            if (text) {
                memset(text, 0, 2048);
                free(text);
            }
            fclose(key);
        }
        wifi_recover();
        FILE *file = fopen(DIR "/WIFI.TXT", "rb");
        if (file) {
            result.wifi = read_profiles(file, settings);
            fclose(file);
        } else result.wifi = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;

        file = fopen(DIR "/NBID.BIN", "rb");
        if (file) {
            result.identity = read_identity(file, settings);
            fclose(file);
        } else result.identity = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        sd_unmount(card);
    }
    return result;
}
