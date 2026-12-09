/* The display and the home button (mx-kernel 7, libs/maxsdk/docs/mx-os-plan.md
   steps 1, 5 and 10).

   - The display registers are the kernel's: maxsdk writes them through
     gs_display, which keeps them per process (this file's state is the one
     in front's, resident.ld) and writes them (also from the program's
     interrupt handlers). Kernel version 65: the display stays off after a
     start and after each change of front until the program's first picture,
     and read circuit 1 is the OS's while its window is on (kosd.c): the
     program's PMODE then has circuit 1 on, blended as the window says, and
     its DISPFB1 and DISPLAY1 are kept but not written. The window's owner
     is told when the program's first picture comes (MX_EVENT_PICTURE).
   - The home button (MX_PAD_HOME: the PS button of a USB pad, Select + Start
     + L1 + R1 held together on a SIO2 pad) is held back from the program,
     which stops at its next frame boundary (maxsdk's ee/src/gs/home.c) with
     the GS idle; then home_run runs here, in its thread: the manager or the
     shell is told and comes in front. Without either the home button does
     nothing (kernel version 65: the kernel's own menu over the program, on
     circuit 1 in GS memory the program lent, is gone). */

#include <mx/bits.h>
#include <mx/cpu.h>
#include <mx/crtc.h>
#include <mx/display.h>
#include <mx/gif.h>
#include <mx/gs.h>
#include <mx/hw/regs.h>
#include <mx/irq.h>
#include <mx/kernel.h>
#include <mx/pad.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/timer.h>

#include "mxlink.h"

/* ---- the display ---------------------------------------------------------- */

static const u32 dreg[MX_DISP_NREGS] = {MX_GS_PMODE,   MX_GS_DISPFB1,  MX_GS_DISPLAY1,
                                        MX_GS_DISPFB2, MX_GS_DISPLAY2, MX_GS_BGCOLOR};
/* the program's display registers, as it last wrote them (mask: which) */
static u64 prog_regs[MX_DISP_NREGS];
static u32 prog_mask;
static struct mx_video_mode mode;
static int mode_known;

/* kernel version 65: the display off (PMODE's circuits) after the program's
   start and after each return to the front, until its picture is there: the
   first change of a DISPFB (a flip), or MX_DISP_SHOW (one buffer: the debug
   screen, beam racing). Its registers are kept and written meanwhile, PMODE
   without the circuits: the TV shows the background (black), not what GS
   memory holds while the program loads or sets up. 0 at the start (bss). */
static int shown;
#define PMODE_OFF MX_SET(GS_PMODE_CRTMD, 1)
#define PMODE_C1 (MX_SET(GS_PMODE_EN1, 1) | MX_SET(GS_PMODE_MMOD, 1) | MX_SET(GS_PMODE_AMOD, 1) | \
                  MX_SET(GS_PMODE_SLBG, 1) | MX_SET(GS_PMODE_ALP, 0xFF))

/* register i as the TV is to get it: the program's value; PMODE without the
   circuits until its picture is there; with the OS's window (kosd.c)
   circuit 1 the window's. Interrupts off. */
static void put(int i, u64 v) {
  u64 fb1, dp1, pm;
  int osd = mode_known && kosd_regs(&mode, &fb1, &dp1, &pm);
  if (i == MX_DISP_PMODE) {
    if (!shown)
      v = PMODE_OFF;
    if (osd) /* by its pixels' alpha or ALP (pm) over circuit 2 (SLBG 0) */
      v = (v & ~PMODE_C1) | MX_SET(GS_PMODE_EN1, 1) | MX_SET(GS_PMODE_CRTMD, 1) | pm;
  } else if (osd && i == MX_DISP_DISPFB1)
    v = fb1;
  else if (osd && i == MX_DISP_DISPLAY1)
    v = dp1;
  MX_R64(dreg[i]) = v;
}

/* all of them, PMODE last: the picture's place before it is on */
static void put_all(void) {
  for (int i = MX_DISP_NREGS - 1; i >= 0; i--)
    if (prog_mask >> i & 1 || i <= MX_DISP_DISPLAY1)
      put(i, prog_regs[i]);
}

static int flip(const u64 *r, u32 mask) {
  for (int i = MX_DISP_DISPFB1; i <= MX_DISP_DISPFB2; i += MX_DISP_DISPFB2 - MX_DISP_DISPFB1)
    if (mask >> i & 1 && prog_mask >> i & 1 && r[i] != prog_regs[i])
      return 1;
  return 0;
}

void home_gs_display(const u64 *r, u32 mask) {
  int was = mx_di();
  int now = !shown && (mask & MX_DISP_SHOW || flip(r, mask));
  for (int i = 0; i < MX_DISP_NREGS; i++)
    if (mask >> i & 1) {
      prog_regs[i] = r[i];
      if (!now)
        put(i, r[i]);
    }
  prog_mask |= mask & ((1u << MX_DISP_NREGS) - 1);
  if (now) {
    shown = 1;
    put_all();
    kosd_picture(end_proc_front()); /* the owner of the OS's picture is told */
  }
  mx_irq_restore(was);
}

/* kosd.c: the window changed: circuit 1 and PMODE again */
void home_osd_again(void) {
  int was = mx_di();
  put_all();
  mx_irq_restore(was);
}

/* the timing of the program's mode, as it last set it (kvideo_crtc_set):
   kept with the rest of its kernel state, so that a switch (step 4d) sets
   it again */
