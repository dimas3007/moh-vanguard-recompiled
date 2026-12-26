/* The player's disc image: is it the USA release this program was made from, and the game program on it.
 * The program (MOH5RDVD.ELF) is read from the disc at every start; no part of it comes with the exe. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include "iso9660.h"
#include "disc.h"

#define SERIAL "SLUS_215.97"
#define PROGRAM "cdrom0:\\MOH5RDVD.ELF;1"
static const char PROGRAM_SHA256[] = "2b57112ebd0b6e58f1634251c2bbbfa50d1ddf2a1c334856cadd89c57e031edc";

static const char FILES_SHA256[] = "515ccf4b7f54cf63ca8273b9df874ef7059e468844091853bdb9f99f6dfb65a9"; /* of iso_file_table */

static int sha256_hex(const void *data, uint32_t len, char out[65]) {
    BCRYPT_ALG_HANDLE alg;
    uint8_t h[32];
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return -1;
    BCRYPT_HASH_HANDLE hash;
    int ok = BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) == 0;
    if (ok) {
        ok = BCryptHashData(hash, (PUCHAR)data, len, 0) == 0 && BCryptFinishHash(hash, h, sizeof(h), 0) == 0;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return -1;
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
    return 0;
}

/* The program the disc starts, from SYSTEM.CNF: "BOOT2 = cdrom0:\SLUS_215.97;1". */
static int disc_serial(char *out, size_t n) {
    uint32_t lba, size;
    char cnf[2049];
    if (iso_find("cdrom0:\\SYSTEM.CNF;1", &lba, &size) != 0) return -1;
    if (size > sizeof(cnf) - 1) size = sizeof(cnf) - 1;
    int got = iso_read_bytes(lba, 0, size, cnf);
    if (got <= 0) return -1;
    cnf[got] = 0;
    const char *p = strstr(cnf, "BOOT2");
    if (!p || !(p = strchr(p, '\\'))) return -1;
    size_t i = 0;
    for (p++; *p && *p != ';' && !isspace((unsigned char)*p) && i + 1 < n; p++) out[i++] = *p;
    out[i] = 0;
    return 0;
}

/* The files are where they are on the known disc. Their content is not read (1.2 GB): README.md has the SHA-1. */
static int files_ok(void) {
    char hash[65];
    size_t n;
    char *table = iso_file_table(&n);
    int ok = table && sha256_hex(table, (uint32_t)n, hash) == 0 && strcmp(hash, FILES_SHA256) == 0 && iso_check_size() == 0;
    if (table && !ok) printf("[ISO] file table %s\n", hash);
    free(table);
    return ok;
}

uint8_t *disc_open(const char *path, uint32_t *size, char *why, size_t why_size) {
    char serial[32], hash[65];
    uint32_t lba, n;
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(why, why_size, "The disc image cannot be opened:\n%s", path);
        return NULL;
    }
    fclose(f);
    if (iso_mount(path) != 0) {
        snprintf(why, why_size, "This file is not a disc image in ISO format. Compressed images (CSO, CHD, ZIP) must be unpacked first.");
        return NULL;
    }
    if (disc_serial(serial, sizeof(serial)) != 0) {
        snprintf(why, why_size, "This is not a PlayStation 2 disc image.");
        return NULL;
    }
    if (_stricmp(serial, SERIAL) != 0) {
        snprintf(why, why_size, "This is another disc (%s). Medal of Honor: Vanguard for the USA, SLUS-21597, is needed.", serial);
        return NULL;
    }
    uint8_t *p = NULL;
    if (iso_find(PROGRAM, &lba, &n) == 0 && n < 16u * 1024u * 1024u && (p = malloc(n)) != NULL
        && iso_read_bytes(lba, 0, n, p) == (int)n && sha256_hex(p, n, hash) == 0 && strcmp(hash, PROGRAM_SHA256) == 0
        && files_ok()) {
        *size = n;
        return p;
    }
    free(p);
    snprintf(why, why_size, "This disc image is damaged, incomplete or modified. An unchanged copy of the USA disc is needed.");
    return NULL;
}
