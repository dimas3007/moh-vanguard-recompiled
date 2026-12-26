#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "iso9660.h"

#define MAX_ISO_FILES 1024
#define MAX_OPEN_FDS  64

typedef struct {
    char     path[160];
    uint32_t lba;
    uint32_t size;
} IsoEntry;

typedef struct {
    int      in_use;
    uint32_t lba;
    uint32_t size;
    uint32_t pos;
    char     path[160];
} IsoFd;

static FILE    *g_iso = NULL;
static SRWLOCK  g_iso_lock = SRWLOCK_INIT; /* file position: the game thread and the reader thread (hle/sif.c) */
static IsoEntry g_entries[MAX_ISO_FILES];
static int      g_entry_count = 0;
static int      g_walk_ok;
static IsoFd    g_fds[MAX_OPEN_FDS];

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Returns 0 when the directory and everything under it is readable and well formed. */
static int walk_dir(uint32_t lba, uint32_t size, const char *prefix, int depth) {
    if (depth > 8 || size == 0 || size > 1024u * 1024u) return -1; /* 8 levels are the limit of ISO 9660 */
    int bad = 0;
    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) return -1;
    _fseeki64(g_iso, (int64_t)lba * 2048LL, SEEK_SET);
    if (fread(buf, 1, size, g_iso) != size) {
        free(buf);
        return -1;
    }

    uint32_t pos = 0;
    while (pos < size) {
        uint8_t rec_len = buf[pos];
        if (rec_len == 0) {
            pos = ((pos / 2048u) + 1u) * 2048u;
            continue;
        }
        if (rec_len < 34 || pos + rec_len > size || 33u + buf[pos + 32] > rec_len) { bad = -1; break; }
        uint32_t ext_lba  = rd_le32(buf + pos + 2);
        uint32_t ext_size = rd_le32(buf + pos + 10);
        uint8_t  flags    = buf[pos + 25];
        uint8_t  nlen     = buf[pos + 32];
        const char *raw_name = (const char *)(buf + pos + 33);
        pos += rec_len;

        if (nlen == 1 && (raw_name[0] == 0 || raw_name[0] == 1)) continue;

        char name[128];
        int copy_len = (nlen < 127) ? nlen : 127;
        int out_len = 0;
        for (int i = 0; i < copy_len; i++) {
            if (raw_name[i] == ';') break;
            name[out_len++] = (char)toupper((unsigned char)raw_name[i]);
        }
        name[out_len] = 0;

        char full[160];
        snprintf(full, sizeof(full), "%s/%s", prefix, name);

        if (flags & 2) {
            if (walk_dir(ext_lba, ext_size, full, depth + 1) != 0) { bad = -1; break; }
        } else if (g_entry_count < MAX_ISO_FILES) {
            strncpy(g_entries[g_entry_count].path, full, sizeof(g_entries[g_entry_count].path) - 1);
            g_entries[g_entry_count].lba = ext_lba;
            g_entries[g_entry_count].size = ext_size;
            g_entry_count++;
        }
    }
    free(buf);
    return bad;
}

int iso_mount(const char *iso_path) {
    if (g_iso) { fclose(g_iso); g_iso = NULL; }
    g_entry_count = 0;
    memset(g_fds, 0, sizeof(g_fds));

    g_iso = fopen(iso_path, "rb");
    if (!g_iso) {
        fprintf(stderr, "[ISO] WARNING: could not open '%s'\n", iso_path);
        return -1;
    }

    uint8_t pvd[2048];
    _fseeki64(g_iso, 16LL * 2048LL, SEEK_SET);
    if (fread(pvd, 1, 2048, g_iso) != 2048 || memcmp(pvd + 1, "CD001", 5) != 0) {
        fprintf(stderr, "[ISO] ERROR: invalid ISO9660 header in '%s'\n", iso_path);
        fclose(g_iso);
        g_iso = NULL;
        return -1;
    }

    uint32_t root_lba  = rd_le32(pvd + 156 + 2);
    uint32_t root_size = rd_le32(pvd + 156 + 10);
    g_walk_ok = walk_dir(root_lba, root_size, "", 1) == 0;
    printf("[ISO] Mounted '%s': %d files indexed.\n", iso_path, g_entry_count);
    return 0;
}

/* The table of files as text: "path lba size" per line. NULL when a directory is damaged. */
char *iso_file_table(size_t *len) {
    if (!g_iso || !g_walk_ok) return NULL;
    size_t cap = (size_t)g_entry_count * 192u + 1u, n = 0;
    char *s = (char *)malloc(cap);
    for (int i = 0; s && i < g_entry_count; i++)
        n += (size_t)snprintf(s + n, cap - n, "%s %u %u\n", g_entries[i].path, g_entries[i].lba, g_entries[i].size);
    *len = n;
    return s;
}

/* Are all files within the image? 0 = yes. */
int iso_check_size(void) {
    if (!g_iso || g_entry_count == 0) return -1;
    _fseeki64(g_iso, 0, SEEK_END);
    int64_t size = _ftelli64(g_iso);
    for (int i = 0; i < g_entry_count; i++)
        if ((int64_t)g_entries[i].lba * 2048LL + g_entries[i].size > size) return -1;
    return 0;
}

