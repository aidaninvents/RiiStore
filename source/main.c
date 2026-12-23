/*
 * RiiStore v1.0.0.0.0
 * Nintendo Wii Homebrew Store client.
 *
 * - Fetches app catalog from RiiStore server (/api/apps)
 * - Downloads and extracts verified .zip packages directly to sd:/apps/ or usb:/apps/
 * - Scans local apps/ folders and marks non-RiiStore apps as:
 *   "This app was installed using other software"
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

#define MAX_APPS        64
#define MAX_OTHER       64
#define MAX_JSON_BUF    (256 * 1024)
#define MAX_ZIP_BUF     (16 * 1024 * 1024)

typedef struct {
    char id[48];
    char name[64];
    char version[32];
    char author[48];
    char desc[160];
    bool installed;
} StoreApp;

static void *xfb = NULL;
static GXRModeObj *rmode = NULL;

static char server_host[128] = "192.168.1.11";
static int  server_port = 8095;
static char install_root[16] = "sd:";

static StoreApp apps[MAX_APPS];
static int app_count = 0;

static char other_apps[MAX_OTHER][48];
static int other_count = 0;

static char status_msg[128] = "Starting RiiStore...";

static void init_video(void) {
    VIDEO_Init();
    WPAD_Init();
    PAD_Init();

    rmode = VIDEO_GetPreferredMode(NULL);
    xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    console_init(xfb, 16, 16, rmode->fbWidth - 32, rmode->xfbHeight - 32,
                 rmode->fbWidth * VI_DISPLAY_PIX_SZ);

    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (rmode->viTVMode & VI_NON_INTERLACE)
        VIDEO_WaitVSync();
}

static void mount_storage(void) {
    fatInitDefault();
    if (fatMountSimple("sd", &__io_wiisd)) {
        strcpy(install_root, "sd:");
    } else if (fatMountSimple("usb", &__io_usbstorage)) {
        strcpy(install_root, "usb:");
    } else {
        usleep(250000);
        if (fatMountSimple("usb", &__io_usbstorage)) {
            strcpy(install_root, "usb:");
        }
    }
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

static uint8_t *http_get(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0;

    struct hostent *he = net_gethostbyname(server_host);
    if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
        snprintf(status_msg, sizeof(status_msg), "DNS failed: %s", server_host);
        return NULL;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)server_port);
    memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);

    int sock = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        snprintf(status_msg, sizeof(status_msg), "Socket error: %d", sock);
        return NULL;
    }

    if (net_connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        net_close(sock);
        snprintf(status_msg, sizeof(status_msg), "Could not connect to %s:%d", server_host, server_port);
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
    }
    net_close(sock);
    buf[total] = '\0';

    char *hdr_end = strstr((char *)buf, "\r\n\r\n");
    if (!hdr_end) {
        free(buf);
        strcpy(status_msg, "Bad HTTP response");
        return NULL;
    }

    /* Handle HTTP 302 redirect (not supported natively for HTTPS without BearSSL) */
    if (strncmp((char *)buf, "HTTP/1.1 30", 11) == 0 || strncmp((char *)buf, "HTTP/1.0 30", 11) == 0) {
        free(buf);
        strcpy(status_msg, "Server redirected (cache zip on server first)");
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
        if (*p == '\\' && (p + 1) < obj_end) {
            p++;
        }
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
    strcpy(status_msg, "Fetching RiiStore catalog...");
    size_t len = 0;
    uint8_t *json = http_get("/api/apps", MAX_JSON_BUF, &len);
    if (!json) return;

    app_count = 0;
    const char *p = strstr((const char *)json, "\"apps\"");
    if (p) p = strchr(p, '[');
    if (!p) {
        free(json);
        strcpy(status_msg, "Invalid catalog JSON");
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
    snprintf(status_msg, sizeof(status_msg), "Loaded %d apps from %s:%d", app_count, server_host, server_port);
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
    printf("\x1b[2J\x1b[H");
    printf("\x1b[44;37m  RiiStore v1.0.0.0.0 — Installing %s  \x1b[40;37m\n\n", a->name);
    printf("Downloading /api/download/%s ...\n", a->id);

    char path[96];
    snprintf(path, sizeof(path), "/api/download/%s", a->id);

    size_t zlen = 0;
    uint8_t *zbuf = http_get(path, MAX_ZIP_BUF, &zlen);
    if (!zbuf || zlen < 64) {
        printf("\x1b[31mDownload failed:\x1b[37m %s\n", status_msg);
        free(zbuf);
        printf("\nPress [A] or [B] to return...");
        for (;;) {
            WPAD_ScanPads(); PAD_ScanPads();
            if ((WPAD_ButtonsDown(0) & (WPAD_BUTTON_A | WPAD_BUTTON_B)) ||
                (PAD_ButtonsDown(0) & (PAD_BUTTON_A | PAD_BUTTON_B))) break;
            VIDEO_WaitVSync();
        }
        return;
    }

    printf("Downloaded %u bytes. Extracting to %s/ ...\n", (unsigned)zlen, install_root);

    mz_zip_archive za;
    memset(&za, 0, sizeof(za));
    if (!mz_zip_reader_init_mem(&za, zbuf, zlen, 0)) {
        printf("\x1b[31mError:\x1b[37m Invalid zip archive.\n");
        free(zbuf);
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
            printf("  %s (%u B)\n", st.m_filename, (unsigned)flen);
            written++;
        }
        mz_free(fbuf);
    }

    mz_zip_reader_end(&za);
    free(zbuf);

    scan_installed();
    printf("\n\x1b[32mDone!\x1b[37m Extracted %d files.\n", written);
    printf("Press [A] or [B] to continue...");
    for (;;) {
        WPAD_ScanPads(); PAD_ScanPads();
        if ((WPAD_ButtonsDown(0) & (WPAD_BUTTON_A | WPAD_BUTTON_B)) ||
            (PAD_ButtonsDown(0) & (PAD_BUTTON_A | PAD_BUTTON_B))) break;
        VIDEO_WaitVSync();
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    init_video();
    mount_storage();
    load_server_cfg();

    printf("\x1b[2J\x1b[H");
    printf("\x1b[44;37m  RiiStore v1.0.0.0.0  \x1b[40;37m\n\n");
    printf("Connecting to Wi-Fi...\n");

    if (if_config(NULL, NULL, NULL, true, 15) >= 0) {
        fetch_catalog();
    } else {
        strcpy(status_msg, "Wi-Fi connection failed");
        scan_installed();
    }

    int cursor = 0;
    for (;;) {
        printf("\x1b[2J\x1b[H");
        printf("\x1b[44;37m  RiiStore v1.0.0.0.0  \x1b[40;37m  [%s]\n", install_root);
        printf("Server: %s:%d | %s\n\n", server_host, server_port, status_msg);

        if (app_count == 0) {
            printf("  (No apps loaded — press [1/X] to retry)\n\n");
        } else {
            for (int i = 0; i < app_count; i++) {
                const char *tag = apps[i].installed ? "\x1b[32m[INSTALLED]\x1b[37m" : "\x1b[33m[AVAILABLE]\x1b[37m";
                if (i == cursor) {
                    printf(" \x1b[36m>\x1b[37m \x1b[47;30m %-18s %-8s \x1b[40;37m %s\n",
                           apps[i].name, apps[i].version, tag);
                } else {
                    printf("   %-18s %-8s %s\n", apps[i].name, apps[i].version, tag);
                }
            }
            printf("\nSelected: %s by %s\n", apps[cursor].name, apps[cursor].author);
            printf("  %.70s\n\n", apps[cursor].desc);
        }

        if (other_count > 0) {
            printf("\x1b[35mOther apps found (%d):\x1b[37m\n", other_count);
            int show = (other_count < 4) ? other_count : 4;
            for (int i = 0; i < show; i++) {
                printf("  - %s: This app was installed using other software\n", other_apps[i]);
            }
            if (other_count > show) printf("  ...and %d more\n", other_count - show);
            printf("\n");
        }

        printf("D-Pad: Move   [A]: Download/Install   [1/X]: Refresh   [HOME]: Exit\n");

        uint32_t w = 0, g = 0;
        while (w == 0 && g == 0) {
            WPAD_ScanPads();
            PAD_ScanPads();
            w = WPAD_ButtonsDown(0);
            g = PAD_ButtonsDown(0);
            VIDEO_WaitVSync();
        }

        if ((w & WPAD_BUTTON_HOME) || (g & PAD_BUTTON_START)) break;
        if ((w & WPAD_BUTTON_1) || (g & PAD_BUTTON_X)) {
            fetch_catalog();
            if (cursor >= app_count) cursor = 0;
        }
        if (app_count > 0) {
            if ((w & WPAD_BUTTON_UP) || (g & PAD_BUTTON_UP))
                cursor = (cursor + app_count - 1) % app_count;
            if ((w & WPAD_BUTTON_DOWN) || (g & PAD_BUTTON_DOWN))
                cursor = (cursor + 1) % app_count;
            if ((w & WPAD_BUTTON_A) || (g & PAD_BUTTON_A))
                install_app(&apps[cursor]);
        }
    }

    return 0;
}
