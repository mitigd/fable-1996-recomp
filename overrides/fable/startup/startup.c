/* Native replacements for Fable's Win32 startup checks.
 *
 * These override the guest functions rather than emulating registry/CD/dialog
 * APIs: no RegOpenKeyExA, GetLogicalDrives/GetDriveTypeA/GetVolumeInformationA,
 * ShowCursor, or MessageBoxA is used by these paths anymore.
 */
#include "overrides.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern char g_game_dir[512];
extern int cd_image_mounted(void);

static void put_cstr(Ctx *c, uint32_t addr, const char *s) {
    if (!s || addr < LOW || addr >= c->memsz) return;
    size_t n = strlen(s);
    if (n >= (size_t)(c->memsz - addr)) n = (size_t)(c->memsz - addr - 1u);
    memcpy(c->mem + addr, s, n);
    c->mem[addr + n] = 0;
}

static void get_cstr(Ctx *c, uint32_t addr, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (addr < LOW || addr >= c->memsz) return;
    size_t i = 0;
    uint32_t lim = c->memsz - addr;
    if (lim > cap - 1u) lim = (uint32_t)(cap - 1u);
    while (i < lim && c->mem[addr + i]) {
        out[i] = (char)c->mem[addr + i];
        ++i;
    }
    out[i] = 0;
}

/* 0x0040120a: old code opened HKLM\SOFTWARE\Telstar\Fable, read Path, and
 * checked Path\FABLE.EXE. Replace with a native check on the port's game root. */
void ovr_fable_0040120a(Ctx *c) {
    char exe[1024];
    const char *dir = (g_game_dir[0] && strcmp(g_game_dir, ".") != 0) ? g_game_dir : ".";
    if (snprintf(exe, sizeof exe, "%s/FABLE.EXE", dir) >= (int)sizeof exe) {
        fprintf(stderr, "[Fable/native] game path too long\n");
        fl_return(c, 0, 0);
        return;
    }
    int ok = access(exe, R_OK) == 0;
    if (!ok) {
        fprintf(stderr, "[Fable/native] FABLE.EXE not found at %s\n", exe);
    } else {
        /* The rest of the guest still resolves C:\Game through flatlift's file
         * layer; keep the expected working directory string without registry. */
        put_cstr(c, 0x004481e0u, "C:\\Game");
    }
    fl_return(c, ok ? 1u : 0u, 0);
}

/* 0x004014bf: old code formatted an error code and opened a MessageBox.
 * Report to stderr and return; callers already treat this as a fatal startup
 * failure and exit after the call. */
void ovr_fable_004014bf(Ctx *c) {
    char msg[512];
    get_cstr(c, c->r[EAX], msg, sizeof msg);
    fprintf(stderr, "[Fable/native] %s (code %d)\n", msg, (int32_t)c->r[EDX]);
    fl_return(c, 0, 0);
}

/* 0x00401536: old code showed a Yes/No MessageBox with ShowCursor toggles and
 * retried CD detection. Do not block on Win32 UI; report natively and decline
 * retry (the caller exits cleanly). */
void ovr_fable_00401536(Ctx *c) {
    char text[512], caption[128];
    get_cstr(c, c->r[EAX], text, sizeof text);
    get_cstr(c, c->r[EDX], caption, sizeof caption);
    fprintf(stderr, "[Fable/native] %s: %s\n", caption[0] ? caption : "Fable", text);
    fl_return(c, 0, 0);
}

/* 0x00406d91: old code enumerated logical drives/volume labels looking for
 * volume "FABLE" and mapped the drive letter to a language id. Replace with the
 * native mounted-CD check; the guest still sees the disc through flatlift's D:
 * image layer, so write the expected D:\ prefix and default English language. */
void ovr_fable_00406d91(Ctx *c) {
    if (ld(c, 0x0044162eu, 1) != 0) {
        put_cstr(c, 0x00455678u, "");
        fl_return(c, 1, 0);
        return;
    }
    if (!cd_image_mounted()) {
        fprintf(stderr, "[Fable/native] Fable CD image is not mounted\n");
        fl_return(c, 0, 0);
        return;
    }
    put_cstr(c, 0x00455678u, "D:\\");
    if ((ld(c, 0x0044a6fcu, 2) & 0x4000u) == 0) st(c, 0x0044a6fcu, 0u, 2);
    fl_return(c, 1, 0);
}

/* 0x00401483: generic MessageBox helper (EAX=text, EDX=caption). */
void ovr_fable_00401483(Ctx *c) {
    char text[512], caption[128];
    get_cstr(c, c->r[EAX], text, sizeof text);
    get_cstr(c, c->r[EDX], caption, sizeof caption);
    fprintf(stderr, "[Fable/native] %s: %s\n", caption[0] ? caption : "Fable", text);
    fl_return(c, 0, 0);
}

/* 0x0040135f: fatal error handler (EAX=message text). Old code released DDraw,
 * destroyed the window, showed MessageBoxA and pumped Win32 messages until the
 * user closed it. Report natively and stop the guest cleanly. */
void ovr_fable_0040135f(Ctx *c) {
    char msg[512];
    get_cstr(c, c->r[EAX], msg, sizeof msg);
    fprintf(stderr, "[Fable/native] fatal: %s\n", msg);
    c->exit_code = 1;
    c->exited = 1;
    c->halt = 1;
    c->why = "Fatal error";
    fl_return(c, 0, 0);
}
