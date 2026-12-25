/*
 * RiiStore v1.0.0.0.0 (Graphical TrueType Edition)
 * Nintendo Wii Homebrew Store client.
 *
 * - 5 Category tabs: Emulators, Games, Media, Utilities, Other (D-Pad L/R, -/+, or IR click)
 * - Smart card states: Get | Installed + Update to <ver> | Open (launches boot.dol directly)
 * - Real anti-aliased TrueType font (RodinPro via stb_truetype.h)
 * - Pre-decoded 128x48 RGB24 icons from /api/icon-rgb/<id>
 * - Chunked 64 KB zip extraction with live progress bar (never appears frozen at 95%)
 * - [2]/[Y] toggles SD:/USB: drive
 * - Flags non-RiiStore apps: "This app was installed using other software"
 */

#include <gccore.h>
#include <ogcsys.h>
#include <ogc/machine/processor.h>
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
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "miniz.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#include "wii_cursor.h"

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
#define EXTRACT_CHUNK   (64 * 1024)

#ifndef INADDR_NONE
#define INADDR_NONE     ((u32)0xFFFFFFFFU)
#endif

enum {
    CAT_EMULATORS = 0,
    CAT_GAMES     = 1,
    CAT_MEDIA     = 2,
    CAT_UTILITIES = 3,
    CAT_OTHER     = 4,
    CAT_COUNT     = 5
};

static const char *CAT_NAMES[CAT_COUNT] = {
    "Emulators", "Games", "Media", "Utilities", "Other"
};

typedef struct {
    char id[48];
    char name[64];
    char version[32];
    char author[48];
    char category[32];
    char desc[180];
    int  cat_idx;
    bool installed;
    bool has_update;
    char installed_ver[32];
    bool has_icon;
    uint8_t icon_rgb[ICON_RGB_BYTES];
} StoreApp;

static GXRModeObj *rmode = NULL;
static uint32_t *xfb[2] = { NULL, NULL };
static int fb_idx = 0;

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
static int active_cat = CAT_MEDIA;
static int cursor = 0;

/* Filtered list of indices into apps[] for active category */
static int filt_idx[MAX_APPS];
static int filt_count = 0;

static int map_category(const char *cat) {
    if (!cat || !*cat) return CAT_OTHER;
    if (strncasecmp(cat, "emu", 3) == 0) return CAT_EMULATORS;
    if (strncasecmp(cat, "gam", 3) == 0) return CAT_GAMES;
    if (strncasecmp(cat, "med", 3) == 0) return CAT_MEDIA;
    if (strncasecmp(cat, "uti", 3) == 0 || strncasecmp(cat, "tool", 4) == 0) return CAT_UTILITIES;
    return CAT_OTHER;
}

static void rebuild_filter(void) {
    filt_count = 0;
    for (int i = 0; i < app_count; i++) {
        if (apps[i].cat_idx == active_cat) {
            filt_idx[filt_count++] = i;
        }
    }
    if (cursor >= filt_count) cursor = 0;
    if (cursor < 0) cursor = 0;
}

static const char *strip_v(const char *v) {
    if (!v) return "";
    while (*v == 'v' || *v == 'V' || *v == ' ') v++;
    return v;
}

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
    char line1[180] = {0}, line2[180] = {0};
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
            draw_ttf(x, y + (int)(px_h + 3), px_h, line2, max_w, r, g, b);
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
    /* Draw real Wii pointer hand (alpha-blended, hotspot near top-left fingertip) */
    int ox = x - 18;
    int oy = y - 10;
    for (int row = 0; row < WII_CURSOR_H; row++) {
        int py = oy + row;
        if (py < 0 || py >= SCREEN_H) continue;
        for (int col = 0; col < WII_CURSOR_W; col++) {
            int px = ox + col;
            if (px < 0 || px >= SCREEN_W) continue;
            const uint8_t *s = WII_CURSOR_RGBA + (row * WII_CURSOR_W + col) * 4;
            uint8_t a = s[3];
            if (a == 0) continue;
            uint8_t *d = canvas + (py * SCREEN_W + px) * 3;
            d[0] = (uint8_t)((s[0] * a + d[0] * (255 - a)) / 255);
            d[1] = (uint8_t)((s[1] * a + d[1] * (255 - a)) / 255);
            d[2] = (uint8_t)((s[2] * a + d[2] * (255 - a)) / 255);
        }
    }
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
    fill_rect(0, 0, SCREEN_W, 56, 17, 24, 39);
    fill_rect(0, 56, SCREEN_W, 2, 56, 189, 248);

    /* Bag logo */
    fill_rect(18, 18, 22, 22, 14, 165, 233);
    fill_rect(22, 11, 3, 7, 125, 211, 252);
    fill_rect(33, 11, 3, 7, 125, 211, 252);
    fill_rect(22, 11, 14, 3, 125, 211, 252);
    fill_rect(26, 24, 6, 9, 255, 255, 255);

    draw_ttf(50, 9, 24.0f, "RiiStore", 160, 255, 255, 255);
    draw_ttf(51, 35, 12.0f, "v1.0.0.0.0", 120, 125, 211, 252);

    draw_ttf(192, 19, 16.0f, status_msg, 290, 226, 232, 240);

    bool is_usb = (strcmp(install_root, "usb:") == 0);
    fill_rect(510, 13, 112, 30, is_usb ? 124 : 2, is_usb ? 58 : 132, is_usb ? 237 : 199);
    stroke_rect(510, 13, 112, 30, 2, 255, 255, 255);
    draw_ttf(is_usb ? 536 : 542, 18, 19.0f, is_usb ? "USB:" : "SD:", 80, 255, 255, 255);
}

