/* Fable (1996) registry keys. flatlift runs the game as C:\Game\FABLE.EXE and
 * mounts the CD image on D:, so Path points at C:\Game. */
#include "registry.h"

#define FB "HKLM\\Software\\Telstar\\Fable"

const FlRegEntry fl_registry[] = {
    FL_REG_DWORD(FB, "Installed", 1),
    FL_REG_SZ(FB, "Path", "C:\\Game"),

    /* DirectX version from the game's installer registry.dat. */
    FL_REG_SZ("HKLM\\Software\\Microsoft\\DirectX", "Version", "4.09.00.0904"),

    /* Windows code page from the game's registry.dat. */
    FL_REG_SZ("HKLM\\System\\CurrentControlSet\\control\\Nls\\Codepage", "ACP", "1252"),
    FL_REG_END,
};
