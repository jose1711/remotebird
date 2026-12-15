#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include "keyboard.h"
#include "keycodes.h"
#include "vnc.h"
#include "ssh_app.h"
#include "portal.h"
#include "led.h"
#include "session_stats.h"
#include "term.h"
#include "wg_net.h"
#include "sd_settings.h"

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "netbird_lite.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "status_display.h"

static const char *TAG = "remotebird";
#ifdef CONFIG_EXAMPLE_USE_OPENETH
#include "protocol_examples_common.h"
#else
static EventGroupHandle_t network;
#define HAS_IP BIT0
#define CHECK_PORTAL BIT1 // a new IP: look for a captive portal

static void network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(network, HAS_IP | CHECK_PORTAL);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, reason=%u", (unsigned)((wifi_event_sta_disconnected_t *)data)->reason);
        xEventGroupClearBits(network, HAS_IP);
    }
}

#endif

#ifndef CONFIG_EXAMPLE_USE_OPENETH
static bool onboard_input;

// One byte from the USB console within timeout_ms, or -1.
static int console_byte(int timeout_ms)
{
    unsigned char byte;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        if (read(STDIN_FILENO, &byte, 1) == 1) return byte;
        if (esp_timer_get_time() >= deadline) return -1;
        vTaskDelay(1); // one tick (10 ms at 100 Hz); pdMS_TO_TICKS(5) would be 0
    }
}

// A key from the USB console: ANSI sequences of arrows, Home, End and Delete become key codes;
// a lone ESC (nothing follows within 50 ms) is Esc. 0 = nothing or an unknown sequence.
static int console_key(void)
{
    int b = console_byte(0);
    if (b != 0x1b) return b < 0 ? 0 : b;
    int c = console_byte(50);
    if (c != '[' && c != 'O') return c < 0 ? KEY_ESC : 0;
    int d = console_byte(50);
    int e = d;
    while ((e >= '0' && e <= '9') || e == ';') e = console_byte(50); // parameters (e.g. ESC [ 1 ; 5 D)
    switch (e) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case '~': // ESC [ n ~ : 1/7 Home, 4/8 End, 3 Delete
        if (d == '1' || d == '7') return KEY_HOME;
        if (d == '4' || d == '8') return KEY_END;
        if (d == '3') return KEY_DELETE;
    }
    return 0;
}

// Edits `out` in a working copy: Enter stores it and returns true; Esc (Fn+`) or the G0 button
// keep the previous value and return false.
static bool prompt_line(const char *label, char *out, size_t capacity, bool required, bool secret)
{
    const char *hint = onboard_input ? "Enter OK  Esc back" : "Type via USB";
    bool masked = secret;
    if (secret && onboard_input) hint = "Tab show Enter Esc";
    char work[130];
    if (capacity > sizeof(work)) capacity = sizeof(work);
    strlcpy(work, out, capacity);
    size_t used = strlen(work), pos = used; // pos: cursor (insertion point)
    printf("%s: ", label);
    fflush(stdout);
    display_field(label, work, pos, masked, hint);
    for (;;) {
        int key = onboard_input ? keyboard_read_char() & ~KEY_REPEAT : 0;
        if (!key) {
            key = console_key();
            if (!key) {
                vTaskDelay(pdMS_TO_TICKS(15));
                continue;
            }
        }
        int code = key & KEY_CODE_MASK;
        if (code == KEY_ESC || code == KEY_BACK) {
            explicit_bzero(work, sizeof(work));
            puts("");
            return false;
        }
        if (key == '\n' || key == '\r') {
            if (used || !required) {
                memcpy(out, work, used + 1);
                explicit_bzero(work, sizeof(work));
                puts("");
                return true;
            }
            display_field(label, work, pos, masked, "Value required");
            continue;
        }
        if (key == '\t' && secret) {
            masked = !masked;
            hint = masked ? "Tab show Enter Esc" : "Tab hide Enter Esc";
            display_field(label, work, pos, masked, hint);
            continue;
        }
        if (code == KEY_LEFT || code == KEY_RIGHT || code == KEY_UP || code == KEY_DOWN || code == KEY_HOME ||
            code == KEY_END) { // Fn+, Fn+/ move by a character, Fn+; Fn+. to the start / end
            if (code == KEY_LEFT && pos) --pos;
            else if (code == KEY_RIGHT && pos < used) ++pos;
            else if (code == KEY_UP || code == KEY_HOME) pos = 0;
            else if (code == KEY_DOWN || code == KEY_END) pos = used;
        } else if (key == '\b' || key == 127) { // Del: the character before the cursor
            if (!pos) continue;
            memmove(work + pos - 1, work + pos, used - pos + 1);
            --pos, --used;
        } else if (code == KEY_DELETE) { // Fn+Del: the character under the cursor
            if (pos == used) continue;
            memmove(work + pos, work + pos + 1, used - pos);
            --used;
        } else if (key >= 32 && key < 127) {
            if (used >= capacity - 1) {
                display_field(label, work, pos, masked, "Full / Del to edit");
                continue;
            }
            memmove(work + pos + 1, work + pos, used - pos + 1);
            work[pos++] = (char)key;
            ++used;
        } else {
            continue;
        }
        work[used] = 0;
        display_field(label, work, pos, masked, hint);
    }
}
#endif

#ifndef CONFIG_EXAMPLE_USE_OPENETH
static bool wifi_online(void)
{
    return (xEventGroupGetBits(network) & HAS_IP) != 0;
}