static uint32_t g_frame = 0;
static bool detail_open = false;
static int detail_idx = 0;

static int measure_ttf_w(float px, const char *text) {
    if (!text || !text[0]) return 0;
    float scale = stbtt_ScaleForPixelHeight(&ttf, px);
    int w = 0;
    for (const char *p = text; *p; p++) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&ttf, (unsigned char)*p, &adv, &lsb);
        w += (int)(adv * scale);
    }
    return w;
}

static void draw_ttf_marquee(int x, int y, float px, const char *text, int max_w,
                             uint8_t r, uint8_t g, uint8_t b) {
    if (!text || !text[0]) return;
    int full_w = measure_ttf_w(px, text);
    if (full_w <= max_w) {
        draw_ttf(x, y, px, text, max_w, r, g, b);
        return;
    }
    int overflow = full_w - max_w + 16;
    uint32_t pause_f = 90;
    uint32_t cycle = pause_f + (uint32_t)overflow + pause_f;
    uint32_t pos = g_frame % cycle;
    int scroll = 0;
    if (pos < pause_f) {
        scroll = 0;
    } else if (pos < pause_f + (uint32_t)overflow) {
        scroll = (int)(pos - pause_f);
    } else {
        scroll = overflow;
    }
    /* Approximate character skip for smooth marquee inside max_w */
    float scale = stbtt_ScaleForPixelHeight(&ttf, px);
    int skipped = 0;
    const char *p = text;
    while (*p && skipped < scroll) {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&ttf, (unsigned char)*p, &adv, &lsb);
        int step = (int)(adv * scale);
        if (step <= 0) step = 6;
        if (skipped + step > scroll) break;
        skipped += step;
        p++;
    }
    draw_ttf(x, y, px, p, max_w, r, g, b);
}

static void draw_button(int x, int y, int w, int h, const char *label, float px,
                        uint8_t r, uint8_t g, uint8_t b, bool hovered) {
    /* Soft drop shadow */
    fill_rect(x + 2, y + 3, w, h, 8, 12, 22);
    /* Button body (brighter on hover) */
    uint8_t br = hovered ? (uint8_t)(r + (255 - r) / 5) : r;
    uint8_t bg = hovered ? (uint8_t)(g + (255 - g) / 5) : g;
    uint8_t bb = hovered ? (uint8_t)(b + (255 - b) / 5) : b;
    fill_rect(x, y, w, h, br, bg, bb);
    /* Top glossy highlight strip */
    fill_rect(x + 2, y + 2, w - 4, 3, 255, 255, 255);
    /* Crisp outer border (glows cyan when hovered) */
    stroke_rect(x, y, w, h, hovered ? 3 : 2,
                hovered ? 125 : 226, hovered ? 211 : 232, hovered ? 252 : 240);
    int tw = measure_ttf_w(px, label);
    int tx = x + (w - tw) / 2;
    int ty = y + (h - (int)px) / 2 - 2;
    draw_ttf(tx, ty, px, label, w - 10, 255, 255, 255);
}

static void draw_category_tabs(void) {
    fill_rect(0, 58, SCREEN_W, 38, 20, 28, 46);
    int tab_w = SCREEN_W / CAT_COUNT;
    for (int i = 0; i < CAT_COUNT; i++) {
        int tx = i * tab_w;
        bool active = (i == active_cat);
        if (active) {
            fill_rect(tx + 4, 62, tab_w - 8, 30, 14, 165, 233);
            draw_ttf(tx + 18, 68, 17.0f, CAT_NAMES[i], tab_w - 20, 255, 255, 255);
        } else {
            draw_ttf(tx + 18, 68, 17.0f, CAT_NAMES[i], tab_w - 20, 148, 163, 184);
        }
    }
}

