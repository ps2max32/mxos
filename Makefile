# mxos: the kernel of mx OS on the PS2 (MXKERNEL.ELF), on maxsdk (clang), and
# the card's files around it (mc0:/MXOS). The host link is mxlink's app
# (apps/mxlink: MXLINK.ELF, a service); the kernel keeps a fallback for the
# host (ee/cmd.c) and loads ps2link's IOP module from apps/mxlink
# (MXLINK=<its directory>).
#
#   make            build/apps/mxos/MXKERNEL.ELF (in the last MiB of main
#                   memory: to boot from the PS2's storage)
#   make shell      mxlink's app (MXLINK.ELF), SERVICES.CFG and the folder's
#                   icon for the card browser (icon/) into build/apps/mxos/MXOS,
#                   for the card; mxshell (apps/mxshell, MXSHELL=<its
#                   directory>) into build/apps/mxos/PS2MAX/mxshell, for the
#                   system folder (an SD card, a USB drive)
#   make emu        build/apps/mxos-emu/mxkernel.elf:
#                   the kernel for PCSX2: libmxk programs need one; the network
#                   when host:mxsock.irx is there (the runner's PCSX2_NET=sockets);
#                   it starts what host:mxload.txt says

# the default goal, before maxsdk.mk's rules
all:

PS2MAX  ?= $(abspath $(CURDIR)/../..)
OUT     ?= $(PS2MAX)/build/apps/mxos
# the IOP side from ps2dev (envsetup.sh): ps2sdk's IOP headers and its
# prebuilt IOP modules (the IOP modules here are clang's and lld's)
PS2MAX_PS2DEV  ?= $(abspath $(PS2MAX)/../ps2dev/install)
PS2MAX_IOP_SDK ?= $(PS2MAX_PS2DEV)/ps2sdk
PS2MAX_IRX     ?= $(PS2MAX_IOP_SDK)/iop/irx
# ps2link's IOP module, built by apps/mxlink; the shell, by apps/mxshell
MXLINK      ?= $(PS2MAX)/apps/mxlink
MXSHELL     ?= $(PS2MAX)/apps/mxshell
PS2LINK_IRX = $(OUT)/mxlink/ps2link.irx
CHIME_IRX   = $(OUT)/iop/chime.irx

# its own libmx, built for size and with a section per function and
# variable, so the link keeps only what mxlink uses (it has to fit below
# 1 MiB); the other programs' libmx stays as it is
MAXSDK_OUT = $(OUT)/maxsdk
# its maxsdk too: a small debug hold buffer (the kernel never holds), and
# its software timers (mx_sleep_us, mx_timer_add) on timer 1, timer 0 lent out
# (mx_timer_claim: mx_hires)
export EXTRA_CFLAGS = -Os -ffunction-sections -fdata-sections -DMX_DEBUG_HOLD_BYTES=256 \
                      -DMX_SOFT_TIMER=1 $(if $(KTRACE),-DKTRACE)

# the kernel and its tools are started by the BIOS: standalone (the kernel links libmxkern itself)
MX_TARGET ?= standalone
include $(PS2MAX)/libs/maxsdk/mk/maxsdk.mk

# SHOT=1: for tests on PCSX2, the screen saved where the start stops
CFLAGS += $(if $(SHOT),-DMXLINK_SHOT)
# READY_END=1: for tests on PCSX2, the test end marker once the start is done (ready)
CFLAGS += $(if $(READY_END),-DMXLINK_READY_END)
# KTRACE=1: the start's steps as screen colours (ee/main.c)
CFLAGS += $(if $(KTRACE),-DKTRACE)
# KWATCH=1 (a test build): a watchdog for a command thread that stops; its threads on the TV (ee/dev.c, main.c)
CFLAGS += $(if $(KWATCH),-DKWATCH)
CFLAGS += $(if $(IRQPROF),-DIRQPROF)
# SWAP_IOP_TEST=1 (make emu): the swap file through host:mxswap.irx
CFLAGS += $(if $(SWAP_IOP_TEST),-DSWAP_IOP_TEST)
# maxsdk's protocols with its IOP modules (mxpad.h)
CFLAGS += -I$(PS2MAX)/libs/maxsdk/common/include
# EMU=1 (make emu): the kernel for PCSX2, without its own IOP
# modules or commands: it starts the program in host:mxload.txt
CFLAGS += $(if $(EMU),-DMXLINK_EMU)
# make MODULE_DIR=mc0:/MXOS/NEW/: the IOP modules (and the shell) from there,
# to try new ones with the one-shot boot
CFLAGS += $(if $(MODULE_DIR),-DMODULE_DIR='"$(MODULE_DIR)"')
# make KBIOS_GONE=1 (a test build, mx OS plan step 4a part 2): the BIOS's
# memory, which the kernel does not use after its first start, is filled with
# breaks, for maxsdk's tests/ps2/k62_bios.c
CFLAGS += $(if $(KBIOS_GONE),-DKBIOS_GONE=$(KBIOS_GONE))