// VNC target from VNC.TXT (editable); the password is kept in RAM until reboot.
static char vnc_endpoint[64];
static char vnc_password[9];
static char vnc_password_for[64]; // the endpoint the password belongs to
static char vnc_direct_ack[64];  // the direct (unencrypted) endpoint that the user accepted
static bool vnc_password_known, vnc_resume;

// The latest warnings, errors and session events for the home screen, newest last.
enum { RECENT_LINES = 4, RECENT_LEN = 36 }; // the first character is the level
static char recent[RECENT_LINES][RECENT_LEN];
static portMUX_TYPE recent_lock = portMUX_INITIALIZER_UNLOCKED;

static void recent_add(char level, const char *text)
{
    char line[RECENT_LEN];
    size_t n = strcspn(text, "\r\n\033");
    if (!n) return;
    if (n >= sizeof(line) - 1) n = sizeof(line) - 2;
    line[0] = level;
    memcpy(line + 1, text, n);
    n += 1;
    line[n] = 0;
    portENTER_CRITICAL(&recent_lock);
    if (strcmp(recent[RECENT_LINES - 1], line)) { // a repeated line is shown once
        memmove(recent[0], recent[1], sizeof(recent) - sizeof(recent[0]));
        memcpy(recent[RECENT_LINES - 1], line, n + 1);
    }
    portEXIT_CRITICAL(&recent_lock);
}

// Log output hook: keeps the text of "W (1234) tag: text" and "E ..." lines, then prints as usual.
static int log_hook(const char *fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    char buf[96];
    vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);
    const char *p = buf;
    if (*p == '\033' && strchr(p, 'm')) p = strchr(p, 'm') + 1; // colour code
    if ((p[0] == 'W' || p[0] == 'E') && p[1] == ' ' && p[2] == '(') {
        const char *close = strstr(p, ") ");
        if (close) recent_add(p[0], close + 2);
    }
    return vprintf(fmt, args);
}

// One line in LOG.TXT with uptime, Wi-Fi/relay state and memory.
static void log_event(const char *what, const char *detail)
{
    nbl_status_t status = {0};
    nbl_get_status(&status);
    char line[256];
    snprintf(line, sizeof(line), "%llus %s: %s | wifi=%d state=%d relay=%d heap=%u blk=%u min=%u",
             (unsigned long long)(esp_timer_get_time() / 1000000), what, detail, (int)wifi_online(),
             (int)status.state, (int)status.relay_up, (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)esp_get_minimum_free_heap_size());
    sd_log(line);
    char brief[RECENT_LEN + 8];
    snprintf(brief, sizeof(brief), "%s: %s", what, detail);
    recent_add('I', brief);
}

static bool stop_requested(void)
{
    return keyboard_cancel_pressed();
}

// Address of the Wi-Fi interface ("" without one): where hosts outside NetBird see this device.
static void wifi_address(char *out, size_t size)
{
    esp_netif_ip_info_t info;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    out[0] = 0;
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr)
        snprintf(out, size, IPSTR, IP2STR(&info.ip));
}

static const char *connection_phase(const nbl_status_t *status);

// Home screen: where the device is, which keys work and what went wrong lately.
static void home_screen(const nbl_status_t *status, const char *ssid)
{
    char lan[16], tail[RECENT_LINES][RECENT_LEN], heading[40];
    const char *log[RECENT_LINES];
    wifi_address(lan, sizeof(lan));
    portENTER_CRITICAL(&recent_lock);
    memcpy(tail, recent, sizeof(tail));
    portEXIT_CRITICAL(&recent_lock);
    for (int i = 0; i < RECENT_LINES; ++i) log[i] = tail[i];
    // The build version (git hash, "-dirty" when built with uncommitted changes) identifies the firmware.
    const char *phase = status->relay_up ? "ONLINE" : connection_phase(status), *version = esp_app_get_description()->version;
    const char *hash = NULL; // the last "-g": "v0.1.0-17-ga0d577d-dirty" -> "a0d577d-dirty"
    for (const char *p = strstr(version, "-g"); p; p = strstr(p + 1, "-g")) hash = p;
    if (hash) version = hash + 2;
    int gap = 31 - (int)strlen(phase) - (int)strlen(version); // version at the right edge of the 32 columns
    snprintf(heading, sizeof(heading), "%s%*s%s", phase, gap > 1 ? gap : 1, " ", version);
    display_home(status->relay_up, heading, ssid, lan[0] ? lan : "-",
                 status->ip[0] ? status->ip : "-",
                 status->relay_up ? "V:VNC S:SSH P:PEERS W:WI-FI" : "V:VNC S:SSH W:WI-FI", log, RECENT_LINES);
}