static void render_main(void) {
    fill_rect(0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header();
    draw_category_tabs();

    if (app_count == 0) {
        fill_rect(32, 128, 576, 190, 30, 41, 59);
        stroke_rect(32, 128, 576, 190, 2, 248, 113, 113);
        draw_ttf(60, 160, 26.0f, "No apps loaded", 480, 248, 113, 113);
        draw_ttf(60, 206, 18.0f, status_msg, 520, 255, 255, 255);
        draw_ttf(60, 240, 16.0f, "Check that RiiStore server is running on port 8095.", 520, 148, 163, 184);
        draw_ttf(60, 270, 16.0f, "Press [1] or [X] to retry.", 520, 125, 211, 252);
    } else if (filt_count == 0) {
        fill_rect(32, 136, 576, 160, 23, 34, 52);
        stroke_rect(32, 136, 576, 160, 2, 51, 65, 85);
        char emsg[96];
        snprintf(emsg, sizeof(emsg), "No apps in %s yet", CAT_NAMES[active_cat]);
        draw_ttf(60, 180, 24.0f, emsg, 520, 226, 232, 240);
        draw_ttf(60, 222, 16.0f, "Use D-Pad Left/Right (or click a tab) to switch categories.", 520, 148, 163, 184);
    } else {
        int start = (cursor / 2) * 2;
        int cy = 106;
        for (int s = start; s < filt_count && s < start + 2; s++) {
            const StoreApp *a = &apps[filt_idx[s]];
            bool sel = (s == cursor);

            fill_rect(20, cy, 600, 130, sel ? 30 : 23, sel ? 48 : 34, sel ? 78 : 52);
            stroke_rect(20, cy, 600, 130, sel ? 3 : 1,
                        sel ? 56 : 51, sel ? 189 : 65, sel ? 248 : 85);

            /* 128x48 HBC icon slot */
            fill_rect(34, cy + 14, ICON_W + 4, ICON_H + 4, 15, 23, 42);
            if (a->has_icon) {
                blit_icon(36, cy + 16, a->icon_rgb);
            } else {
                fill_rect(36, cy + 16, ICON_W, ICON_H, 14, 116, 144);
                draw_ttf(64, cy + 26, 20.0f, a->name, 92, 255, 255, 255);
            }

            /* Title (auto-scrolling marquee if long) + version/author */
            draw_ttf_marquee(180, cy + 12, 24.0f, a->name, 265, 255, 255, 255);
            char meta[80];
            snprintf(meta, sizeof(meta), "%s  -  by %s", a->version, a->author);
            draw_ttf(180, cy + 40, 14.0f, meta, 265, 125, 211, 252);

            /* Description (scrolls if longer than one line) */
            draw_ttf_marquee(36, cy + 78, 15.0f, a->desc, 405, 226, 232, 240);

            /* Right-side action state:
             * 1) Installed + update available -> "Installed" + "Update to <ver>"
             * 2) Installed + up to date       -> "Open"
             * 3) Not installed                -> "Get"
             */
            bool btn_hover = (ptr_x >= 456 && ptr_x <= 604 && ptr_y >= cy + 14 && ptr_y <= cy + 86);
            if (a->installed && a->has_update) {
                draw_button(456, cy + 14, 148, 30, "Installed", 15.0f, 22, 163, 74, false);
                char ulbl[48];
                snprintf(ulbl, sizeof(ulbl), "Update to %s", a->version);
                draw_button(456, cy + 50, 148, 36, ulbl, 14.0f, 217, 119, 6, btn_hover);
            } else if (a->installed) {
                draw_button(456, cy + 24, 148, 42, "Open", 21.0f, 22, 163, 74, btn_hover);
            } else {
                draw_button(456, cy + 24, 148, 42, "Get", 21.0f, 2, 132, 199, btn_hover);
            }

            cy += 140;
        }
    }

    /* Other software banner */
    fill_rect(20, 392, 600, 38, 46, 16, 101);
    stroke_rect(20, 392, 600, 38, 2, 167, 139, 250);
    if (other_count > 0) {
        char omsg[128];
        snprintf(omsg, sizeof(omsg), "%s: This app was installed using other software (+%d)",
                 other_apps[0], other_count > 1 ? other_count - 1 : 0);
        draw_ttf(34, 401, 15.0f, omsg, 574, 243, 232, 255);
    } else {
        draw_ttf(34, 401, 15.0f, "All installed apps are tracked by RiiStore", 574, 243, 232, 255);
    }

    /* Footer */
    fill_rect(0, 440, SCREEN_W, 40, 11, 17, 30);
    draw_ttf(18, 451, 14.0f, "Card: Details   Btn: Get/Open   L/R: Cat   [1]: Refresh   [2]: SD/USB   [HOME]: Exit", 608, 226, 232, 240);

    draw_cursor(ptr_x, ptr_y);
    flush_canvas();
}

static void render_detail(const StoreApp *a) {
    fill_rect(0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header();

    fill_rect(24, 72, 592, 356, 23, 34, 52);
    stroke_rect(24, 72, 592, 356, 2, 56, 189, 248);

    /* Icon */
    fill_rect(44, 92, ICON_W + 6, ICON_H + 6, 15, 23, 42);
    if (a->has_icon) {
        blit_icon(47, 95, a->icon_rgb);
    } else {
        fill_rect(47, 95, ICON_W, ICON_H, 14, 116, 144);
        draw_ttf(64, 108, 18.0f, a->name, 96, 255, 255, 255);
    }

    draw_ttf_marquee(192, 92, 26.0f, a->name, 404, 255, 255, 255);
    char meta1[96];
    snprintf(meta1, sizeof(meta1), "Version: %s   |   Author: %s", a->version, a->author);
    draw_ttf(192, 126, 15.0f, meta1, 404, 125, 211, 252);

    char meta2[96];
    snprintf(meta2, sizeof(meta2), "ID: %s   |   Category: %s", a->id, a->category);
    draw_ttf(192, 148, 14.0f, meta2, 404, 148, 163, 184);

    /* Divider */
    fill_rect(44, 174, 552, 2, 51, 65, 85);

    /* Full description (multi-line wrap) */
    draw_ttf(44, 188, 14.0f, "ABOUT THIS APP", 200, 125, 211, 252);
    draw_ttf_wrap2(44, 212, 16.0f, a->desc, 552, 226, 232, 240);

    /* Status badge */
    if (a->installed && a->has_update) {
        char sbuf[80];
        snprintf(sbuf, sizeof(sbuf), "Status: Installed (%s) -> Update to %s available",
                 a->installed_ver[0] ? a->installed_ver : "old", a->version);
        draw_ttf(44, 304, 15.0f, sbuf, 552, 251, 191, 36);
    } else if (a->installed) {
        char sbuf[80];
        snprintf(sbuf, sizeof(sbuf), "Status: Installed (%s) - Up to date", a->version);
        draw_ttf(44, 304, 15.0f, sbuf, 552, 74, 222, 128);
    } else {
        draw_ttf(44, 304, 15.0f, "Status: Not installed", 552, 148, 163, 184);
    }

    /* Action button */
    bool act_hover = (ptr_x >= 44 && ptr_x <= 264 && ptr_y >= 348 && ptr_y <= 396);
    if (a->installed && !a->has_update) {
        draw_button(44, 348, 220, 48, "Open", 22.0f, 22, 163, 74, act_hover);
    } else if (a->installed && a->has_update) {
        char ulbl[48];
        snprintf(ulbl, sizeof(ulbl), "Update to %s", a->version);
        draw_button(44, 348, 220, 48, ulbl, 18.0f, 217, 119, 6, act_hover);
    } else {
        draw_button(44, 348, 220, 48, "Get", 22.0f, 2, 132, 199, act_hover);
    }

    /* Back button */
    bool back_hover = (ptr_x >= 426 && ptr_x <= 596 && ptr_y >= 348 && ptr_y <= 396);
    draw_button(426, 348, 170, 48, "Back", 22.0f, 51, 65, 85, back_hover);

    fill_rect(0, 440, SCREEN_W, 40, 11, 17, 30);
    draw_ttf(18, 451, 15.0f, "[A] / Button: Get/Update/Open   [B] / Back: Return to Store   [HOME]: Exit", 608, 226, 232, 240);

    draw_cursor(ptr_x, ptr_y);
    flush_canvas();
}

static void render_progress(const char *title, const char *detail, int pct) {
    fill_rect(0, 0, SCREEN_W, SCREEN_H, 15, 23, 42);
    draw_header();

    fill_rect(48, 138, 544, 210, 30, 41, 59);
    stroke_rect(48, 138, 544, 210, 3, 56, 189, 248);

    draw_ttf(76, 166, 26.0f, title, 496, 255, 255, 255);
    draw_ttf(76, 208, 17.0f, detail, 496, 226, 232, 240);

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
    WPAD_SetVRes(WPAD_CHAN_0, SCREEN_W, SCREEN_H);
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
            server_host[sizeof(server_host) - 1] = '\0';
            fclose(f);
            return;
        }
        fclose(f);
    }
}

