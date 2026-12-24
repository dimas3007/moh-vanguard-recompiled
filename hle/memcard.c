/* PS2 memory card HLE: the IOP MCSERV/MCMAN side of libmc, backed by host folders.
 *
 * The game links Sony's libmc (SDK 2.8) at 0x004AE2A0..0x004AF550. It binds SIF RPC server
 * 0x80000400 into the client data at 0x00664200 and sends every command with SifCallRpc in
 * NOWAIT mode; the end function signals a semaphore that sceMcSync (0x004AEB08) polls, and the
 * result is read from recv[0] (0x006657C0). Function numbers and send layouts below come from
 * disassembling that libmc:
 *
 *   0xFE init      desc 0x30          recv: [0] result, [4] mcserv ver (>=0x20A), [8] mcman ver (>=0x20E)
 *   0x01 getInfo   desc: +4 port +8 slot +0xC want format +0x10 want free +0x14 want type
 *                  +0x1C end param: [0] type, [4] free, [0x90] format (copied by 0x004AEBD0)
 *   0x02 open      name: +0 port +4 slot +8 flags +0x14 name   (mkdir = open with flags 0x40)
 *   0x03 close     desc: +0 fd
 *   0x04 seek      desc: +0 fd +0x10 offset +0x14 origin
 *   0x05 read      desc: +0 fd +0xC size +0x18 buffer +0x1C end param ([0]/[4] unaligned
 *                  head/tail sizes, copied by 0x004AE7E0; zero = data already in buffer)
 *   0x06 write     desc: +0 fd +0x14 head size, head bytes at +0x20, +0xC size +0x18 buffer
 *   0x0A flush     desc: +0 fd
 *   0x0C chdir     name: +0 port +4 slot +0x10 buffer for the old directory (EE 0x006647C0)
 *   0x0D getDir    name: +0 port +4 slot +8 flags (0 = new search) +0xC maxent +0x10 table
 *   0x0E setInfo   name: +0 port +4 slot +8 valid mask +0x10 sceMcTblGetDir
 *   0x0F delete    name: +0 port +4 slot +0x14 name
 *   0x10 format    desc: +4 port +8 slot
 *
 * Port 0 (slot 1) holds a formatted 8 MB PS2 card stored in <exe dir>/memcard/slot0 (or
 * $MOH_MEMCARD_DIR/slot0). Port 1 reports no card. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ee_ctx.h"
#include "ee_mem.h"
#include "memcard.h"

/* sceMcRes* result codes */
#define MC_OK            0
#define MC_CHANGED      (-1)
#define MC_FULL         (-3)
#define MC_NOENTRY      (-4)
#define MC_DENIED       (-5)
#define MC_NOTEMPTY     (-6)
#define MC_UPLIMIT      (-7)
#define MC_NOCARD       (-10)

/* sceMcFileAttr* */
#define ATTR_FILE   0x8497u /* exists | closed | file | rwx | PS2 */
#define ATTR_DIR    0x8427u /* exists | subdir | rwx | PS2 */

#define MC_TOTAL_CLUSTERS 8000 /* free KB reported for an empty formatted 8 MB card */
#define MC_MAX_FD 16
#define MC_PATH_MAX 1024

typedef struct {
    FILE *fp;
    int port;
} McFile;

typedef struct {
    char name[32];
    uint32_t size;
    uint16_t attr;
    FILETIME ctime, mtime;
} McDirEnt;

static McFile g_mc_fd[MC_MAX_FD];
static char g_mc_cwd[2][MC_PATH_MAX] = { "/", "/" };
static int g_mc_info_seen[2];
static char g_mc_root[MAX_PATH];
static McDirEnt *g_mc_list[2];
static int g_mc_list_n[2], g_mc_list_pos[2];
static int g_mc_log;

#define MCLOG(...) do { if (g_mc_log++ < 2000) { printf(__VA_ARGS__); fflush(stdout); } } while (0)