// Shows an error in full and waits: true for Enter (retry or edit), false for Esc/G0/Fn+Q.
static bool error_choice_with(bool warning, const char *title, const char *error, const char *hint)
{
    (warning ? display_warning : display_message)(title, error, hint);
    for (;;) {
        int key = keyboard_read_char();
        int code = key & KEY_CODE_MASK;
        if (key & KEY_REPEAT) continue;
        if (code == '\n') return true;
        if (code == KEY_ESC || code == KEY_BACK || code == '`' || ((key & KEY_FN) && code == 'q')) return false;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

static bool error_choice(const char *title, const char *error, const char *hint)
{
    return error_choice_with(false, title, error, hint);
}

// The endpoint is reached over Wi-Fi, not through NetBird.
static bool direct_endpoint(const char *endpoint)
{
    net_path_t path;
    return wg_endpoint_path(endpoint, &path) && path == NET_PATH_DIRECT;
}

static void open_viewer(bool resume)
{
again:
    vnc_resume = false;
    if (!resume) {
        if (!prompt_line("VNC host[:port]", vnc_endpoint, sizeof(vnc_endpoint), false, false) || !vnc_endpoint[0])
            return;
    }
    resume = false;
    if (direct_endpoint(vnc_endpoint) && strcmp(vnc_direct_ack, vnc_endpoint)) { // once per host
        if (!error_choice_with(true, "VNC NOT ENCRYPTED",
                               "Direct link, NOT via NetBird. Screen, keys and passwords are sent UNENCRYPTED. "
                               "Anyone on this network can watch and take over. Never on public Wi-Fi.",
                               "Enter: accept risk  Esc: back"))
            return;
        strlcpy(vnc_direct_ack, vnc_endpoint, sizeof(vnc_direct_ack));
    }
    if (vnc_password_known && strcmp(vnc_password_for, vnc_endpoint)) { // another server
        explicit_bzero(vnc_password, sizeof(vnc_password));
        vnc_password_known = false;
    }
    if (!vnc_password_known) {
        if (!prompt_line("VNC password", vnc_password, sizeof(vnc_password), false, true)) return;
        strlcpy(vnc_password_for, vnc_endpoint, sizeof(vnc_password_for));
        vnc_password_known = true;
    }
    for (bool retry = resume;; retry = true) {
        status_display3(retry ? "VNC RECONNECTING" : "VNC CONNECTING", vnc_endpoint, "G0: cancel");
        const char *error = vnc_connect(vnc_endpoint, vnc_password, wifi_online);
        char stats[96], line[200];
        session_stats_text(stats, sizeof(stats));
        snprintf(line, sizeof(line), "%s, %s%s%s", error ? error : "closed", stats,
                 sd_capture_notes()[0] ? ", capture: " : "", sd_capture_notes());
        sd_capture_notes_clear();
        log_event("VNC", line); // every session end, with the lowest free RAM it saw
        if (!error) return; // closed with Fn+Q
        ESP_LOGW(TAG, "VNC: %s", error);
        if (vnc_error_is_permanent(error)) {
            if (strstr(error, "Login") || strstr(error, "Auth") || strstr(error, "auth")) {
                explicit_bzero(vnc_password, sizeof(vnc_password));
                vnc_password_known = false;
            }
            if (error_choice("VNC ERROR", error, "Enter: edit and retry   Esc: back")) goto again;
            return;
        }
        if (!wifi_online()) { // the main loop reconnects Wi-Fi, then resumes the viewer
            vnc_resume = true;
            return;
        }
        char lost[80];
        snprintf(lost, sizeof(lost), "%s - reconnecting in 3 s.", error);
        display_message("VNC CONNECTION LOST", lost, "Esc or G0: stop");
        for (int i = 0; i < 30; ++i) {
            if (stop_requested()) return;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

// ---- Wi-Fi scan ---------------------------------------------------------------

static void portal_progress(void *ctx, const char *step, const char *url)
{
    (void)ctx;
    const char *host = strstr(url, "://");
    host = host ? host + 3 : url;
    char line[40];
    snprintf(line, sizeof(line), "%.*s", (int)strcspn(host, "/?#"), host);
    status_display3("WI-FI PORTAL", step, line);
}

static void portal_save(void *ctx, const char *html)
{
    (void)ctx;
    sd_write_setting("PORTAL.HTM", html);
}

// Free Wi-Fi with "accept the terms": passes the portal like a click; the first portal page is
// kept in PORTAL.HTM so that an unsupported portal can be looked at.
static void portal_login(bool save_page)
{
    portal_io_t io = {.progress = portal_progress, .save_page = save_page ? portal_save : NULL};
    char detail[96];
    portal_result_t r = portal_check(&io, detail, sizeof(detail));
    char line[140];
    snprintf(line, sizeof(line), "%s%s%s", portal_result_name(r), detail[0] ? ": " : "", detail);
    ESP_LOGI(TAG, "portal check: %s", line);
    if (r == PORTAL_OPEN) return;
    log_event("portal", line);
    if (r == PORTAL_LOGGED_IN) {
        status_display("PORTAL ACCEPTED", "Internet is open");
        vTaskDelay(pdMS_TO_TICKS(1500));
    } else if (r == PORTAL_STUCK) {
        status_display3("PORTAL NOT PASSED", detail, "Page saved: PORTAL.HTM");
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

static bool wifi_running;

// Scans, lets the user pick a network (and type its password) and stores it as a profile
// in RAM and WIFI.TXT. Returns true when *profile now names the network to join; Wi-Fi is
// then stopped so that the main loop applies the new configuration.
static bool wifi_pick(netbird_settings_t *st, size_t *profile)
{
    if (!wifi_running) {
        wifi_config_t empty = {0};
        esp_wifi_set_config(WIFI_IF_STA, &empty);
        if (esp_wifi_start() != ESP_OK) return false;
        wifi_running = true;
    } else if (!wifi_online()) {
        esp_wifi_disconnect(); // a scan is refused while a connection attempt runs
    }
    enum { MAX_AP = 24, ROWS = 13 };
    wifi_ap_record_t *ap = calloc(MAX_AP, sizeof(*ap));
    if (!ap) return false;
    uint16_t n = 0;
    int sel = 0, top = 0;
    bool rescan = true, redraw = false, picked = false;
    for (;;) {
        if (rescan) {
            status_display("SCANNING WI-FI", "");
            n = 0;
            const wifi_scan_config_t cfg = {.show_hidden = false};
            if (esp_wifi_scan_start(&cfg, true) == ESP_OK) {
                n = MAX_AP;
                if (esp_wifi_scan_get_ap_records(&n, ap) != ESP_OK) n = 0;
            }
            // strongest first, one entry per SSID
            for (int i = 0; i < n; ++i)
                for (int j = i + 1; j < n; ++j)
                    if (ap[j].rssi > ap[i].rssi) {
                        wifi_ap_record_t t = ap[i];
                        ap[i] = ap[j], ap[j] = t;
                    }
            int k = 0;
            for (int i = 0; i < n; ++i) {
                bool dup = !ap[i].ssid[0];
                for (int j = 0; j < k && !dup; ++j) dup = !strcmp((char *)ap[i].ssid, (char *)ap[j].ssid);
                if (!dup) ap[k++] = ap[i];
            }
            n = k;
            sel = top = 0;
            rescan = false;
            redraw = true;
        }
        int items = n + 1; // last item: type an SSID
        if (redraw) {
            char line[48];
            snprintf(line, sizeof(line), "WI-FI %d found  R:rescan Esc", n);
            display_text_line(0, line, true);
            if (sel < top) top = sel;
            if (sel >= top + ROWS) top = sel - ROWS + 1;
            for (int r = 0; r < ROWS; ++r) {
                int i = top + r;
                line[0] = 0;
                if (i < n) {
                    snprintf(line, sizeof(line), "%c %-28.28s %4d", ap[i].authmode == WIFI_AUTH_OPEN ? ' ' : '*',
                             (char *)ap[i].ssid, ap[i].rssi);
                } else if (i == n) {
                    strcpy(line, "  (type an SSID)");
                }
                display_text_line(1 + r, line, i == sel && i < items);
            }
            display_text_line(14, "", false);
            display_text_line(15, "* = password  ;/. select  Enter", false);
            display_term_clear_bottom(TERM_ROWS * 8);
            redraw = false;
        }
        int key = keyboard_read_char();
        int code = key & KEY_CODE_MASK;
        if (code == ';' || code == KEY_UP) {
            sel = (sel + items - 1) % items;
            redraw = true;
        } else if (code == '.' || code == KEY_DOWN) {
            sel = (sel + 1) % items;
            redraw = true;
        } else if (key & KEY_REPEAT) {
            // only navigation repeats
        } else if (code == 'r' || code == 'R') {
            rescan = true;
        } else if (code == KEY_ESC || code == KEY_BACK || code == '`' || ((key & KEY_FN) && code == 'q')) {
            break;
        } else if (code == '\n') {
            wifi_profile_t p = {0};
            if (sel < n) {
                strlcpy(p.ssid, (char *)ap[sel].ssid, sizeof(p.ssid));
            } else {
                if (!prompt_line("Wi-Fi SSID", p.ssid, sizeof(p.ssid), false, false) || !p.ssid[0]) {
                    redraw = true;
                    continue;
                }
            }
            size_t idx = st->profile_count;
            for (size_t i = 0; i < st->profile_count; ++i)
                if (!strcmp(st->profiles[i].ssid, p.ssid)) idx = i;
            if (sel >= n || ap[sel].authmode != WIFI_AUTH_OPEN) {
                if (idx < st->profile_count) strlcpy(p.password, st->profiles[idx].password, sizeof(p.password));
                if (!prompt_line("Wi-Fi password", p.password, sizeof(p.password), false, true)) {
                    explicit_bzero(&p, sizeof(p)); // Esc: back to the list
                    redraw = true;
                    continue;
                }
            }
            if (idx == st->profile_count) {
                if (st->profile_count == 1 && !st->profiles[0].ssid[0]) idx = 0; // empty placeholder
                else if (st->profile_count < MAX_WIFI_PROFILES) st->profile_count++;
                else idx = MAX_WIFI_PROFILES - 1; // full: replace the last profile
            }
            if (!st->profile_count) st->profile_count = 1;
            st->profiles[idx] = p;
            explicit_bzero(&p, sizeof(p));
            *profile = idx;
            esp_err_t err = sd_save_wifi(st->profiles, st->profile_count);
            status_display(err == ESP_OK ? "SAVED TO WIFI.TXT" : "NOT SAVED (SD)", st->profiles[idx].ssid);
            vTaskDelay(pdMS_TO_TICKS(1000));
            picked = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    free(ap);
    if (picked || !wifi_online()) { // apply the new network, or retry the old one
        esp_wifi_stop();
        xEventGroupClearBits(network, HAS_IP);
        wifi_running = false;
    }
    return picked;
}

// Scans and returns the index of the strongest stored profile in range, skipping those in *failed;
// when only failed ones are in range the mask is cleared and they are tried again. -1: none in range.
static int wifi_choose(const netbird_settings_t *st, unsigned *failed)
{
    enum { MAX_AP = 24 };
    wifi_ap_record_t *ap = calloc(MAX_AP, sizeof(*ap));
    if (!ap) return -1;
    uint16_t n = 0;
    const wifi_scan_config_t cfg = {.show_hidden = false};
    if (esp_wifi_scan_start(&cfg, true) == ESP_OK) {
        n = MAX_AP;
        if (esp_wifi_scan_get_ap_records(&n, ap) != ESP_OK) n = 0;
    }
    bool seen[MAX_WIFI_PROFILES] = {false};
    for (size_t i = 0; i < st->profile_count && i < MAX_WIFI_PROFILES; ++i)
        for (uint16_t j = 0; j < n; ++j)
            if (strcmp((const char *)ap[j].ssid, st->profiles[i].ssid) == 0) seen[i] = true;
    bool failed_seen = false; // a profile that failed before is in range again
    for (size_t i = 0; i < st->profile_count && i < MAX_WIFI_PROFILES; ++i)
        if (seen[i] && (*failed & (1u << i))) failed_seen = true;
    bool every_failed = failed_seen; // clear the memory only when all that are in range failed
    for (size_t i = 0; i < st->profile_count && i < MAX_WIFI_PROFILES; ++i)
        if (seen[i] && !(*failed & (1u << i))) every_failed = false;
    if (every_failed) *failed = 0;
    int best = -1, best_rssi = -128;
    for (size_t i = 0; i < st->profile_count && i < MAX_WIFI_PROFILES; ++i) {
        if (*failed & (1u << i)) continue;
        for (uint16_t j = 0; j < n; ++j) {
            if (strcmp((const char *)ap[j].ssid, st->profiles[i].ssid) == 0 && ap[j].rssi > best_rssi) {
                best = (int)i, best_rssi = ap[j].rssi;
            }
        }
    }
    if (best >= 0) ESP_LOGI(TAG, "Wi-Fi %s in range, %d dBm", st->profiles[best].ssid, best_rssi);
    free(ap);
    return best;
}

// SSH target from SSH.TXT (editable), key from ID_ED25519; the password stays in RAM until reboot.
static char ssh_target[64], ssh_password[64];
static char ssh_password_for[64]; // user@host[:port] the password belongs to
static bool ssh_password_known, ssh_has_key;
static uint8_t ssh_key[64];

static void open_ssh(const char *ip)
{
    if (ip) { // from the peer list: keep the user name of SSH.TXT
        char user[33] = "root";
        const char *at = strchr(ssh_target, '@');
        if (at && at > ssh_target && (size_t)(at - ssh_target) < sizeof(user)) {
            memcpy(user, ssh_target, at - ssh_target);
            user[at - ssh_target] = 0;
        }
        snprintf(ssh_target, sizeof(ssh_target), "%s@%s", user, ip);
    }
again:
    if (!prompt_line("SSH user@host:port", ssh_target, sizeof(ssh_target), false, false) || !ssh_target[0]) return;
    if (ssh_password_known && strcmp(ssh_password_for, ssh_target)) { // another user or server
        explicit_bzero(ssh_password, sizeof(ssh_password));
        ssh_password_known = false;
    }
    for (int attempt = 0;; ++attempt) {
        if (!ssh_has_key && !ssh_password_known) {
            if (!prompt_line("SSH password", ssh_password, sizeof(ssh_password), false, true)) return;
            strlcpy(ssh_password_for, ssh_target, sizeof(ssh_password_for));
            ssh_password_known = true;
        }
        bool auth_failed = false;
        const char *error = ssh_app_run(ssh_target, ssh_password_known ? ssh_password : NULL,
                                        ssh_has_key ? ssh_key : NULL, wifi_online, &auth_failed);
        char stats[96], line[200];
        session_stats_text(stats, sizeof(stats));
        snprintf(line, sizeof(line), "%s, %s%s%s", error ? error : "closed", stats,
                 sd_capture_notes()[0] ? ", capture: " : "", sd_capture_notes());
        sd_capture_notes_clear();
        log_event("SSH", line);
        if (!error) return; // the shell exited or Fn+Q
        ESP_LOGW(TAG, "SSH: %s", error);
        if (auth_failed) {
            explicit_bzero(ssh_password, sizeof(ssh_password));
            ssh_password_known = false;
            if (attempt == 0) { // the key or the cached password was rejected: ask once
                if (!error_choice("SSH LOGIN", error, "Enter: type the password   Esc: back")) return;
                if (!prompt_line("SSH password", ssh_password, sizeof(ssh_password), false, true)) return;
                strlcpy(ssh_password_for, ssh_target, sizeof(ssh_password_for));
                ssh_password_known = true;
                continue;
            }
        }
        // login problems: edit target and password; connection problems: just try again
        if (!error_choice("SSH ERROR", error, auth_failed ? "Enter: edit   Esc: back" : "Enter: retry   Esc: back"))
            return;
        if (auth_failed) goto again;
    }
}

// List of the peers this device can reach; V/S open VNC or SSH to the selected one.
static void peers_view(void)
{
    char sel_ip[16] = ""; // the selection follows the peer, not the row
    int sel = 0;
    int64_t next = 0;
    bool redraw = true;
    for (;;) {
        if (!wifi_online()) return;
        nbl_peer_info_t peers[8];
        int n = nbl_get_peers(peers, 8);
        int found = -1;
        for (int i = 0; i < n; ++i)
            if (!strcmp(peers[i].ip, sel_ip)) found = i;
        if (found >= 0) sel = found;
        else if (sel >= n) sel = n ? n - 1 : 0; // the selected peer went away: pick again
        if (n) strlcpy(sel_ip, peers[sel].ip, sizeof(sel_ip));
        if (redraw || esp_timer_get_time() >= next) {
            nbl_status_t st = {0};
            nbl_get_status(&st);
            // 7x13 font with a margin: 32 columns, 9 rows = header and up to 8 peers
            const font_t *f = &font_7x13;
            enum { MX = 8, MY = 9 };
            char line[64];
            snprintf(line, sizeof(line), n ? "PEERS %d/%d  V:VNC S:SSH Esc" : "PEERS %d/%d  Esc: back", n, st.peers_in_map);
            display_term_clear_range(0, MY);
            display_text_line_at(f, 0, line, true, MX, MY);
            for (int i = 0; i < 8; ++i) {
                line[0] = 0;
                if (i < n) {
                    char label[15];
                    size_t k = strcspn(peers[i].name, ".");
                    if (!k) strlcpy(label, "?", sizeof(label));
                    else snprintf(label, sizeof(label), "%.*s", (int)(k < 14 ? k : 14), peers[i].name);
                    snprintf(line, sizeof(line), "%c %-14s %s", peers[i].up ? '*' : ' ', label, peers[i].ip);
                } else if (i == 0) {
                    strlcpy(line, "No reachable peer in the map yet", sizeof(line));
                }
                display_text_line_at(f, 1 + i, line, i == sel && i < n, MX, MY);
            }
            display_term_clear_range(MY + 9 * f->height, 135);
            next = esp_timer_get_time() + 1000000;
            redraw = false;
        }
        int key = keyboard_read_char();
        int code = key & KEY_CODE_MASK;
        if (code == ';' || code == KEY_UP) {
            if (sel > 0) strlcpy(sel_ip, peers[sel - 1].ip, sizeof(sel_ip));
            redraw = true;
        } else if (code == '.' || code == KEY_DOWN) {
            if (sel + 1 < n) strlcpy(sel_ip, peers[sel + 1].ip, sizeof(sel_ip));
            redraw = true;
        } else if (key & KEY_REPEAT) {
            // only navigation repeats
        } else if ((code == 'v' || code == 'V' || code == '\n') && n) {
            strlcpy(vnc_endpoint, peers[sel].ip, sizeof(vnc_endpoint));
            open_viewer(false);
            redraw = true;
        } else if ((code == 's' || code == 'S') && n) {
            open_ssh(peers[sel].ip);
            redraw = true;
        } else if (code == KEY_ESC || code == KEY_BACK || code == '`' || code == 'q' || ((key & KEY_FN) && code == 'q')) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

static const char *reset_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "POWER ON";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_TASK_WDT: return "TASK WATCHDOG";
    case ESP_RST_INT_WDT: return "INTERRUPT WATCHDOG";
    case ESP_RST_WDT: return "WATCHDOG";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_CPU_LOCKUP: return "CPU LOCKUP";
    case ESP_RST_PWR_GLITCH: return "POWER GLITCH";
    case ESP_RST_USB: return "USB";
    default: return "OTHER";
    }
}
#endif

static const char *connection_phase(const nbl_status_t *status)
{
    switch (status->state) {
    case NBL_WAIT_TIME: return "WAITING FOR CLOCK";
    case NBL_CONNECTING: return "CONTACTING SERVER";
    case NBL_LOGIN: return "NETBIRD LOGIN";
    case NBL_SYNCED: return status->relay_up ? "RELAY ONLINE" : "WAITING FOR RELAY";
    case NBL_RETRY_WAIT: return "NETBIRD RETRY";
    case NBL_FATAL: return "NETBIRD ERROR";
    default: return "STARTING NETBIRD";
    }
}

void app_main(void)
{
    static netbird_settings_t settings = {
        .management_url = CONFIG_ADV_MANAGEMENT_URL, .setup_key = CONFIG_ADV_SETUP_KEY,
    };
#ifndef CONFIG_EXAMPLE_USE_OPENETH
    esp_log_set_vprintf(log_hook);
    ESP_ERROR_CHECK_WITHOUT_ABORT(status_display_init());
    esp_reset_reason_t reason = esp_reset_reason();
    ESP_LOGI(TAG, "Boot, reset reason=%d (%s)", (int)reason, reset_name(reason));
    status_display("LAST RESET", reset_name(reason));
    vTaskDelay(pdMS_TO_TICKS(1600));
#endif
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK) {
        display_error("NVS INIT ERROR", esp_err_to_name(nvs_err));
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(nvs_err));
        return;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
#ifdef CONFIG_EXAMPLE_USE_OPENETH
    ESP_ERROR_CHECK(example_connect());
    ESP_LOGI(TAG, "QEMU Ethernet ready");
#else
    sd_settings_result_t files = load_sd_settings(&settings);
    {
        char line[64];
        snprintf(line, sizeof(line), "0s BOOT: reset=%s", reset_name(reason));
        sd_log(line);
    }
    if (files.identity == ESP_ERR_INVALID_SIZE || files.identity == ESP_ERR_INVALID_ARG) {
        display_error("Invalid NBID.BIN", "Check card identity");
        return;
    }
    if (files.wifi == ESP_ERR_INVALID_ARG) {
        display_error("Invalid WIFI.TXT", "Check profile format");
        return;
    }
    size_t profile = 0;
    if (!settings.profile_count) {
        if (strlen(CONFIG_ADV_WIFI_SSID) > 32 || strlen(CONFIG_ADV_WIFI_PASSWORD) > 64) {
            display_error("Wi-Fi config error", "SSID/password length");
            return;
        }
        strcpy(settings.profiles[0].ssid, CONFIG_ADV_WIFI_SSID);
        strcpy(settings.profiles[0].password, CONFIG_ADV_WIFI_PASSWORD);
        settings.profile_count = 1;
    }
    strlcpy(vnc_endpoint, settings.vnc_host, sizeof(vnc_endpoint));
    strlcpy(ssh_target, settings.ssh_target, sizeof(ssh_target));
    vnc_set_subpixel(settings.subpixel);
    ssh_has_key = settings.has_ssh_key;
    memcpy(ssh_key, settings.ssh_key, sizeof(ssh_key));
    explicit_bzero(settings.ssh_key, sizeof(settings.ssh_key));
    led_init();
    onboard_input = keyboard_init() == ESP_OK;
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    if (!settings.management_url[0]) {
        do {
            prompt_line(files.url == ESP_ERR_INVALID_ARG ? "Fix URL (https://)" : "URL (https://...)", settings.management_url, sizeof(settings.management_url), true, false);
        } while (!valid_management_url(settings.management_url));
    }
    // Without a setup key NetBird logs in with the stored identity; the key is asked for only
    // when the server reports the peer as not registered (see the main loop).
    if (!settings.setup_key[0] && files.key == ESP_ERR_INVALID_ARG) {
        prompt_line("Invalid KEY.TXT", settings.setup_key, sizeof(settings.setup_key), false, true);
    } else if (files.key == ESP_OK && !CONFIG_ADV_SETUP_KEY[0]) {
        status_display("KEY.TXT loaded", "Starting Wi-Fi");
        vTaskDelay(pdMS_TO_TICKS(700));
    }
    network = xEventGroupCreate();
    ESP_ERROR_CHECK(network ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_netif_create_default_wifi_sta() ? ESP_OK : ESP_ERR_NO_MEM);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0; // All Wi-Fi credentials come from SD, menuconfig or the keyboard.
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, network_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    while (!settings.profiles[0].ssid[0]) { // no profile yet: choose a network from a scan
        if (!onboard_input || !wifi_pick(&settings, &profile)) {
            wifi_profile_t *manual = &settings.profiles[0];
            prompt_line("Wi-Fi SSID", manual->ssid, sizeof(manual->ssid), true, false);
            prompt_line("Wi-Fi password", manual->password, sizeof(manual->password), false, true);
        }
    }

#endif
    if (!valid_management_url(settings.management_url)) {
        ESP_LOGW(TAG, "Configure the NetBird HTTPS management URL in menuconfig > RemoteBird");
        return;
    }
    // The device handles at most 8 peers of the network map: the VNC and SSH hosts and the peers listed in
    // PEERS.TXT (IP or name per line, # starts a comment) always get a slot.
    static char whitelist[NBL_MAX_PREFERRED][48];
    static const char *whitelist_ptr[NBL_MAX_PREFERRED];
    size_t whitelist_count = 0;
    {
        const char *hosts[2] = {settings.vnc_host, strchr(settings.ssh_target, '@') ? strchr(settings.ssh_target, '@') + 1 : settings.ssh_target};
        for (int i = 0; i < 2; ++i) {
            size_t len = strcspn(hosts[i], ":");
            if (len && len < sizeof(whitelist[0])) {
                memcpy(whitelist[whitelist_count], hosts[i], len);
                whitelist[whitelist_count++][len] = 0;
            }
        }
        if (strlen(settings.peers) == sizeof(settings.peers) - 1)
            ESP_LOGW(TAG, "PEERS.TXT is longer than %u bytes: the rest is ignored", (unsigned)(sizeof(settings.peers) - 1));
        char *save = NULL, *line = strtok_r(settings.peers, "\r\n", &save);
        for (; line && whitelist_count < NBL_MAX_PREFERRED; line = strtok_r(NULL, "\r\n", &save)) {
            line[strcspn(line, "#")] = 0;
            while (*line == ' ' || *line == '\t') ++line;
            size_t n = strlen(line);
            while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '.')) line[--n] = 0; // also "name."
            if (n && n < sizeof(whitelist[0])) memcpy(whitelist[whitelist_count++], line, n + 1);
        }
        if (line) ESP_LOGW(TAG, "Peer whitelist is limited to %d entries: the rest of PEERS.TXT is ignored", NBL_MAX_PREFERRED);
        if (whitelist_count > CONFIG_NBL_MAX_PEERS)
            ESP_LOGW(TAG, "Peer whitelist has %u entries but only %d peers fit", (unsigned)whitelist_count, CONFIG_NBL_MAX_PEERS);
        for (size_t i = 0; i < whitelist_count; ++i) whitelist_ptr[i] = whitelist[i];
    }
    const nbl_config_t cfg = {
        .management_url = settings.management_url,
        .setup_key = settings.setup_key,
        .hostname = "remotebird",
        .preferred_peers = whitelist_ptr,
        .n_preferred_peers = whitelist_count,
        .fallback_private_key = settings.has_sd_identity ? settings.sd_identity : NULL,
    };
    bool started = false, force_profile = false; // force_profile: the user chose a network with W
    for (;;) {
#ifndef CONFIG_EXAMPLE_USE_OPENETH
        if (!(xEventGroupGetBits(network) & HAS_IP)) {
            // Scan first and join the strongest stored network that is in range; networks that are
            // absent are not waited for. Hidden networks cannot be seen, so after a few empty scans the
            // profiles are tried blind, one after another.
            static unsigned failed_mask;     // profiles that were in range but did not give an IP
            static int misses;               // scans in a row without any stored network
            static size_t blind;             // next profile for a blind attempt
            if (!force_profile) {
                if (!wifi_running) {
                    wifi_config_t empty = {0};
                    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &empty));
                    ESP_ERROR_CHECK(esp_wifi_start());
                    wifi_running = true;
                } else {
                    esp_wifi_disconnect(); // a scan is refused while a connection attempt runs
                }
                status_display3("SCANNING WI-FI", "", onboard_input ? "W: scan networks" : "");
                int best = wifi_choose(&settings, &failed_mask);
                if (best >= 0) {
                    profile = (size_t)best, misses = 0;
                } else if (++misses < 3) { // nothing known in range: look again in 3 s
                    status_display3("NO KNOWN WI-FI", "scanning again", onboard_input ? "W: scan networks" : "");
                    bool scanned = false;
                    for (int t = 0; t < 30 && !scanned; ++t) {
                        int key = onboard_input ? keyboard_read_char() : 0;
                        if (key == 'w' || key == 'W') {
                            wifi_pick(&settings, &profile);
                            scanned = force_profile = true;
                        } else {
                            vTaskDelay(pdMS_TO_TICKS(100));
                        }
                    }
                    continue;
                } else { // hidden network, or the scan misses it: try the profiles blind
                    misses = 0;
                    profile = blind++ % (settings.profile_count ? settings.profile_count : 1);
                    ESP_LOGW(TAG, "No stored Wi-Fi in range, trying %s blind", settings.profiles[profile].ssid);
                }
            }
            force_profile = false;
            const wifi_profile_t *candidate = &settings.profiles[profile];
            status_display3("CONNECTING WI-FI", candidate->ssid, onboard_input ? "W: scan networks" : "");
            wifi_config_t wifi = {0};
            memcpy(wifi.sta.ssid, candidate->ssid, strlen(candidate->ssid));
            memcpy(wifi.sta.password, candidate->password, strlen(candidate->password));
            if (!wifi_running) {
                ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi));
                ESP_ERROR_CHECK(esp_wifi_start());
                wifi_running = true;
            } else {
                ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi));
            }
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Wi-Fi connect: %s", esp_err_to_name(err));
            }
            bool scanned = false;
            for (int t = 0; t < 150 && !(xEventGroupGetBits(network) & HAS_IP); ++t) {
                int key = onboard_input ? keyboard_read_char() : 0;
                if (key == 'w' || key == 'W') {
                    wifi_pick(&settings, &profile);
                    scanned = force_profile = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (scanned) continue;
            if (xEventGroupGetBits(network) & HAS_IP) {
                failed_mask = 0, misses = 0;
            } else {
                ESP_LOGW(TAG, "Waiting for Wi-Fi and DHCP");
                failed_mask |= 1u << profile; // the next scan prefers another network in range
                continue;
            }
        }
#endif
#ifndef CONFIG_EXAMPLE_USE_OPENETH
        static int64_t portal_checked_us;
        if (xEventGroupGetBits(network) & CHECK_PORTAL) {
            xEventGroupClearBits(network, CHECK_PORTAL);
            portal_login(true);
            portal_checked_us = esp_timer_get_time();
        } else if (started && wifi_online() && esp_timer_get_time() - portal_checked_us > 60000000) {
            nbl_status_t s = {0};
            nbl_get_status(&s);
            if (!s.relay_up) { // the portal session may have expired
                portal_login(false);
                portal_checked_us = esp_timer_get_time();
            }
        }
#endif
        if (!started) {
            esp_err_t start_err = nbl_start(&cfg);
            if (start_err != ESP_OK) {
                display_error("NETBIRD START ERROR", esp_err_to_name(start_err));
                ESP_LOGE(TAG, "NetBird start failed: %s", esp_err_to_name(start_err));
                return;
            }
            started = true;
        }
        nbl_status_t status = {0};
        nbl_get_status(&status);
        if ((status.state == NBL_FATAL || status.state == NBL_RETRY_WAIT) && status.last_error[0]) {
            const char *title = status.state == NBL_FATAL ? "NETBIRD LOGIN ERROR" : "NETBIRD RETRY";
#ifndef CONFIG_EXAMPLE_USE_OPENETH
            if (onboard_input) display_message(title, status.last_error, "V:VNC S:SSH W:WI-FI"); // hosts outside NetBird still work
            else
#endif
            display_error(title, status.last_error);
#ifndef CONFIG_EXAMPLE_USE_OPENETH
            if (status.state == NBL_FATAL && strstr(status.last_error, "not registered") && onboard_input &&
                !settings.setup_key[0]) {
                // NetBird starts only once: store the key on the card and restart with it.
                vTaskDelay(pdMS_TO_TICKS(2500));
                char key[64] = "";
                if (!prompt_line("NetBird setup key", key, sizeof(key), true, true)) continue;
                esp_err_t err = sd_write_setting("KEY.TXT", key);
                explicit_bzero(key, sizeof(key));
                status_display(err == ESP_OK ? "KEY.TXT SAVED" : "SD ERROR: use KEY.TXT", "Restarting");
                vTaskDelay(pdMS_TO_TICKS(1500));
                esp_restart();
            }
#endif
        }
#ifndef CONFIG_EXAMPLE_USE_OPENETH
        else if (status.relay_up && onboard_input) {
            home_screen(&status, settings.profiles[profile].ssid);
        }
#endif
#ifndef CONFIG_EXAMPLE_USE_OPENETH
        else if (onboard_input) // IP but no relay yet: the network can still be changed
            home_screen(&status, settings.profiles[profile].ssid);
#endif
        else status_display(connection_phase(&status), status.ip);
        ESP_LOGI(TAG, "NetBird state=%d ip=%s relay=%d peers_up=%d free_heap=%u",
                 (int)status.state, status.ip, (int)status.relay_up, (int)status.peers_up,
                 (unsigned)esp_get_free_heap_size());
#ifndef CONFIG_EXAMPLE_USE_OPENETH
        if (onboard_input && wifi_online()) { // W, V and S always, the peer list once the relay is up
            if (vnc_resume && (status.relay_up || direct_endpoint(vnc_endpoint))) {
                open_viewer(true);
                continue;
            }
            for (int poll = 0; poll < 50 && wifi_online(); ++poll) {
                int key = keyboard_read_char();
                if (key == 'w' || key == 'W') {
                    wifi_pick(&settings, &profile);
                    break;
                }
                if (key == 'v' || key == 'V') {
                    open_viewer(false);
                    break;
                }
                if (key == 's' || key == 'S') {
                    open_ssh(NULL);
                    break;
                }
                if (status.relay_up && (key == 'p' || key == 'P')) {
                    peers_view();
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}
