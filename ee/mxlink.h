#ifndef MXLINK_H
#define MXLINK_H

/* mxlink: the EE side of the PS2 loader and monitor, on maxsdk. It talks to
   ps2client through ps2link's IOP module (ps2link.irx) and protocol, and
   loads programs itself, those linked into maxsdk's VM too. */

#include <mx/debug.h>
#include <mx/types.h>


/* ---- the console (con.c): the status screen ----------------------------- */

/* in the system's video mode (con.c): con_cols columns (84 on 480i, 170 on
   720p and 1080i), con_rows rows; CON_COLS, CON_ROWS at most */
#define CON_COLS 172
#define CON_ROWS 40
extern u32 con_rows, con_cols;

#define CON_WHITE 0xE0E0E0
#define CON_GREY 0x808080
#define CON_GREEN 0x60E060
#define CON_YELLOW 0x40E0E0
#define CON_RED 0x6060FF
#define CON_CYAN 0xE0E060

extern const u8 con_font[95][5];

/* Set up the GS and the screen (640 x 448 NTSC, 640 x 512 PAL, interlaced).
   Thread code. */
void con_init(void);
void con_hide(void);
int con_shown(void);
/* Text at (col, row) in colour 0xBBGGRR; the rest of the row is not
   touched. */
void con_text(u32 col, u32 row, u32 rgb, const char *s);
/* Row row cleared, then text formatted as mx_printf. */
void con_line(u32 row, u32 rgb, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* The event log at the bottom of the screen: one line more, scrolled; also
   on the debug output when it is safe (no program running). */
void con_log(u32 rgb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void con_debug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- the status screen (main.c) ---------------------------------------- */

/* the status's states (ps2client status): ST_FREE, the
   front free while programs run beside, ready for a program but not the run's
   end */
enum { ST_BOOT, ST_READY, ST_RUNNING, ST_MENU, ST_FREE };
void status_state(int state, const char *what);
int status_get(void);

/* ---- commands from the host (cmd.c) ------------------------------------ */

int cmd_init(void);
/* the command thread: its id, and woken (a program ended: program_ended) */
int cmd_thread_id(void);
void cmd_wake(void);
/* main.c: a program has ended without the restart; the command thread ends it */
int end_pending(void);
void program_ended(void);

/* ---- the pad (pad.c) ------------------------------------------------- */

struct mx_pad_state;
/* the pad's settings, applied to what programs read */
struct pad_settings {
  u8 swap_ports; /* port 0 reads port 1 and the other way round */
  u8 swap_xo;    /* Cross and Circle swapped */
};
extern struct pad_settings pad_settings;
/* <mx/kernel.h>'s pad_init: the SIO2 ports open (mx__pad_init), a pad that
   was there before keeps its port while it is found again */
int pad_init(void);
/* <mx/kernel.h>'s pad_read */
int pad_read(int port, struct mx_pad_state *s, int sticks);
/* the ports a program can read: the two SIO2 ones and mxpad.irx's slots */
#define PAD_PORTS 6
/* the same without the settings: the SIO2 pads, then the USB pads */
int pad_merged(int port, struct mx_pad_state *s, int sticks);
/* after the IOP's set-up: the USB pads (mxpad.irx), if it runs */
void pad_usb_start(void);
/* <mx/kernel.h>'s pad_rumble (version 11); and at a program's end, every
   motor it left running off */
int pad_rumble(int port, u32 small, u32 big);
void pad_rumble_off(void);

/* ---- the home menu (home.c): <mx/kernel.h>'s version 7 ------------------ */

struct mx_video_mode;
void home_gs_display(const u64 *regs, u32 mask);
void home_gs_mode(const struct mx_video_mode *m);
struct mx_crtc;
void home_crtc_seen(const struct mx_crtc *c);
void home_video_again(void);
void home_display_off(void);
void home_osd_again(void);
/* kosd.c: the OS's picture on circuit 1 (kernel version 65, <mx/osd.h>) */
struct mx_osd_k;
struct mx_osd_up;
struct mx_osd_view;
struct mx_osd_screen;
int kosd_load(const struct mx_osd_k *k);
u32 kosd_loaded(void);
int kosd_view(const struct mx_osd_view *v);
int kosd_screen(struct mx_osd_screen *s);
int home_mode(struct mx_video_mode *m);
void kosd_proc_end(int proc);
int kosd_frame(struct mx_osd_up *u);
void kosd_ready(u32 seq);
void kosd_front_changed(void);
void kosd_picture(int proc);
int kosd_regs(const struct mx_video_mode *m, u64 *dispfb1, u64 *display1, u64 *pmode);
void home_hold(void);
int kproc_shell(void);
int kproc_init(void); /* the caller is INIT.ELF, running at the first start (main.c) */
void kproc_front_wait(void);
int kproc_in_front(void);
/* kpic.c: the picture of the program paused at the home button */
struct mx_picture;
void kpic_set(const struct mx_picture *p, u32 phys);
int kpic_get(struct mx_picture *p);
int kpic_read(void *buf, u32 bytes);
u32 home_wanted(void);
int home_run(u32 page, u32 pages);
/* the buttons a program gets: the home button held back from it */
u32 home_filter(u32 buttons);
/* the end of the program */
void home_unhook(void);

/* ---- a program's end without the restart (end.c) ------------------------ */

struct mxk_irq_tables;
/* the threads and semaphores there are, just before a program starts */
void end_snapshot(int proc);
/* <mx/kernel.h>'s irq_tables: where the program's interrupt slots are */
void end_irq_tables(const struct mxk_irq_tables *t);
/* can a program end so (resident.ld has the program's area)? */
int end_possible(void);
/* its threads, semaphores, handlers, the units; then, after main.c's
   cleanup of the IOP, the kernel's state of it set back */
int end_tables_known(void);
int end_park(int self, int beside, void *rec);
u32 end_rec_size(void);
void end_unpark(const void *rec);
void end_drop(const void *rec);
/* a process's copy of the kernel's state (packed, end.c): at most this
   (resident.ld checks it) */
#define KSTATE_MAX 4608
u32 end_state_size(void);
void end_state_save(void *to);
void end_state_load(const void *from);
void end_state_swap(void *buf);
void end_unpark_beside(const void *rec);
/* kproc.c: a process beside the one in front (step 2e-2) */
struct vm_space;
void kproc_side_begin(void *rec, int proc, void *state, u32 core_end, struct vm_space *space);
void kproc_side_begin_cmd(void *rec, int proc, void *state, u32 core_end, struct vm_space *space);
/* kernel version 67: a process started beside, never in front for it */
void kproc_side_new(void *rec, int proc, void *state, u32 asid, u32 core_off, u32 core_end);
void kproc_side_space(void *rec, struct vm_space *space);
void end_side_new(void *rec, int proc);
void end_state_initial(void *to, u32 text_lo, u32 text_hi);
struct parked;
struct parked *exec_side_end_rec(void);
int exec_elf_side(int argc, const char *args, u32 args_len, int front_first);
/* exec.c's list of records: the kproc.c part of the i-th (0: none) */
void *exec_rec_side(int i);
u32 kproc_rec_size(void);
/* vm.c's address spaces (mx OS plan, phase 3a) */
struct vm_space *mx__vm_space_new(u32 size);
void mx__vm_space_switch(struct vm_space *s);
struct vm_space *mx__vm_space_now(void);
void mx__vm_space_free(struct vm_space *s);
void mx__vm_space_limit(struct vm_space *s, u32 bytes);
int mx__vm_swap_open(const char *cfg_swap);
int mx__vm_has_swap(void);
int mx__vm_writer(u32 clean, int ids[3]);
void mx__vm_shutdown(void);
void mx__vm_swap_close(void);
void mx__vm_tlb_again(void);
void mx__vm_tlb_fix(void);
void mx__vm_swap_size(u32 bytes);
const char *kswap_path(u32 *bytes);
void *mx__vm_frames_take_aligned(u32 bytes, u32 align);
void mx__vm_frames_give(void *p, u32 bytes);
int exec_vm_kept(void);
/* mx OS plan 4e: the VM made at the kernel's boot */
int kvm_boot(void);
int kvm_on(void);
void kvm_off(void);
void kvm_restart(void);
/* kernel version 26: devices and notifications (dev.c), the swap file
   (swap.c) */
struct mx_dev_info;
struct mx_notify;
struct mx_swap_info;
void dev_start(void);
int dev_pending(void);
void dev_now(void);
int dev_present(const char *name);
int kdev_list(struct mx_dev_info *out, int max);
u32 kdev_gen(void);
int kdev_eject(const char *name);
int knotify_add(u32 kind, int urgent, u32 action, const char *source, const char *title,
                const char *text);
void knotify_resolve(int id);
int knotify(u32 kind, int urgent, const char *title, const char *text);
int knotify_read(u32 after, struct mx_notify *out, int max);
u32 knotify_seq(void);
void kswap_boot(void);
void kswap_reload(void);
void kswap_device(const char *name, int came);
int kswap_on(const char *name);
int kswap_set(const char *path, u32 mib);
int kswap_info(struct mx_swap_info *s);
int kswap_path_set(const char *path, u32 mib);
int kswap_host(const char *spec);
void kswap_host_end(void);
void mx__vm_swap_gone(void);
int mx__vm_swap_detach(void);
int mx__vm_swap_drain(void);
void kmsg_post_all(const void *data, u32 len);
void ptab_name(int proc, char *to, u32 room);
void cmd_iwake(void);
void pad_watch(void);
void pad_ports_closed(void);
void pad_watch_quiet(void);
u32 kseconds(void);
/* kernel version 27: the settings store (settings.c) */
struct mx_setting;
void settings_load(const char *kernel_dir);
int settings_kept(void);
void settings_tick(void);
int ksetting_get(const char *key, char *value, u32 size);
int ksetting_set(const char *key, const char *value);
int ksetting_set_shell(const char *key, const char *value);
int ksetting_list(u32 after, struct mx_setting *out, int max);
u32 ksetting_seq(void);
int ksetting_on(const char *key);
int ksetting_set_boot(const char *key, const char *value); /* this boot only (kernel version 47) */
void kroot_tick(void); /* main.c: the system folder (kernel version 47) */
/* kernel version 28: the controllers for the shell (pad.c) */
struct mx_pad_info;
struct mx_pad_pairing;
struct mx_pad_paired;
int kpad_info(int port, struct mx_pad_info *i);
int kpad_disconnect(int port);
int kpad_pair(u32 seconds);
int kpad_pair_state(struct mx_pad_pairing *p);
int kpad_paired(struct mx_pad_paired *p, int max);
int kpad_forget(u32 id);
u32 kpad_gen(void);
/* kernel version 29: the time (time.c), the clock through mxio (dev.c) */
int dev_clock(int set, u8 c[8]);
void ktime_boot(void);
s64 ktime_now(void);
int ktime_set(s64 utc);
/* kernel version 30: the network (net.c) */
struct mx_net_status;
void knet_start(void);
void knet_report(void);
void knet_setting(void);
int knet_changed(void);
void knet_now(void);
int knet_status(struct mx_net_status *s);
int knet_addr(u32 *ip, u32 *mask, u32 *gw, int *dhcp);
void screen_net(void);
struct vm_space *exec_space_of(int proc);
void exec_proc_done(int proc);
void kproc_side_end(void *rec);
int kproc_side(void);
u32 kproc_switches(void);
u32 kproc_side_runs(int proc);
void kproc_side_split(void *rec, u32 va);
int ksched_proc_stacks(int proc, u32 *r, int max);
void end_cleanup(void);
u32 end_vu_busy(void); /* VPU_STAT when a VU stayed busy at the end (0: none), once */
void end_kernel_clients(void); /* main.c */
void end_reset_state(void);
void end_counts(u32 *threads_left, u32 *semas_left, u32 *calls_left);
/* what end_cleanup ended: the program's threads and semaphores */
void end_ended(u32 *threads, u32 *semas);

/* the running program's path (main.c) */
const char *status_program(void);

/* ---- programs (exec.c) -------------------------------------------------- */

/* Load the ELF at path and start it in a thread of its own with the
   arguments (argc strings, one after the other in args, argv[0] the path).
   Returns 0, < 0 with the reason on the console. */
int exec_elf(int argc, const char *args, u32 args_len);
/* Start that program from the command thread, as an EXECEE. */
void cmd_launch(int argc, const char *args, u32 args_len);
int cmd_launch_side(int argc, const char *args, u32 args_len, int front_first);
/* 1 while a program runs */
int exec_running(void);
/* Is the program running the shell (the kernel's shell_path())? */
int exec_in_shell(void);
/* The next exec_elf starts the shell. */
void exec_shell_next(void);
int exec_shell_was(void);
/* Is this the resident mxlink, below the programs (not mxlink-high)? */
int exec_resident(void);
/* The memory mxlink takes. */
void exec_self(u32 *start, u32 *end);
/* Is the running program on libmxk (it may end without the restart)? */
int exec_on_libmxk(void);
/* it ended so: no program now */
void exec_ended(void);
/* Stop the running program (its thread). */
void exec_kill(void);
void tlb_restore(void);
/* kirq.c: the kernel first at INTC and DMAC interrupts (step 2d-1) */
void kirq_on(void);
void kirq_off(void);
/* kirq.c, ksys.S: the BIOS syscalls of the program started last, counted
   (mx OS plan step 2h-3) */
void ksys_watch_set(u32 asid);
const u32 *ksys_watch_end(void);
/* the kernel's own BIOS syscalls since its boot (step 2h-4) */
const u32 *ksys_kernel_counts(void);
/* a syscall handler of the kernel's own (ksys.S; step 2h-4a): 0, or -1 */
int ksys_set(int number, void *handler);
/* before a program: the BIOS thread's SetupThread arguments none (kirq.c) */
void kirq_setup_args_clear(void);
/* mx OS plan step 4a, part 2: the BIOS's memory (but the vectors' 4 KiB) no
   longer used after the kernel's first start */
#define KIRQ_BIOS_LO 0x00001000u
#define KIRQ_BIOS_HI 0x00088000u
#define KIRQ_BIOS_FILL 0x0000000Du /* break */
void kirq_bios_leave(int fill);
int kirq_bios_gone(void);
u32 kirq_bios_delta(void);
int kvideo_known(void);
struct kreplace_handoff;
void kirq_handoff(u32 at, u32 argc, u32 argv);
struct kreplace_handoff *kirq_take_over(void);
void kvideo_handoff(struct kreplace_handoff *h, int take);
void kirq_counts(u32 *intc, u32 *dmac);
u32 kirq_bios_count(void);
void kirq_sif0_off(void);
int kirq_kept(void);
void kirq_keep(void);
int kirq_is_on(void);
u32 kpeek32(u32 a);
void kpoke32(u32 a, u32 v);
u32 kpeek8(u32 a);
void kpoke8(u32 a, u32 v);
u32 kpeek16(u32 a);
void kpoke16(u32 a, u32 v);
/* kvideo.c: the CRTC timing without the BIOS (kernel version 22) */
struct mx_crtc;
void kvideo_init(void);
int kvideo_crtc_set(const struct mx_crtc *c);
int kvideo_video_set(const struct mx_crtc *c, int prog);
int kvideo_video_set_prog(const struct mx_crtc *c);
void kvideo_board_offset(int code, int *dx, int *dy);
/* kernel version 31: the video settings (<mx/screen.h>) as the kernel uses
   them; a video.* key changed; the command thread's part; a pad's buttons
   at the start (L1 L2 R1 R2: the region's SD mode); con.c set up */
struct mx_screen_conf;
void kvideo_conf(struct mx_screen_conf *c);
void kvideo_setting(void);
void kvideo_now(void);
void kvideo_pad(u32 buttons);
void kvideo_shown(void);
/* main.c: the console set up again and redrawn (a new video mode) */
void screen_again(void);
int tlb_core_map(u32 va_end, u32 off);
u32 tlb_core_plan(u32 bytes, u32 *align);
/* PCSX2's TLB ignores the ASID (tlb.c): measured at the start, the way round */
void tlb_emu_asid(u32 asid);
extern int tlb_emu;
int tlb_ignores_asid(void);
void tlb_core_side(u32 va_end);
/* The BIOS's entry for mxlink's code, for a loader that writes there. */
void tlb_writable(void);

/* the restart (main.c): the IOP reset and mxlink started again, as ps2link
   does on a reset command */
void mxlink_restart(void) __attribute__((noreturn));
/* main.c: lines about a hang, kept over the restart for the host */
void hang_note(const char *line);
void hang_threads(void);
/* what the first steps found, said once the screen is there */
void kirq_report(void);
void kvideo_report(void);
void hang_log(void);
/* a program's return (<mx/loader.h>'s ret): mxlink started again, the IOP
   kept when the program left it as it was */
void mxlink_return(int status) __attribute__((noreturn));
/* the path of the program started, for the screen after its return */
void exec_started(const char *path);
/* A program's mx_loader_launch: mxlink restarts and starts that program,
   the IOP as it is. */
/* The shell stopped for a host, the IOP kept: argc 0: to the text screen,
   else this program in its place. */
void mxlink_takeover(int argc, const char *args, u32 args_len) __attribute__((noreturn));
/* A host's program: it comes back to the text screen, not to the shell. */
void mxlink_host_run(void);
/* mx_loader_launch: the caller ends, or waits and gets the other's exit
   status (step 2c, exec_park) */
int mxlink_launch(int argc, const char *args, u32 args_len, const char *swap);
int mxlink_launch_beside(int argc, const char *args, u32 args_len, const char *swap);
/* step 2c (exec.c) */
int exec_parked(void);
int exec_park(int beside);
int exec_park_done(void);
volatile int *exec_park_done_flag(void);
/* ptab.c: the table of processes (mx OS plan, step 4a) */
struct mx_proc_info;
void ptab_start(int proc, int parent, const char *path, const char *cwd);
const char *ptab_cwd(int proc);
void ptab_cwd_set(int proc, const char *dir);
void ptab_core(int proc, u32 lo, u32 fast, u32 hi);
void ptab_split(int proc, int split);
void ptab_build_id(int proc, const u8 *id);
void ptab_perf(int proc, u32 *core_lo, u32 *core_hi, u32 *fast_lo, u8 *id, char *path, u32 room);
/* kperf.c: the sampling profiler (kernel version 54) */
struct mx_perf_conf;
void kperf_vblank(void);
void kirq_vec_write(u32 at, const u32 *code, u32 bytes);
void kperf_exec(int proc, u32 asid, const char *path);
void kperf_end(int proc);
int kperf_start(const struct mx_perf_conf *c);
int kperf_stop(void);
void ptab_state(int proc, int state);
void ptab_service(int proc);
int ptab_is_service(int proc);
int ptab_is_shell(int proc);
void exec_service_next(void);
void boot_started(int proc);
void ptab_shell(int proc);
void ptab_end(int proc, int status);
void ptab_end_all(int status);
int ptab_status(int proc, int *status);
int ptab_parent(int proc);
int ptab_alive(int proc);
int ptab_room(void);
int ptab_top_status(void);
void ptab_bg(int proc, int bg);
int ptab_bg_take(int proc);
void exec_bg(int bg);
int kproc_spawn_bg(const char *dir, int argc, const char *args, u32 args_len, const char *swap);
void kproc_main(void);
int kproc_front_manager(void);
int kproc_manager(void);
int kproc_front_take(int id);
int kproc_front_claim(void);
int kproc_front_release(void);
int ptab_id_taken(int proc);
void ptab_told(int proc);
void ptab_reap(int proc);
void ptab_wait_set(int proc, int tid);
void ptab_wait_wake(int proc);
int ptab_done(int proc);
void ptab_live(u8 *ids, int max, int but);
int ptab_waiting(int proc);
int ptab_list(struct mx_proc_info *p, int max);
struct mx_proc_mem;
void ptab_space(int proc, u32 space);
u32 ptab_space_id(int proc);
void ptab_space_gone(u32 space);
int ptab_memory(struct mx_proc_mem *m, int max);
/* step 4c: a process beside ends alone */
int exec_side_ended(int proc);
void end_side_off(int proc);
void kproc_side_remove(void *rec);
int kproc_is_side(int proc);
int side_end_pending(void);
void side_end_now(void);
/* step 4d: another process in front */
int exec_front_switch(int proc, char *path, int keep);
char *exec_park_path(void);
void kproc_side_front(void *rec);
void kproc_vu_save(void *rec);
void kproc_vu_load(void *rec);
int kproc_front(int id);
int kproc_front_give(int id);
int kproc_front_kill(int id, int status);
int kproc_front_home(int shell, int from);
int exec_shell_parked(void);
u32 pads_closed(void);
int exec_proc_parked(int proc);
int front_pending(void);
void front_now(void);
int exec_park_status(void);
void exec_unpark(int status, int end);
int exec_park_drop(void);
void exec_park_forget(void);
/* the pad's ports closed (main.c) */
void pads_close(void);
/* The next program's swap file, for one exec_elf. */
void exec_swap(const char *swap);
/* programs returned to mxlink since it booted, the last one's exit status */
u32 exec_returns(void);
s32 exec_last_status(void);
/* The program's text for the report of a crash, 0 for a program without the
   kernel's exceptions. */
const char *const *exec_note(void);
/* The crash of the last program: 1, or 0 if it did not crash. */
int mxlink_crash(struct mx_crash *c);

/* processes and messages (kernel version 13; kmsg.c, exec.c) */
struct mx_proc_info;
struct mx_msg;
int end_proc_front(void);
int end_proc_dropped(void);
u32 end_gfx_gen(void);
int kproc_list(struct mx_proc_info *p, int max);
int kproc_self(void);
int kproc_spawn(int argc, const char *args, u32 args_len, const char *swap);
int kproc_spawn_in(const char *dir, int argc, const char *args, u32 args_len, const char *swap);
/* the working directory of the next program exec_elf starts ("" or 0: its
   ELF's) */
void exec_dir(const char *dir);
int kproc_wait(int id, int *status, int nohang);
int kproc_kill(int id, int status);
void exec_park_wait_set(void);
void exec_park_wait_clear(void);
int exec_park_child(void);
void exec_park_started(void);
int exec_park_service(void);
int exec_service_caller(void);
void exec_park_start_failed(void);
void exec_front_ended(int ended, int status);
int exec_park_top(int proc);
void exec_park_released(void);
int exec_beside_others(void);
int exec_service_proc(void);
void exec_parent(int proc);
int free_pending(void);
void free_now(void);
void end_told(int proc, int status);
int kproc_service(void);
void kmsg_init(void);
void kmsg_proc_end(int proc);
int kmsg_port_create(const char *name);
int kmsg_port_find(const char *name);
int kmsg_port_delete(int port);
int kmsg_send(int port, const void *req, u32 len, void *reply, u32 max);
int kmsg_receive(int port, void *buf, u32 max, struct mx_msg *m);
int kmsg_reply(int msg, const void *reply, u32 len);
int kmsg_events(int port);
int kmsg_event_mask(u32 hints);
int kmsg_post(int proc, const void *data, u32 len);
int kmsg_iop_channel(u32 cid, int port);
int kmsg_host_post(const void *data, u32 len);
int kmem_copy(u32 phys, void *buf, u32 n, int write);
void klog_init(void);
void klog_write(const char *s, u32 n);
int klog_tty_write(const char *s, u32 n);
int klog_read(u32 *pos, void *buf, u32 max, int *proc, int wait);

#endif
