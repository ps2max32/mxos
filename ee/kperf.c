/* The sampling profiler (kernel version 54, <mx/perf.h>): the EE's
   performance counters PCR0 and PCR1, each with an event and a period; at
   an overflow the level 2 handler (kperf.S) writes a sample into a ring of
   pinned frames and loads the counter again. One process at a time: the
   one a host's run starts with host:mxperf.txt (the runner's PERF=), or
   the caller of mx_perf_start. Its samples go to host:<its name>.perf when
   it ends (kperf_end, from the program's end in the command thread). */

#include <mx/bios.h>
#include <mx/cpu.h>
#include <mx/debug.h>
#include <mx/kernel.h>
#include <mx/perf.h>
#include <mx/sif.h>
#include <mx/string.h>
#include "kperf.h"
#include "ksched.h"
#include "mxlink.h"

void *mx__vm_frames_take(u32 bytes);
void mx__vm_frames_give(void *p, u32 bytes);

/* the handler's state: written by it uncached, so read and written here
   only through the uncached alias */
struct kperf_st {
  u32 wr, end, asid, flags, load0, load1, mask, lfsr;
  u32 drop0, drop1, other, pad[5];
  u128 save[4];
};
_Static_assert(__builtin_offsetof(struct kperf_st, drop0) == KP_DROP0, "kperf.h");
_Static_assert(__builtin_offsetof(struct kperf_st, other) == KP_OTHER, "kperf.h");
_Static_assert(__builtin_offsetof(struct kperf_st, save) == KP_SAVE, "kperf.h");
_Static_assert(sizeof(struct kperf_st) == KP_SIZE, "kperf.h");
struct kperf_st kperf_st __attribute__((aligned(64)));
static volatile struct kperf_st *st(void) {
  return (volatile struct kperf_st *)(uintptr_t)((u32)(uintptr_t)&kperf_st | 0x20000000u);
}

extern const u32 kperf_vec[], kperf_vec_end[];

/* what this run is */
static struct {
  int on;      /* the counters run */
  int proc;    /* the process sampled, 0: none */
  u8 *ring;    /* MX_PHYS_WIN */
  u32 bytes;
  struct mx_perf_conf c;
  u64 start, stop;
} run;

/* Count, 64 bits: kperf_vblank at each vblank (Count goes round in 14.5 s) */
static u64 c64;
static u32 c_last;
static u32 count(void) {
  u32 c;
  __asm__ volatile("mfc0 %0, $9" : "=r"(c));
  return c;
}
static u64 count64(void) {
  int was = mx_di();
  u32 now = count();
  c64 += now - c_last;
  c_last = now;
  u64 r = c64;
  mx_irq_restore(was);
  return r;
}
void kperf_vblank(void) { (void)count64(); }

/* MTPC and MTPS, each followed by the SYNC.P the manual asks for */
#define MTPC(v, reg) __asm__ volatile("mtpc %0, " #reg "\n\tsync.p" : : "r"((u32)(v)))
#define MTPS(v) __asm__ volatile("mtps %0, 0\n\tsync.p" : : "r"((u32)(v)))

static void counters_off(void) { MTPS(0u); }

/* the vector: kperf_vec at 0x8000_0080 */
static void vector_in(void) {
  static int done;
  if (done)
    return;
  done = 1;
  /* in kernel mode (a syscall: the kernel's threads run in user mode, where
     kseg0 is an address error), its first line only: the line at 0xC0 holds
     the place where the vector keeps k0 and k1 (KP_K0, KP_K1) */
  kirq_vec_write(0x80u, kperf_vec, 64);
}

static u32 modes(u32 flags) {
  return (flags & MX_PERF_USER ? 1u : 0) << 3 | (flags & MX_PERF_KERNEL ? 3u : 0) << 1 |
         (flags & MX_PERF_EXL ? 1u : 0);
}

