/* Object table: 0x15e entries of 0x5a at 0x44b51c; +0x26 current program,
 * +0x36 script IP, +0x3a script block. Save block 0x45b1a8..+0x75c8, byte-sum
 * checksum at 0x462770. IP records: count word 0x45e574, 0x12-byte records at
 * 0x45e576 (+0 object index, +0xe IP - block, -1 = none). */
#include "overrides.h"
#include <stdio.h>
#include <stdlib.h>

#define OBJ(i)        (0x44b51cu + (uint32_t)(i) * 0x5au)
#define REC(k)        (0x45e576u + (uint32_t)(k) * 0x12u)
#define NREC(c)       ((int)(int16_t)ld((c), 0x45e574, 2))
#define SAVE_BASE     0x45b1a8u
#define SAVE_SUMLEN   0x75c8u
#define SAVE_SUM      0x462770u
#define STUB_PROG     0x441c26u
#define STUB_END      0x441ca0u
#define EXE_LO        0x00401000u
#define EXE_HI        0x00500000u
#define TAG           0x7f000000u   /* tagged record: TAG | (ip - 0x400000) */

static int logon(void) { return getenv("FL_LOG") != NULL; }

/* Character entries: 0x14 of 0x32 at 0x44a714; +0x10 owner kind (0 object,
 * else character), +0x12 owner, +0x1a base (owner's script block), +0x22 IP,
 * +0x26 name. Saved IP = +0x22 - +0x1a at 0x45e520 + i*4. */
#define CHR(i)        (0x44a714u + (uint32_t)(i) * 0x32u)

/* The object whose script block starts closest below addr (blocks sit in one arena). */
static int block_of(Ctx *c, uint32_t addr) {
    int best = -1; uint32_t bb = 0;
    for (int i = 0; i < 0x15e; ++i) {
        uint32_t b = ld(c, OBJ(i) + 0x3a, 4);
        if (b && b <= addr && b > bb) { bb = b; best = i; }
    }
    return best;
}

static void log_chars(Ctx *c, const char *when) {
    if (!logon()) return;
    for (int i = 0; i < 0x15e; ++i) {
        uint32_t blk = ld(c, OBJ(i) + 0x3a, 4);
        if (!blk) continue;
        char nm[12]; uint32_t j = 0;
        for (; j < sizeof nm - 1 && c->mem[OBJ(i) + 0x3e + j] >= 0x20 && c->mem[OBJ(i) + 0x3e + j] < 0x7f; ++j) nm[j] = (char)c->mem[OBJ(i) + 0x3e + j];
        nm[j] = 0;
        fprintf(stderr, "[savegame] %s: obj %d \"%s\" block=0x%x prog=0x%x ip=0x%x\n", when, i, nm, blk,
                ld(c, OBJ(i) + 0x26, 4), ld(c, OBJ(i) + 0x36, 4));
    }
    for (int i = 0; i < 0x14; ++i) {
        uint32_t e = CHR(i);
        if ((uint16_t)ld(c, e, 2) == 0xfffe) continue;
        uint32_t base = ld(c, e + 0x1a, 4), ip = ld(c, e + 0x22, 4), own = ld(c, e + 0x12, 4);
        int ob = block_of(c, ip);
        fprintf(stderr, "[savegame] %s: char %d kind=%u owner=0x%x base=0x%x ip=0x%x (base+0x%x) ip in block of obj %d (0x%x)\n",
                when, i, ld(c, e + 0x10, 2), own, base, ip, ip - base, ob,
                ob >= 0 ? ld(c, OBJ(ob) + 0x3a, 4) : 0);
    }
}

void ovr_fable_0041fc66(Ctx *c) {
    orig_fable_0041fc66(c);
    log_chars(c, "save");
    int n = NREC(c), fixed = 0;
    for (int k = 0; k < n && k < 0x15e; ++k) {
        uint32_t r = REC(k), obj = OBJ((int16_t)ld(c, r, 2));
        if (ld(c, r + 0xe, 4) == 0xffffffffu) continue;
        uint32_t ip = ld(c, obj + 0x36, 4);
        if (ip < EXE_LO || ip >= EXE_HI) continue;
        st(c, r + 0xe, TAG | (ip - 0x400000u), 4);
        ++fixed;
        if (logon()) fprintf(stderr, "[savegame] save: object %d IP 0x%x in EXE, stored tagged\n",
                             (int16_t)ld(c, r, 2), ip);
    }
    if (fixed) {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < SAVE_SUMLEN; ++i) sum += c->mem[SAVE_BASE + i];
        st(c, SAVE_SUM, sum, 4);
    }
}

void ovr_fable_0041ecb6(Ctx *c) {
    orig_fable_0041ecb6(c);
    log_chars(c, "load");
    int n = NREC(c);
    for (int k = 0; k < n && k < 0x15e; ++k) {
        uint32_t r = REC(k);
        int idx = (int16_t)ld(c, r, 2);
        uint32_t obj = OBJ(idx), off = ld(c, r + 0xe, 4);
        if (off == 0xffffffffu) continue;
        uint32_t ip = ld(c, obj + 0x36, 4), fix = 0;
        if ((off & 0xff000000u) == TAG) {
            fix = 0x400000u + (off & 0x00ffffffu);
        } else if (ld(c, obj + 0x26, 4) == STUB_PROG && (ip < STUB_PROG || ip >= STUB_END)) {
            /* Older save: the stub IP was stored against another heap layout.
             * Restart the stub as 0x40a491 does on a fresh load. */
            fix = STUB_PROG - 2u + (uint32_t)(int16_t)ld(c, STUB_PROG, 2);
        }
        if (!fix) continue;
        st(c, obj + 0x36, fix, 4);
        if (logon()) fprintf(stderr, "[savegame] load: object %d IP 0x%x -> 0x%x\n", idx, ip, fix);
    }
}