SRCS = main.c cmd.c exec.c con.c font.c tlb.c pad.c home.c kosd.c end.c notrace.c kirq.c ksched.c kproc.c kmsg.c klog.c kvideo.c \
       ptab.c dev.c swap.c settings.c time.c net.c kpic.c kperf.c
# the IOP modules, in $(OUT)/MXOS: files of the memory card (mc0:/MXOS)
MODULES = poweroff mxdev9 mxeth mxnet mxfast ioptrap sio2man mxmc mcserv padman libsd mxsnd \
          mxio mxsock usbd mxpad bdm bdmfs_fatfs mxumass sio2hub mx4sio_bd mmceman mxata mxswap

# the last MiB of main memory (maxsdk's <mx/cpu.h>: MX_KERNEL_LO): the code in
# its first half, the data in the second, the VM's tables in its last 64 KiB
KERNEL_LDFLAGS = --defsym=__mx_text=0x1F00000 --defsym=__mx_data=0x1F80000 --defsym=__mx_top=0x2000000 \
                 --defsym=__mx_tables=0x10000 --defsym=__mx_stack_size=0x4000

OBJS = $(SRCS:%.c=$(OUT)/obj/%.o) $(OUT)/obj/hook.o $(OUT)/obj/kirq_s.o $(OUT)/obj/ksched_s.o \
       $(OUT)/obj/kvu0.o $(OUT)/obj/kreplace_s.o $(OUT)/obj/ksys_s.o $(OUT)/obj/kvec_s.o $(OUT)/obj/kperf_s.o

all: $(OUT)/MXKERNEL.ELF $(OUT)/iop/mxroot.irx modules
modules: $(MODULES:%=$(OUT)/MXOS/%.irx) $(OUT)/MXOS/ps2link.irx $(OUT)/MXOS/chime.irx
emu:
	$(MAKE) EMU=1 OUT=$(OUT)-emu $(OUT)-emu/mxkernel.elf
# make bundle: the kernel with its IOP modules in its ELF (a release on a USB
# stick, started by a loader: no memory card), $(OUT)-bundle/MXKERNEL.ELF. The
# modules are a segment of their own at BUNDLE_AT, below the kernel, read
# from there once at the boot (ee/main.c, MXOS_BUNDLE)
bundle:
	$(MAKE) BUNDLE=1 OUT=$(OUT)-bundle $(OUT)-bundle/MXKERNEL.ELF
BUNDLE_AT = 0x01400000
# in the order the kernel loads them (ee/main.c's module_names)
BUNDLE_MODULES = chime poweroff mxdev9 mxeth mxnet mxfast ioptrap ps2link sio2man mxmc mcserv padman \
                 libsd mxsnd mxio mxsock usbd mxpad bdm bdmfs_fatfs mxumass sio2hub mx4sio_bd mmceman mxata mxswap
ifdef BUNDLE
CFLAGS += -DMXOS_BUNDLE
OBJS_BUNDLE = $(OUT)/obj/bundle.o
$(OUT)/bundle.S: Makefile $(BUNDLE_MODULES:%=$(OUT)/MXOS/%.irx)
	@mkdir -p $(dir $@)
	{ echo '/* made by the Makefile (make bundle): the IOP modules */'; \
	  echo '.section .bundle, "a"'; \
	  for m in $(BUNDLE_MODULES); do \
	    echo ".balign 64"; echo "m_$$m:"; echo ".incbin \"$(OUT)/MXOS/$$m.irx\""; echo "e_$$m:"; \
	  done; \
	  echo '.section .rodata.bundle, "a"'; echo '.balign 4'; echo '.globl mx_bundle'; echo 'mx_bundle:'; \
	  for m in $(BUNDLE_MODULES); do echo ".word n_$$m, m_$$m, e_$$m - m_$$m"; done; \
	  echo '.word 0, 0, 0'; \
	  for m in $(BUNDLE_MODULES); do echo "n_$$m: .asciz \"$$m\""; done; } > $@
