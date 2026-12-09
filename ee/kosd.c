/* The OS's picture on the screen (kernel version 65, <mx/osd.h>,
   libs/maxsdk/docs/mx-os-plan.md step 10): a canvas in the OS's pages of GS
   memory and a window on it on read circuit 1, over whatever program is in
   front. The kernel only offers them; what is shown, when and for how long
   is the caller's (the shell's): it has no time of its own.

   - osd_load takes the picture where it is: the caller's pinned memory, by
     its physical address (libmxk checks it is one piece and in the canvas).
     The kernel keeps no copy: its memory (the heap between its .bss and its
     stack) is too small for 64 KiB (a copy here left the IOP's start too
     little: it hung). One load at a time.
   - The program in front sends it to the OS's pages (MX_VRAM_OS_PAGE, which
     libmxk never hands out) in its own frame stream: libmxk asks at each
     frame's start (osd_frame), and says when that frame is done
     (osd_ready). So the upload is in order with its draws, also in beam
     racing, and its drawing does not wait for it. A program without the
     frame pipeline never asks: the load waits for one that does, however
     long (a game's load). The pages keep what is there over a change of
     front: no program has them. A change of front before the upload's frame
     was done sends it again.
   - osd_view sets the window: home.c's put writes the PMODE, DISPFB1 and
     DISPLAY1 of the one in front with the window over them, at the caller's
     place and scale: sy in display lines, made MAGV for the program in
     front's FFMD (kosd_regs).
   - The last caller of either owns them: at its end the window goes off and
     a waiting load is dropped (its memory is free). It gets MX_EVENT_PICTURE
     when the one in front shows its first picture (home.c). */

#include <mx/bios.h>
#include <mx/bits.h>
#include <mx/cpu.h>
#include <mx/display.h>
#include <mx/gs.h>
#include <mx/hw/regs.h>
#include <mx/irq.h>
#include <mx/osd.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/vram.h>

#include "ksched.h"
#include "mxlink.h"

static struct mx_osd_k load; /* the newest load */
static struct mx_osd_view view; /* the window (on 0: off) */
static int owner; /* the process that last loaded or set the window */
/* the newest load, the one sent (in a frame not yet done), the one in GS memory */
static volatile u32 seq, sent, loaded;

/* the rectangle w x h at (x, y) is in the canvas read as psm, fbw (as libmxk checks) */
static int in_canvas(u32 x, u32 y, u32 w, u32 h, u32 psm, u32 fbw) {
  u32 ph = psm == MX_GS_PSM_CT32 ? 32 : 64;
  return w && h && (psm == MX_GS_PSM_CT32 || psm == MX_GS_PSM_CT16) && fbw && fbw <= MX_VRAM_OS_PAGES &&
         x + w <= fbw * 64 && fbw * ((y + h + ph - 1) / ph) <= MX_VRAM_OS_PAGES;
}

static int caller(void) { return ksched_thread_proc(mx_bios_get_thread_id()); }

int kosd_load(const struct mx_osd_k *pk) {
  struct mx_osd_k k = *pk; /* the caller's memory: read once */
  if (!k.phys || !in_canvas(k.x, k.y, k.w, k.h, k.psm, k.fbw) || k.w % (k.psm == MX_GS_PSM_CT32 ? 4 : 8))
    return -1;
  int me = caller();
  int was = mx_di();
  int r = 0;
  if (loaded == seq) { /* none waiting */
    load = k;
    owner = me;
    r = (int)++seq; /* sent stays: to send */
  }
  mx_irq_restore(was);
  return r;
}

u32 kosd_loaded(void) { return loaded; }

int kosd_view(const struct mx_osd_view *pv) {
  struct mx_osd_view v = *pv;
  if (v.on && (!in_canvas(v.cx, v.cy, v.w, v.h, v.psm, v.fbw) || !v.sx || v.sx > 16 || !v.sy || v.sy > 8 ||
               v.blend > MX_OSD_ALPHA_FIXED))
    return -1;
  int me = caller();
  int was = mx_di();
  view = v;
  owner = me;
  mx_irq_restore(was);
  home_osd_again();
  return 0;
}

