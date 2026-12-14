#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

enum { MAX_WIFI_PROFILES = 8 };
typedef struct {
    char ssid[33];
    char password[65];
} wifi_profile_t;

typedef struct {
    wifi_profile_t profiles[MAX_WIFI_PROFILES];
    size_t profile_count;
    uint8_t sd_identity[32];
    bool has_sd_identity;
    char management_url[128];
    char setup_key[64];
    char vnc_host[22]; // IPv4[:port] from VNC.TXT
    char ssh_target[64]; // user@IPv4[:port] from SSH.TXT
    uint8_t ssh_key[64]; // ed25519 seed || public key from ID_ED25519
    bool has_ssh_key;
    char peers[512]; // PEERS.TXT: whitelist of NetBird peers (IP or name per line, # comments)
    char subpixel[16]; // SUBPIX.TXT: off, v-rgb, v-bgr, h-rgb, h-bgr
} netbird_settings_t;

typedef struct {
    esp_err_t url, key, wifi, identity;
} sd_settings_result_t;

bool valid_management_url(const char *url);
sd_settings_result_t load_sd_settings(netbird_settings_t *settings);
void sd_log(const char *line);
// Writes a one-line setting file (e.g. SUBPIX.TXT) to the card root.
esp_err_t sd_write_setting(const char *name, const char *value);
// Rewrites WIFI.TXT with the given profiles.
esp_err_t sd_save_wifi(const wifi_profile_t *profiles, size_t count);
// Host key check against KNOWN.TXT: 1 = known and equal, 0 = new and stored, -1 = different key,
// -2 = card error (not readable, or the new key could not be stored): the key is not verified.
int sd_known_host(const char *hostport, const uint8_t key[32]);
