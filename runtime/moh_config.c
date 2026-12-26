#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "moh_config.h"

#define CFG_MAX 256
static struct { char key[48], val[1000]; } g_cfg[CFG_MAX];
static int g_cfg_n = 0;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

int moh_beside_exe(char *out, size_t n, const char *name) {
    char path[1024];
    DWORD len = GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = len && len < sizeof(path) ? strrchr(path, '\\') : NULL;
    out[0] = 0;
    if (!slash) return -1;
    slash[1] = 0;
    int k = snprintf(out, n, "%s%s", path, name);
    if (k >= 0 && (size_t)k < n) return 0;
    out[0] = 0;
    return -1;
}

static FILE *open_ini(void) {
    char path[1100];
    FILE *f = moh_beside_exe(path, sizeof(path), "moh.ini") == 0 ? fopen(path, "r") : NULL;
    return f ? f : fopen("moh.ini", "r");
}

static BOOL CALLBACK load(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    FILE *f = open_ini();
    char line[1100];
    while (f && g_cfg_n < CFG_MAX && fgets(line, sizeof(line), f)) {
        char *s = trim(line), *eq = strchr(s, '=');
        if (*s == '#' || *s == ';' || *s == '[' || !eq) continue;
        *eq = 0;
        char *v = trim(eq + 1), *end = *v == '"' ? strchr(v + 1, '"') : NULL;
        if (end) { *end = 0; eq = v; } /* "value": may hold a # */
        else for (char *h = eq + 1; (h = strchr(h, '#')) != NULL; h++) /* a comment after the value */
            if (isspace((unsigned char)h[-1]) || h == eq + 1) { *h = 0; break; }
        snprintf(g_cfg[g_cfg_n].key, sizeof(g_cfg[0].key), "%s", trim(s));
        snprintf(g_cfg[g_cfg_n].val, sizeof(g_cfg[0].val), "%s", trim(eq + 1));
        g_cfg_n++;
    }
    if (f) fclose(f);
    return TRUE;
}

const char *moh_cfg_str(const char *name, const char *def) {
    char env[64] = "MOH_";
    size_t i = 4;
    for (const char *p = name; *p && i < sizeof(env) - 1; p++) env[i++] = (char)toupper((unsigned char)*p);
    env[i] = 0;
    const char *e = getenv(env);
    if (e && *e) return e;
    InitOnceExecuteOnce(&g_once, load, NULL, NULL);
    for (int k = 0; k < g_cfg_n; k++) if (_stricmp(g_cfg[k].key, name) == 0) return g_cfg[k].val;
    return def;
}

int moh_cfg_int(const char *name, int def) {
    const char *s = moh_cfg_str(name, NULL);
    char *end;
    if (!s) return def;
    long v = strtol(s, &end, 0);
    return end != s ? (int)v : def;
}

float moh_cfg_float(const char *name, float def) {
    const char *s = moh_cfg_str(name, NULL);
    char *end;
    if (!s) return def;
    float v = strtof(s, &end);
    return end != s ? v : def;
}
