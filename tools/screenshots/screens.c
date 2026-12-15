// Renders device screens with the real drawing code into PPM files (fake data only).
#include <stdio.h>
#include <string.h>
#include "status_display.h"
#include "term.h"
static uint16_t fb[135][240];
esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, int y1, const void *px)
{
    const uint16_t *s = px;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) fb[y][x] = *s++;
    return 0;
}
static void save(const char *name)
{
    FILE *f = fopen(name, "wb");
    fprintf(f, "P6 240 135 255\n");
    for (int y = 0; y < 135; ++y)
        for (int x = 0; x < 240; ++x) {
            uint16_t v = fb[y][x];
            v = (uint16_t)(v << 8 | v >> 8); // LCD byte order
            unsigned char p[3] = {(v >> 11) << 3, ((v >> 5) & 63) << 2, (v & 31) << 3};
            fwrite(p, 1, 3, f);
        }
    fclose(f);
}
static void term_draw(void *ctx, int row, const term_cell_t *cells, int cursor)
{
    display_term_row(row, cells, 34, cursor, &font_7x13);
}
int main(void)
{
    status_display_init();
    const char *log[] = {"Wwifi: disconnected, reason=201", "Iportal: logged in: hotspot.exam",
                         "EVNC: Connection lost, after 412", "IVNC: closed, after 95 s"};
    display_home(true, "ONLINE                  a0d577d", "Cafe Guest", "192.168.100.123", "100.92.14.7", "V:VNC S:SSH P:PEERS W:WI-FI", log, 4);
    save("main.ppm");
    display_warning("VNC NOT ENCRYPTED", "Direct link, NOT via NetBird. Screen, keys and passwords are sent UNENCRYPTED. "
                    "Anyone on this network can watch and take over. Never on public Wi-Fi.",
                    "Enter: accept risk  Esc: back");
    save("warning.ppm");
    display_field("SSH user@IP[:port]", "alice@100.92.31.5", 5, false, "Enter OK  Esc back");
    save("field.ppm");
    status_display3("WI-FI PORTAL", "Portal", "hotspot.example.net");
    save("portal.ppm");

    const char *peers[][3] = {{"*", "workstation", "100.92.31.5"}, {"*", "nas", "100.92.8.20"},
                              {" ", "laptop", "100.92.77.3"},      {"*", "raspberrypi", "100.92.4.11"},
                              {" ", "build-server", "100.92.50.2"}, {"*", "printer", "100.92.9.40"},
                              {" ", "homebox", "100.92.12.6"}};
    display_term_clear_range(0, 9);
    display_text_line_at(&font_7x13, 0, "PEERS 7/7  V:VNC S:SSH Esc", true, 8, 9);
    for (int i = 0; i < 8; ++i) {
        char line[48] = "";
        if (i < 7) snprintf(line, sizeof(line), "%s %-14s %s", peers[i][0], peers[i][1], peers[i][2]);
        display_text_line_at(&font_7x13, 1 + i, line, i == 0, 8, 9);
    }
    display_term_clear_range(126, 135);
    save("peers.ppm");

    term_t *t = term_new(term_draw, NULL);
    term_resize(t, 34, 10);
    const char *text =
        "\033[1;32malice@workstation\033[0m:\033[1;34m~\033[0m$ uptime\r\n"
        " 14:02:11 up 12 days,  3:41\r\n"
        "\033[1;32malice@workstation\033[0m:\033[1;34m~\033[0m$ ls\r\n"
        "\033[1;34mDocuments\033[0m  \033[1;34mprojects\033[0m  notes.txt\r\n"
        "\033[1;32mbackup.sh\033[0m  \033[1;31mlogs.tar.gz\033[0m\r\n"
        "\033[1;32malice@workstation\033[0m:\033[1;34m~\033[0m$ df -h /\r\n"
        "Filesystem  Size  Used Avail Use%\r\n"
        "/dev/nvme0  468G  211G  234G  48%\r\n"
        "\033[1;32malice@workstation\033[0m:\033[1;34m~\033[0m$ ";
    term_write(t, (const uint8_t *)text, strlen(text));
    term_flush(t);
    display_term_clear_bottom(130);
    save("ssh.ppm");
    return 0;
}
