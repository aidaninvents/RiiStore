/*
 * RiiStore v1.0.0.0.0 (Graphical TrueType Edition)
 * Nintendo Wii Homebrew Store client.
 *
 * - Real anti-aliased TrueType font (RodinPro via stb_truetype.h)
 * - Pre-decoded 128x48 RGB24 icons from /api/icon-rgb/<id> (no endian/flip bugs)
 * - Fixed progress title truncation (shows full "Installing WiiBrowser27")
 * - Raw IPv4 direct connect via inet_addr()
 * - [2]/[Y] toggles SD:/USB: drive
 * - Downloads and extracts .zip packages directly with embedded miniz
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

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

extern const u8 font_ttf[];
extern const u8 font_ttf_end[];

#define SCREEN_W        640
#define SCREEN_H        480
#define MAX_APPS        64
#define MAX_OTHER       64
#define MAX_JSON_BUF    (256 * 1024)
#define MAX_ZIP_BUF     (16 * 1024 * 1024)
#define ICON_W          128
#define ICON_H          48
#define ICON_RGB_BYTES  (ICON_W * ICON_H * 3)

#ifndef INADDR_NONE
#define INADDR_NONE     ((u32)0xFFFFFFFFU)
#endif

typedef struct {
    char id[48];
    char name[64];
    char version[32];
    char author[48];
    char desc[180];
    bool installed;
    bool has_icon;
    uint8_t icon_rgb[ICON_RGB_BYTES];
} StoreApp;

static GXRModeObj *rmode = NULL;
static uint32_t *xfb[2] = { NULL, NULL };
static int fb_idx = 0;

/* 640x480 RGB24 software canvas for crisp anti-aliased TrueType + icon blending */
static uint8_t canvas[SCREEN_W * SCREEN_H * 3];

static stbtt_fontinfo ttf;
static bool font_ok = false;

static char server_host[128] = "192.168.1.11";
static int  server_port = 8095;

static bool sd_ok = false;
static bool usb_ok = false;
static char install_root[16] = "sd:";

static StoreApp apps[MAX_APPS];
static int app_count = 0;

static char other_apps[MAX_OTHER][48];
static int other_count = 0;

static char status_msg[128] = "Connecting...";
static int ptr_x = SCREEN_W / 2;
static int ptr_y = SCREEN_H / 2;
static int cursor = 0;

static void fill_rect(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    if (w <= 0 || h <= 0) return;

    for (int py = y; py < y + h; py++) {
        uint8_t *p = canvas + (py * SCREEN_W + x) * 3;
        for (int px = 0; px < w; px++) {
            p[0] = r; p[1] = g; p[2] = b;
            p += 3;
        }
    }
}

static void stroke_rect(int x, int y, int w, int h, int t, uint8_t r, uint8_t g, uint8_t b) {
    fill_rect(x, y, w, t, r, g, b);
    fill_rect(x, y + h - t, w, t, r, g, b);
    fill_rect(x, y, t, h, r, g, b);
    fill_rect(x + w - t, y, t, h, r, g, b);
}

static void blit_icon(int dx, int dy, const uint8_t *rgb) {
    for (int y = 0; y < ICON_H; y++) {
        int py = dy + y;
        if (py < 0 || py >= SCREEN_H) continue;
        memcpy(canvas + (py * SCREEN_W + dx) * 3, rgb + y * ICON_W * 3, ICON_W * 3);
    }
}

static void draw_ttf(int x, int y, float px_h, const char *s, int max_w, uint8_t r, uint8_t g, uint8_t b) {
    if (!font_ok || !s || !*s) return;
    float scale = stbtt_ScaleForPixelHeight(&ttf, px_h);
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(&ttf, &ascent, &descent, &line_gap);
    int baseline = y + (int)(ascent * scale);
    float cx = (float)x;

    for (const char *p = s; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 32 || ch > 126) continue;

        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&ttf, ch, &adv, &lsb);
        if (max_w > 0 && cx + adv * scale > (float)(x + max_w)) break;

        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(&ttf, ch, scale, scale, &x0, &y0, &x1, &y1);
        int bw = x1 - x0;
        int bh = y1 - y0;
        if (bw > 0 && bh > 0 && bw < 128 && bh < 128) {
            uint8_t bmp[128 * 128];
            stbtt_MakeCodepointBitmap(&ttf, bmp, bw, bh, bw, scale, scale, ch);
            for (int row = 0; row < bh; row++) {
                int py = baseline + y0 + row;
                if (py < 0 || py >= SCREEN_H) continue;
                for (int col = 0; col < bw; col++) {
                    int px = (int)cx + x0 + col;
                    if (px < 0 || px >= SCREEN_W) continue;
                    uint8_t a = bmp[row * bw + col];
                    if (a == 0) continue;
                    uint8_t *dst = canvas + (py * SCREEN_W + px) * 3;
                    dst[0] = (uint8_t)((r * a + dst[0] * (255 - a)) / 255);
                    dst[1] = (uint8_t)((g * a + dst[1] * (255 - a)) / 255);
                    dst[2] = (uint8_t)((b * a + dst[2] * (255 - a)) / 255);
                }
            }
        }
        cx += adv * scale;
    }
}