/* start sampling process proc (its ASID asid) with c; 0, or -1 */
static int start(int proc, u32 asid, const struct mx_perf_conf *c) {
  if (run.on || run.ring)
    return -1;
  struct mx_perf_conf k = *c;
  if (!k.buf_bytes)
    k.buf_bytes = 1u << 20;
  k.buf_bytes = (k.buf_bytes + MX_VM_PAGE - 1) & ~(MX_VM_PAGE - 1);
  if (k.event0 > 16 || k.event1 > 16 || (k.event0 != 16 && k.period0 < 64) ||
      (k.event1 != 16 && k.period1 < 64) || (k.period0 | k.period1) >= 0x40000000u ||
      k.buf_bytes > (8u << 20))
    return -1;
  u8 *ring = mx__vm_frames_take(k.buf_bytes);
  if (!ring)
    return -1;
  run.ring = ring, run.bytes = k.buf_bytes, run.c = k, run.proc = proc;
  vector_in();
  counters_off();
  /* the jitter after the shorter period of the counters that count */
  u32 pmin = ~0u, mask = 0;
  if (k.event0 != MX_PERF0_NONE)
    pmin = k.period0;
  if (k.event1 != MX_PERF1_NONE && k.period1 < pmin)
    pmin = k.period1;
  if (k.flags & MX_PERF_JITTER)
    for (mask = 1; mask * 16 <= pmin; mask <<= 1)
      ;
  mask = (k.flags & MX_PERF_JITTER) && mask > 1 ? mask - 1 : 0;
  u32 phys = (u32)(uintptr_t)ring - MX_PHYS_WIN;
  /* no dirty line of the ring's frames (their pages before) or of the
     state may be written back over what the handler writes uncached */
  mx_dcache_flush_all();
  volatile struct kperf_st *s = st();
  s->wr = phys, s->end = phys + k.buf_bytes;
  s->asid = asid, s->flags = k.flags;
  /* a counter without an event stays 0 (no overflow, no sample: its load
     from a period 0 was past 0x80000000 at once) */
  s->load0 = k.event0 == MX_PERF0_NONE ? 0 : 0x80000000u - k.period0 + mask / 2;
  s->load1 = k.event1 == MX_PERF1_NONE ? 0 : 0x80000000u - k.period1 + mask / 2;
  s->mask = mask, s->lfsr = 0xACE1u ^ count();
  s->drop0 = s->drop1 = s->other = 0;
  run.start = count64();
  u32 m = modes(k.flags);
  u32 pccr = 1u << 31 | (k.event1 & 31) << 15 | m << 11 | (k.event0 & 31) << 5 | m << 1;
  MTPC(s->load0, 0);
  MTPC(s->load1, 1);
  MTPS(pccr);
  run.on = 1;
  con_log(CON_GREY, "perf: process %d, PCR0 event %u every %u, PCR1 event %u every %u, %u KiB", proc,
          k.event0, k.period0, k.event1, k.period1, k.buf_bytes >> 10);
  return 0;
}

static void stop(void) {
  if (!run.on)
    return;
  counters_off();
  run.stop = count64();
  run.on = 0;
}

/* host:mxperf.txt (the runner's PERF=): "e0=6 p0=2000 e1=1 p1=50000
   buf=1m flags=u,ra"; the defaults for what it does not say */
static u32 num(const char *s, const char **end) {
  u32 v = 0;
  while (*s >= '0' && *s <= '9')
    v = v * 10 + (u32)(*s++ - '0');
  if (*s == 'k' || *s == 'K')
    v <<= 10, s++;
  else if (*s == 'm' || *s == 'M')
    v <<= 20, s++;
  *end = s;
  return v;
}
static int conf_read(struct mx_perf_conf *c) {
  static char t[128];
  int fd = mx_fio_open("host:mxperf.txt", MX_FIO_RDONLY);
  if (fd < 0)
    return -1;
  int n = mx_fio_read(fd, t, sizeof t - 1);
  mx_fio_close(fd);
  if (n <= 0)
    return -1;
  t[n] = 0;
  c->event0 = MX_PERF0_ICACHE_MISS, c->period0 = 2000;
  c->event1 = MX_PERF1_CYCLES, c->period1 = 50000;
  c->flags = MX_PERF_DEFAULT, c->buf_bytes = 1u << 20;
  for (const char *p = t; *p;) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
    if (!*p)
      break;
    const char *e = p;
    if (!strncmp(p, "e0=", 3))
      c->event0 = num(p + 3, &e);
    else if (!strncmp(p, "p0=", 3))
      c->period0 = num(p + 3, &e);
    else if (!strncmp(p, "e1=", 3))
      c->event1 = num(p + 3, &e);
    else if (!strncmp(p, "p1=", 3))
      c->period1 = num(p + 3, &e);
    else if (!strncmp(p, "buf=", 4))
      c->buf_bytes = num(p + 4, &e);
    else if (!strncmp(p, "flags=", 6)) {
      c->flags = MX_PERF_JITTER;
      for (e = p + 6; *e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n';) {
        const char *w = e;
        while (*e && *e != ',' && *e != ' ' && *e != '\r' && *e != '\n')
          e++;
        u32 l = (u32)(e - w);
        if (l == 1 && *w == 'u')
          c->flags |= MX_PERF_USER;
        else if (l == 1 && *w == 'k')
          c->flags |= MX_PERF_KERNEL;
        else if (l == 3 && !strncmp(w, "exl", 3))
          c->flags |= MX_PERF_EXL;
        else if (l == 3 && !strncmp(w, "all", 3))
          c->flags |= MX_PERF_ALL;
        else if (l == 2 && !strncmp(w, "ra", 2))
          c->flags |= MX_PERF_RA;
        else if (l == 8 && !strncmp(w, "nojitter", 8))
          c->flags &= ~MX_PERF_JITTER;
        if (*e == ',')
          e++;
      }
    }
    while (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n')
      e++;
    p = e;
  }
  return 0;
}