static struct mx_crtc mode_crtc;
static int crtc_known;
void home_crtc_seen(const struct mx_crtc *c) {
  mode_crtc = *c;
  crtc_known = 1;
}
/* step 4d, in the command thread: the process brought in front (its kernel
   state live again) gets its video mode and display back (the shell set
   its own meanwhile, or the game's was on while the shell came) */
void home_video_again(void) {
  /* kernel version 65: off until its next picture (home_gs_display), which
     GS memory does not hold yet: the other drew there meanwhile. Its mode
     again if the other changed it (kvideo_video_set: nothing for the same
     one); its registers kept, PMODE without the circuits. The OS's
     picture is in the OS's pages, which no program has: it stays. */
  kosd_front_changed();
  int was = mx_di();
  shown = 0;
  put(MX_DISP_PMODE, PMODE_OFF);
  mx_irq_restore(was);
  if (!crtc_known || !prog_mask)
    return;
  struct mx_crtc c = mode_crtc;
  kvideo_video_set(&c, 0);
  was = mx_di();
  put_all();
  mx_irq_restore(was);
}

/* kernel version 65: none has the screen (the front free at a program's
   end, the manager to choose who comes): the display off, not the ended
   program's last picture, until the next one's first picture */
void home_display_off(void) {
  int was = mx_di();
  shown = 0;
  MX_R64(MX_GS_PMODE) = PMODE_OFF;
  mx_irq_restore(was);
}

/* kosd.c: the mode of the one in front (0: none told) */
int home_mode(struct mx_video_mode *m) {
  if (mode_known)
    *m = mode;
  return mode_known;
}

void home_gs_mode(const struct mx_video_mode *m) {
  /* a program before version 22 has no crtc: the fields before it */
  __builtin_memcpy(&mode, m, __builtin_offsetof(struct mx_video_mode, crtc));
  mode.crtc = 0;
  mode_known = 1;
}

/* ---- the home button ------------------------------------------------------ */

#define GIVE_UP (2 * MX_EE_HZ)

static int wanted;      /* the home button seen, the program asked to stop */
static u32 wanted_at;   /* since */
static int quit_now;    /* it did not stop, or none to go to: the button held back from it */
static int hold_back;   /* after the shell: no buttons until all are released */
static int told_no_mode;

u32 home_filter(u32 b) {
  if (hold_back) {
    if (b)
      return 0;
    hold_back = 0;
  }
  if (exec_in_shell())
    return b; /* the shell's own: its home screen (step 4d) */
  if (!(b & MX_PAD_HOME))
    return b;
  /* the home button does nothing for it (kernel version 46; before, the
     program got it and libmxk ended it: a game without a shell to go back
     to ended at a press) */
  if (quit_now)
    return b & ~MX_PAD_HOME;
  /* only for a program whose maxsdk stops for it (it told the mode) */
  if (!mode_known) {
    if (!told_no_mode)
      mx_printf("mxkernel: home button, but the program told no video mode: nothing done\n");
    told_no_mode = 1;
    return b & ~MX_PAD_HOME;
  }
  if (!wanted) {
    wanted = 1;
    wanted_at = mx_count();
  } else if (mx_count() - wanted_at > GIVE_UP) {
    mx_printf("mxkernel: home button, but no frame boundary within 2 s: nothing done\n");
    quit_now = 1; /* it did not come to a frame boundary */
  }
  return b & ~MX_PAD_HOME;
}

/* the one in front sees no buttons until all are let go (step 4d: the
   shell brought in front by the home button, which is still held) */
void home_hold(void) { hold_back = 1; }

u32 home_wanted(void) { return wanted && !quit_now; }

int home_run(u32 page, u32 pages) {
  (void)page, (void)pages;
  wanted = 0;
  /* kernel version 64 (mx OS plan step 9, part 3c3): with a manager the
     home button is its event (MX_EVENT_HOME, the one in front's process);
     the manager takes the front (mx_front_take) and gives it back, or ends
     this one. This thread waits here meanwhile, at its frame boundary (its
     picture for the shell kept, home.c of maxsdk): until the front is taken
     (at most GIVE_UP: a manager that does not take it leaves it here), then
     until it is in front again. */
  {
    int m = kproc_manager(), me = end_proc_front();
    if (m > 0 && me > 0 && m != me && exec_running()) {
      struct mx_event e = {MX_EVENT_HOME, (u32)me, 0, 0};
      kmsg_post(m, &e, sizeof e);
      u32 t0 = mx_count();
      while (exec_running() && end_proc_front() == me && mx_count() - t0 < GIVE_UP)
        mx_sleep_us(20000);
      if (exec_running() && end_proc_front() == me)
        return 0; /* not taken: the program goes on */
      while (!(exec_running() && end_proc_front() == me))
        mx_sleep_us(20000);
      hold_back = 1; /* back in front: the home button may still be held */
      return 0;
    }
  }
  /* step 4d: the shell waits for this program or runs beside it (it
     started it, or brought it in front): the shell in front, told by an
     event (MX_EVENT_HOME, kernel version 25); this program paused at its
     frame boundary until the shell brings it back (mx_proc_front) or ends it */
  int sh = exec_shell_parked();
  int me = end_proc_front();
  if (sh > 0 && me > 0 && sh != me) {
    int fr = kproc_front_home(sh, me);
    con_log(CON_GREY, "home: process %d, the shell %d in front: %d", me, sh, fr);
    if (fr == 0) {
      hold_back = 1; /* back in front: the home button may still be held */
      return 0;
    }
  }
  mx_printf("mxkernel: home button, but no shell or manager to go to: nothing done\n");
  quit_now = 1;
  return 0;
}

/* the end of the program (end.c): this file's state is set back as linked
   after it */
void home_unhook(void) {}
