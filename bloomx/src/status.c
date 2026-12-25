/* status.c — constellation status for BloomX (see status.h).
 *
 * Published file (schema 1):
 *   { "schema": 1, "project": "bloomx", "version": "<version>",
 *     "status": "ok", "platform": "linux|macos|windows|other",
 *     "pid": <pid>, "updated": <unix time> }
 *
 * Neighbours are discovered by scanning the parent state directory (and
 * ~/.cache-mango when it exists) for <name>/status.json.  Only flat
 * "key": "value" pairs are read; anything unreadable is skipped quietly. */
#include "status.h"
#include "version.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define bx_mkdir(p) _mkdir(p)
#define bx_getpid() ((long)_getpid())
#else
#include <unistd.h>
#define bx_mkdir(p) mkdir((p), 0700)
#define bx_getpid() ((long)getpid())
#endif

#define BX_ST_PATH 4096
#define BX_ST_MAX_NEIGHBOURS 16
#define BX_ST_READ_CAP 4096

typedef struct {
    char project[64];
    char version[64];
    char status[32];
} BxNeighbour;

static const char *status_platform(void) {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "other";
#endif
}

/* Join "base/leaf" into out, collapsing one trailing slash on base.
   Returns 0 on success, -1 if the result would not fit. */
static int join_path(char *out, size_t cap, const char *base, const char *leaf) {
    size_t blen = strlen(base);
    int n;
    while (blen > 1 && base[blen - 1] == '/') blen--;
    n = snprintf(out, cap, "%.*s/%s", (int)blen, base, leaf);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* Resolve the directory where BloomX publishes status.json:
   $BLOOMX_STATE_DIR, else $XDG_STATE_HOME/bloomx, else $HOME/.local/state/bloomx. */
static int resolve_state_dir(char *out, size_t cap) {
    const char *v = getenv("BLOOMX_STATE_DIR");
    if (v && v[0]) {
        if (strlen(v) >= cap) return -1;
        memcpy(out, v, strlen(v) + 1);
        return 0;
    }
    v = getenv("XDG_STATE_HOME");
    if (v && v[0]) return join_path(out, cap, v, "bloomx");
    v = getenv("HOME");
    if (v && v[0]) {
        char base[BX_ST_PATH];
        if (join_path(base, sizeof base, v, ".local/state") != 0) return -1;
        return join_path(out, cap, base, "bloomx");
    }
    return -1;
}

/* Create path and any missing parents (0700 on new directories). */
static int ensure_dir(const char *path) {
    char tmp[BX_ST_PATH];
    size_t len = strlen(path), i;
    struct stat st;
    if (len == 0 || len >= sizeof tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (bx_mkdir(tmp) != 0 && errno != EEXIST) return -1;
            tmp[i] = '/';
        }
    }
    if (bx_mkdir(tmp) != 0 && errno != EEXIST) return -1;
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    return 0;
}

/* Write data to path through a sibling temp file and rename(), so readers
   never observe a half-written file.  Returns 0 on success. */
static int write_atomic(const char *path, const char *data) {
    char tmp[BX_ST_PATH];
    FILE *f;
    size_t len = strlen(data);
    int ok;
    if (snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, bx_getpid()) >= (int)sizeof tmp) return -1;
    f = fopen(tmp, "wb");
    if (!f) return -1;
    ok = (fwrite(data, 1, len, f) == len);
#ifndef _WIN32
    if (ok && fflush(f) != 0) ok = 0;
    if (ok && fsync(fileno(f)) != 0) ok = 0; /* durability is best effort */
#else
    if (ok && fflush(f) != 0) ok = 0;