static void normalize_path(const char *in, char *out, size_t out_sz) {
    const char *p = in;
    /* Strip cdrom0:, host0:, etc. */
    const char *colon = strchr(p, ':');
    if (colon) p = colon + 1;

    size_t i = 0;
    if (*p != '/' && *p != '\\') {
        if (i + 1 < out_sz) out[i++] = '/';
    }
    while (*p && *p != ';' && i + 1 < out_sz) {
        char c = (*p == '\\') ? '/' : (char)toupper((unsigned char)*p);
        out[i++] = c;
        p++;
    }
    out[i] = 0;
}

int iso_find(const char *ps2_path, uint32_t *out_lba, uint32_t *out_size) {
    char norm[160];
    normalize_path(ps2_path, norm, sizeof(norm));
    for (int i = 0; i < g_entry_count; i++) {
        if (strcmp(g_entries[i].path, norm) == 0) {
            if (out_lba) *out_lba = g_entries[i].lba;
            if (out_size) *out_size = g_entries[i].size;
            return 0;
        }
    }
    return -1;
}

static size_t read_at(int64_t pos, void *dst, size_t len) {
    AcquireSRWLockExclusive(&g_iso_lock);
    _fseeki64(g_iso, pos, SEEK_SET);
    size_t got = fread(dst, 1, len, g_iso);
    ReleaseSRWLockExclusive(&g_iso_lock);
    return got;
}

int iso_read_sectors(uint32_t lba, uint32_t count, void *dst) {
    if (!g_iso) return -1;
    size_t want = (size_t)count * 2048u;
    return read_at((int64_t)lba * 2048LL, dst, want) == want ? 0 : -1;
}

int iso_read_bytes(uint32_t lba, uint32_t offset, uint32_t len, void *dst) {
    if (!g_iso) return -1;
    return (int)read_at((int64_t)lba * 2048LL + (int64_t)offset, dst, len);
}

/* Test aid: MOH_START_LEVEL=<name> (e.g. 1_5) changes startLevel="1_99" in DATA/GAME.XML, the game's
 * own level list, as it is read. The game then boots straight into that level instead of the shell.
 * The text keeps its length (spaces go after the closing quote). Off by default. */
static void patch_start_level(const char *path, char *buf, int len) {
    static const char key[] = "startLevel=\"1_99\"";
    const char *lv = getenv("MOH_START_LEVEL");
    if (!lv || !*lv || strlen(lv) > 4 || strcmp(path, "/DATA/GAME.XML") != 0) return;
    int klen = (int)sizeof(key) - 1;
    for (int i = 0; i + klen <= len; i++) {
        if (memcmp(buf + i, key, (size_t)klen) != 0) continue;
        char rep[32];
        snprintf(rep, sizeof(rep), "startLevel=\"%s\"    ", lv);
        memcpy(buf + i, rep, (size_t)klen);
        printf("[ISO] MOH_START_LEVEL: game.xml startLevel is now %s\n", lv);
        return;
    }
}

int iso_fd_open(const char *ps2_path) {
    uint32_t lba = 0, size = 0;
    if (iso_find(ps2_path, &lba, &size) != 0) {
        return -1;
    }
    for (int i = 1; i < MAX_OPEN_FDS; i++) {
        if (!g_fds[i].in_use) {
            g_fds[i].in_use = 1;
            g_fds[i].lba = lba;
            g_fds[i].size = size;
            g_fds[i].pos = 0;
            normalize_path(ps2_path, g_fds[i].path, sizeof(g_fds[i].path));
            return i;
        }
    }
    return -1;
}

int iso_fd_close(int fd) {
    if (fd <= 0 || fd >= MAX_OPEN_FDS || !g_fds[fd].in_use) return -1;
    g_fds[fd].in_use = 0;
    return 0;
}

int iso_fd_read_begin(int fd, uint32_t len, uint32_t *lba, uint32_t *offset) {
    if (fd <= 0 || fd >= MAX_OPEN_FDS || !g_fds[fd].in_use) return -1;
    IsoFd *f = &g_fds[fd];
    uint32_t avail = f->pos < f->size ? f->size - f->pos : 0;
    if (len > avail) len = avail;
    *lba = f->lba;
    *offset = f->pos;
    f->pos += len;
    return (int)len;
}

void iso_fd_read_end(uint32_t lba, void *dst, int got) {
    if (got <= 0) return;
    for (int i = 0; i < g_entry_count; i++)
        if (g_entries[i].lba == lba) { patch_start_level(g_entries[i].path, (char *)dst, got); return; }
}

int iso_fd_read(int fd, void *dst, uint32_t len) {
    uint32_t lba = 0, offset = 0;
    int want = iso_fd_read_begin(fd, len, &lba, &offset);
    if (want <= 0) return want;
    int got = iso_read_bytes(lba, offset, (uint32_t)want, dst);
    if (got < want) g_fds[fd].pos = offset + (uint32_t)(got > 0 ? got : 0);
    iso_fd_read_end(lba, dst, got);
    return got;
}

int iso_fd_lseek(int fd, int32_t offset, int whence) {
    if (fd <= 0 || fd >= MAX_OPEN_FDS || !g_fds[fd].in_use) return -1;
    IsoFd *f = &g_fds[fd];
    int64_t npos = f->pos;
    if (whence == 0) npos = offset;
    else if (whence == 1) npos = (int64_t)f->pos + offset;
    else if (whence == 2) npos = (int64_t)f->size + offset;
    if (npos < 0) npos = 0;
    if (npos > (int64_t)f->size) npos = (int64_t)f->size;
    f->pos = (uint32_t)npos;
    return (int)f->pos;
}