$(OUT)/obj/bundle.o: $(OUT)/bundle.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
# resident.ld with a third segment, the modules', at BUNDLE_AT
$(OUT)/bundle.ld: ee/resident.ld Makefile
	@mkdir -p $(dir $@)
	sed -e 's|^  spr : ORIGIN = 0x70000000, LENGTH = 16K$$|&\n  bundle : ORIGIN = $(BUNDLE_AT), LENGTH = 0x00800000|' \
	    -e 's|^  data PT_LOAD;$$|&\n  bundle PT_LOAD;|' \
	    -e 's|^  /DISCARD/ :|  .bundle : { KEEP(*(.bundle)) } >bundle :bundle\n&|' $< > $@
	grep -q '^  bundle PT_LOAD;' $@ && grep -q '^  .bundle :' $@ && grep -q '^  bundle : ORIGIN' $@
endif

$(OUT)/obj/%.o: ee/%.c ee/mxlink.h $(MX_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/hook.o: ee/hook.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/kreplace_s.o: ee/kreplace.S ee/kreplace.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/ksys_s.o: ee/ksys.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/kperf_s.o: ee/kperf.S ee/kperf.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/kvec_s.o: ee/kvec.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/obj/kirq_s.o: ee/kirq.S ee/ksched.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# VU0's registers of a process (kproc.c)
$(OUT)/obj/kvu0.o: ee/kvu0.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -mvu0 -c $< -o $@

$(OUT)/obj/ksched_s.o: ee/ksched.S ee/ksched.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/MXOS/%.irx: $(PS2MAX_IRX)/%.irx
	@mkdir -p $(dir $@)
	cp $< $@

# maxsdk's network drivers, stack and fast path, its file and socket
# services, its sound, its USB mass storage driver in place of ps2sdk's, its HDD
# driver and the SIO2's (sio2hub, MX4SIO, MMCE): all built by one make of maxsdk's iop/ (one per module would run
# in parallel with -j and build the same files at once), into maxsdk's own
# build dir whatever OUT is
MAXSDK_IRX = $(PS2MAX)/build/libs/maxsdk/iop
$(OUT)/MXOS/mxdev9.irx $(OUT)/MXOS/mxeth.irx $(OUT)/MXOS/mxnet.irx $(OUT)/MXOS/mxfast.irx \
$(OUT)/MXOS/mxio.irx $(OUT)/MXOS/mxsock.irx $(OUT)/MXOS/mxumass.irx $(OUT)/MXOS/mxata.irx \
$(OUT)/MXOS/mxpad.irx $(OUT)/MXOS/mxsnd.irx $(OUT)/MXOS/mxmc.irx $(OUT)/MXOS/mxswap.irx \
$(OUT)/MXOS/sio2hub.irx $(OUT)/MXOS/mx4sio_bd.irx $(OUT)/MXOS/mmceman.irx: maxsdk-iop
	@mkdir -p $(dir $@)
	cp $(MAXSDK_IRX)/$(notdir $@) $@
maxsdk-iop:
	$(MAKE) -C $(PS2MAX)/libs/maxsdk/iop EXTRA_CFLAGS= OUT=$(MAXSDK_IRX)
.PHONY: maxsdk-iop

$(OUT)/MXOS/ps2link.irx: $(PS2LINK_IRX)
	@mkdir -p $(dir $@)
	cp $< $@

$(OUT)/MXOS/chime.irx: $(CHIME_IRX)
	@mkdir -p $(dir $@)
	cp $< $@

$(PS2LINK_IRX): mxlink-iop
mxlink-iop:
	$(MAKE) -C $(MXLINK) OUT=$(OUT)/mxlink
.PHONY: mxlink-iop

# the host link's app, the service the kernel starts at the boot
# (SERVICES.CFG: kernel version 20; a path in the kernel's directory since
# 68); the shell in the system folder, PS2MAX/mxshell, as the store installs
# it (the setting shell.path, MXSHELL/MXSHELL.ELF there: kernel version 47),
# not on the card
shell: mxlink-iop
	$(MAKE) -C $(MXSHELL) OUT=$(OUT)/mxshell $(OUT)/mxshell/PS2MAX/mxshell/MXSHELL.ELF
	@mkdir -p $(OUT)/MXOS $(OUT)/PS2MAX/mxshell
	cp $(OUT)/mxshell/PS2MAX/mxshell/* $(OUT)/PS2MAX/mxshell/
	rm -f $(OUT)/MXOS/MXSHELL.ELF
	cp $(OUT)/mxlink/mxlink.elf $(OUT)/MXOS/MXLINK.ELF
	cp icon/icon.sys icon/MXOS.ICN $(OUT)/MXOS/
	printf 'MXLINK.ELF\n' > $(OUT)/MXOS/SERVICES.CFG
	printf 'mxshell/MXSHELL.ELF\n' > $(OUT)/MXOS/SHELL.CFG

# INIT.ELF, the boot script's program (init/; kernel version 46): beside the
# kernel in its directory, with an RC.SH there
init:
	$(MAKE) -C init OUT=$(OUT)/init
.PHONY: init

mxos-fill: $(OUT)/mxos-fill.elf
$(OUT)/mxos-fill.elf: tools/mxos-fill.c $(MX_LIB) $(MX_CRT0)
	@mkdir -p $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $(OUT)/obj/mxos-fill.o
	$(call link,$@,$(MX_CRT0) $(OUT)/obj/mxos-fill.o $(MX_LIB))

# the kernel: maxsdk with the VM
KERNEL_LIB = $(MAXSDK_OUT)/libmxkern.a
$(KERNEL_LIB): $(MX_LIB)
KERNEL_LD = $(if $(BUNDLE),$(OUT)/bundle.ld,ee/resident.ld)
$(OUT)/mxkernel.elf: MX_LD = $(KERNEL_LD)
$(OUT)/mxkernel.elf: $(OBJS) $(OBJS_BUNDLE) $(KERNEL_LIB) $(MX_CRT0) $(KERNEL_LD)
	$(call link,$@,$(KERNEL_LDFLAGS) $(MX_CRT0) $(OBJS) $(OBJS_BUNDLE) $(KERNEL_LIB))
	tools/wait-stack-check.sh $(LLVM) $@ || { rm -f $@; exit 1; }

# the name ps2link has on the PS2's storage
$(OUT)/MXKERNEL.ELF: $(OUT)/mxkernel.elf
	$(LLVM)/llvm-strip -o $@ $<

# ---- the kernel's IOP modules (iop/: the chime, mxroot), with LLVM ----------------------

# maxsdk's IOP toolchain (libs/maxsdk/iop/iop.mk): clang for mipsel-none-irx,
# which links with ld.lld --irx into the IRX, the import tables from the ILB
# files of maxsdk's and ps2sdk's IOP libraries
PS2MAX_LLVM_BIN ?= $(LLVM)
include $(PS2MAX)/libs/maxsdk/iop/iop.mk
IOP_FLAGS  = $(IOP_CFLAGS) -Os -Werror $(IOP_INCS) -Iiop

$(OUT)/iop/%.o: iop/%.c $(wildcard iop/*.h) $(PS2MAX)/libs/maxsdk/iop/iop.mk
	@mkdir -p $(dir $@)
	$(IOP_CC) $(IOP_FLAGS) -c $< -o $@

$(OUT)/iop/chime.irx: $(OUT)/iop/chime.o
$(OUT)/iop/mxroot.irx: $(OUT)/iop/mxroot.o
$(OUT)/iop/%.irx: $(MAXSDK_ILBS) $(IOP_ILB_RSP)
	$(IOP_CC) -s -o $@ $(filter %.o,$^) $(call iop_link_libs)
# made again when their objects are, not left out as in-between files
.NOTINTERMEDIATE: $(OUT)/iop/chime.irx $(OUT)/iop/mxroot.irx

clean:
	rm -rf $(OUT)

.PHONY: all emu modules mxos-fill shell clean
