/*
 * RiiStore v1.0.0.0.0 (Graphical Edition)
 * Nintendo Wii Homebrew Store client with 640x480 YCbYCr GUI.
 *
 * - Fixes raw IPv4 connections (uses inet_addr() before net_gethostbyname())
 * - Full dark-mode card UI with Wii Remote IR pointer + D-Pad navigation
 * - [2]/[Y] switches between SD and USB when both are mounted
 * - Downloads and extracts .zip packages with embedded miniz + progress bar
 * - Flags non-RiiStore apps: "This app was installed using other software"
 */

#include <gccore.h>
#include <ogcsys.h>
#include <wiiuse/wpad.h>
#include <network.h>
#include <fat.h>
#include <sdcard/wiisd_io.h>
#include <ogc/usbstorage.h>

#include <ctype.h>
#include <dirent.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "miniz.h"

#define SCREEN_W        640
#define SCREEN_H        480
#define MAX_APPS        64
#define MAX_OTHER       64
#define MAX_JSON_BUF    (256 * 1024)
#define MAX_ZIP_BUF     (16 * 1024 * 1024)

#ifndef INADDR_NONE
#define INADDR_NONE     ((u32)0xFFFFFFFFU)
#endif

typedef struct {
    char id[48];
    char name[64];
    char version[32];
    char author[48];
    char desc[160];
    bool installed;
} StoreApp;

static GXRModeObj *rmode = NULL;
static uint32_t *xfb[2] = { NULL, NULL };
static int fb_idx = 0;

static char server_host[128] = "192.168.1.11";
static int  server_port = 8095;

static bool sd_ok = false;
static bool usb_ok = false;
static char install_root[16] = "sd:";

static StoreApp apps[MAX_APPS];
static int app_count = 0;

static char other_apps[MAX_OTHER][48];
static int other_count = 0;

static char status_msg[128] = "CONNECTING...";
static int ptr_x = SCREEN_W / 2;
static int ptr_y = SCREEN_H / 2;
static int cursor = 0;