static int open_tcp_socket(void) {
    int sock = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (sock >= 0) return sock;
        if (attempt == 0) {
            /* -6 (-ENXIO) happens if IOS net stack needs re-init or brief cooldown */
            if_config(NULL, NULL, NULL, true, 10);
        }
        usleep(150000);
    }
    return sock;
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
            snprintf(status_msg, sizeof(status_msg), "DNS failed: %.80s", server_host);
            return NULL;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    int sock = open_tcp_socket();
    if (sock < 0) {
        snprintf(status_msg, sizeof(status_msg), "Socket error %d", sock);
        return NULL;
    }

    if (net_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(sock);
        strcpy(status_msg, "Connect failed");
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
    bool sized_once = false;
    int last_pct = -1;

    for (;;) {
        if (!sized_once && total > 64) {
            buf[total] = '\0';
            char *hdr = strstr((char *)buf, "\r\n\r\n");
            if (hdr) {
                char *cl = strstr((char *)buf, "Content-Length: ");
                if (!cl) cl = strstr((char *)buf, "content-length: ");
                if (cl) {
                    expected = (size_t)atol(cl + 16);
                    size_t need = (size_t)(hdr + 4 - (char *)buf) + expected + 16;
                    if (need > cap && need <= max_bytes) {
                        uint8_t *nb = (uint8_t *)realloc(buf, need);
                        if (nb) { buf = nb; cap = need - 1; }
                    }
                }
                sized_once = true;
            }
        }
        if (total + 16384 > cap) {
            size_t new_cap = cap + (256 * 1024);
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
            int pct = expected ? (int)((total * 75) / expected) : 40;
            if (pct > 75) pct = 75;
            if (pct / 4 != last_pct / 4) {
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
        snprintf(status_msg, sizeof(status_msg), "HTTP error on %.60s", path);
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
    snprintf(path, sizeof(path), "/api/icon-rgb/%.48s", a->id);
    size_t len = 0;
    /* Reserve extra room for HTTP response headers so body isn't truncated */
    uint8_t *rgb = http_get(path, ICON_RGB_BYTES + 4096, &len, NULL);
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

static void read_meta_version(const char *app_id, char *out, size_t out_sz) {
    out[0] = '\0';
    char mpath[160];
    snprintf(mpath, sizeof(mpath), "%s/apps/%.48s/meta.xml", install_root, app_id);
    FILE *f = fopen(mpath, "rb");
    if (!f) return;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    const char *s = strstr(buf, "<version>");
    if (!s) return;
    s += 9;
    const char *e = strstr(s, "</version>");
    if (!e || e <= s) return;
    size_t len = (size_t)(e - s);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

static void scan_installed(void) {
    other_count = 0;
    for (int i = 0; i < app_count; i++) {
        char check[160];
        snprintf(check, sizeof(check), "%s/apps/%.48s/boot.dol", install_root, apps[i].id);
        struct stat st;
        if (stat(check, &st) == 0 && st.st_size > 1024) {
            apps[i].installed = true;
            read_meta_version(apps[i].id, apps[i].installed_ver, sizeof(apps[i].installed_ver));
            const char *iv = strip_v(apps[i].installed_ver);
            const char *lv = strip_v(apps[i].version);
            apps[i].has_update = (iv[0] != '\0' && lv[0] != '\0' && strcmp(iv, lv) != 0);
        } else {
            apps[i].installed = false;
            apps[i].has_update = false;
            apps[i].installed_ver[0] = '\0';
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
            snprintf(other_apps[other_count], 48, "%.47s", ent->d_name);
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
            extract_json_str(obj, end, "category", a->category, sizeof(a->category));
            extract_json_str(obj, end, "desc", a->desc, sizeof(a->desc));
            a->cat_idx = map_category(a->category);
            app_count++;
        }
        p = end + 1;
    }
    free(json);

    for (int i = 0; i < app_count; i++) {
        snprintf(status_msg, sizeof(status_msg), "Loading icon %d/%d...", i + 1, app_count);
        render_main();
        fetch_icon(&apps[i]);
        usleep(40000);
    }

    scan_installed();
    rebuild_filter();
    /* Land on first non-empty category if Media is empty */
    if (filt_count == 0 && app_count > 0) {
        active_cat = apps[0].cat_idx;
        rebuild_filter();
    }
    snprintf(status_msg, sizeof(status_msg), "%d apps online", app_count);
}

static void ensure_dirs(const char *path) {
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%.319s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
}

/* Chunked DOL loader to launch installed apps directly from RiiStore */
typedef struct {
    u32 text_pos[7];
    u32 data_pos[11];
    u32 text_start[7];
    u32 data_start[11];
    u32 text_size[7];
    u32 data_size[11];
    u32 bss_start;
    u32 bss_size;
    u32 entry_point;
} dolheader;

static void launch_app(const StoreApp *a) {
    char dol_path[160];
    snprintf(dol_path, sizeof(dol_path), "%s/apps/%.48s/boot.dol", install_root, a->id);

    char title[96];
    snprintf(title, sizeof(title), "Opening %s", a->name);
    render_progress(title, "Reading boot.dol...", 30);

    FILE *f = fopen(dol_path, "rb");
    if (!f) {
        render_progress("Launch Failed", "boot.dol not found", 0);
        wait_ab();
        return;
    }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= (long)sizeof(dolheader)) {
        fclose(f);
        remove(dol_path);
        scan_installed();
        rebuild_filter();
        render_progress("Launch Failed", "Corrupt boot.dol removed - press [A] & reinstall", 0);
        wait_ab();
        return;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        render_progress("Launch Failed", "Out of memory", 0);
        wait_ab();
        return;
    }
    fread(buf, 1, (size_t)sz, f);
    fclose(f);

    render_progress(title, "Starting app...", 100);

    dolheader *dh = (dolheader *)buf;
    for (int i = 0; i < 7; i++) {
        if (!dh->text_size[i] || dh->text_start[i] < 0x80003100) continue;
        memcpy((void *)dh->text_start[i], buf + dh->text_pos[i], dh->text_size[i]);
        DCFlushRange((void *)dh->text_start[i], dh->text_size[i]);
        ICInvalidateRange((void *)dh->text_start[i], dh->text_size[i]);
    }
    for (int i = 0; i < 11; i++) {
        if (!dh->data_size[i] || dh->data_start[i] < 0x80003100) continue;
        memcpy((void *)dh->data_start[i], buf + dh->data_pos[i], dh->data_size[i]);
        DCFlushRange((void *)dh->data_start[i], dh->data_size[i]);
    }
    if (dh->bss_size && dh->bss_start >= 0x80003100) {
        memset((void *)dh->bss_start, 0, dh->bss_size);
        DCFlushRange((void *)dh->bss_start, dh->bss_size);
    }

    void (*ep)(void) = (void (*)(void))dh->entry_point;
    free(buf);

    WPAD_Shutdown();
    VIDEO_SetBlack(TRUE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    fatUnmount("sd");
    fatUnmount("usb");
    USB_Deinitialize();

    u32 level;
    SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
    _CPU_ISR_Disable(level);
    ep();
    _CPU_ISR_Restore(level);
}

typedef struct {
    FILE *fp;
    size_t written_total;
    size_t total_uncomp;
    int last_pct;
    const char *title;
    bool write_error;
} ExtractCtx;

static size_t zip_write_cb(void *pOpaque, mz_uint64 file_ofs, const void *pBuf, size_t n) {
    (void)file_ofs;
    ExtractCtx *ctx = (ExtractCtx *)pOpaque;
    if (!ctx->fp || ctx->write_error) return 0;
    size_t w = fwrite(pBuf, 1, n, ctx->fp);
    if (w != n) {
        ctx->write_error = true;
        return 0;
    }
    ctx->written_total += w;
    int pct = ctx->total_uncomp ? (78 + (int)((ctx->written_total * 21) / ctx->total_uncomp)) : 95;
    if (pct > 99) pct = 99;
    if (pct != ctx->last_pct) {
        char det[96];
        snprintf(det, sizeof(det), "Writing %u/%u KB...", (unsigned)(ctx->written_total / 1024), (unsigned)(ctx->total_uncomp / 1024));
        render_progress(ctx->title, det, pct);
        ctx->last_pct = pct;
    }
    return w;
}

/* Stream HTTP GET body directly to SD/USB so any size zip (20MB, 50MB+) works with minimal RAM */
static bool http_download_to_file(const char *path, const char *dest_path, const char *prog_title) {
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
            snprintf(status_msg, sizeof(status_msg), "DNS failed: %.80s", server_host);
            return false;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    int sock = open_tcp_socket();
    if (sock < 0) {
        snprintf(status_msg, sizeof(status_msg), "Socket error %d", sock);
        return false;
    }

    if (net_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(sock);
        strcpy(status_msg, "Connect failed");
        return false;
    }

    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                        path, server_host, server_port);
    net_write(sock, req, rlen);

    FILE *fp = fopen(dest_path, "wb");
    if (!fp) {
        net_close(sock);
        strcpy(status_msg, "Cannot write temp zip");
        return false;
    }

    static uint8_t io_buf[32 * 1024];
    char hdr[2048];
    size_t hdr_len = 0;
    bool hdr_done = false;
    size_t expected = 0;
    size_t total = 0;
    int last_pct = -1;
    bool ok = true;

    for (;;) {
        int n = net_read(sock, io_buf, sizeof(io_buf));
        if (n <= 0) break;

        if (!hdr_done) {
            size_t copy = (size_t)n;
            if (hdr_len + copy >= sizeof(hdr)) copy = sizeof(hdr) - 1 - hdr_len;
            memcpy(hdr + hdr_len, io_buf, copy);
            hdr_len += copy;
            hdr[hdr_len] = '\0';

            char *end = strstr(hdr, "\r\n\r\n");
            if (end) {
                if (strncmp(hdr, "HTTP/1.1 200", 12) != 0 && strncmp(hdr, "HTTP/1.0 200", 12) != 0) {
                    snprintf(status_msg, sizeof(status_msg), "HTTP error on %.60s", path);
                    ok = false;
                    break;
                }
                char *cl = strstr(hdr, "Content-Length: ");
                if (!cl) cl = strstr(hdr, "content-length: ");
                if (cl) expected = (size_t)atol(cl + 16);

                size_t used_from_chunk = (size_t)(end + 4 - hdr) - (hdr_len - copy);
                if (used_from_chunk < (size_t)n) {
                    size_t body_n = (size_t)n - used_from_chunk;
                    if (fwrite(io_buf + used_from_chunk, 1, body_n, fp) != body_n) {
                        strcpy(status_msg, "SD/USB write error");
                        ok = false;
                        break;
                    }
                    total += body_n;
                }
                hdr_done = true;
            }
        } else {
            if (fwrite(io_buf, 1, (size_t)n, fp) != (size_t)n) {
                strcpy(status_msg, "SD/USB write error");
                ok = false;
                break;
            }
            total += (size_t)n;
        }

        if (prog_title && hdr_done) {
            int pct = expected ? (int)((total * 75) / expected) : 40;
            if (pct > 75) pct = 75;
            if (pct / 3 != last_pct / 3) {
                char det[96];
                if (expected) {
                    snprintf(det, sizeof(det), "Downloading %u/%u KB...", (unsigned)(total / 1024), (unsigned)(expected / 1024));
                } else {
                    snprintf(det, sizeof(det), "Downloading %u KB...", (unsigned)(total / 1024));
                }
                render_progress(prog_title, det, pct);
                last_pct = pct;
            }
        }
    }

    fclose(fp);
    net_close(sock);

    if (!ok || !hdr_done || total < 64) {
        remove(dest_path);
        if (ok && total < 64) strcpy(status_msg, "Empty download");
        return false;
    }
    return true;
}

static void install_app(const StoreApp *a) {
    char title[96];
    snprintf(title, sizeof(title), "Installing %s", a->name);
    render_progress(title, "Connecting to RiiStore...", 0);

    char path[96];
    snprintf(path, sizeof(path), "/api/download/%.48s", a->id);

    char tmp_zip[96];
    snprintf(tmp_zip, sizeof(tmp_zip), "%s/apps/_riistore_tmp.zip", install_root);
    ensure_dirs(tmp_zip);

    if (!http_download_to_file(path, tmp_zip, title)) {
        render_progress("Download Failed", status_msg, 0);
        wait_ab();
        return;
    }

    render_progress(title, "Opening zip archive...", 78);

    mz_zip_archive za;
    memset(&za, 0, sizeof(za));
    if (!mz_zip_reader_init_file(&za, tmp_zip, 0)) {
        remove(tmp_zip);
        render_progress("Extract Failed", "Invalid zip archive", 0);
        wait_ab();
        return;
    }

    mz_uint num = mz_zip_reader_get_num_files(&za);
    size_t total_uncomp = 0;
    for (mz_uint i = 0; i < num; i++) {
        mz_zip_archive_file_stat st;
        if (mz_zip_reader_file_stat(&za, i, &st) && !mz_zip_reader_is_file_a_directory(&za, i)) {
            total_uncomp += (size_t)st.m_uncomp_size;
        }
    }

    ExtractCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.total_uncomp = total_uncomp;
    ctx.last_pct = 78;
    ctx.title = title;

    int files_written = 0;
    int files_failed = 0;
    char err_detail[96] = "";

    for (mz_uint i = 0; i < num; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&za, i, &st)) continue;
        if (mz_zip_reader_is_file_a_directory(&za, i)) continue;

        char out_path[320];
        snprintf(out_path, sizeof(out_path), "%s/%.290s", install_root, st.m_filename);
        ensure_dirs(out_path);

        FILE *fp = fopen(out_path, "wb");
        if (!fp) {
            files_failed++;
            snprintf(err_detail, sizeof(err_detail), "Cannot create %.50s", st.m_filename);
            continue;
        }

        ctx.fp = fp;
        ctx.write_error = false;
        /* Stream directly from zip file on SD/USB to target file (tiny RAM footprint) */
        mz_bool ok = mz_zip_reader_extract_to_callback(&za, i, zip_write_cb, &ctx, 0);
        fclose(fp);
        ctx.fp = NULL;

        if (!ok || ctx.write_error) {
            remove(out_path);
            files_failed++;
            snprintf(err_detail, sizeof(err_detail), "Failed: %.60s", st.m_filename);
            break;
        }
        files_written++;
    }

    mz_zip_reader_end(&za);
    remove(tmp_zip);

    scan_installed();
    rebuild_filter();

    if (files_failed > 0 || files_written == 0) {
        render_progress("Install Failed", err_detail[0] ? err_detail : "No files extracted", 0);
    } else {
        char done_msg[96];
        snprintf(done_msg, sizeof(done_msg), "Installed %d files to %s/  Press [A]", files_written, install_root);
        render_progress("Done!", done_msg, 100);
    }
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

            if (filt_count > 0 && ptr_y >= 106 && ptr_y < 386) {
                int start = (cursor / 2) * 2;
                int slot = (ptr_y - 106) / 140;
                if (slot >= 0 && slot < 2 && start + slot < filt_count) {
                    cursor = start + slot;
                }
            }
        }

        uint32_t w = WPAD_ButtonsDown(0);
        uint32_t g = PAD_ButtonsDown(0);
        g_frame++;

        if ((w & WPAD_BUTTON_HOME) || (g & PAD_BUTTON_START)) break;

        if (detail_open) {
            const StoreApp *sel = &apps[detail_idx];
            if ((w & WPAD_BUTTON_B) || (g & PAD_BUTTON_B)) {
                detail_open = false;
            } else if ((w & WPAD_BUTTON_A) || (g & PAD_BUTTON_A)) {
                if (ir.valid && ptr_x >= 426 && ptr_x <= 596 && ptr_y >= 348 && ptr_y <= 396) {
                    detail_open = false;
                } else {
                    detail_open = false;
                    if (sel->installed && !sel->has_update) {
                        launch_app(sel);
                    } else {
                        install_app(sel);
                    }
                }
            }
            render_detail(sel);
            continue;
        }

        if ((w & WPAD_BUTTON_1) || (g & PAD_BUTTON_X)) {
            fetch_catalog();
        }
        if ((w & WPAD_BUTTON_2) || (g & PAD_BUTTON_Y)) {
            toggle_drive();
        }
        if ((w & (WPAD_BUTTON_LEFT | WPAD_BUTTON_MINUS)) || (g & (PAD_BUTTON_LEFT | PAD_TRIGGER_L))) {
            active_cat = (active_cat + CAT_COUNT - 1) % CAT_COUNT;
            rebuild_filter();
        }
        if ((w & (WPAD_BUTTON_RIGHT | WPAD_BUTTON_PLUS)) || (g & (PAD_BUTTON_RIGHT | PAD_TRIGGER_R))) {
            active_cat = (active_cat + 1) % CAT_COUNT;
            rebuild_filter();
        }
        if (filt_count > 0) {
            if ((w & WPAD_BUTTON_UP) || (g & PAD_BUTTON_UP))
                cursor = (cursor + filt_count - 1) % filt_count;
            if ((w & WPAD_BUTTON_DOWN) || (g & PAD_BUTTON_DOWN))
                cursor = (cursor + 1) % filt_count;
        }
        if ((w & WPAD_BUTTON_A) || (g & PAD_BUTTON_A)) {
            if (ir.valid && ptr_x >= 510 && ptr_x <= 622 && ptr_y >= 13 && ptr_y <= 43) {
                toggle_drive();
            } else if (ir.valid && ptr_y >= 58 && ptr_y <= 96) {
                int tab_w = SCREEN_W / CAT_COUNT;
                int t = ptr_x / tab_w;
                if (t >= 0 && t < CAT_COUNT) {
                    active_cat = t;
                    rebuild_filter();
                }
            } else if (filt_count > 0) {
                const StoreApp *sel = &apps[filt_idx[cursor]];
                bool hit_btn = false;
                if (ir.valid && ptr_y >= 106 && ptr_y < 386) {
                    int slot = (ptr_y - 106) / 140;
                    int rel_y = (ptr_y - 106) % 140;
                    (void)slot;
                    /* Only the right-side Get / Update / Open button acts directly */
                    if (ptr_x >= 456 && ptr_x <= 604 && rel_y >= 14 && rel_y <= 86) {
                        hit_btn = true;
                    }
                }
                if (hit_btn || !ir.valid) {
                    if (sel->installed && !sel->has_update) {
                        launch_app(sel);
                    } else {
                        install_app(sel);
                    }
                } else {
                    detail_idx = filt_idx[cursor];
                    detail_open = true;
                }
            }
        }

        render_main();
    }

    return 0;
}