static int mc_card_present(int port) { return port == 0; }

static const char *mc_root(void) {
    if (!g_mc_root[0]) {
        char base[MAX_PATH];
        DWORD n = GetEnvironmentVariableA("MOH_MEMCARD_DIR", base, sizeof(base));
        if (n == 0 || n >= sizeof(base)) {
            n = GetModuleFileNameA(NULL, base, sizeof(base));
            char *slash = strrchr(base, '\\');
            if (!slash) slash = strrchr(base, '/');
            if (slash) *slash = '\0'; else strcpy(base, ".");
            strncat(base, "\\memcard", sizeof(base) - strlen(base) - 1);
        }
        CreateDirectoryA(base, NULL);
        snprintf(g_mc_root, sizeof(g_mc_root), "%s\\slot0", base);
        CreateDirectoryA(g_mc_root, NULL);
        printf("[MC] card in slot 1 backed by %s\n", g_mc_root);
    }
    return g_mc_root;
}

/* Card names may hold characters Windows rejects; store them as %XX. */
static int mc_host_char_ok(unsigned char c) {
    return c >= 0x20 && c < 0x7F && !strchr("<>:\"\\|?*%", c);
}

static void mc_encode(const char *in, char *out, size_t outsz) {
    size_t o = 0, len = strlen(in);
    for (size_t i = 0; i < len && o + 4 < outsz; i++) {
        unsigned char c = (unsigned char)in[i];
        int last = (i + 1 == len);
        if (mc_host_char_ok(c) && !(last && (c == '.' || c == ' '))) out[o++] = (char)c;
        else o += (size_t)snprintf(out + o, outsz - o, "%%%02X", c);
    }
    out[o] = '\0';
}