/* --- Crisp 5x7 bitmap font --- */
typedef struct { char c; uint8_t r[7]; } Glyph5x7;
static const Glyph5x7 FONT[] = {
    {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
    {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
    {',',{0x00,0x00,0x00,0x00,0x04,0x04,0x08}},
    {':',{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
    {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
    {'-',{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
    {'_',{0x00,0x00,0x00,0x00,0x00,0x00,0x1F}},
    {'[',{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}},
    {']',{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}},
    {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}},
    {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
    {'!',{0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
    {'?',{0x0E,0x11,0x01,0x02,0x04,0x00,0x04}},
    {'&',{0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}},
    {'+',{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
    {'=',{0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}},
    {'%',{0x18,0x19,0x02,0x04,0x08,0x13,0x03}},
    {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
    {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2',{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
    {'3',{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}},
    {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
    {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6',{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}},
    {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
    {'9',{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
    {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
    {'D',{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
    {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
    {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
    {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
    {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
    {'J',{0x07,0x02,0x02,0x02,0x02,0x12,0x0C}},
    {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
    {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
    {'N',{0x11,0x11,0x19,0x15,0x13,0x11,0x11}},
    {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
    {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
    {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
    {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
    {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
    {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
    {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
    {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
};

static inline uint32_t rgb_to_ycbycr(uint8_t r, uint8_t g, uint8_t b) {
    int y = (299 * r + 587 * g + 114 * b) / 1000;
    int cb = ((-169 * r - 331 * g + 500 * b) / 1000) + 128;
    int cr = ((500 * r - 419 * g - 81 * b) / 1000) + 128;
    if (y < 16) y = 16; else if (y > 235) y = 235;
    if (cb < 16) cb = 16; else if (cb > 240) cb = 240;
    if (cr < 16) cr = 16; else if (cr > 240) cr = 240;
    return ((uint32_t)y << 24) | ((uint32_t)cb << 16) | ((uint32_t)y << 8) | (uint32_t)cr;
}

static void fill_rect(uint32_t *fb, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    if (w <= 0 || h <= 0) return;

    int x0 = x & ~1;
    int x1 = (x + w + 1) & ~1;
    uint32_t col = rgb_to_ycbycr(r, g, b);
    for (int py = y; py < y + h; py++) {
        uint32_t *row = fb + py * (SCREEN_W / 2);
        for (int px = x0; px < x1; px += 2) {
            row[px / 2] = col;
        }
    }
}

static void stroke_rect(uint32_t *fb, int x, int y, int w, int h, int t, uint8_t r, uint8_t g, uint8_t b) {
    fill_rect(fb, x, y, w, t, r, g, b);
    fill_rect(fb, x, y + h - t, w, t, r, g, b);
    fill_rect(fb, x, y, t, h, r, g, b);
    fill_rect(fb, x + w - t, y, t, h, r, g, b);
}

static const uint8_t *find_glyph(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    size_t n = sizeof(FONT) / sizeof(FONT[0]);
    for (size_t i = 0; i < n; i++) {
        if (FONT[i].c == ch) return FONT[i].r;
    }
    return FONT[0].r;
}

static void draw_text_n(uint32_t *fb, int x, int y, const char *s, int max_chars, uint8_t r, uint8_t g, uint8_t b, int scale) {
    int cx = x;
    int drawn = 0;
    while (*s && drawn < max_chars && cx + 6 * scale < SCREEN_W) {
        const uint8_t *gph = find_glyph(*s);
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if (gph[row] & (1 << (4 - col))) {
                    fill_rect(fb, cx + col * scale, y + row * scale, scale, scale, r, g, b);
                }
            }
        }
        cx += 6 * scale;
        s++;
        drawn++;
    }
}

static void draw_text(uint32_t *fb, int x, int y, const char *s, uint8_t r, uint8_t g, uint8_t b, int scale) {
    draw_text_n(fb, x, y, s, 96, r, g, b, scale);
}

static void draw_cursor(uint32_t *fb, int x, int y) {
    fill_rect(fb, x - 1, y - 1, 12, 12, 0, 0, 0);
    fill_rect(fb, x, y, 10, 10, 255, 255, 255);
    fill_rect(fb, x + 2, y + 2, 6, 6, 56, 189, 248);
}

static void present(uint32_t *fb) {
    VIDEO_SetNextFramebuffer(fb);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    fb_idx ^= 1;
}

static void draw_header(uint32_t *fb) {
    fill_rect(fb, 0, 0, SCREEN_W, 56, 17, 24, 39);
    fill_rect(fb, 0, 56, SCREEN_W, 3, 56, 189, 248);

    /* Bag logo */
    fill_rect(fb, 16, 18, 22, 22, 14, 165, 233);
    fill_rect(fb, 20, 11, 3, 7, 125, 211, 252);
    fill_rect(fb, 31, 11, 3, 7, 125, 211, 252);
    fill_rect(fb, 20, 11, 14, 3, 125, 211, 252);
    fill_rect(fb, 24, 24, 6, 8, 255, 255, 255);

    draw_text(fb, 48, 14, "RIISTORE", 255, 255, 255, 2);
    draw_text(fb, 48, 34, "V1.0.0.0.0", 125, 211, 252, 1);

    /* Drive badge (clickable) */
    bool is_usb = (strcmp(install_root, "usb:") == 0);
    fill_rect(fb, 514, 14, 110, 28, is_usb ? 124 : 2, is_usb ? 58 : 132, is_usb ? 237 : 199);
    draw_text(fb, 530, 22, is_usb ? "USB:" : "SD:", 255, 255, 255, 2);
    draw_text(fb, 586, 24, "2/Y", 220, 235, 255, 1);

    /* Server status */
    char sline[96];
    snprintf(sline, sizeof(sline), "%s:%d", server_host, server_port);
    draw_text(fb, 220, 18, sline, 148, 163, 184, 1);
    draw_text_n(fb, 220, 34, status_msg, 46, 203, 213, 225, 1);
}

static void render_main(void) {
    uint32_t *fb = xfb[fb_idx];
    fill_rect(fb, 0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header(fb);

    if (app_count == 0) {
        fill_rect(fb, 36, 120, 568, 180, 30, 41, 59);
        stroke_rect(fb, 36, 120, 568, 180, 2, 71, 85, 105);
        draw_text(fb, 64, 156, "NO APPS LOADED YET", 248, 113, 113, 2);
        draw_text_n(fb, 64, 198, status_msg, 52, 226, 232, 240, 1);
        draw_text(fb, 64, 228, "CHECK THAT START-RIISTORE-SERVER.BAT IS RUNNING", 148, 163, 184, 1);
        draw_text(fb, 64, 254, "PRESS [1] OR [X] TO RETRY CONNECTION", 125, 211, 252, 1);
    } else {
        int start = (cursor / 3) * 3;
        int cy = 76;
        for (int i = start; i < app_count && i < start + 3; i++) {
            const StoreApp *a = &apps[i];
            bool sel = (i == cursor);

            fill_rect(fb, 20, cy, 600, 96, sel ? 30 : 23, sel ? 48 : 34, sel ? 76 : 52);
            stroke_rect(fb, 20, cy, 600, 96, sel ? 3 : 1,
                        sel ? 56 : 51, sel ? 189 : 65, sel ? 248 : 85);

            /* App icon square */
            fill_rect(fb, 34, cy + 16, 64, 64, sel ? 14 : 30, sel ? 165 : 58, sel ? 233 : 95);
            char init[2] = { (char)(a->name[0] ? toupper((unsigned char)a->name[0]) : 'A'), '\0' };
            draw_text(fb, 56, cy + 34, init, 255, 255, 255, 3);

            /* Title + author + desc */
            draw_text_n(fb, 114, cy + 16, a->name, 22, 255, 255, 255, 2);
            char meta[80];
            snprintf(meta, sizeof(meta), "BY %s  -  %s", a->author, a->version);
            draw_text_n(fb, 114, cy + 40, meta, 48, 125, 211, 252, 1);
            draw_text_n(fb, 114, cy + 60, a->desc, 56, 203, 213, 225, 1);

            /* Action pill */
            if (a->installed) {
                fill_rect(fb, 484, cy + 30, 120, 34, 22, 163, 74);
                draw_text(fb, 496, cy + 41, "INSTALLED", 255, 255, 255, 1);
            } else {
                fill_rect(fb, 484, cy + 30, 120, 34, 2, 132, 199);
                draw_text(fb, 514, cy + 40, "GET", 255, 255, 255, 2);
            }
            cy += 108;
        }
    }

    /* Other software banner */
    fill_rect(fb, 20, 404, 600, 34, 30, 27, 56);
    stroke_rect(fb, 20, 404, 600, 34, 1, 139, 92, 246);
    if (other_count > 0) {
        char omsg[120];
        snprintf(omsg, sizeof(omsg), "%s: INSTALLED USING OTHER SOFTWARE (+%d)", other_apps[0], other_count > 1 ? other_count - 1 : 0);
        draw_text_n(fb, 32, 417, omsg, 80, 221, 214, 254, 1);
    } else {
        draw_text(fb, 32, 417, "ALL INSTALLED APPS ARE TRACKED BY RIISTORE", 196, 181, 253, 1);
    }

    /* Footer controls */
    fill_rect(fb, 0, 446, SCREEN_W, 34, 11, 17, 30);
    draw_text(fb, 20, 459, "D-PAD/IR: MOVE   [A]: INSTALL   [1/X]: REFRESH   [2/Y]: SD/USB   [HOME]: EXIT", 148, 163, 184, 1);

    draw_cursor(fb, ptr_x, ptr_y);
    present(fb);
}

static void render_progress(const char *title, const char *detail, int pct) {
    uint32_t *fb = xfb[fb_idx];
    fill_rect(fb, 0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header(fb);

    fill_rect(fb, 60, 148, 520, 190, 30, 41, 59);
    stroke_rect(fb, 60, 148, 520, 190, 2, 56, 189, 248);

    draw_text_n(fb, 86, 178, title, 28, 255, 255, 255, 2);
    draw_text_n(fb, 86, 216, detail, 54, 203, 213, 225, 1);

    /* Progress bar */
    fill_rect(fb, 86, 256, 468, 28, 15, 23, 42);
    stroke_rect(fb, 86, 256, 468, 28, 2, 71, 85, 105);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int bw = (464 * pct) / 100;
    if (bw > 0) fill_rect(fb, 88, 258, bw, 24, 14, 165, 233);

    char plbl[16];
    snprintf(plbl, sizeof(plbl), "%d%%", pct);
    draw_text(fb, 300, 296, plbl, 125, 211, 252, 2);

    present(fb);
}

static void wait_ab(void) {
    for (;;) {
        WPAD_ScanPads();
        PAD_ScanPads();
        if ((WPAD_ButtonsDown(0) & (WPAD_BUTTON_A | WPAD_BUTTON_B)) ||
            (PAD_ButtonsDown(0) & (PAD_BUTTON_A | PAD_BUTTON_B))) {
            return;
        }
        VIDEO_WaitVSync();
    }
}

static void init_video(void) {
    VIDEO_Init();
    WPAD_Init();
    WPAD_SetDataFormat(WPAD_CHAN_0, WPAD_FMT_BTNS_ACC_IR);
    PAD_Init();

    rmode = VIDEO_GetPreferredMode(NULL);
    xfb[0] = (uint32_t *)MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    xfb[1] = (uint32_t *)MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb[0]);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
}

static void mount_storage(void) {
    fatInitDefault();
    sd_ok = fatMountSimple("sd", &__io_wiisd);
    usb_ok = fatMountSimple("usb", &__io_usbstorage);
    if (!usb_ok) {
        usleep(250000);
        usb_ok = fatMountSimple("usb", &__io_usbstorage);
    }
    if (sd_ok) strcpy(install_root, "sd:");
    else if (usb_ok) strcpy(install_root, "usb:");
}

static void load_server_cfg(void) {
    const char *paths[] = {
        "sd:/apps/riistore/server.cfg",
        "usb:/apps/riistore/server.cfg",
    };
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[256] = {0};
        if (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p && isspace((unsigned char)*p)) p++;
            char *end = p + strlen(p);
            while (end > p && isspace((unsigned char)end[-1])) *--end = '\0';
            if (strncmp(p, "http://", 7) == 0) p += 7;
            else if (strncmp(p, "https://", 8) == 0) p += 8;
            char *slash = strchr(p, '/');
            if (slash) *slash = '\0';
            char *colon = strchr(p, ':');
            if (colon) {
                *colon = '\0';
                server_port = atoi(colon + 1);
                if (server_port <= 0) server_port = 80;
            } else {
                server_port = 80;
            }
            strncpy(server_host, p, sizeof(server_host) - 1);
            fclose(f);
            return;
        }
        fclose(f);
    }
}

static uint8_t *http_get(const char *path, size_t max_bytes, size_t *out_len, const char *prog_title) {
    if (out_len) *out_len = 0;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)server_port);

    /* Fix: handle raw IPv4 literals directly without calling DNS */
    uint32_t ip = inet_addr(server_host);
    if (ip != INADDR_NONE) {
        addr.sin_addr.s_addr = ip;
    } else {
        struct hostent *he = net_gethostbyname(server_host);
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            snprintf(status_msg, sizeof(status_msg), "DNS FAILED: %s", server_host);
            return NULL;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    int sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        snprintf(status_msg, sizeof(status_msg), "SOCKET ERROR %d", sock);
        return NULL;
    }

    if (net_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(sock);
        snprintf(status_msg, sizeof(status_msg), "CONNECT FAILED %s:%d", server_host, server_port);
        return NULL;
    }

    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                        path, server_host, server_port);
    net_write(sock, req, rlen);

    size_t cap = (max_bytes < (64 * 1024)) ? max_bytes : (64 * 1024);
    uint8_t *buf = (uint8_t *)malloc(cap + 1);
    if (!buf) {
        net_close(sock);
        strcpy(status_msg, "OUT OF MEMORY");
        return NULL;
    }

    size_t total = 0;
    size_t expected = 0;
    int last_pct = -1;

    for (;;) {
        if (total + 16384 > cap) {
            size_t new_cap = cap * 2;
            if (new_cap > max_bytes) new_cap = max_bytes;
            if (new_cap <= total) break;
            uint8_t *nb = (uint8_t *)realloc(buf, new_cap + 1);
            if (!nb) break;
            buf = nb;
            cap = new_cap;
        }
        int n = net_read(sock, buf + total, (int)((cap - total > 16384) ? 16384 : (cap - total)));
        if (n <= 0) break;
        total += (size_t)n;

        if (prog_title) {
            if (expected == 0 && total > 64) {
                buf[total] = '\0';
                char *cl = strstr((char *)buf, "Content-Length: ");
                if (!cl) cl = strstr((char *)buf, "content-length: ");
                if (cl) expected = (size_t)atol(cl + 16);
            }
            int pct = expected ? (int)((total * 100) / expected) : 50;
            if (pct > 99) pct = 99;
            if (pct / 5 != last_pct / 5) {
                char det[80];
                snprintf(det, sizeof(det), "DOWNLOADING %u KB...", (unsigned)(total / 1024));
                render_progress(prog_title, det, pct);
                last_pct = pct;
            }
        }
    }
    net_close(sock);
    buf[total] = '\0';

    char *hdr_end = strstr((char *)buf, "\r\n\r\n");
    if (!hdr_end) {
        free(buf);
        strcpy(status_msg, "BAD HTTP REPLY");
        return NULL;
    }

    if (strncmp((char *)buf, "HTTP/1.1 30", 11) == 0 || strncmp((char *)buf, "HTTP/1.0 30", 11) == 0) {
        free(buf);
        strcpy(status_msg, "SERVER REDIRECT (CACHE ZIP FIRST)");
        return NULL;
    }

    uint8_t *body = (uint8_t *)(hdr_end + 4);
    size_t body_len = total - (size_t)(body - buf);
    uint8_t *out = (uint8_t *)malloc(body_len + 1);
    if (!out) {
        free(buf);
        strcpy(status_msg, "OUT OF MEMORY");
        return NULL;
    }
    memcpy(out, body, body_len);
    out[body_len] = '\0';
    free(buf);

    if (out_len) *out_len = body_len;
    return out;
}

static bool extract_json_str(const char *obj_start, const char *obj_end, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj_start, pat);
    if (!p || p >= obj_end) return false;
    p += strlen(pat);
    while (p < obj_end && (*p == ' ' || *p == '\t' || *p == ':')) p++;
    if (p >= obj_end || *p != '"') return false;
    p++;
    size_t j = 0;
    while (p < obj_end && *p != '"' && j + 1 < out_sz) {
        if (*p == '\\' && (p + 1) < obj_end) p++;
        out[j++] = *p++;
    }
    out[j] = '\0';
    return true;
}

static bool is_in_store(const char *id) {
    for (int i = 0; i < app_count; i++) {
        if (strcasecmp(apps[i].id, id) == 0) return true;
    }
    return false;
}

static void scan_installed(void) {
    other_count = 0;
    for (int i = 0; i < app_count; i++) {
        char check[128];
        snprintf(check, sizeof(check), "%s/apps/%s/boot.dol", install_root, apps[i].id);
        FILE *f = fopen(check, "rb");
        if (f) {
            apps[i].installed = true;
            fclose(f);
        } else {
            apps[i].installed = false;
        }
    }

    char apps_dir[64];
    snprintf(apps_dir, sizeof(apps_dir), "%s/apps", install_root);
    DIR *d = opendir(apps_dir);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && other_count < MAX_OTHER) {
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, "riistore") == 0) continue;
        if (!is_in_store(ent->d_name)) {
            strncpy(other_apps[other_count], ent->d_name, 47);
            other_apps[other_count][47] = '\0';
            other_count++;
        }
    }
    closedir(d);
}

static void fetch_catalog(void) {
    strcpy(status_msg, "LOADING CATALOG...");
    render_main();

    size_t len = 0;
    uint8_t *json = http_get("/api/apps", MAX_JSON_BUF, &len, NULL);
    if (!json) return;

    app_count = 0;
    const char *p = strstr((const char *)json, "\"apps\"");
    if (p) p = strchr(p, '[');
    if (!p) {
        free(json);
        strcpy(status_msg, "INVALID CATALOG JSON");
        return;
    }

    while (app_count < MAX_APPS) {
        const char *obj = strchr(p, '{');
        if (!obj) break;
        const char *end = strchr(obj, '}');
        if (!end) break;

        StoreApp *a = &apps[app_count];
        memset(a, 0, sizeof(*a));
        if (extract_json_str(obj, end, "id", a->id, sizeof(a->id))) {
            extract_json_str(obj, end, "name", a->name, sizeof(a->name));
            if (!extract_json_str(obj, end, "resolved_version", a->version, sizeof(a->version))) {
                extract_json_str(obj, end, "version", a->version, sizeof(a->version));
            }
            extract_json_str(obj, end, "author", a->author, sizeof(a->author));
            extract_json_str(obj, end, "desc", a->desc, sizeof(a->desc));
            app_count++;
        }
        p = end + 1;
    }
    free(json);

    scan_installed();
    snprintf(status_msg, sizeof(status_msg), "%d APPS ONLINE", app_count);
}

static void ensure_dirs(const char *path) {
    char tmp[256];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
}

static void install_app(const StoreApp *a) {
    char title[80];
    snprintf(title, sizeof(title), "INSTALLING %s", a->name);
    render_progress(title, "CONNECTING TO RIISTORE...", 0);

    char path[96];
    snprintf(path, sizeof(path), "/api/download/%s", a->id);

    size_t zlen = 0;
    uint8_t *zbuf = http_get(path, MAX_ZIP_BUF, &zlen, title);
    if (!zbuf || zlen < 64) {
        free(zbuf);
        render_progress("DOWNLOAD FAILED", status_msg, 0);
        wait_ab();
        return;
    }

    render_progress(title, "EXTRACTING FILES...", 95);

    mz_zip_archive za;
    memset(&za, 0, sizeof(za));
    if (!mz_zip_reader_init_mem(&za, zbuf, zlen, 0)) {
        free(zbuf);
        render_progress("EXTRACT FAILED", "INVALID ZIP ARCHIVE", 0);
        wait_ab();
        return;
    }

    mz_uint num = mz_zip_reader_get_num_files(&za);
    int written = 0;
    for (mz_uint i = 0; i < num; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&za, i, &st)) continue;
        if (mz_zip_reader_is_file_a_directory(&za, i)) continue;

        char out_path[256];
        snprintf(out_path, sizeof(out_path), "%s/%s", install_root, st.m_filename);
        ensure_dirs(out_path);

        size_t flen = 0;
        void *fbuf = mz_zip_reader_extract_to_heap(&za, i, &flen, 0);
        if (!fbuf) continue;

        FILE *fp = fopen(out_path, "wb");
        if (fp) {
            fwrite(fbuf, 1, flen, fp);
            fclose(fp);
            written++;
        }
        mz_free(fbuf);
    }

    mz_zip_reader_end(&za);
    free(zbuf);

    scan_installed();
    char done_msg[80];
    snprintf(done_msg, sizeof(done_msg), "INSTALLED %d FILES TO %s/  PRESS [A]", written, install_root);
    render_progress("DONE!", done_msg, 100);
    wait_ab();
}

static void toggle_drive(void) {
    if (strcmp(install_root, "sd:") == 0) {
        if (!usb_ok) usb_ok = fatMountSimple("usb", &__io_usbstorage);
        if (usb_ok) {
            strcpy(install_root, "usb:");
            scan_installed();
            strcpy(status_msg, "SWITCHED TO USB:");
        } else {
            strcpy(status_msg, "NO USB DRIVE FOUND");
        }
    } else {
        if (!sd_ok) sd_ok = fatMountSimple("sd", &__io_wiisd);
        if (sd_ok) {
            strcpy(install_root, "sd:");
            scan_installed();
            strcpy(status_msg, "SWITCHED TO SD:");
        } else {
            strcpy(status_msg, "NO SD CARD FOUND");
        }
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    init_video();
    mount_storage();
    load_server_cfg();
    render_main();

    if (if_config(NULL, NULL, NULL, true, 15) >= 0) {
        fetch_catalog();
    } else {
        strcpy(status_msg, "WIFI INIT FAILED");
        scan_installed();
    }

    for (;;) {
        WPAD_ScanPads();
        PAD_ScanPads();

        ir_t ir;
        WPAD_IR(WPAD_CHAN_0, &ir);
        if (ir.valid) {
            ptr_x = (int)ir.x;
            ptr_y = (int)ir.y;
            if (ptr_x < 0) ptr_x = 0; else if (ptr_x >= SCREEN_W) ptr_x = SCREEN_W - 1;
            if (ptr_y < 0) ptr_y = 0; else if (ptr_y >= SCREEN_H) ptr_y = SCREEN_H - 1;

            /* Hover card highlight */
            if (app_count > 0 && ptr_y >= 76 && ptr_y < 400) {
                int start = (cursor / 3) * 3;
                int slot = (ptr_y - 76) / 108;
                if (slot >= 0 && slot < 3 && start + slot < app_count) {
                    cursor = start + slot;
                }
            }
        }

        uint32_t w = WPAD_ButtonsDown(0);
        uint32_t g = PAD_ButtonsDown(0);

        if ((w & WPAD_BUTTON_HOME) || (g & PAD_BUTTON_START)) break;
        if ((w & WPAD_BUTTON_1) || (g & PAD_BUTTON_X)) {
            fetch_catalog();
            if (cursor >= app_count) cursor = 0;
        }
        if ((w & WPAD_BUTTON_2) || (g & PAD_BUTTON_Y)) {
            toggle_drive();
        }
        if (app_count > 0) {
            if ((w & WPAD_BUTTON_UP) || (g & PAD_BUTTON_UP))
                cursor = (cursor + app_count - 1) % app_count;
            if ((w & WPAD_BUTTON_DOWN) || (g & PAD_BUTTON_DOWN))
                cursor = (cursor + 1) % app_count;
            if ((w & WPAD_BUTTON_A) || (g & PAD_BUTTON_A)) {
                if (ir.valid && ptr_x >= 514 && ptr_x <= 624 && ptr_y >= 14 && ptr_y <= 42) {
                    toggle_drive();
                } else {
                    install_app(&apps[cursor]);
                }
            }
        }

        render_main();
    }

    return 0;
}