static void draw_ttf_wrap2(int x, int y, float px_h, const char *s, int max_w, uint8_t r, uint8_t g, uint8_t b) {
    if (!font_ok || !s || !*s) return;
    float scale = stbtt_ScaleForPixelHeight(&ttf, px_h);
    char line1[160] = {0}, line2[160] = {0};
    const char *p = s;
    const char *last_space = NULL;
    float w = 0;
    size_t i = 0;

    while (*p && i + 1 < sizeof(line1)) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&ttf, (unsigned char)*p, &adv, &lsb);
        if (w + adv * scale > (float)max_w && last_space) {
            size_t cut = (size_t)(last_space - s);
            memcpy(line1, s, cut);
            line1[cut] = '\0';
            strncpy(line2, last_space + 1, sizeof(line2) - 1);
            draw_ttf(x, y, px_h, line1, max_w, r, g, b);
            draw_ttf(x, y + (int)(px_h + 4), px_h, line2, max_w, r, g, b);
            return;
        }
        if (*p == ' ') last_space = p;
        w += adv * scale;
        line1[i++] = *p++;
    }
    line1[i] = '\0';
    draw_ttf(x, y, px_h, line1, max_w, r, g, b);
}

static void draw_cursor(int x, int y) {
    fill_rect(x - 2, y - 2, 14, 14, 0, 0, 0);
    fill_rect(x, y, 10, 10, 255, 255, 255);
    fill_rect(x + 2, y + 2, 6, 6, 56, 189, 248);
}

static void flush_canvas(void) {
    uint32_t *fb = xfb[fb_idx];
    for (int y = 0; y < SCREEN_H; y++) {
        uint32_t *dst = fb + y * (SCREEN_W / 2);
        const uint8_t *src = canvas + y * SCREEN_W * 3;
        for (int x = 0; x < SCREEN_W; x += 2) {
            int r1 = src[0], g1 = src[1], b1 = src[2];
            int r2 = src[3], g2 = src[4], b2 = src[5];
            int y1 = (299 * r1 + 587 * g1 + 114 * b1) / 1000;
            int y2 = (299 * r2 + 587 * g2 + 114 * b2) / 1000;
            int r = (r1 + r2) >> 1, g = (g1 + g2) >> 1, b = (b1 + b2) >> 1;
            int cb = ((-169 * r - 331 * g + 500 * b) / 1000) + 128;
            int cr = ((500 * r - 419 * g - 81 * b) / 1000) + 128;
            if (y1 < 16) y1 = 16; else if (y1 > 235) y1 = 235;
            if (y2 < 16) y2 = 16; else if (y2 > 235) y2 = 235;
            if (cb < 16) cb = 16; else if (cb > 240) cb = 240;
            if (cr < 16) cr = 16; else if (cr > 240) cr = 240;
            dst[x / 2] = ((uint32_t)y1 << 24) | ((uint32_t)cb << 16) | ((uint32_t)y2 << 8) | (uint32_t)cr;
            src += 6;
        }
    }
    VIDEO_SetNextFramebuffer(fb);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    fb_idx ^= 1;
}

static void draw_header(void) {
    fill_rect(0, 0, SCREEN_W, 60, 17, 24, 39);
    fill_rect(0, 60, SCREEN_W, 3, 56, 189, 248);

    /* Bag logo */
    fill_rect(18, 20, 24, 24, 14, 165, 233);
    fill_rect(22, 12, 4, 8, 125, 211, 252);
    fill_rect(34, 12, 4, 8, 125, 211, 252);
    fill_rect(22, 12, 16, 3, 125, 211, 252);
    fill_rect(27, 26, 6, 10, 255, 255, 255);

    draw_ttf(54, 10, 26.0f, "RiiStore", 180, 255, 255, 255);
    draw_ttf(55, 38, 13.0f, "v1.0.0.0.0", 120, 125, 211, 252);

    draw_ttf(196, 21, 16.0f, status_msg, 290, 226, 232, 240);

    bool is_usb = (strcmp(install_root, "usb:") == 0);
    fill_rect(506, 14, 114, 32, is_usb ? 124 : 2, is_usb ? 58 : 132, is_usb ? 237 : 199);
    stroke_rect(506, 14, 114, 32, 2, 255, 255, 255);
    draw_ttf(is_usb ? 532 : 538, 19, 20.0f, is_usb ? "USB:" : "SD:", 80, 255, 255, 255);
}

