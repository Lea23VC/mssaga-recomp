/*
 * Frame rate. The game runs at 30 frames a second because it tells RenderWare, once at start-up
 * (B3D_VsyncCntSet(2) from 0x1006C8), to wait at least 2 vertical blanks per frame:
 * _rwDMAMinVsyncCntSet (0x1C73E8) keeps the count in a byte (D_003C941C). The game measures each frame's
 * length in vertical blanks (B3D_Main: D_0044312C, read through B3D_GetVSyncInterval by the field, town and
 * battle code), so much of it keeps its speed at another rate.
 *
 * The game's own task scheduler also wakes its main loop every N vertical blanks: SYS_VsyncWakeUp(N) (0x10F158,
 * from 0x1006BC) keeps N in D_00442CC8, which the vertical blank handler (func_0010F800) and a wait
 * (func_0010FE60) honour.
 *
 * MSSAGA_FPS=60: both minimums become 1 (an experiment: what still counts frames runs twice as fast).
 */
#include <stdlib.h>

#include "r5900.h"
#include "runtime.h"

#define RW_MIN_VSYNC_CNT 0x003C941Cu   /* D_003C941C */
#define SYS_VSYNC_VAL    0x00442CC8u   /* D_00442CC8 */
#define SYS_VSYNC_CNT    0x00442CC0u   /* D_00442CC0: vertical blanks so far (the handler adds one each) */
#define RA_PLAYTIME_ADD  0x001009DCu   /* in the per-frame code after GAME_PlayTimeCountStop (0x100B18) */
#define RA_PLAYTIME_START 0x00100AF0u  /* in GAME_PlayTimeCountStart (0x100AE0) */

u32 kernel_real_vblanks(void);         /* kernel.c */

static int fps60(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("MSSAGA_FPS"); on = e && atoi(e) >= 60; }
    return on;
}

void hle_rwDMAMinVsyncCntSet(Ctx *c) {
    u8 n = (u8)RW(4);
    if (fps60() && n > 1) n = 1;
    rt_log("fps", "RenderWare: at least %u vertical blank(s) per frame (game asked %u)", n, RW(4) & 0xFF);
    wr8(c, RW_MIN_VSYNC_CNT, n);
}

void hle_SYS_VsyncWakeUp(Ctx *c) {
    u32 n = RW(4);
    if (fps60() && n > 1) n = 1;
    rt_log("fps", "main loop: every %u vertical blank(s) (game asked %u)", n, RW(4));
    wr32(c, SYS_VSYNC_VAL, n);
}

/* SYS_GetVsyncCnt (0x10F178): the vertical blanks so far. The save's play time is made of them: GAME_PlayTimeCountStart
   keeps the count, and each frame the code at 0x1009C0 adds those since, a second each 60. With turbo they come 2-4
   times as fast (kernel.c), and so did the play time. Asked from those two places, the count is the real-rate one
   (kernel_real_vblanks); anywhere else, the game's own. */
void hle_SYS_GetVsyncCnt(Ctx *c) {
    u32 ra = RW(31);
    SET64(3, (s64)(s32)0x440000);       /* as the original leaves it */
    if (ra == RA_PLAYTIME_ADD || ra == RA_PLAYTIME_START) SET64(2, (s64)(s32)kernel_real_vblanks());
    else SET64(2, (s64)(s32)rd32(c, SYS_VSYNC_CNT));
}