/* a process ended (main.c): its picture's memory is free now */
void kosd_proc_end(int proc) {
  if (proc <= 0 || proc != owner)
    return;
  int was = mx_di();
  view.on = 0;
  if (loaded != seq) /* the waiting load dropped: nothing to send */
    sent = loaded = seq;
  owner = 0;
  mx_irq_restore(was);
  home_osd_again();
}

int kosd_screen(struct mx_osd_screen *s) {
  struct mx_video_mode m;
  if (!s || !home_mode(&m))
    return -1;
  *s = (struct mx_osd_screen){.vck_w = m.vck_w, .lines = m.lines, .interlace = m.interlace, .hz = m.hz};
  return 0;
}

/* libmxk's frame pipeline, at a frame's start in the program in front */
int kosd_frame(struct mx_osd_up *u) {
  int was = mx_di();
  int go = sent != seq && exec_running();
  if (go) {
    *u = (struct mx_osd_up){.phys = load.phys, .w = load.w, .h = load.h, .x = load.x, .y = load.y,
                            .page = MX_VRAM_OS_PAGE, .fbw = load.fbw, .psm = load.psm, .seq = seq};
    sent = seq;
  }
  mx_irq_restore(was);
  return go;
}

/* the frame with upload s is done: in GS memory */
void kosd_ready(u32 s) {
  int was = mx_di();
  if (s == seq && sent == seq)
    loaded = seq;
  mx_irq_restore(was);
}

/* home.c's video_again: another in front before the upload's frame was
   done (its stream may have been dropped): sent again by the new one */
void kosd_front_changed(void) {
  int was = mx_di();
  if (sent == seq && loaded != seq)
    sent = seq - 1;
  mx_irq_restore(was);
}

/* home.c, interrupts off: the one in front (proc) shows its first picture */
void kosd_picture(int proc) {
  if (owner > 0) {
    struct mx_event e = {MX_EVENT_PICTURE, proc, 0, 0};
    kmsg_post(owner, &e, sizeof e);
  }
}

/* home.c: circuit 1's registers for the window in video mode m (the
   program in front's, its FFMD too), and PMODE's MMOD and ALP for it, when
   it is on */
int kosd_regs(const struct mx_video_mode *m, u64 *dispfb1, u64 *display1, u64 *pmode) {
  if (!view.on || !exec_running())
    return 0;
  /* sy display lines a line: MAGV in the lines a buffer line takes here */
  u32 ll = mx_video_line_lines(m), magv = view.sy / (ll ? ll : 1);
  magv = magv < 1 ? 1 : magv > 4 ? 4 : magv;
  struct mx_display d = {0};
  d.c[0] = (struct mx_circuit){.on = 1, .fbp = MX_VRAM_OS_PAGE, .fbw = view.fbw, .psm = view.psm,
                               .dbx = view.cx, .dby = view.cy, .w = view.w, .h = view.h,
                               .magh = view.sx, .magv = magv};
  /* (x, y) from the area's top left, inside it; mx_display_regs places
     from the centre (display.c), an interlaced one by whole frames */
  s32 dw = (s32)(view.w * view.sx), dh = (s32)(view.h * ll * magv);
  s32 x = view.x, y = view.y;
  if (x + dw > (s32)m->vck_w)
    x = (s32)m->vck_w - dw;
  if (y + dh > (s32)m->lines)
    y = (s32)m->lines - dh;
  x = x < 0 ? 0 : x, y = y < 0 ? 0 : y;
  s32 cy = ((s32)m->lines - dh) / 2;
  if (m->interlace)
    cy &= ~1, y &= ~1;
  d.c[0].dx = x - ((s32)m->vck_w - dw) / 2;
  d.c[0].dy = y - cy;
  u64 r[MX_DISP_NREGS];
  mx_display_regs(m, &d, r);
  *dispfb1 = r[MX_DISP_DISPFB1];
  *display1 = r[MX_DISP_DISPLAY1];
  *pmode = view.blend == MX_OSD_ALPHA_FIXED ? MX_SET(GS_PMODE_MMOD, 1) | MX_SET(GS_PMODE_ALP, view.alp) : 0;
  return 1;
}