/* exec.c, before a program from host: starts: sampled when the host asks
   (host:mxperf.txt) */
void kperf_exec(int proc, u32 asid, const char *path) {
  struct mx_perf_conf c;
  if (strncmp(path, "host:", 5) || conf_read(&c) < 0)
    return;
  if (start(proc, asid, &c) < 0)
    con_log(CON_RED, "perf: cannot start (counters in use, or no memory for %u KiB)", c.buf_bytes >> 10);
}

/* the kernel's services (mx_perf_start, mx_perf_stop) */
int kperf_start(const struct mx_perf_conf *c) {
  int proc = ksched_thread_proc(mx_bios_get_thread_id());
  return proc > 0 && c ? start(proc, mx__asid, c) : -1;
}
int kperf_stop(void) {
  int proc = ksched_thread_proc(mx_bios_get_thread_id());
  if (!run.on || proc != run.proc)
    return -1;
  stop();
  return 0;
}

/* the kernel's build-id (resident.ld: its .note.gnu.build-id) */
extern const u8 __kernel_build_id[] __attribute__((weak));
static void kernel_id(u8 *to) {
  memset(to, 0, 20);
  const u32 *n = (const u32 *)__kernel_build_id;
  if (n && n[0] == 4 && n[1] == 20 && n[2] == 3)
    memcpy(to, (const u8 *)&n[4], 20);
}

/* the end of process proc (the program in front ended, crashed or was
   killed): its samples to host:<name>.perf */
void kperf_end(int proc) {
  if (!run.ring || proc != run.proc)
    return;
  stop();
  volatile struct kperf_st *s = st();
  u32 phys = (u32)(uintptr_t)run.ring - MX_PHYS_WIN, n = (s->wr - phys) / 16;
  static struct mx_perf_header h;
  static struct mx_perf_proc p;
  memset(&h, 0, sizeof h);
  memcpy(h.magic, MX_PERF_MAGIC, 8);
  h.version = 1, h.header_size = sizeof h, h.record_size = 16, h.proc_size = sizeof p;
  h.event0 = run.c.event0, h.period0 = run.c.period0, h.event1 = run.c.event1, h.period1 = run.c.period1;
  h.flags = run.c.flags, h.nrecords = n;
  h.dropped0 = s->drop0, h.dropped1 = s->drop1, h.other = s->other;
  h.cpu_hz = 294912000u, h.kernel_version = MX_KERNEL_VERSION, h.nprocs = 1;
  h.count_start = run.start, h.count_stop = run.stop;
  kernel_id(h.kernel_build_id);
  h.jitter_mask = s->mask, h.buf_bytes = run.bytes;
  memset(&p, 0, sizeof p);
  p.asid = (u8)s->asid, p.pid = (u8)proc, p.flags = 1;
  ptab_perf(proc, &p.core_lo, &p.core_hi, &p.fast_lo, p.build_id, p.path, sizeof p.path);
  /* host:<the ELF's name without its extension>.perf */
  char name[48], out[64];
  ptab_name(proc, name, sizeof name);
  const char *b = name;
  for (const char *q = name; *q; q++)
    if (*q == '/' || *q == ':')
      b = q + 1;
  u32 l = 0;
  while (b[l] && b[l] != '.' && l < 40)
    l++;
  mx_snprintf(out, sizeof out, "host:%.*s.perf", (int)l, b);
  int fd = mx_fio_open(out, MX_FIO_WRONLY | MX_FIO_CREAT | MX_FIO_TRUNC);
  int ok = fd >= 0 && mx_fio_write(fd, &h, sizeof h) == 0 && mx_fio_write(fd, &p, sizeof p) == 0;
  /* the ring through the uncached alias, in pieces */
  static u8 buf[4096] __attribute__((aligned(64)));
  for (u32 off = 0; ok && off < n * 16; off += sizeof buf) {
    u32 k = n * 16 - off < sizeof buf ? n * 16 - off : sizeof buf;
    memcpy(buf, (const void *)(uintptr_t)((phys + off) | 0x20000000u), k);
    ok = mx_fio_write(fd, buf, k) == 0;
  }
  if (fd >= 0)
    mx_fio_close(fd);
  con_log(ok ? CON_GREY : CON_RED, "perf: %s: %u samples, %u dropped, %u of others%s", out, n,
          h.dropped0 + h.dropped1, h.other, ok ? "" : ": not written");
  mx__vm_frames_give(run.ring, run.bytes);
  run.ring = 0, run.proc = 0;
}
