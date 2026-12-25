/* Guest memory as a 4 GB host address range laid out like the EE's address space.
 *
 * Recompiled code adds the guest address to the base of the range (rc_rd32 in ee_rc.h) and only
 * tests for the I/O segment 0x1xxxxxxx. RAM is one file mapping that appears at 0x00000000 and at
 * each of its mirrors: 0x20000000 (uncached), 0x30000000 (uncached accelerated, as an alias of the
 * same 32 MB), 0x80000000 and 0xA0000000. The scratchpad is at 0x70000000. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include "ee_mem.h"

uint8_t *g_ee_ram, *g_ee_spr;
static uint8_t *g_window;

/* An access outside RAM, scratchpad and I/O (a guest bug, e.g. a wild index): the console reads
 * open bus there and goes on. Give the page zeros and carry on too, with a note in the log. */
static LONG CALLBACK stray_access(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !g_window) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)ep->ExceptionRecord->ExceptionInformation[1];
    if (a < g_window || a >= g_window + 0x100000000ull) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *page = (uint8_t *)((uintptr_t)a & ~0xFFFFull);
    if (!VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_SEARCH;
    static LONG logged;
    if (InterlockedIncrement(&logged) <= 50)
        fprintf(stderr, "[MEM] stray %s at 0x%08X by exe+0x%llX\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                (unsigned)(a - g_window), (unsigned long long)((uint8_t *)ep->ExceptionRecord->ExceptionAddress - (uint8_t *)GetModuleHandleA(NULL)));
    return EXCEPTION_CONTINUE_EXECUTION;
}

int ee_window_init(void) {
    static const uint32_t ram_at[] = { 0x00000000u, 0x20000000u, 0x30000000u, 0x80000000u, 0xA0000000u };
    if (g_window) return 0;
    HANDLE ram = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, EE_RAM_SIZE, NULL);
    HANDLE spr = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, EE_SPR_SIZE, NULL);
    if (!ram || !spr) return -1;
    for (int attempt = 0; attempt < 16; attempt++) {
        /* Find a free range, give it back, and map into it. Another thread may take part of it in
         * between; then try elsewhere. */
        uint8_t *w = VirtualAlloc(NULL, 0x100010000ull, MEM_RESERVE, PAGE_NOACCESS);
        if (!w) return -1;
        VirtualFree(w, 0, MEM_RELEASE);
        void *view[6] = { 0 };
        int ok = 1, n = 0;
        for (unsigned i = 0; ok && i < sizeof(ram_at) / sizeof(ram_at[0]); i++)
            ok = (view[n++] = MapViewOfFileEx(ram, FILE_MAP_ALL_ACCESS, 0, 0, EE_RAM_SIZE, w + ram_at[i])) != NULL;
        if (ok) ok = (view[n++] = MapViewOfFileEx(spr, FILE_MAP_ALL_ACCESS, 0, 0, EE_SPR_SIZE, w + 0x70000000u)) != NULL;
        if (!ok) {
            while (n--) if (view[n]) UnmapViewOfFile(view[n]);
            continue;
        }
        /* Reserve the rest, so that nothing else of the process ends up inside the range. */
        uint8_t *p = w, *end = w + 0x100000000ull;
        while (p < end) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(p, &mi, sizeof(mi))) break;
            uint8_t *next = (uint8_t *)mi.BaseAddress + mi.RegionSize;
            if (mi.State == MEM_FREE) {
                uint8_t *a = (uint8_t *)(((uintptr_t)mi.BaseAddress + 0xFFFFu) & ~(uintptr_t)0xFFFFu);
                if (next > end) next = end;
                if (a < next) VirtualAlloc(a, (size_t)(next - a), MEM_RESERVE, PAGE_READWRITE);
            }
            p = next;
        }
        g_window = w;
        g_ee_ram = w;
        g_ee_spr = w + 0x70000000u;
        AddVectoredExceptionHandler(1, stray_access);
        return 0;
    }
    return -1;
}