#endif
    if (fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

/* Extract "key": "string" from a flat JSON object.  Returns 1 when found. */
static int json_str_field(const char *json, const char *key, char *out, size_t cap) {
    char pat[80];
    const char *p;
    size_t i = 0;
    int n = snprintf(pat, sizeof pat, "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof pat) return 0;
    p = strstr(json, pat);
    if (!p) return 0;
    p += n;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return 0;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"' && *p != '\n') {
        if (*p == '\\' && p[1]) p++;
        if (i + 1 < cap) out[i++] = *p;
        p++;
    }
    if (*p != '"') return 0;
    out[i] = '\0';
    return 1;
}

/* Bounded copy that always NUL-terminates. */
static void copy_cstr(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int neighbour_cmp(const void *a, const void *b) {
    return strcmp(((const BxNeighbour *)a)->project, ((const BxNeighbour *)b)->project);
}

/* Scan one state root for <entry>/status.json files.  Quietly returns how
   many valid neighbours were appended (never more than max - *count). */
static int scan_root(const char *root, BxNeighbour *out, int max, int count,
                     const char *skip_dir) {
    DIR *d;
    struct dirent *e;
    if (!root || !root[0]) return count;
    d = opendir(root);
    if (!d) return count;
    while (count < max && (e = readdir(d)) != NULL) {
        char dirp[BX_ST_PATH], filep[BX_ST_PATH], buf[BX_ST_READ_CAP];
        struct stat st;
        BxNeighbour nb;
        FILE *f;
        size_t got;
        if (e->d_name[0] == '.' || strcmp(e->d_name, "bloomx") == 0) continue;
        if (join_path(dirp, sizeof dirp, root, e->d_name) != 0) continue;
        /* Never list our own state directory as a neighbour; a custom
           BLOOMX_STATE_DIR need not be named "bloomx". */
        if (skip_dir && skip_dir[0] && strcmp(dirp, skip_dir) == 0) continue;
        if (stat(dirp, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (join_path(filep, sizeof filep, dirp, "status.json") != 0) continue;
        f = fopen(filep, "rb");
        if (!f) continue;
        got = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[got] = '\0';
        memset(&nb, 0, sizeof nb);
        if (!json_str_field(buf, "project", nb.project, sizeof nb.project) || nb.project[0] == '\0')
            copy_cstr(nb.project, sizeof nb.project, e->d_name);
        if (!json_str_field(buf, "version", nb.version, sizeof nb.version)) nb.version[0] = '\0';
        if (!json_str_field(buf, "status", nb.status, sizeof nb.status)) nb.status[0] = '\0';
        out[count++] = nb;
    }
    closedir(d);
    return count;
}

/* Print a string safely inside JSON. */
static void json_print_str(FILE *f, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', f);
    for (; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(f, "\\%c", *p);
        else if (*p < 0x20 || *p == 0x7f) fprintf(f, "\\u%04x", (unsigned)*p);
        else fputc(*p, f);
    }
    fputc('"', f);
}

/* Print a string safely to a terminal (control bytes become '?'). */
static void text_print_safe(FILE *f, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    for (; *p; p++) fputc((*p < 0x20 || *p == 0x7f) ? '?' : *p, f);
}

int bloomx_status_command(int json) {
    char state_dir[BX_ST_PATH], state_file[BX_ST_PATH], root[BX_ST_PATH];
    char self_dir[BX_ST_PATH];
    char doc[1024];
    char *slash;
    BxNeighbour nb[BX_ST_MAX_NEIGHBOURS];
    int count = 0, have_dir, published = 0, i;
    time_t now = time(NULL);
    long pid = bx_getpid();

    have_dir = (resolve_state_dir(state_dir, sizeof state_dir) == 0);
    self_dir[0] = '\0';
    if (have_dir) {
        size_t slen = strlen(state_dir);
        while (slen > 1 && state_dir[slen - 1] == '/') slen--;
        if (slen > 0 && slen < sizeof self_dir) {
            memcpy(self_dir, state_dir, slen);
            self_dir[slen] = '\0';
        }
    }
    state_file[0] = '\0';
    snprintf(doc, sizeof doc,
             "{\n"
             "  \"schema\": 1,\n"
             "  \"project\": \"bloomx\",\n"
             "  \"version\": \"%s\",\n"
             "  \"status\": \"ok\",\n"
             "  \"platform\": \"%s\",\n"
             "  \"pid\": %ld,\n"
             "  \"updated\": %ld\n"
             "}\n",
             BLOOMX_VERSION, status_platform(), pid, (long)now);

    if (have_dir) {
        if (join_path(state_file, sizeof state_file, state_dir, "status.json") != 0) state_file[0] = '\0';
        if (state_file[0] && ensure_dir(state_dir) == 0 && write_atomic(state_file, doc) == 0)
            published = 1;
    }
    if (have_dir && state_file[0] && !published) {
        fprintf(stderr, "bloomx: status: could not write %s (%s)\n", state_file, strerror(errno));
    }

    /* Neighbour state roots: the parent of our state dir, and ~/.cache-mango. */
    if (have_dir) {
        size_t len = strlen(state_dir);
        while (len > 1 && state_dir[len - 1] == '/') len--;
        memcpy(root, state_dir, len + 1);
        slash = strrchr(root, '/');
        if (slash && slash != root) {
            *slash = '\0';
            count = scan_root(root, nb, BX_ST_MAX_NEIGHBOURS, count, self_dir);
        } else if (slash && slash == root && root[1] != '\0') {
            root[1] = '\0';
            count = scan_root(root, nb, BX_ST_MAX_NEIGHBOURS, count, self_dir);
        }
    }
    {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char mango[BX_ST_PATH];
            if (join_path(mango, sizeof mango, home, ".cache-mango") == 0) {
                int before = count;
                count = scan_root(mango, nb, BX_ST_MAX_NEIGHBOURS, count, self_dir);
                /* skip duplicates already listed from the other root */
                for (i = before; i < count; i++) {
                    int j, dup = 0;
                    for (j = 0; j < before; j++)
                        if (strcmp(nb[i].project, nb[j].project) == 0) dup = 1;
                    if (dup) {
                        nb[i] = nb[count - 1];
                        count--;
                        i--;
                    }
                }
            }
        }
    }
    if (count > 1) qsort(nb, (size_t)count, sizeof nb[0], neighbour_cmp);

    if (json) {
        printf("{\"schema\":1,\"project\":\"bloomx\",\"version\":\"%s\",\"status\":\"ok\","
               "\"platform\":\"%s\",\"pid\":%ld,\"updated\":%ld,\"published\":%s,"
               "\"state_file\":",
               BLOOMX_VERSION, status_platform(), pid, (long)now, published ? "true" : "false");
        json_print_str(stdout, state_file);
        printf(",\"neighbors\":[");
        for (i = 0; i < count; i++) {
            if (i) fputc(',', stdout);
            printf("{\"project\":");
            json_print_str(stdout, nb[i].project);
            printf(",\"version\":");
            json_print_str(stdout, nb[i].version);
            printf(",\"status\":");
            json_print_str(stdout, nb[i].status);
            fputc('}', stdout);
        }
        printf("]}\n");
    } else {
        printf("BloomX %s (ok)\n", BLOOMX_VERSION);
        if (state_file[0])
            printf("  state: %s (%s)\n", state_file, published ? "written" : "not written");
        else
            printf("  state: not written (set BLOOMX_STATE_DIR or HOME)\n");
        printf("  platform: %s  pid: %ld\n", status_platform(), pid);
        if (count == 0) {
            printf("  neighbours: none publishing status\n");
        } else {
            printf("  neighbours: %d publishing status\n", count);
            for (i = 0; i < count; i++) {
                printf("    ");
                text_print_safe(stdout, nb[i].project);
                printf(" ");
                text_print_safe(stdout, nb[i].version);
                if (nb[i].status[0]) {
                    printf(" (");
                    text_print_safe(stdout, nb[i].status);
                    printf(")");
                }
                printf("\n");
            }
        }
    }
    return 0;
}