static void mc_decode(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < outsz; i++) {
        if (in[i] == '%' && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char hex[3] = { in[i + 1], in[i + 2], 0 };
            out[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = '\0';
}

/* Resolve a card path against the port's current directory into a normalized absolute card
 * path ("/" or "/A/B"). Returns 0 on failure (path too deep or long). */
static int mc_normalize(int port, const char *name, char *out, size_t outsz) {
    char tmp[2 * MC_PATH_MAX];
    if (name[0] == '/') snprintf(tmp, sizeof(tmp), "%s", name);
    else snprintf(tmp, sizeof(tmp), "%s/%s", g_mc_cwd[port & 1], name);
    char *parts[64];
    int np = 0;
    for (char *tok = strtok(tmp, "/"); tok; tok = strtok(NULL, "/")) {
        if (strcmp(tok, ".") == 0) continue;
        if (strcmp(tok, "..") == 0) { if (np > 0) np--; continue; }
        if (np >= 64) return 0;
        parts[np++] = tok;
    }
    size_t o = 0;
    out[0] = '\0';
    for (int i = 0; i < np; i++) {
        int n = snprintf(out + o, outsz - o, "/%s", parts[i]);
        if (n < 0 || (size_t)n >= outsz - o) return 0;
        o += (size_t)n;
    }
    if (np == 0) snprintf(out, outsz, "/");
    return 1;
}

/* Normalized card path -> host path. */
static void mc_host_path(const char *cpath, char *out, size_t outsz) {
    snprintf(out, outsz, "%s", mc_root());
    char tmp[MC_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", cpath);
    for (char *tok = strtok(tmp, "/"); tok; tok = strtok(NULL, "/")) {
        char enc[256];
        mc_encode(tok, enc, sizeof(enc));
        size_t l = strlen(out);
        snprintf(out + l, outsz - l, "\\%s", enc);
    }
}

static int mc_resolve(int port, const char *name, char *cpath, char *host) {
    if (!mc_normalize(port, name, cpath, MC_PATH_MAX)) return 0;
    mc_host_path(cpath, host, MAX_PATH * 2);
    return 1;
}

/* 0 = missing, 1 = file, 2 = directory */
static int mc_kind(const char *host) {
    DWORD a = GetFileAttributesA(host);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
}

static void mc_parent(const char *host, char *out, size_t outsz) {
    snprintf(out, outsz, "%s", host);
    char *s = strrchr(out, '\\');
    if (s) *s = '\0';
}

static int mc_dir_count(const char *host_dir) {
    char pat[MAX_PATH * 2];
    snprintf(pat, sizeof(pat), "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 2;
    int n = 0;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..")) n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n + 2; /* "." and ".." */
}

/* Clusters (1 KB) used below a host directory, counting 2 entries (512 B each) per cluster. */
static int mc_used_clusters(const char *host_dir, int depth) {
    char pat[MAX_PATH * 2];
    snprintf(pat, sizeof(pat), "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    int used = 0, entries = 2;
    if (h == INVALID_HANDLE_VALUE) return 1;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        entries++;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 8) {
                char sub[MAX_PATH * 2];
                snprintf(sub, sizeof(sub), "%s\\%s", host_dir, fd.cFileName);
                used += mc_used_clusters(sub, depth + 1);
            }
        } else {
            uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            used += (int)((sz + 1023) / 1024);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return used + (entries + 1) / 2;
}

static int mc_free_clusters(void) {
    int f = MC_TOTAL_CLUSTERS - mc_used_clusters(mc_root(), 0);
    return f < 0 ? 0 : f;
}

/* sceMcStDateTime: resv, sec, min, hour, day, month, year (u16) */
static void mc_put_time(uint8_t *p, const FILETIME *ft) {
    FILETIME lt;
    SYSTEMTIME st;
    if (ft->dwLowDateTime == 0 && ft->dwHighDateTime == 0) GetLocalTime(&st);
    else { FileTimeToLocalFileTime(ft, &lt); FileTimeToSystemTime(&lt, &st); }
    p[0] = 0;
    p[1] = (uint8_t)st.wSecond;
    p[2] = (uint8_t)st.wMinute;
    p[3] = (uint8_t)st.wHour;
    p[4] = (uint8_t)st.wDay;
    p[5] = (uint8_t)st.wMonth;
    p[6] = (uint8_t)(st.wYear & 0xFF);
    p[7] = (uint8_t)(st.wYear >> 8);
}

/* Card wildcard match: '*' any run, '?' one character. */
static int mc_match(const char *pat, const char *s) {
    if (*pat == '\0') return *s == '\0';
    if (*pat == '*') {
        while (*pat == '*') pat++;
        if (*pat == '\0') return 1;
        for (; *s; s++) if (mc_match(pat, s)) return 1;
        return 0;
    }
    if (*s == '\0') return 0;
    if (*pat == '?' || *pat == *s) return mc_match(pat + 1, s + 1);
    return 0;
}

static void mc_list_add(int port, int *cap, const McDirEnt *e) {
    if (g_mc_list_n[port] >= *cap) {
        *cap = *cap ? *cap * 2 : 32;
        g_mc_list[port] = (McDirEnt *)realloc(g_mc_list[port], (size_t)*cap * sizeof(McDirEnt));
    }
    g_mc_list[port][g_mc_list_n[port]++] = *e;
}

/* New search: list the entries of the path's directory whose names match its last component. */
static int mc_build_list(int port, const char *name) {
    char dir[MC_PATH_MAX], host_dir[MAX_PATH * 2];
    const char *pat;
    g_mc_list_n[port] = 0;
    g_mc_list_pos[port] = 0;
    /* Split before normalizing so a wildcard last component is kept verbatim. */
    char raw[MC_PATH_MAX];
    snprintf(raw, sizeof(raw), "%s", name);
    char *slash = strrchr(raw, '/');
    if (slash) {
        *slash = '\0';
        pat = name + (slash - raw) + 1;
        if (!mc_normalize(port, raw[0] ? raw : "/", dir, sizeof(dir))) return MC_NOENTRY;
    } else {
        pat = name;
        if (!mc_normalize(port, ".", dir, sizeof(dir))) return MC_NOENTRY;
    }
    if (pat[0] == '\0') pat = "*";
    mc_host_path(dir, host_dir, sizeof(host_dir));
    if (mc_kind(host_dir) != 2) return MC_NOENTRY;

    int cap = 0;
    WIN32_FILE_ATTRIBUTE_DATA self;
    memset(&self, 0, sizeof(self));
    GetFileAttributesExA(host_dir, GetFileExInfoStandard, &self);
    McDirEnt e;
    memset(&e, 0, sizeof(e));
    e.attr = ATTR_DIR;
    e.size = (uint32_t)mc_dir_count(host_dir);
    e.ctime = self.ftCreationTime;
    e.mtime = self.ftLastWriteTime;
    strcpy(e.name, ".");
    if (mc_match(pat, e.name)) mc_list_add(port, &cap, &e);
    strcpy(e.name, "..");
    if (mc_match(pat, e.name)) mc_list_add(port, &cap, &e);

    char spec[MAX_PATH * 2];
    snprintf(spec, sizeof(spec), "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(spec, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char card_name[256];
            mc_decode(fd.cFileName, card_name, sizeof(card_name));
            if (strlen(card_name) > 31 || !mc_match(pat, card_name)) continue;
            memset(&e, 0, sizeof(e));
            strcpy(e.name, card_name);
            e.ctime = fd.ftCreationTime;
            e.mtime = fd.ftLastWriteTime;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                char sub[MAX_PATH * 2];
                snprintf(sub, sizeof(sub), "%s\\%s", host_dir, fd.cFileName);
                e.attr = ATTR_DIR;
                e.size = (uint32_t)mc_dir_count(sub);
            } else {
                e.attr = ATTR_FILE;
                e.size = fd.nFileSizeLow;
            }
            mc_list_add(port, &cap, &e);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return MC_OK;
}

static int mc_get_dir(EEContext *ctx, int port, const char *name, int flags, int maxent, uint32_t tbl) {
    if (flags == 0) {
        int r = mc_build_list(port, name);
        if (r < 0) return r;
    }
    /* maxent < 0 (the game passes -1 with a NULL table): count the matches only. */
    if (maxent < 0) return g_mc_list_n[port] - g_mc_list_pos[port];
    int n = 0;
    while (n < maxent && g_mc_list_pos[port] < g_mc_list_n[port]) {
        const McDirEnt *e = &g_mc_list[port][g_mc_list_pos[port]++];
        uint32_t a = tbl + (uint32_t)n * 64u;
        uint8_t *p = ee_ptr(ctx, a);
        uint8_t *pe = ee_ptr(ctx, a + 63u);
        if (!p || !pe) break;
        memset(p, 0, 64);
        mc_put_time(p + 0, &e->ctime);
        mc_put_time(p + 8, &e->mtime);
        memcpy(p + 16, &e->size, 4);
        memcpy(p + 20, &e->attr, 2);
        memcpy(p + 32, e->name, strlen(e->name));
        n++;
    }
    return n;
}

int hle_mc_busy(void) {
    for (int i = 0; i < MC_MAX_FD; i++) if (g_mc_fd[i].fp) return 1;
    return 0;
}

static int mc_alloc_fd(void) {
    for (int i = 0; i < MC_MAX_FD; i++) if (!g_mc_fd[i].fp) return i;
    return -1;
}

static int mc_open(int port, const char *name, uint32_t flags) {
    char cpath[MC_PATH_MAX], host[MAX_PATH * 2], parent[MAX_PATH * 2];
    if (!mc_resolve(port, name, cpath, host) || strcmp(cpath, "/") == 0) return MC_NOENTRY;
    int kind = mc_kind(host);
    mc_parent(host, parent, sizeof(parent));
    if (flags == 0x40u) { /* sceMcMkdir */
        if (kind != 0 || mc_kind(parent) != 2) return MC_NOENTRY;
        return CreateDirectoryA(host, NULL) ? MC_OK : MC_DENIED;
    }
    if (kind == 2) return MC_DENIED;
    const char *mode;
    if (kind == 0) {
        if (!(flags & 0x200u)) return MC_NOENTRY; /* no SCE_CREAT */
        if (mc_kind(parent) != 2) return MC_NOENTRY;
        if (mc_free_clusters() < 1) return MC_FULL;
        mode = "w+b";
    } else if (flags & 0x400u) { /* SCE_TRUNC */
        mode = "w+b";
    } else if ((flags & 3u) == 1u) {
        mode = "rb";
    } else {
        mode = "r+b";
    }
    int fd = mc_alloc_fd();
    if (fd < 0) return MC_UPLIMIT;
    FILE *fp = fopen(host, mode);
    if (!fp) return MC_DENIED;
    g_mc_fd[fd].fp = fp;
    g_mc_fd[fd].port = port;
    return fd;
}

static FILE *mc_fp(int fd) {
    return (fd >= 0 && fd < MC_MAX_FD) ? g_mc_fd[fd].fp : NULL;
}

static int mc_delete(int port, const char *name) {
    char cpath[MC_PATH_MAX], host[MAX_PATH * 2];
    if (!mc_resolve(port, name, cpath, host) || strcmp(cpath, "/") == 0) return MC_NOENTRY;
    int kind = mc_kind(host);
    if (kind == 0) return MC_NOENTRY;
    if (kind == 2) {
        if (mc_dir_count(host) > 2) return MC_NOTEMPTY;
        return RemoveDirectoryA(host) ? MC_OK : MC_DENIED;
    }
    return DeleteFileA(host) ? MC_OK : MC_DENIED;
}

static void mc_wipe(const char *host_dir) {
    char pat[MAX_PATH * 2];
    snprintf(pat, sizeof(pat), "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        char sub[MAX_PATH * 2];
        snprintf(sub, sizeof(sub), "%s\\%s", host_dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { mc_wipe(sub); RemoveDirectoryA(sub); }
        else DeleteFileA(sub);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static void mc_read_name(EEContext *ctx, uint32_t send_ptr, char *name) {
    uint8_t *p = ee_ptr(ctx, send_ptr + 0x14u);
    name[0] = '\0';
    if (p) { memcpy(name, p, 1023); name[1023] = '\0'; }
}

void hle_mc_rpc(EEContext *ctx, uint32_t fn, uint32_t send_ptr, uint32_t send_size,
                uint32_t recv_ptr, uint32_t recv_size) {
    int32_t ret = 0;
    char name[1024];
    (void)send_size;
    if (!send_ptr && fn != 0xFEu) return;
    switch (fn) {
    case 0xFEu: /* init: report mcserv/mcman versions new enough for this libmc */
        if (recv_ptr && recv_size >= 12) {
            ee_wr32(ctx, recv_ptr + 4, 0x20Au);
            ee_wr32(ctx, recv_ptr + 8, 0x20Eu);
        }
        mc_root();
        MCLOG("[MC] init\n");
        break;
    case 0x01u: { /* getInfo */
        int port = (int)ee_rd32(ctx, send_ptr + 4);
        uint32_t ep = ee_rd32(ctx, send_ptr + 0x1C);
        int present = mc_card_present(port);
        if (ep && ee_ptr(ctx, ep) && ee_ptr(ctx, ep + 0x93u)) {
            ee_wr32(ctx, ep + 0x00, present ? 2u : 0u);                    /* type: PS2 card */
            ee_wr32(ctx, ep + 0x04, present ? (uint32_t)mc_free_clusters() : 0u);
            ee_wr32(ctx, ep + 0x90, present ? 1u : 0u);                    /* formatted */
        }
        if (!present) ret = MC_NOCARD;
        else if (!g_mc_info_seen[port & 1]) { g_mc_info_seen[port & 1] = 1; ret = MC_CHANGED; }
        else ret = MC_OK;
        static int last_ret[2] = { 99, 99 };
        if (ret != last_ret[port & 1]) MCLOG("[MC] getInfo port=%d -> %d\n", port, ret);
        last_ret[port & 1] = ret;
        break;
    }
    case 0x02u: { /* open / mkdir */
        int port = (int)ee_rd32(ctx, send_ptr + 0);
        uint32_t flags = ee_rd32(ctx, send_ptr + 8);
        mc_read_name(ctx, send_ptr, name);
        ret = mc_card_present(port) ? mc_open(port, name, flags) : MC_NOCARD;
        MCLOG("[MC] %s port=%d '%s' flags=0x%X -> %d\n", flags == 0x40u ? "mkdir" : "open",
              port, name, flags, ret);
        break;
    }
    case 0x03u: { /* close */
        int fd = (int)ee_rd32(ctx, send_ptr + 0);
        FILE *fp = mc_fp(fd);
        if (fp) { fclose(fp); g_mc_fd[fd].fp = NULL; ret = MC_OK; }
        else ret = MC_DENIED;
        MCLOG("[MC] close fd=%d -> %d\n", fd, ret);
        break;
    }
    case 0x04u: { /* seek */
        int fd = (int)ee_rd32(ctx, send_ptr + 0);
        int32_t off = (int32_t)ee_rd32(ctx, send_ptr + 0x10);
        int origin = (int)ee_rd32(ctx, send_ptr + 0x14);
        FILE *fp = mc_fp(fd);
        if (!fp || origin < 0 || origin > 2) ret = MC_DENIED;
        else if (fseek(fp, off, origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END) != 0) ret = MC_DENIED;
        else ret = (int32_t)ftell(fp);
        MCLOG("[MC] seek fd=%d off=%d origin=%d -> %d\n", fd, off, origin, ret);
        break;
    }
    case 0x05u: { /* read */
        int fd = (int)ee_rd32(ctx, send_ptr + 0);
        int32_t size = (int32_t)ee_rd32(ctx, send_ptr + 0x0C);
        uint32_t buf = ee_rd32(ctx, send_ptr + 0x18);
        uint32_t ep = ee_rd32(ctx, send_ptr + 0x1C);
        FILE *fp = mc_fp(fd);
        if (ep && ee_ptr(ctx, ep)) { ee_wr32(ctx, ep + 0, 0u); ee_wr32(ctx, ep + 4, 0u); }
        uint8_t *dst = ee_ptr(ctx, buf);
        if (!fp) ret = MC_DENIED;
        else if (size <= 0) ret = 0;
        else if (!dst || !ee_ptr(ctx, buf + (uint32_t)size - 1u)) ret = MC_DENIED;
        else ret = (int32_t)fread(dst, 1, (size_t)size, fp);
        MCLOG("[MC] read fd=%d size=%d buf=0x%08X -> %d\n", fd, size, buf, ret);
        break;
    }
    case 0x06u: { /* write */
        int fd = (int)ee_rd32(ctx, send_ptr + 0);
        uint32_t head = ee_rd32(ctx, send_ptr + 0x14);
        int32_t size = (int32_t)ee_rd32(ctx, send_ptr + 0x0C);
        uint32_t buf = ee_rd32(ctx, send_ptr + 0x18);
        FILE *fp = mc_fp(fd);
        if (!fp || head > 16u || size < 0) { ret = MC_DENIED; }
        else {
            uint8_t *hp = ee_ptr(ctx, send_ptr + 0x20);
            size_t w = 0;
            if (head && hp) w += fwrite(hp, 1, head, fp);
            if (size > 0) {
                uint8_t *src = ee_ptr(ctx, buf);
                if (src && ee_ptr(ctx, buf + (uint32_t)size - 1u)) w += fwrite(src, 1, (size_t)size, fp);
            }
            fflush(fp);
            ret = (int32_t)w;
        }
        MCLOG("[MC] write fd=%d head=%u size=%d -> %d\n", fd, head, size, ret);
        break;
    }
    case 0x0Au: { /* flush */
        FILE *fp = mc_fp((int)ee_rd32(ctx, send_ptr + 0));
        if (fp) fflush(fp);
        ret = fp ? MC_OK : MC_DENIED;
        break;
    }
    case 0x0Cu: { /* chdir: return the old directory, then change */
        int port = (int)ee_rd32(ctx, send_ptr + 0) & 1;
        uint32_t out = ee_rd32(ctx, send_ptr + 0x10);
        mc_read_name(ctx, send_ptr, name);
        if (out && ee_ptr(ctx, out) && ee_ptr(ctx, out + 0x3FFu)) {
            uint8_t *o = ee_ptr(ctx, out);
            memset(o, 0, 0x400);
            memcpy(o, g_mc_cwd[port], strlen(g_mc_cwd[port]));
        }
        char cpath[MC_PATH_MAX], host[MAX_PATH * 2];
        if (!mc_card_present(port)) ret = MC_NOCARD;
        else if (!mc_resolve(port, name, cpath, host) || mc_kind(host) != 2) ret = MC_NOENTRY;
        else { snprintf(g_mc_cwd[port], MC_PATH_MAX, "%s", cpath); ret = MC_OK; }
        MCLOG("[MC] chdir port=%d '%s' -> %d (cwd '%s')\n", port, name, ret, g_mc_cwd[port]);
        break;
    }
    case 0x0Du: { /* getDir */
        int port = (int)ee_rd32(ctx, send_ptr + 0) & 1;
        int flags = (int)ee_rd32(ctx, send_ptr + 8);
        int maxent = (int)ee_rd32(ctx, send_ptr + 0x0C);
        uint32_t tbl = ee_rd32(ctx, send_ptr + 0x10);
        mc_read_name(ctx, send_ptr, name);
        ret = mc_card_present(port) ? mc_get_dir(ctx, port, name, flags, maxent, tbl) : MC_NOCARD;
        MCLOG("[MC] getDir port=%d '%s' flags=%d max=%d -> %d\n", port, name, flags, maxent, ret);
        break;
    }
    case 0x0Eu: { /* setFileInfo: timestamps/attributes are not kept on the host */
        int port = (int)ee_rd32(ctx, send_ptr + 0) & 1;
        char cpath[MC_PATH_MAX], host[MAX_PATH * 2];
        mc_read_name(ctx, send_ptr, name);
        if (!mc_card_present(port)) ret = MC_NOCARD;
        else ret = (mc_resolve(port, name, cpath, host) && mc_kind(host)) ? MC_OK : MC_NOENTRY;
        MCLOG("[MC] setFileInfo port=%d '%s' -> %d\n", port, name, ret);
        break;
    }
    case 0x0Fu: { /* delete */
        int port = (int)ee_rd32(ctx, send_ptr + 0) & 1;
        mc_read_name(ctx, send_ptr, name);
        ret = mc_card_present(port) ? mc_delete(port, name) : MC_NOCARD;
        MCLOG("[MC] delete port=%d '%s' -> %d\n", port, name, ret);
        break;
    }
    case 0x10u: { /* format */
        int port = (int)ee_rd32(ctx, send_ptr + 4) & 1;
        if (!mc_card_present(port)) ret = MC_NOCARD;
        else { mc_wipe(mc_root()); ret = MC_OK; }
        MCLOG("[MC] format port=%d -> %d\n", port, ret);
        break;
    }
    case 0x11u: /* unformat */
        ret = MC_OK;
        break;
    default:
        MCLOG("[MC] unhandled fn=0x%X\n", fn);
        ret = MC_OK;
        break;
    }
    if (recv_ptr && recv_size >= 4) ee_wr32(ctx, recv_ptr, (uint32_t)ret);
}
