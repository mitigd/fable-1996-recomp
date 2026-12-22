/* Title-screen cursor fix; see overrides.txt. */
#include "overrides.h"

#define CURSOR_ENABLED 0x00437caeu /* DAT_00437cae, set by 0x403b17 / cleared by 0x403b40 */

/* 0x004236fc: title setup (only caller: title menu 0x421af6). Leave the
 * software cursor off for the title, as on the first title screen; gameplay
 * (0x403e84) turns it back on through 0x403b17. */
void ovr_fable_004236fc(Ctx *c) {
    st(c, CURSOR_ENABLED, 0, 4);
    orig_fable_004236fc(c);
}
