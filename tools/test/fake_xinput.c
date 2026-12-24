/* Synthetic gamepad for testing hle/input.c without hardware. Build and use:
 *   clang -shared -O2 -o build/fake_xinput.dll tools/test/fake_xinput.c
 *   MOH_XINPUT_DLL=<path>/fake_xinput.dll MOH_FAKE_PAD=<text file> build/moh_vanguard.exe
 * The text file holds "<buttons hex> <LT> <RT> <LX> <LY> <RX> <RY>" (triggers 0..255, sticks
 * -32768..32767, XInput button bits) and is read again on every poll. No file = no gamepad. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef struct { WORD b; BYTE lt, rt; SHORT lx, ly, rx, ry; } Pad;
typedef struct { DWORD packet; Pad p; } State;

__declspec(dllexport) DWORD WINAPI XInputGetState(DWORD user, State *s) {
    static DWORD packet;
    const char *path = getenv("MOH_FAKE_PAD");
    FILE *f = (user == 0 && path) ? fopen(path, "r") : NULL;
    if (!f) return ERROR_DEVICE_NOT_CONNECTED;
    unsigned b = 0;
    int v[6] = { 0 };
    int n = fscanf(f, "%x %d %d %d %d %d %d", &b, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    fclose(f);
    memset(s, 0, sizeof(*s));
    s->packet = ++packet;
    if (n >= 1) {
        s->p.b = (WORD)b; s->p.lt = (BYTE)v[0]; s->p.rt = (BYTE)v[1];
        s->p.lx = (SHORT)v[2]; s->p.ly = (SHORT)v[3]; s->p.rx = (SHORT)v[4]; s->p.ry = (SHORT)v[5];
    }
    return ERROR_SUCCESS;
}