static void render_main(void) {
    fill_rect(0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header();

    if (app_count == 0) {
        fill_rect(32, 122, 576, 196, 30, 41, 59);
        stroke_rect(32, 122, 576, 196, 2, 248, 113, 113);
        draw_ttf(60, 154, 28.0f, "No apps loaded", 480, 248, 113, 113);
        draw_ttf(60, 202, 19.0f, status_msg, 520, 255, 255, 255);
        draw_ttf(60, 238, 16.0f, "Check that RiiStore server is running on port 8095.", 520, 148, 163, 184);
        draw_ttf(60, 270, 16.0f, "Press [1] or [X] to retry.", 520, 125, 211, 252);
    } else {
        int start = (cursor / 2) * 2;
        int cy = 78;
        for (int i = start; i < app_count && i < start + 2; i++) {
            const StoreApp *a = &apps[i];
            bool sel = (i == cursor);

            fill_rect(20, cy, 600, 138, sel ? 30 : 23, sel ? 48 : 34, sel ? 78 : 52);
            stroke_rect(20, cy, 600, 138, sel ? 3 : 1,
                        sel ? 56 : 51, sel ? 189 : 65, sel ? 248 : 85);

            /* 128x48 HBC icon slot */
            fill_rect(34, cy + 16, ICON_W + 4, ICON_H + 4, 15, 23, 42);
            if (a->has_icon) {
                blit_icon(36, cy + 18, a->icon_rgb);
            } else {
                fill_rect(36, cy + 18, ICON_W, ICON_H, 14, 116, 144);
                draw_ttf(64, cy + 28, 22.0f, a->name, 92, 255, 255, 255);
            }

            /* Title + version/author */
            draw_ttf(182, cy + 14, 26.0f, a->name, 275, 255, 255, 255);
            char meta[80];
            snprintf(meta, sizeof(meta), "%s  -  by %s", a->version, a->author);
            draw_ttf(182, cy + 44, 15.0f, meta, 280, 125, 211, 252);

            /* Wrapped description */
            draw_ttf_wrap2(36, cy + 78, 16.0f, a->desc, 564, 226, 232, 240);

            /* Action pill */
            if (a->installed) {
                fill_rect(476, cy + 20, 126, 38, 22, 163, 74);
                draw_ttf(494, cy + 27, 20.0f, "Installed", 104, 255, 255, 255);
            } else {
                fill_rect(476, cy + 20, 126, 38, 2, 132, 199);
                draw_ttf(522, cy + 27, 20.0f, "Get", 80, 255, 255, 255);
            }

            cy += 152;
        }
    }

    /* Other software banner */
    fill_rect(20, 386, 600, 40, 46, 16, 101);
    stroke_rect(20, 386, 600, 40, 2, 167, 139, 250);
    if (other_count > 0) {
        char omsg[128];
        snprintf(omsg, sizeof(omsg), "%s: This app was installed using other software (+%d)",
                 other_apps[0], other_count > 1 ? other_count - 1 : 0);
        draw_ttf(34, 396, 16.0f, omsg, 574, 243, 232, 255);
    } else {
        draw_ttf(34, 396, 16.0f, "All installed apps are tracked by RiiStore", 574, 243, 232, 255);
    }

    /* Footer */
    fill_rect(0, 438, SCREEN_W, 42, 11, 17, 30);
    draw_ttf(20, 449, 17.0f, "D-Pad / IR: Move    [A]: Get    [1/X]: Refresh    [2/Y]: SD/USB    [HOME]: Exit", 604, 226, 232, 240);

    draw_cursor(ptr_x, ptr_y);
    flush_canvas();
}

static void render_progress(const char *title, const char *detail, int pct) {
    fill_rect(0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header();

    fill_rect(48, 138, 544, 210, 30, 41, 59);
    stroke_rect(48, 138, 544, 210, 3, 56, 189, 248);

    draw_ttf(76, 166, 26.0f, title, 496, 255, 255, 255);
    draw_ttf(76, 208, 18.0f, detail, 496, 226, 232, 240);

    fill_rect(76, 252, 488, 30, 15, 23, 42);
    stroke_rect(76, 252, 488, 30, 2, 71, 85, 105);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int bw = (484 * pct) / 100;
    if (bw > 0) fill_rect(78, 254, bw, 26, 14, 165, 233);

    char plbl[16];
    snprintf(plbl, sizeof(plbl), "%d%%", pct);
    draw_ttf(296, 294, 24.0f, plbl, 100, 125, 211, 252);

    flush_canvas();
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

    if ((size_t)(font_ttf_end - font_ttf) > 0 && stbtt_InitFont(&ttf, font_ttf, 0)) {
        font_ok = true;
    }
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

    uint32_t ip = inet_addr(server_host);
    if (ip != INADDR_NONE) {
        addr.sin_addr.s_addr = ip;
    } else {
        struct hostent *he = net_gethostbyname(server_host);
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            snprintf(status_msg, sizeof(status_msg), "DNS failed: %s", server_host);
            return NULL;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    int sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        snprintf(status_msg, sizeof(status_msg), "Socket error %d", sock);
        return NULL;
    }

    if (net_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(sock);
        snprintf(status_msg, sizeof(status_msg), "Connect failed");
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
        strcpy(status_msg, "Out of memory");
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
                snprintf(det, sizeof(det), "Downloading %u KB...", (unsigned)(total / 1024));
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
        strcpy(status_msg, "Bad HTTP reply");
        return NULL;
    }

    if (strncmp((char *)buf, "HTTP/1.1 200", 12) != 0 && strncmp((char *)buf, "HTTP/1.0 200", 12) != 0) {
        free(buf);
        snprintf(status_msg, sizeof(status_msg), "HTTP error on %s", path);
        return NULL;
    }

    uint8_t *body = (uint8_t *)(hdr_end + 4);
    size_t body_len = total - (size_t)(body - buf);
    uint8_t *out = (uint8_t *)malloc(body_len + 1);
    if (!out) {
        free(buf);
        strcpy(status_msg, "Out of memory");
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

static void fetch_icon(StoreApp *a) {
    char path[96];
    snprintf(path, sizeof(path), "/api/icon-rgb/%s", a->id);
    size_t len = 0;
    uint8_t *rgb = http_get(path, ICON_RGB_BYTES + 16, &len, NULL);
    if (rgb && len == ICON_RGB_BYTES) {
        memcpy(a->icon_rgb, rgb, ICON_RGB_BYTES);
        a->has_icon = true;
    }
    free(rgb);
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
    strcpy(status_msg, "Loading catalog...");
    render_main();

    size_t len = 0;
    uint8_t *json = http_get("/api/apps", MAX_JSON_BUF, &len, NULL);
    if (!json) return;

    app_count = 0;
    const char *p = strstr((const char *)json, "\"apps\"");
    if (p) p = strchr(p, '[');
    if (!p) {
        free(json);
        strcpy(status_msg, "Invalid catalog");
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

    for (int i = 0; i < app_count; i++) {
        snprintf(status_msg, sizeof(status_msg), "Loading icon %d/%d...", i + 1, app_count);
        render_main();
        fetch_icon(&apps[i]);
    }

    scan_installed();
    snprintf(status_msg, sizeof(status_msg), "%d apps online", app_count);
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
    char title[96];
    snprintf(title, sizeof(title), "Installing %s", a->name);
    render_progress(title, "Connecting to RiiStore...", 0);

    char path[96];
    snprintf(path, sizeof(path), "/api/download/%s", a->id);

    size_t zlen = 0;
    uint8_t *zbuf = http_get(path, MAX_ZIP_BUF, &zlen, title);
    if (!zbuf || zlen < 64) {
        free(zbuf);
        render_progress("Download Failed", status_msg, 0);
        wait_ab();
        return;
    }

    render_progress(title, "Extracting files...", 95);

    mz_zip_archive za;
    memset(&za, 0, sizeof(za));
    if (!mz_zip_reader_init_mem(&za, zbuf, zlen, 0)) {
        free(zbuf);
        render_progress("Extract Failed", "Invalid zip archive", 0);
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
    char done_msg[96];
    snprintf(done_msg, sizeof(done_msg), "Installed %d files to %s/  Press [A]", written, install_root);
    render_progress("Done!", done_msg, 100);
    wait_ab();
}

static void toggle_drive(void) {
    if (strcmp(install_root, "sd:") == 0) {
        if (!usb_ok) usb_ok = fatMountSimple("usb", &__io_usbstorage);
        if (usb_ok) {
            strcpy(install_root, "usb:");
            scan_installed();
            strcpy(status_msg, "Drive: USB");
        } else {
            strcpy(status_msg, "No USB drive found");
        }
    } else {
        if (!sd_ok) sd_ok = fatMountSimple("sd", &__io_wiisd);
        if (sd_ok) {
            strcpy(install_root, "sd:");
            scan_installed();
            strcpy(status_msg, "Drive: SD");
        } else {
            strcpy(status_msg, "No SD card found");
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
        strcpy(status_msg, "Wi-Fi init failed");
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

            if (app_count > 0 && ptr_y >= 78 && ptr_y < 382) {
                int start = (cursor / 2) * 2;
                int slot = (ptr_y - 78) / 152;
                if (slot >= 0 && slot < 2 && start + slot < app_count) {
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
                if (ir.valid && ptr_x >= 506 && ptr_x <= 620 && ptr_y >= 14 && ptr_y <= 46) {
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
