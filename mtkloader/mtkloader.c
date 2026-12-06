/*
 * mtkloader: boots XNU on the Infinix Hot 20 (X6826B, MT6768) from boot_a, and brings Android
 * back afterwards with XNU's log in pstore.
 *
 * The boot image's kernel (tools/chainboot.py) is this program, then Android's own kernel Image
 * at CHAIN_OFFSET, then the XNU payload ("XNUP": kernel, ramdisk). Each boot, by the marker:
 *
 *   none     RUN: load XNU, give it LK's framebuffer, arm the watchdog, start it.
 *   RUNNING  XNU was cut short by the watchdog: copy its log from DRAM into ramoops, start
 *            Android.
 *   DONE     XNU came back to us (panic, early exception, orderly end) and its log was saved
 *            then: start Android.
 *
 * The log ends up in /sys/fs/pstore/console-ramoops-0 under Android. See mtkdbg.h for the
 * screen and ramoops output.
 *
 * Display: the panel is video mode and keeps scanning OVL0 layer 0 (LK's framebuffer,
 * 0x787b0000, pitch 2944 = 736 pixels). LK enables per-pixel alpha on that layer, and XNU's
 * console writes 0x00rrggbb pixels: fully transparent. So per-pixel alpha is switched off, and
 * XNU's color table gets alpha 0xff besides.
 */
#include <stdint.h>
#include <stddef.h>
#include "mtkdbg.h"
#include "board.h"
#include "msdc.h"
#include "mtkspi.h"
#include "tcm.h"

/*
 * The identity header (target-type, product-name, the panel's class) is generated from the device
 * tree of YOUR IPSW by xnuloader/mkidentity.sh, and is never kept in git. mtkloader/build.sh
 * makes an empty placeholder when it is absent so the loader itself still builds; such a loader
 * says nothing about the device to XNU and is a test build, not a bootable one.
 */
#if defined(__has_include)
# if __has_include("../xnuloader/identity.h")
#  include "../xnuloader/identity.h"
# elif __has_include("identity.h")
#  include "identity.h"
# else
#  error "no identity.h: run xnuloader/mkidentity.sh with your own IPSW, or mtkloader/build.sh for a placeholder"
# endif
#else
# include "../xnuloader/identity.h"
#endif

/*
 * XNU's view of memory: one contiguous range that nothing else (LK, Android, TEE, ATF, the
 * framebuffer) uses; 0xc0000000-0xfe000000 is free DRAM on this board. DRAM itself begins at
 * DRAM_BASE (0x40000000, board.h); the loader is entered at 0x40080000, so XNU cannot have the
 * bottom of it. The device tree's "dram-base" is this window, not the physical DRAM base -- the
 * common XNU tree names it that way.
 */
#define XNU_PHYS_BASE       0xc0000000ULL
#define XNU_MEM_SIZE        0xfe000000ULL       /* up to dramc-rk1 at 0x1bffff000; room for the system image */
/* Where the system image is put, clear of the kernel, as xnuloader does it (RESIDENT_RD_OFFSET). */
#define SYSTEM_PA           (XNU_PHYS_BASE + 0x08000000ULL)
#define SYSTEM_PART         "xnusys"
/* 0: all of it. Smaller is for trying the path out: packfs will not mount a half image. */
#ifndef SYSTEM_MAX_MB
#define SYSTEM_MAX_MB       0
#endif
/* boot_args.virtBase, as xnuloader/loader.c has it: the kernel's text is 48 MB above it. */
#define KERNEL_VIRT_BASE    0xfffffff004000000ULL
#define XNU_SLIDE           (XNU_PHYS_BASE - KERNEL_VIRT_BASE)
#define PAGE_SIZE_MAX       0x4000ULL

/* Seconds XNU may run before the watchdog resets into Android; 0: run until reset by hand. */
#ifndef XNU_WDT_SECONDS
#define XNU_WDT_SECONDS     0
#endif
/* Seconds after which the second core takes a snapshot of XNU and resets; 0: no watcher. */
#ifndef XNU_WATCH_SECONDS
#define XNU_WATCH_SECONDS   0
#endif
/*
 * How many processors the device tree offers the kernel. It takes them from the head of
 * core_order below, so what is left of that list is nobody's but ours -- the watcher takes the
 * next one. Leaving all eight in the tree and trusting "cpus=N" to stop the kernel sooner is a
 * guess about its parsing; this is not. XNU_EXTRA_ARGS should carry the same number as "cpus=".
 *
 * A watcher on a core the kernel wants is worse than none: PSCI CPU_ON answers "already on", the
 * kernel counts a processor that never checks in, and every rendezvous between cores waits for
 * it -- which is how a 15 minute run stayed on the Apple logo.
 */
#ifndef XNU_CORES
#define XNU_CORES           BOARD_XNU_CORES
#endif
_Static_assert(XNU_CORES >= 1 && XNU_CORES <= 7, "one core at least, and one left for the watcher");

/*
 * The processors in the order the kernel is offered them: the one this code runs on first (LK
 * leaves us on core 0), then the two Cortex-A75s, which are about twice the Cortex-A55s, then
 * the rest of the A55s. So "cpus=3" already gives iOS both fast cores.
 */
static const uint8_t core_order[8] = { 0, 7, 6, 1, 2, 3, 4, 5 };
#define WATCH_CORE          core_order[XNU_CORES]
/* Checkpoint for XNU to return at (osfmk/arm/arm_init.c LOADER_CHECKPOINT), 0 = none. */
#ifndef XNU_CHECKPOINT
#define XNU_CHECKPOINT      0
#endif
/* loader_return_after: XNU comes back by itself after that long, with its log (loader_return.c) */
#ifndef XNU_RETURN_AFTER
#define XNU_RETURN_AFTER    "0"
#endif
/* 1: always start XNU (tools/xnu-cycle.sh); 0: Android unless asked once (tools/boot-xnu.sh). */
/* 1: look at the touch screen's SPI and report, then go back to Android (no XNU). */
#ifndef TOUCH_PROBE
#define TOUCH_PROBE         0
#endif
#if TOUCH_PROBE
#include "ft8057fw.h"           /* only the probe downloads it; the release loader leaves it out */
#endif
/*
 * 1: use the touch firmware Android left running instead of resetting the chip and downloading
 * it again. The FT8057M keeps its application in SRAM, and a reboot that does not cut the touch
 * rail leaves it there -- the normal way into XNU here is a warm reboot from Android.
 */
#ifndef TOUCH_NO_RESET
#define TOUCH_NO_RESET      0
#endif
/*
 * (There is no #error here for the FT8057M: the probe has two halves now -- the TD4160's TCM
 * ladder for a board whose chip needs firmware, and the FT8057M's register reads for one whose
 * chip runs from flash. Which one runs is TOUCH_NEEDS_FIRMWARE's, and mtkloader.c picks.)
 */
/* 1: wake the GPU and ask it what it is, if Android asked for it (tools/gpu-probe.sh); then Android. */
#ifndef GPU_PROBE
#define GPU_PROBE           0
#endif
/* 1: read the camera's pins, rails and I2C controller and report, if Android asked for it (tools/cam-probe.sh); then Android. */
#ifndef CAM_PROBE
#define CAM_PROBE           0
#endif
/* 1: read the eMMC and report, then go back to Android (no XNU). */
#ifndef MSDC_TEST
#define MSDC_TEST           0
#endif
/*
 * 1: just before XNU, print what state LK left the eMMC controller in and make the same
 * one-block read the kernel's driver is about to make. Diagnostics for lake, whose first read
 * came back "command" 0x200 (no answer from the card).
 */
#ifndef EMMC_PROBE
#define EMMC_PROBE          0
#endif
/*
 * 1: with EMMC_PROBE, read the card and go straight back to Android instead of starting XNU.
 * The probe is the fast half of the work on the eMMC's width and clock: a run that only reads the
 * card and takes the log back is about a minute, where a run that boots iOS is ten (at one line,
 * 25 MHz, the system image alone takes minutes to read).
 */
#ifndef EMMC_PROBE_ONLY
#define EMMC_PROBE_ONLY     0
#endif
/* 1: check at EL1 that the timer interrupts arrive at all (diagnostics, leaves GIC state). */
#ifndef TIMER_PROBE
#define TIMER_PROBE         0
#endif
#ifndef MENU_DEFAULT_XNU
#define MENU_DEFAULT_XNU    0
#endif
/*
 * 1: log the stages and hand over to Android without bringing anything else up (no touch reset,
 * no payload parse, no marker). It is the first step after LK: if Android returns, the log in
 * /sys/fs/pstore/console-ramoops-0 says whether the chain itself works, and every later step is
 * added back with its own line.
 */
#ifndef EARLY_LOG_ONLY
#define EARLY_LOG_ONLY      0
#endif
/* how long the early-log build leaves its last line on the screen before the handover */
#ifndef EARLY_LOG_PAUSE_MS
#define EARLY_LOG_PAUSE_MS  8000
#endif
/*
 * 1: the kernel's text console on the screen (-v). It is a slow way to run -- scrolling reads
 * the whole framebuffer back -- and iOS cannot draw while it is on, so a real boot goes without
 * it and the log comes back through the loader instead (v_display = 1 says "graphics mode").
 */
#ifndef XNU_VERBOSE
#define XNU_VERBOSE         0
#endif
/* More for the kernel's command line: cores, the clock (epoch=), whatever a run wants to try. */
/* The serial number iOS is told (the device tree's serial-number): a placeholder, not any real device's. */
#ifndef XNU_SERIAL
#define XNU_SERIAL          "HAKIOS0000000000"
#endif
#ifndef XNU_EXTRA_ARGS
#define XNU_EXTRA_ARGS      BOARD_XNU_EXTRA_ARGS
#endif
/*
 * 1: the system image stays on the eMMC and the kernel reads it as it needs it (emmc_root=1,
 * bsd/dev/redwood_emmc.c), the default; 0: it is read into DRAM here as md0 -- 2.4 GB of the kernel's 4 GB,
 * wired from the start, and three and a half minutes of every boot (run 320).
 */
#ifndef XNU_ROOT_EMMC
#define XNU_ROOT_EMMC       1
#endif
#if XNU_ROOT_EMMC
#define XNU_ROOT_ARG        "rd=md0 emmc_root=1"     /* (rd=md0 for libignition's "ramdisk" boot) */
#else
#define XNU_ROOT_ARG        "rd=md0"
#endif
#if XNU_VERBOSE
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 " XNU_ROOT_ARG " -v " XNU_EXTRA_ARGS " loader_return_after=" XNU_RETURN_AFTER
#else
#define XNU_BOOT_ARGS       "debug=0x8 serial=3 " XNU_ROOT_ARG " " XNU_EXTRA_ARGS " loader_return_after=" XNU_RETURN_AFTER
#endif

#define CHAIN_OFFSET        0x40000u
#define KERNEL_PA           0x40080000ULL
#define CHAIN_STUB_PA       0x4a000000ULL

/* MT6768's DRAM base and the loader's own address, checked rather than assumed. */
_Static_assert(DRAM_BASE == 0x40000000ULL, "MT6768 DRAM base is 0x40000000");
_Static_assert(KERNEL_PA > DRAM_BASE && KERNEL_PA < XNU_PHYS_BASE,
    "the loader runs above DRAM's base and below XNU's window");
_Static_assert(XNU_PHYS_BASE + XNU_MEM_SIZE <= 0x200000000ULL,
    "XNU's window stays inside the 8 GB the MT6768 can address");

/*
 * Run state, kept in DRAM across the watchdog reset (three copies: a bit may flip).
 *
 * The X6826B has a free page at 0x80000000. On lake that address is not known to be free: LK
 * has loaded Android's Image and its ramdisk before this program runs, and nothing says where
 * its own buffers end. So the marker goes into the last 4 KB of ramoops' dump area, just below
 * the console. The kernel reads that record as a crash dump, finds no "====" header and zaps
 * it; the three copies stay inside the one page either way.
 */
#if defined(BOARD_LAKE)
#define MARKER_PA           (RAMOOPS_CONSOLE - 0x1000ULL)
#else
#define MARKER_PA           0x80000000ULL
#endif
#define MARK_RUNNING        0x4e52584eu /* "NXRN" */
#define MARK_DONE           0x4e44584eu /* "NXDN" */

#define MH_MAGIC_64         0xfeedfacfu
#define LC_SEGMENT_64       0x19
#define LC_SYMTAB           0x2
#define LC_UNIXTHREAD       0x5
#define LC_MAIN             0x80000028
#define PAYLOAD_MAGIC       0x50554e58u /* "XNUP" */

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

#define BOOT_LINE_LENGTH 608

/* pexpert/pexpert/arm64/boot.h: virtBase comes first (start.s reads BA_VIRT_BASE, BA_PHYS_BASE). */
struct boot_args {
	uint16_t revision;
	uint16_t version;
	uint64_t virtBase;
	uint64_t physBase;
	uint64_t memSize;
	uint64_t topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags;
	uint64_t memSizeActual;
};

_Static_assert(__builtin_offsetof(struct boot_args, virtBase) == 8, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, physBase) == 16, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, video) == 40, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, deviceTreeP) == 96, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, commandLine) == 108, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, bootFlags) == 720, "boot_args");

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct load_command {
	uint32_t cmd, cmdsize;
};

struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};

struct symtab_command {
	uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize;
};

struct nlist_64 {
	uint32_t n_strx;
	uint8_t n_type, n_sect;
	uint16_t n_desc;
	uint64_t n_value;
};

struct payload_header {
	uint32_t magic;
	uint32_t size;
};

struct payload_entry {
	char name[16];
	uint32_t size;
	uint32_t reserved;
};

struct payload_info {
	const uint8_t *kernel;
	uint32_t kernel_size;
	const uint8_t *ramdisk;
	uint32_t ramdisk_size;
};

/* The XNU symbols the loader works with (kernel virtual addresses, 0 if absent). */
struct xnu_syms {
	uint64_t stub_slot, vc_colors, log, log_len, log_ring_at, log_wrapped, panic_str, panic_args, iso_font,
	    msgbufp, cpu_ttep, live, uart_tx_ready, uart_tx_data, uart_rx_ready, uart_putc, uart_putc_options, log_putc,
	    nprocs, tasks_count, initproc, gic_cpu_init,
	    gic_unhandled_count, gic_last_unhandled, gic_active_iar, host_keep, host_keep_len, host_keep_dropped,
	    hk_keep, hk_keep_len, hk_keep_dropped;
};

static struct xnu_syms xsyms; /* of the kernel that was started; kept for when it comes back */
static const uint8_t *xkernel;  /* its Mach-O file, for symbols */
/* XNU's x29, x30, TCR_EL1 and TTBR1_EL1 when it came back (start.S) */
uint64_t xnu_fp[4];
static volatile uint64_t xnu_back __attribute__((aligned(64))); /* set by xnu_returned() */

struct dt_writer {
	uint8_t *base, *cur;
	uint32_t *counts[16];
	int depth;
};

/* defined with the watcher, used by chain_android() first: the early log must be in DRAM before
 * the handover, not in a cache line waiting for someone to write it back */
static void plog_flush(void);

/* set when save_host_keep() has put the kernel's own lines into pmsg: the loader's log must not
 * overwrite them afterwards */
static int pmsg_has_host_keep;

extern char _start[];
extern char chain_stub[], chain_stub_end[];
extern char xnu_return_stub[];
extern void jump_to_kernel(uint64_t entry_pa, uint64_t boot_args_pa);
extern void psci_system_reset(void);
extern int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry, uint64_t context);
extern void watcher_entry(void);
extern void mmu_on(uint64_t l1_table);
extern void dcache_clean_range(uint64_t va, uint64_t len);
extern uint64_t irq_wait(uint64_t until_ticks);

/* set by the IRQ handler in start.S */
uint64_t irq_count, irq_intid;

static uint64_t lk_dtb;

/* ---- small libc (device memory: plain loops, word copies when aligned) ---- */

void *memset(void *dst, int c, size_t n)
{
	uint8_t *d = dst;
	if (c == 0 && !((uintptr_t)d & 7)) {
		for (; n >= 8; n -= 8, d += 8) {
			*(volatile uint64_t *)d = 0;
		}
	}
	while (n--) {
		*(volatile uint8_t *)d++ = (uint8_t)c;
	}
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;
	if (!(((uintptr_t)d | (uintptr_t)s) & 7)) {
		for (; n >= 8; n -= 8, d += 8, s += 8) {
			*(volatile uint64_t *)d = *(const volatile uint64_t *)s;
		}
	}
	while (n--) {
		*(volatile uint8_t *)d++ = *(const volatile uint8_t *)s++;
	}
	return dst;
}

size_t strlen(const char *s)
{
	size_t len = 0;
	while (*s++) {
		len++;
	}
	return len;
}

/* 0 when the first n bytes are the same; device memory, so byte by byte. */
static int memcmp_n(const volatile void *a, const void *b, size_t n)
{
	const volatile uint8_t *x = a;
	const uint8_t *y = b;

	for (size_t i = 0; i < n; i++) {
		if (x[i] != y[i]) {
			return 1;
		}
	}
	return 0;
}

int strcmp(const char *s1, const char *s2)
{
	while (*s1 && *s1 == *s2) {
		s1++;
		s2++;
	}
	return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

/* ---- output: screen + ramoops + UART ---- */

#define MT6768_UART_BASE 0x11002000ULL

static void uart_putc(char c)
{
	uint32_t timeout = 20000;
	while (!(rd32(MT6768_UART_BASE + 0x14) & 0x20) && --timeout) {
	}
	wr32(MT6768_UART_BASE, (uint8_t)c);
}

static void out_putc(char c)
{
	if (c == '\n') {
		uart_putc('\r');
	}
	uart_putc(c);
	dbg_putc(c);
}

static void out(const char *s)
{
	while (*s) {
		out_putc(*s++);
	}
}

static void out_hex(uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	int i = 60;
	out("0x");
	while (i > 0 && !((v >> i) & 0xf)) {
		i -= 4;
	}
	for (; i >= 0; i -= 4) {
		out_putc(hex[(v >> i) & 0xf]);
	}
}

static void out_dec(uint64_t v)
{
	char buf[21];
	int n = 0;
	do {
		buf[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n) {
		out_putc(buf[--n]);
	}
}

#include "mtkconnsys.h"         /* Wi-Fi step 1: Android's device tree on CONNSYS, printed (uses out()) */

/* ---- run state ---- */

static void marker_set(uint32_t v)
{
	for (int i = 0; i < 3; i++) {
		wr32(MARKER_PA + 64 * i, v);
	}
}

static uint32_t marker_get(void)
{
	uint32_t a = rd32(MARKER_PA), b = rd32(MARKER_PA + 64), c = rd32(MARKER_PA + 128);
	return (a == b || a == c) ? a : (b == c ? b : 0);
}

/* ---- the display ---- */

static uint64_t fb_base;
static uint32_t fb_pitch;

/* LK's layer as OVL0 scans it. The X6826B's LK framebuffer address is a fallback there; on lake
 * a guess is worse than no screen at all (see below), so only the register is believed. */
static void display_find(void)
{
	uint32_t addr = rd32(OVL0_BASE + OVL_L0_ADDR);
	uint32_t pitch = rd32(OVL0_BASE + OVL_L0_PITCH) & 0xffff;
	int looks_like_a_buffer = (addr & 3) == 0 && pitch >= PANEL_W * 4 && pitch <= 4096;

	fb_base = LK_FB_BASE;
	fb_pitch = LK_FB_PITCH;
	if (looks_like_a_buffer && addr >= LK_FB_BASE && addr < LK_FB_BASE + LK_FB_SIZE) {
		fb_base = addr;
		fb_pitch = pitch;
	}
#if defined(BOARD_LAKE)
	/*
	 * LK_FB_BASE is the X6826B's buffer. lake's LK puts the panel's buffer wherever its own
	 * memory layout says, and if that is not 0x787b0000 the fallback above writes text over
	 * whatever really sits there — LK's ramdisk being the one that ends a boot in a loop with
	 * the logo on screen. So on lake the OVL0 address is the only one used, and when it does
	 * not look like a framebuffer this build draws nothing and says so in ramoops.
	 */
	fb_base = 0;
	fb_pitch = 0;
	if (looks_like_a_buffer && addr >= DRAM_BASE) {
		fb_base = addr;
		fb_pitch = pitch;
	}
#endif
	out("display: OVL0 L0 addr ");
	out_hex(addr);
	out(", pitch ");
	out_hex(pitch);
	out(", drawing at ");
	out_hex(fb_base);
	out(fb_base ? "\n" : " (none: the address is not a framebuffer)\n");
}

/* Opaque pixels only from here on: XNU's console writes alpha 0. */
static void display_alpha_off(void)
{
	uint32_t con = rd32(OVL0_BASE + OVL_L0_CON);
	wr32(OVL0_BASE + OVL_L0_CON, con & ~(1u << 8));
	out("OVL0 L0_CON ");
	out_hex(con);
	out(" -> ");
	out_hex(rd32(OVL0_BASE + OVL_L0_CON));

	/*
	 * LK composes two layers: layer 0 is the picture, and layer 3 is its own overlay with the
	 * warning it prints on an unlocked phone ("Orange State: your device has been unlocked"),
	 * from a buffer of its own. Nothing of iOS writes to that buffer, so the words stayed on
	 * top of the home screen. Leave the overlay's layers out of what the hardware composes.
	 */
	uint32_t src = rd32(OVL0_BASE + OVL_SRC_CON);
	wr32(OVL0_BASE + OVL_SRC_CON, src & 1u);
	wr32(DISP_MUTEX_EN, 1);
	wr32(DISP_MUTEX_RUN, 1);
	out(", SRC_CON ");
	out_hex(src);
	out(" -> ");
	out_hex(rd32(OVL0_BASE + OVL_SRC_CON));
	out("\n");
}

/* ---- payload and the kernel's symbols ---- */

static const struct payload_header *payload_find(void)
{
	const volatile uint64_t *hdr = (const volatile uint64_t *)_start;
	uint64_t off = hdr[6]; /* res3 */
	const struct payload_header *ph = (const struct payload_header *)((uint64_t)_start + off);

	if (off == 0 || (off & 15) || ph->magic != PAYLOAD_MAGIC) {
		return NULL;
	}
	return ph;
}

static int parse_payload(struct payload_info *pi)
{
	const struct payload_header *ph = payload_find();

	memset(pi, 0, sizeof(*pi));
	if (!ph) {
		return 0;
	}
	const uint8_t *p = (const uint8_t *)(ph + 1), *pend = p + ph->size;
	while (p + sizeof(struct payload_entry) <= pend) {
		const struct payload_entry *e = (const struct payload_entry *)p;
		if (e->name[0] == 0) {
			break;
		}
		if (strcmp(e->name, "kernel") == 0) {
			pi->kernel = p + sizeof(*e);
			pi->kernel_size = e->size;
		} else if (strcmp(e->name, "ramdisk") == 0) {
			pi->ramdisk = p + sizeof(*e);
			pi->ramdisk_size = e->size;
		}
		p += sizeof(*e) + ((e->size + 15) & ~15u);
	}
	return pi->kernel != NULL && ((const struct mach_header_64 *)pi->kernel)->magic == MH_MAGIC_64;
}

static void find_syms(const uint8_t *kernel, struct xnu_syms *s)
{
	/* in the order of struct xnu_syms: the loop below fills it field by field */
	static const char *const names[] = {
		"_loader_stub_slot", "_vc_colors", "_loader_log", "_loader_log_len", "_loader_log_ring_at",
		"_loader_log_wrapped", "_debugger_panic_str", "_debugger_panic_args", "_iso_font",
		"_msgbufp", "_cpu_ttep", "_loader_live",
		"_vmapple_uart_transmit_ready", "_vmapple_uart_transmit_data",
		"_vmapple_uart_receive_ready", "_uart_putc", "_uart_putc_options", "_loader_log_putc",
		"_nprocs", "_tasks_count", "_initproc", "_gic_v3_irq_cpu_init",
		"_gic_unhandled_count", "_gic_last_unhandled", "_gic_active_iar",
		"_redwood_host_keep", "_redwood_host_keep_len", "_redwood_host_keep_dropped",
		/* (the same in a kernel of the common tree, hakios-xnu-kernel's mtk/mt6768/drivers/gpu/hakios.mali.c) */
		"_hakios_host_keep", "_hakios_host_keep_len", "_hakios_host_keep_dropped",
	};
	_Static_assert(sizeof(struct xnu_syms) == sizeof(names), "every field needs its name, in order");
	uint64_t *slots = (uint64_t *)s;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	const struct symtab_command *st = NULL;

	memset(s, 0, sizeof(*s));
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB) {
			st = (const void *)lc;
		}
	}
	if (!st) {
		return;
	}
	const struct nlist_64 *sym = (const struct nlist_64 *)(kernel + st->symoff);
	const char *strs = (const char *)(kernel + st->stroff);
	for (uint32_t i = 0; i < st->nsyms; i++) {
		const char *n = strs + sym[i].n_strx;
		if (n[0] != '_' || (n[1] != 'l' && n[1] != 'v' && n[1] != 'd' && n[1] != 'i' && n[1] != 'm' && n[1] != 'c' && n[1] != 'g' && n[1] != 'n' && n[1] != 't' && n[1] != 'r' && n[1] != 'h')) {
			continue;
		}
		for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
			if (!slots[k] && strcmp(n, names[k]) == 0) {
				slots[k] = sym[i].n_value;
			}
		}
	}
}

static uint64_t kva_to_pa(uint64_t va)
{
	return va + XNU_SLIDE;
}


/* ---- the system image, on the flash ---- */

/*
 * userland/system.packfs is the root XNU mounts (md0), 2.8 GB of it: too large for a boot image,
 * so it lives in its own partition (tools/gpt-carve.py made "xnusys" out of the end of userdata)
 * and is read into DRAM here. The payload's small root.packfs stays the second disk (md1).
 */
static uint8_t gpt_entries[128 * 128] __attribute__((aligned(16)));
static uint8_t sector_buf[512] __attribute__((aligned(16)));

/* The partition's first block and length, by the name in the GPT. */
static int gpt_find(const char *name, uint64_t *lba, uint64_t *blocks)
{
	if (!msdc_read(1, 1, sector_buf)) {
		return 0;
	}
	if (memcmp_n(sector_buf, "EFI PART", 8)) {
		return 0;
	}
	uint64_t ent_lba = *(volatile uint64_t *)(sector_buf + 72);
	uint32_t count = *(volatile uint32_t *)(sector_buf + 80);
	uint32_t size = *(volatile uint32_t *)(sector_buf + 84);

	if (count > 128 || size != 128) {
		return 0;
	}
	if (!msdc_read(ent_lba, count * size / 512, gpt_entries)) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = gpt_entries + i * size;
		int same = 1;

		for (int k = 0; same && name[k - (k ? 0 : 0)] != 0; k++) {
			same = e[56 + 2 * k] == (uint8_t)name[k] && e[57 + 2 * k] == 0;
		}
		if (same && e[56 + 2 * (int)strlen(name)] == 0) {
			uint64_t first = *(const volatile uint64_t *)(e + 32);
			uint64_t last = *(const volatile uint64_t *)(e + 40);
			if (first == 0 || last < first) {
				return 0;
			}
			*lba = first;
			*blocks = last - first + 1;
			return 1;
		}
	}
	return 0;
}

/* Reads the image into SYSTEM_PA; returns its length, 0 if there is none to read. */
static uint64_t load_system_image(void)
{
	uint64_t lba, blocks, size = 0, done = 0, t0 = dbg_ticks(), f = dbg_freq();

	if (!gpt_find(SYSTEM_PART, &lba, &blocks)) {
		out("no " SYSTEM_PART " partition on the flash (or the GPT could not be read)\n");
		return 0;
	}
	out(SYSTEM_PART " at block ");
	out_hex(lba);
	out(", ");
	out_dec(blocks / 2048);
	out(" MB\n");

	/*
	 * APFS: a container's superblock is at its first block -- "NXSB" at offset 32, then the
	 * block size and how many blocks it has. An image may hold several containers back to
	 * back (the cryptexes come that way), so follow them until one does not begin with NXSB.
	 */
	for (uint64_t at = 0;;) {
		if (!msdc_read(lba + at / 512, 1, sector_buf)) {
			out("cannot read it: ");
			out(msdc_last.what);
			out("\n");
			return 0;
		}
		if (*(volatile uint32_t *)(sector_buf + 32) != 0x4253584eu) { /* "NXSB" */
			break;
		}
		uint32_t bs = *(volatile uint32_t *)(sector_buf + 36);
		uint64_t count = *(volatile uint64_t *)(sector_buf + 40);

		if (bs < 512 || bs > 65536 || count == 0 || count > blocks) {
			out("the APFS container at ");
			out_dec(at / 1024 / 1024);
			out(" MB says ");
			out_dec(count);
			out(" blocks of ");
			out_dec(bs);
			out(": that cannot be\n");
			return 0;
		}
		at += count * bs;
		size = at;
		if (at >= blocks * 512) {
			break;
		}
	}
	if (size == 0) {
		out("no APFS container there (write userland/system.apfs to it)\n");
		return 0;
	}
	out("APFS: ");
	out_dec(size / 1024 / 1024);
	out(" MB\n");
	if (SYSTEM_MAX_MB && size > (uint64_t)SYSTEM_MAX_MB * 1024 * 1024) {
		size = (uint64_t)SYSTEM_MAX_MB * 1024 * 1024;
		out("(only the first ");
		out_dec(SYSTEM_MAX_MB);
		out(" MB of it, as built)\n");
	}

	out("reading ");
	out_dec(size / 1024 / 1024);
	out(" MB into ");
	out_hex(SYSTEM_PA);
	out(": ");
	uint32_t last_shown = 0;
	while (done < size) {
		uint64_t left = (size - done + 511) / 512;
		uint32_t n = left > 4096 ? 4096 : (uint32_t)left;   /* 2 MB at a time */

		if (!msdc_read(lba + done / 512, n, (void *)(SYSTEM_PA + done))) {
			out("\nfailed at ");
			out_dec(done / 1024 / 1024);
			out(" MB: ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
			out("\n");
			return 0;
		}
		done += (uint64_t)n * 512;
		uint32_t pct = (uint32_t)(done * 100 / size);
		if (pct >= last_shown + 10) {
			last_shown = pct - pct % 10;
			out_dec(last_shown);
			out("% ");
		}
	}
	uint64_t ms = (dbg_ticks() - t0) * 1000 / f;
	out("done in ");
	out_dec(ms / 1000);
	out(" s (");
	out_dec(size / 1024 / (ms ? ms : 1) * 1000 / 1024);
	out(" MB/s)\n");
	return size;
}

/* ---- device tree for XNU ---- */

static void dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len)
{
	memset(w->cur, 0, 32);
	memcpy(w->cur, name, strlen(name));
	*(volatile uint32_t *)(w->cur + 32) = len;
	memset(w->cur + 36, 0, (len + 3) & ~3u);
	memcpy(w->cur + 36, data, len);
	w->cur += 36 + ((len + 3) & ~3u);
	w->counts[w->depth - 1][0]++;
}

static void dt_prop_str(struct dt_writer *w, const char *name, const char *value)
{
	dt_prop(w, name, value, (uint32_t)strlen(value) + 1);
}

static void dt_prop_u32(struct dt_writer *w, const char *name, uint32_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_u64(struct dt_writer *w, const char *name, uint64_t value)
{
	dt_prop(w, name, &value, sizeof(value));
}

static void dt_prop_padded(struct dt_writer *w, const char *name, const char *value, uint32_t size)
{
	uint8_t field[64];
	memset(field, 0, sizeof(field));
	memcpy(field, value, strlen(value));
	dt_prop(w, name, field, size);
}

static void dt_begin(struct dt_writer *w, const char *name)
{
	if (w->depth > 0) {
		w->counts[w->depth - 1][1]++;
	}
	w->counts[w->depth++] = (uint32_t *)w->cur;
	memset(w->cur, 0, 8);
	w->cur += 8;
	dt_prop_str(w, "name", name);
}

static void dt_end(struct dt_writer *w)
{
	w->depth--;
}


/* What the iPhone's own device tree says (model, compatible, product ...), from xnuloader. */
static void dt_identity(struct dt_writer *w, const struct identity_prop *props, uint32_t count, const unsigned char *data)
{
	for (uint32_t i = 0; i < count; i++) {
		/* the panel is sRGB, not the iPhone X's P3 (see xnuloader/loader.c) */
		if (strcmp(props[i].name, "artwork-display-gamut") == 0) {
			dt_prop(w, props[i].name, "sRGB", 5);
			continue;
		}
		/*
		 * The screen class iOS lays itself out for. The identity was generated with the panel's
		 * own height here, 1640, which no iPhone has: iOS takes an unknown class for a phone
		 * with a home button, and the Control Centre came up from the bottom edge as on an
		 * iPhone 8. The display driver reports the iPhone X's 1125 x 2436 whatever the panel,
		 * so the class has to be the iPhone X's too.
		 */
		if (strcmp(props[i].name, "artwork-device-subtype") == 0) {
			static const uint32_t subtype = 2436;

			dt_prop(w, props[i].name, &subtype, sizeof(subtype));
			continue;
		}
		dt_prop(w, props[i].name, data + props[i].offset, props[i].length);
	}
}

/* An empty NVRAM image in CHRP format (iokit/Kernel/IONVRAMCHRPHandler.cpp): IOKit needs one. */
#define NVRAM_BANK_SIZE 0x2000u
static uint8_t nvram_image[NVRAM_BANK_SIZE];

static void nvram_chrp_header(uint8_t *h, uint8_t sig, uint32_t bytes, const char *name)
{
	uint16_t blocks = (uint16_t)(bytes / 16), sum;

	memset(h, 0, 16);
	h[0] = sig;
	h[2] = (uint8_t)blocks;
	h[3] = (uint8_t)(blocks >> 8);
	memcpy(h + 4, name, strlen(name));
	sum = h[0];
	for (int i = 2; i < 16; i++) {
		sum += h[i];
	}
	while (sum > 0xff) {
		sum = (sum & 0xff) + (sum >> 8);
	}
	h[1] = (uint8_t)sum;
}

static void build_nvram_image(uint8_t *image)
{
	uint32_t lo = 1, hi = 0, generation = 1;

	memset(image, 0, NVRAM_BANK_SIZE);
	nvram_chrp_header(image, 0x5a, 0x20, "nvram");
	nvram_chrp_header(image + 0x20, 0x70, NVRAM_BANK_SIZE - 0x20, "common");
	memcpy(image + 20, &generation, 4);
	for (uint32_t i = 20; i < NVRAM_BANK_SIZE; i++) {
		lo = (lo + image[i]) % 65521;
		hi = (hi + lo) % 65521;
	}
	uint32_t adler = (hi << 16) | lo;
	memcpy(image + 16, &adler, 4);
}

/* Panic log region (the device tree's "pram"): DRAM outside XNU's window, kept across a reset. */
#define PANIC_LOG_BASE 0x80100000ULL
#define PANIC_LOG_SIZE 0x80000u

/* As xnuloader/loader.c builds it for x6826b, minus what needs UEFI. */
static uint32_t build_device_tree(uint64_t dt_pa, uint64_t rd_pa, uint64_t rd_size,
    uint64_t sys_pa, uint64_t sys_size)
{
	struct dt_writer w = { .base = (uint8_t *)dt_pa, .cur = (uint8_t *)dt_pa, .depth = 0 };
	uint64_t cntfrq = dbg_freq();
	uint8_t seed[64];

	for (unsigned i = 0; i < sizeof(seed); i++) {
		seed[i] = (uint8_t)(dbg_ticks() >> (i & 7)) ^ (uint8_t)(i * 37);
	}

	dt_begin(&w, "device-tree");
	dt_identity(&w, identity_root, sizeof(identity_root) / sizeof(identity_root[0]), identity_root_data);
	dt_prop_str(&w, "platform-name", "t8015");
	dt_prop_padded(&w, "serial-number", XNU_SERIAL, 32);
	dt_prop_padded(&w, "mlb-serial-number", XNU_SERIAL "MLB", 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "chosen");
	dt_prop_str(&w, "darwin-board", "x6826b");
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", XNU_PHYS_BASE);
	dt_prop_u64(&w, "dram-size", XNU_MEM_SIZE);
	dt_prop_u32(&w, "debug-enabled", 1);
	dt_prop_u32(&w, "display-scale", 2);
	dt_prop_u32(&w, "display-rotation", 0);
	dt_prop_str(&w, "psci-method", "smc");
	static const uint8_t wifi_address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x01 };
	static const uint8_t bluetooth_address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x02 };
	static const uint8_t manifest_hash[48] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64 };
	static const uint8_t no_behavior[16];
	dt_prop_u64(&w, "unique-chip-id", 0x000052445730001ULL);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "mac-address-wifi0", wifi_address, sizeof(wifi_address));
	dt_prop(&w, "mac-address-bluetooth0", bluetooth_address, sizeof(bluetooth_address));
	dt_prop(&w, "boot-manifest-hash", manifest_hash, sizeof(manifest_hash));
	dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
	dt_prop_u32(&w, "certificate-production-status", 1);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
	build_nvram_image(nvram_image);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));
	/*
	 * "RAMDisk" becomes /dev/md0, which is the root; "RAMDisk1" becomes /dev/md1. With the big
	 * system image present it is the root, and the payload's small one is the second disk --
	 * the same way round as xnuloader has it.
	 */
	dt_begin(&w, "memory-map");
	if (sys_size != 0) {
		uint64_t sys_reg[2] = { sys_pa, sys_size };
		dt_prop(&w, "RAMDisk", sys_reg, sizeof(sys_reg));
		if (rd_size != 0) {
			uint64_t rd_reg[2] = { rd_pa, rd_size };
			dt_prop(&w, "RAMDisk1", rd_reg, sizeof(rd_reg));
		}
	} else if (rd_size != 0) {
		uint64_t rd_reg[2] = { rd_pa, rd_size };
		/* (with the system image on the eMMC the payload stays md1, where stage0 mounts it) */
		dt_prop(&w, XNU_ROOT_EMMC ? "RAMDisk1" : "RAMDisk", rd_reg, sizeof(rd_reg));
	}
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	dt_end(&w);

	dt_begin(&w, "product");
	dt_identity(&w, identity_product, sizeof(identity_product) / sizeof(identity_product[0]), identity_product_data);
	dt_begin(&w, "haptics");
	dt_identity(&w, identity_haptics, sizeof(identity_haptics) / sizeof(identity_haptics[0]), identity_haptics_data);
	dt_end(&w);
	dt_end(&w);

	dt_begin(&w, "options");
	dt_end(&w);

	uint64_t pram_reg[2] = { PANIC_LOG_BASE, PANIC_LOG_SIZE };
	memset((void *)PANIC_LOG_BASE, 0, PANIC_LOG_SIZE);
	dt_begin(&w, "pram");
	dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
	dt_end(&w);

	dt_begin(&w, "cpus");
	for (int i = 0; i < XNU_CORES; i++) {
		char name[5] = { 'c', 'p', 'u', (char)('0' + i), 0 };
		int core = core_order[i];

		dt_begin(&w, name);
		dt_prop_str(&w, "device_type", "cpu");
		dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
		dt_prop_u32(&w, "reg", (uint32_t)(core << 8));
		dt_prop_u32(&w, "cpu-id", (uint32_t)i);
		dt_prop_u64(&w, "timebase-frequency", cntfrq);
		dt_prop_u64(&w, "fixed-frequency", cntfrq);
		dt_prop_u64(&w, "clock-frequency", 1800000000ULL);
		dt_prop_u64(&w, "bus-frequency", 100000000ULL);
		dt_prop_u64(&w, "memory-frequency", 100000000ULL);
		dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
		if (core < 6) { /* cores 0-5 are the Cortex-A55s, 6 and 7 the A75s */
			dt_prop_u32(&w, "small-core", 1);
		}
		dt_end(&w);
	}
	dt_end(&w);

	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", "x6826b");
	uint64_t ranges[3] = { 0, 0x0c000000, 0x14000000 };
	dt_prop(&w, "ranges", ranges, sizeof(ranges));
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	uint64_t gic_reg[4] = { 0x0c000000 - 0x0c000000, 0x10000, 0x0c040000 - 0x0c000000, 0x100000 };
	dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	dt_end(&w);

	/* The console the kernel is told about; its driver is patched in run_xnu(). */
	dt_begin(&w, "uart0");
	dt_prop_str(&w, "device_type", "uart");
	dt_prop_str(&w, "compatible", "mediatek,mt6577-uart");
	uint64_t uart_reg[2] = { 0x11002000 - 0x0c000000, 0x1000 };
	dt_prop(&w, "reg", uart_reg, sizeof(uart_reg));
	dt_prop_u32(&w, "boot-console", 1);
	dt_end(&w);

	dt_end(&w);
	dt_end(&w);
	return (uint32_t)(w.cur - w.base);
}

/* ---- leaving: Android, or a reset ---- */

static void __attribute__((noreturn)) reset_board(void)
{
	psci_system_reset();
	wdt_reset();
}

#if TOUCH_PROBE
static void touch_hand_back(void);
#endif
/* The SPI clock mux as we found it, so that Android can be given it back that way. The probes
 * need it, and so does the firmware download on the board that has one. */
/*
 * A second copy of the log in ramoops' pmsg zone. The console zone cannot carry it past Android's
 * boot: Linux's ramoops marks every zone single-use (PRZ_FLAG_ZAP_OLD), so at the next boot it
 * copies the console ring aside and then wipes it, and the kernel's console refills the ring from
 * its first byte long before anything reads /sys/fs/pstore/console-ramoops-0. The pmsg zone is
 * read from that copy (persistent_ram_save_old) and nothing writes it again during a normal boot,
 * so the same lines are still there as pmsg-ramoops-0. Header as the kernel's own writer leaves
 * it: sig "DBGC", start = size = length (see save_host_keep).
 */
/*
 * Did the last loader run put the kernel's lines (save_host_keep) in pmsg? Then this boot must
 * not replace them with its own log, even if the run marker did not survive the reset: the pmsg
 * zone is the only place Android reads the XNU log from.
 */
static int pmsg_has_keep(void)
{
	static const char head[] = "=== kept for the host by the kernel: ";
	volatile const struct ramoops_hdr *h = (volatile const struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile const char *d = (volatile const char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));

	if (h->sig != RAMOOPS_SIG || h->size < sizeof(head) - 1) {
		return 0;
	}
	for (uint32_t i = 0; i < sizeof(head) - 1; i++) {
		if (d[i] != head[i]) {
			return 0;
		}
	}
	return 1;
}

static void pmsg_save_log(void)
{
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile char *d = (volatile char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));
	uint32_t cap = RAMOOPS_PMSG_SIZE - sizeof(struct ramoops_hdr);
	uint32_t size = PLOG_HDR->size, start = PLOG_HDR->start, at = 0;

	if (PLOG_HDR->sig != RAMOOPS_SIG || size > PLOG_CAP) {
		return;
	}
	if (size < PLOG_CAP) {
		for (uint32_t i = 0; i < size && at < cap; i++) {
			d[at++] = PLOG_DATA[i];
		}
	} else {
		/* the console ring has wrapped: the oldest byte is at start */
		for (uint32_t i = start; i < size && at < cap; i++) {
			d[at++] = PLOG_DATA[i];
		}
		for (uint32_t i = 0; i < start && at < cap; i++) {
			d[at++] = PLOG_DATA[i];
		}
	}
	h->sig = RAMOOPS_SIG;
	h->start = at;
	h->size = at;
	dcache_clean_range(RAMOOPS_PMSG, RAMOOPS_PMSG_SIZE);
	/* read back, for the screen: this only shows that the store landed, the kernel's own check
	 * is whether pmsg-ramoops-0 exists after Android boots */
	out("pmsg: wrote ");
	out_dec(at);
	out(" bytes, header ");
	out_hex(h->sig);
	out(" ");
	out_dec(h->start);
	out(" ");
	out_dec(h->size);
	out("\n");
}

static void __attribute__((noreturn)) chain_android(void)
{
	const volatile uint64_t *hdr = (const volatile uint64_t *)_start;
	const volatile uint32_t *img = (const volatile uint32_t *)((uint64_t)_start + CHAIN_OFFSET);
	uint64_t image_size = (hdr[5] + 7) & ~7ULL; /* res2 */

#if !EARLY_LOG_ONLY
	/* This boot is Android's: clear a MARK_DONE or MARK_RUNNING left by an XNU run. */
	marker_set(0);
#endif
	out("chain: Android Image at ");
	out_hex((uint64_t)img);
	out(", size ");
	out_hex(image_size);
	out("\n");
	if (image_size == 0 || img[14] != 0x644d5241u) { /* "ARM\x64" */
		out("no Android kernel in this image: reset\n");
		dbg_delay_ms(3000);
		reset_board();
	}
#if TOUCH_PROBE
	touch_hand_back();
#endif
	/*
	 * Where the stub waits while it copies the Image down over this program. CHAIN_STUB_PA is
	 * the X6826B's free page; on lake nothing is known about LK's own buffers (its ramdisk is
	 * loaded to a fixed place of LK's choosing), so the stub goes into the one window this
	 * program already owns: just below its stack, 96 KB under the load address. If LK had put
	 * anything there, the stack above it would have been writing into that thing already.
	 */
	uint64_t stub_pa = CHAIN_STUB_PA;
#if defined(BOARD_LAKE)
	stub_pa = 0x40060000ULL;
	out("chain: stub at ");
	out_hex(stub_pa);
	out("\n");
#endif
	out("starting Android\n");
	/* A copy where Android can still read it after its own console has run (pmsg_save_log). */
	if (!pmsg_has_host_keep) {
		out("log: the same lines for pstore at ");
		out_hex(RAMOOPS_PMSG);
		out("\n");
		pmsg_save_log();
	}
	/* The early log lives in DRAM, not in the cache: this is the last moment it can be put
	 * there, and anything after it (the stub, the Image, its first instructions) may fall over. */
	plog_flush();
#if EARLY_LOG_ONLY
	/* leave the last line where it can be photographed if Android never comes back */
	dbg_delay_ms(EARLY_LOG_PAUSE_MS);
#endif

	volatile uint32_t *dst = (volatile uint32_t *)stub_pa;
	const volatile uint32_t *src = (const volatile uint32_t *)chain_stub;
	for (uint64_t i = 0; i < (uint64_t)(chain_stub_end - chain_stub) / 4; i++) {
		dst[i] = src[i];
	}
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	void (*stub)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = (void *)stub_pa;
	stub(lk_dtb, KERNEL_PA, (uint64_t)img, image_size, KERNEL_PA);
	__builtin_unreachable();
}

void loader_fault(uint64_t vec, uint64_t esr, uint64_t elr, uint64_t far)
{
	fbc.fg = 0xffff4040u;
	out("\n*** loader fault: vector ");
	out_hex(vec);
	out(" ESR ");
	out_hex(esr);
	out(" ELR ");
	out_hex(elr);
	out(" FAR ");
	out_hex(far);
	out("\n");
	dbg_delay_ms(5000);
	chain_android();
}

/* ---- XNU's log into ramoops ---- */

struct span {
	const volatile char *p;
	uint64_t n;
};

/* Append spans (in order) to the ramoops console: all of it if it fits, else its start and
 * as much of its end as there is room for. */
static void save_log(const struct span *sp, int nsp)
{
	uint64_t total = 0, room, head, tail, skip_to, at = 0;

	for (int i = 0; i < nsp; i++) {
		total += sp[i].n;
	}
	room = PLOG_CAP - PLOG_HDR->size;
	room = room > 1024 ? room - 1024 : 0;
	head = total <= room ? total : room / 4;
	tail = total <= room ? 0 : room - head;
	skip_to = total - tail;

	uint64_t fb = fbc.base;
	fbc.base = 0; /* the screen gets the tail, separately */
	for (int i = 0; i < nsp; i++) {
		for (uint64_t k = 0; k < sp[i].n; k++, at++) {
			if (at < head || at >= skip_to) {
				char c = sp[i].p[k];
				plog_putc(c ? c : ' ');
			} else if (at == head) {
				dbg_puts("\n\n[... ");
				dbg_dec(skip_to - head);
				dbg_puts(" bytes of the XNU log left out here ...]\n\n");
			}
		}
	}
	plog_putc('\n');
	fbc.base = fb;
}

/*
 * The kernel's lines for the host (kern.redwood.host_keep, bsd/dev/redwood_mali.c) into ramoops' pmsg
 * zone, whole: Android shows them as /sys/fs/pstore/pmsg-ramoops-0, and tools/xnu-cycle.sh appends them
 * to the run's log. Called on each way back from XNU, after the boot request in that zone was taken.
 */
static void save_host_keep(const struct xnu_syms *s)
{
	static const char head[] = "=== kept for the host by the kernel: ";
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile char *d = (volatile char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));
	uint32_t cap = RAMOOPS_PMSG_SIZE - sizeof(struct ramoops_hdr), at = 0, len, dropped;
	char num[12];
	int n;

	uint64_t keep_va = s->host_keep ? s->host_keep : s->hk_keep;
	uint64_t len_va = s->host_keep ? s->host_keep_len : s->hk_keep_len;
	uint64_t dropped_va = s->host_keep ? s->host_keep_dropped : s->hk_keep_dropped;

	if (!keep_va || !len_va) {
		return;
	}
	len = rd32(kva_to_pa(len_va));
	dropped = dropped_va ? rd32(kva_to_pa(dropped_va)) : 0;
	for (const char *c = head; *c; c++) {
		d[at++] = *c;
	}
	for (int part = 0; part < 2; part++) {
		uint32_t v = part ? dropped : len;
		n = 0;
		do {
			num[n++] = (char)('0' + v % 10);
			v /= 10;
		} while (v);
		while (n) {
			d[at++] = num[--n];
		}
		const char *tail = part ? " dropped) ===\n" : " bytes (";
		for (const char *c = tail; *c; c++) {
			d[at++] = *c;
		}
	}
	const volatile char *keep = (const volatile char *)kva_to_pa(keep_va);
	for (uint32_t i = 0; i < len && at < cap; i++) {
		d[at++] = keep[i];
	}
	h->sig = RAMOOPS_SIG;
	h->start = at;          /* not wrapped: Linux takes data[start..size) then data[0..start) */
	h->size = at;
	dcache_clean_range(RAMOOPS_PMSG, RAMOOPS_PMSG_SIZE);
	pmsg_has_host_keep = 1; /* the kernel's lines win over the loader's log from here on */
	out("host_keep: ");
	out_dec(len);
	out(" bytes into pmsg, ");
	out_dec(dropped);
	out(" lines dropped\n");
}

/* The last lines of what is in ramoops, on the lower part of the screen. */
static void show_log_tail(uint32_t lines)
{
	uint32_t size = PLOG_HDR->size, start = PLOG_HDR->start, n = 0;
	uint32_t top = PANEL_H - (lines + 1) * 16;
	uint64_t i;

	if (!fbc.base || size == 0 || size != start) { /* only a log that has not wrapped */
		return;
	}
	for (i = size; i > 0 && n <= lines; i--) {
		n += PLOG_DATA[i - 1] == '\n';
	}
	fb_rect(0, top - 4, PANEL_W, PANEL_H - top + 4, 0xff000000u);
	fb_rect(0, top - 4, PANEL_W, 2, 0xffff3030u);
	fbc.top = fbc.y = top;
	fbc.x = 0;
	fbc.scale = 1;
	for (; i < size; i++) {
		fbcon_putc(PLOG_DATA[i]);
	}
}

/*
 * A kernel virtual address to physical through XNU's own page tables (TTBR1_EL1; 4K or 16K
 * granule), as they were when it came back. 0 if not mapped.
 */
static uint64_t xnu_va_to_pa(uint64_t va)
{
	uint64_t tcr = xnu_fp[2], ttbr1 = xnu_fp[3];
	uint32_t t1sz = (tcr >> 16) & 0x3f, tg1 = (tcr >> 30) & 3;
	uint32_t g = tg1 == 2 ? 12 : tg1 == 1 ? 14 : 0;
	if (!g || t1sz < 16) {
		return 0;
	}
	uint32_t vabits = 64 - t1sz, per = g - 3;
	uint32_t levels = (vabits - g + per - 1) / per;
	uint64_t table = ttbr1 & 0x0000fffffffffffeULL & ~((1ULL << g) - 1);
	for (uint32_t l = 0; l < levels; l++) {
		uint32_t shift = g + per * (levels - 1 - l);
		uint64_t idx = (va >> shift) & ((1ULL << per) - 1);
		if (l == 0) {
			idx &= (1ULL << (vabits - shift)) - 1;
		}
		uint64_t d = *(volatile uint64_t *)(table + idx * 8);
		if (!(d & 1)) {
			return 0;
		}
		uint64_t oa = d & 0x0000ffffffffffffULL & ~((1ULL << g) - 1);
		if (l == levels - 1 || !(d & 2)) { /* page, or block */
			uint64_t span = 1ULL << shift;
			return (oa & ~(span - 1)) | (va & (span - 1));
		}
		table = oa;
	}
	return 0;
}

static uint64_t xnu_rd64(uint64_t va)
{
	uint64_t pa = xnu_va_to_pa(va);
	return pa && !(pa & 7) ? *(volatile uint64_t *)pa : 0;
}

static char xnu_rd8(uint64_t va)
{
	uint64_t pa = xnu_va_to_pa(va);
	return pa ? *(volatile char *)pa : 0;
}

static void out_xnu_str(uint64_t va, int max)
{
	char c;
	for (int i = 0; i < max && (c = xnu_rd8(va + i)) != 0; i++) {
		out_putc(c);
	}
}

/* AAPCS64 va_list, as debugger_panic_args points at it */
struct xnu_va_list {
	uint64_t stack, gr_top, vr_top;
	int32_t gr_offs, vr_offs;
};

static uint64_t va_next(struct xnu_va_list *ap)
{
	uint64_t v;
	if (ap->gr_offs < 0) {
		v = xnu_rd64(ap->gr_top + (int64_t)ap->gr_offs);
		ap->gr_offs += 8;
	} else {
		v = xnu_rd64(ap->stack);
		ap->stack += 8;
	}
	return v;
}

/* The panic message: debugger_panic_str formatted with debugger_panic_args (integers in hex). */
static void show_panic_string(const struct xnu_syms *x)
{
	uint64_t fmt = x->panic_str ? xnu_rd64(x->panic_str) : 0;
	uint64_t argp = x->panic_args ? xnu_rd64(x->panic_args) : 0;
	struct xnu_va_list ap = { 0 };

	if (!fmt) {
		out("(no panic string)\n");
		return;
	}
	if (argp) {
		ap.stack = xnu_rd64(argp);
		ap.gr_top = xnu_rd64(argp + 8);
		ap.vr_top = xnu_rd64(argp + 16);
		uint64_t offs = xnu_rd64(argp + 24);
		ap.gr_offs = (int32_t)offs;
		ap.vr_offs = (int32_t)(offs >> 32);
	}
	out("panic: ");
	for (int i = 0; i < 1024; i++) {
		char c = xnu_rd8(fmt + i);
		if (!c) {
			break;
		}
		if (c != '%') {
			out_putc(c);
			continue;
		}
		/* flags, width, precision, length */
		do {
			c = xnu_rd8(fmt + ++i);
		} while (c && ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == ' ' || c == '#' || c == '.' ||
		    c == 'l' || c == 'h' || c == 'z' || c == 'j' || c == 't' || c == 'q' || c == '*'));
		if (!argp && c != '%') {
			out("<?>");
			continue;
		}
		switch (c) {
		case '%':
			out_putc('%');
			break;
		case 's':
			out_xnu_str(va_next(&ap), 200);
			break;
		case 'c':
			out_putc((char)va_next(&ap));
			break;
		case 'd':
		case 'i':
		case 'u': {
			uint64_t v = va_next(&ap);
			out_dec(v);
			out("(");
			out_hex(v);
			out(")");
			break;
		}
		case 0:
			i = 1024;
			break;
		default:
			out_hex(va_next(&ap));
			break;
		}
	}
	out("\n");
}

/* The symbol at or below a kernel address, from the Mach-O symbol table: "name+0xoff". */
static void out_sym(uint64_t addr)
{
	const struct mach_header_64 *mh = (const struct mach_header_64 *)xkernel;
	const struct load_command *lc;
	const struct symtab_command *st = NULL;
	uint64_t best = 0;
	const char *best_name = NULL;

	out_hex(addr);
	if (!xkernel) {
		return;
	}
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB) {
			st = (const void *)lc;
		}
	}
	if (!st) {
		return;
	}
	const struct nlist_64 *sym = (const struct nlist_64 *)(xkernel + st->symoff);
	const char *strs = (const char *)(xkernel + st->stroff);
	for (uint32_t i = 0; i < st->nsyms; i++) {
		if ((sym[i].n_type & 0x0e) == 0x0e && sym[i].n_value <= addr && sym[i].n_value > best) { /* N_SECT */
			best = sym[i].n_value;
			best_name = strs + sym[i].n_strx;
		}
	}
	if (best_name && addr - best < 0x100000) {
		out(" ");
		out(best_name);
		out("+");
		out_hex(addr - best);
	}
}

static void show_backtrace(void)
{
	uint64_t fp = xnu_fp[0];

	out("TCR_EL1 ");
	out_hex(xnu_fp[2]);
	out(" TTBR1_EL1 ");
	out_hex(xnu_fp[3]);
	out(" fp ");
	out_hex(fp);
	out(" -> pa ");
	out_hex(xnu_va_to_pa(fp));
	out(" sym debugger_panic_str -> pa ");
	out_hex(xnu_va_to_pa(xsyms.panic_str));
	out(" (slide: ");
	out_hex(kva_to_pa(xsyms.panic_str));
	out(")\nbacktrace:\n  lr ");
	out_sym(xnu_fp[1]);
	out("\n");
	for (int i = 0; i < 24 && fp; i++) {
		uint64_t lr = xnu_rd64(fp + 8);
		if (!lr) {
			break;
		}
		out("  ");
		out_sym(lr);
		out("\n");
		fp = xnu_rd64(fp);
	}
}

/*
 * What XNU's text console shows, read back from the framebuffer: each 8x16 cell is looked up in
 * XNU's own font (iso_font, 16 bytes a character, bit 0 the leftmost pixel; video_console.c).
 * Proof that the text reached the screen, and a copy of it.
 */
static void read_screen(void)
{
	static uint32_t font_hash[256];
	uint64_t font = xsyms.iso_font ? kva_to_pa(xsyms.iso_font) : 0;
	const uint32_t cols = PANEL_W / 8, rows = PANEL_H / 16;
	uint32_t lit_cells = 0, known = 0, last_row = 0;
	static char line[PANEL_W / 8 + 1];

	if (!font || !fb_base) {
		return;
	}
	for (int ch = 0; ch < 256; ch++) {
		uint32_t h = 0;
		for (int r = 0; r < 16; r++) {
			h = h * 0x01000193u ^ *(volatile uint8_t *)(font + ch * 16 + r);
		}
		font_hash[ch] = h;
	}
	for (uint32_t row = 0; row < rows; row++) {
		for (uint32_t col = 0; col < cols; col++) {
			uint8_t bits[16];
			uint32_t h = 0, any = 0;
			for (uint32_t r = 0; r < 16; r++) {
				const volatile uint32_t *px = (const volatile uint32_t *)(fb_base + (uint64_t)(row * 16 + r) * fb_pitch) + col * 8;
				uint8_t b = 0;
				for (uint32_t x = 0; x < 8; x++) {
					uint32_t p = px[x];
					uint32_t lum = ((p >> 16) & 0xff) + ((p >> 8) & 0xff) + (p & 0xff);
					if (lum > 3 * 0x60) {
						b |= (uint8_t)(1u << x);
					}
				}
				bits[r] = b;
				any |= b;
			}
			char out_c = ' ';
			if (any) {
				lit_cells++;
				for (int inv = 0; inv < 2 && out_c == ' '; inv++) {
					h = 0;
					for (int r = 0; r < 16; r++) {
						h = h * 0x01000193u ^ (uint8_t)(inv ? ~bits[r] : bits[r]);
					}
					for (int ch = 0x21; ch < 0x7f; ch++) {
						if (font_hash[ch] == h) {
							out_c = (char)ch;
							known++;
							break;
						}
					}
				}
				if (out_c == ' ') {
					out_c = '#';
				}
			}
			line[col] = out_c;
		}
		line[cols] = 0;
		/* trailing spaces off; blank rows kept short */
		int n = (int)cols;
		while (n > 0 && line[n - 1] == ' ') {
			n--;
		}
		line[n] = 0;
		if (n) {
			last_row = row + 1;
		}
		dbg_puts(line);
		dbg_putc('\n');
	}
	dbg_puts("[screen: ");
	dbg_dec(lit_cells);
	dbg_puts(" cells lit, ");
	dbg_dec(known);
	dbg_puts(" read as characters, last text row ");
	dbg_dec(last_row);
	dbg_puts("]\n");
}

/*
 * XNU is back (start.S xnu_return_stub): MMU off, our vectors, our stack. Its log was
 * linearized and written back to RAM by XNU. Save it, show its end, then reset into Android.
 */
void xnu_returned(uint64_t log_pa, uint64_t len, uint64_t reason, uint64_t code, uint64_t elr, uint64_t far)
{
	struct span sp = { (const volatile char *)log_pa, len };

	wdt_disable();
	xnu_back = 1;
	marker_set(MARK_DONE);
	uint64_t screen = fbc.base;
	fbc.base = 0; /* nothing drawn over XNU's console before it has been read */
	dbg_puts("\n=== what the screen showed when XNU came back ===\n");
	read_screen();
	fbc.base = screen;
	fbc.fg = 0xffffff40u;
	out("\n=== XNU returned to mtkloader: reason ");
	out_dec(reason);
	out(reason == 0 ? " (end)" : reason == 1 ? " (early exception)" : reason == 2 ? " (checkpoint)" : "");
	out(" code ");
	out_hex(code);
	if (reason == 1) {
		out(" ELR ");
		out_hex(elr);
		out(" FAR ");
		out_hex(far);
	}
	out("\n");
	/* Did user space ever start? tasks_count is 1 while only the kernel's task exists. */
	if (xsyms.tasks_count) {
		out("tasks ");
		out_dec(rd32(kva_to_pa(xsyms.tasks_count)));
		if (xsyms.nprocs) {
			out(" processes ");
			out_dec(rd32(kva_to_pa(xsyms.nprocs)));
		}
		if (xsyms.initproc) {
			out(" initproc ");
			out_hex(*(volatile uint64_t *)kva_to_pa(xsyms.initproc));
		}
		out("\n");
	}
	if (reason != 1) {
		show_panic_string(&xsyms);
		show_backtrace();
	}
	out("=== XNU log (");
	out_dec(len);
	out(" bytes) ===\n");
	if (len > 4 * 1024 * 1024) {
		sp.n = 0;
	}
	save_log(&sp, 1);
	dbg_puts("=== end of XNU log ===\n");
	save_host_keep(&xsyms);
	show_log_tail(40);
	dbg_delay_ms(20000);
	reset_board();
}

/*
 * After a watchdog reset: what XNU had printed (its message buffer, through its own page tables:
 * cpu_ttep, 4K granule, 39-bit kernel addresses as TCR_EL1 had them), whether its clock ticked
 * (loader_live.heartbeat), and any panic string.
 */
static void rescue_state(void)
{
	if (xsyms.cpu_ttep) {
		xnu_fp[3] = rd32(kva_to_pa(xsyms.cpu_ttep)) | (uint64_t)rd32(kva_to_pa(xsyms.cpu_ttep) + 4) << 32;
		xnu_fp[2] = 0x22a51a251aULL;
	}
	out("cpu_ttep ");
	out_hex(xnu_fp[3]);
	if (xsyms.live) {
		out(" heartbeat ");
		out_dec(*(volatile uint64_t *)kva_to_pa(xsyms.live + 8));
	}
	out("\n");
	show_panic_string(&xsyms);
	if (!xsyms.msgbufp || !xnu_fp[3]) {
		return;
	}
	uint64_t mb = xnu_rd64(xsyms.msgbufp);
	uint64_t w0 = xnu_rd64(mb), w1 = xnu_rd64(mb + 8), bufc = xnu_rd64(mb + 16);
	int32_t size = (int32_t)(w0 >> 32), bufx = (int32_t)w1;
	out("msgbuf ");
	out_hex(mb);
	out(" size ");
	out_dec((uint32_t)size);
	out(" bufx ");
	out_dec((uint32_t)bufx);
	out("\n--- kernel message buffer (from DRAM) ---\n");
	if (size <= 0 || size > 1024 * 1024 || bufx < 0 || bufx > size) {
		return;
	}
	uint64_t fbsave = fbc.base;
	fbc.base = 0;
	for (int pass = 0; pass < 2; pass++) {
		int from = pass == 0 ? bufx : 0, to = pass == 0 ? size : bufx;
		for (int i = from; i < to; i++) {
			char c = xnu_rd8(bufc + i);
			if (c) {
				dbg_putc(c);
			}
		}
	}
	fbc.base = fbsave;
	dbg_puts("\n--- end of message buffer ---\n");
}

/* The watchdog cut XNU short: its log is still in DRAM, at the addresses of its symbols. */
static void rescue_log(void)
{
	struct payload_info pi;
	struct xnu_syms s;

	out("\n=== mtkloader: XNU ran until the watchdog reset ===\n");
	if (!parse_payload(&pi)) {
		out("no XNU payload\n");
		return;
	}
	find_syms(pi.kernel, &s);
	if (!s.log || !s.log_len || !s.log_ring_at || !s.log_wrapped) {
		out("XNU log symbols not found\n");
		return;
	}
	/* osfmk/arm64/loader_return.c: a 256 KB head, then a 1 MB ring */
	const uint64_t head_sz = 256 * 1024, ring_sz = 1024 * 1024;
	const volatile char *log = (const volatile char *)kva_to_pa(s.log);
	uint32_t len = rd32(kva_to_pa(s.log_len));
	uint32_t ring_at = rd32(kva_to_pa(s.log_ring_at));
	uint8_t wrapped = *(const volatile uint8_t *)kva_to_pa(s.log_wrapped);
	struct span sp[3];
	int n = 0;

	out("loader_log_len ");
	out_dec(len);
	out(" ring_at ");
	out_dec(ring_at);
	out(" wrapped ");
	out_dec(wrapped);
	out("\n");
	if (ring_at > ring_sz) {
		ring_at = 0;
	}
	if (!wrapped) {
		if (len > head_sz + ring_sz) {
			len = head_sz + ring_sz;
		}
		sp[n++] = (struct span){ log, len };
	} else {
		sp[n++] = (struct span){ log, head_sz };
		sp[n++] = (struct span){ log + head_sz + ring_at, ring_sz - ring_at };
		sp[n++] = (struct span){ log + head_sz, ring_at };
	}
	xsyms = s;
	xkernel = pi.kernel;
	rescue_state();
	dbg_puts("=== XNU log (from DRAM; a few bits may have flipped in the reset) ===\n");
	save_log(sp, n);
	dbg_puts("=== end of XNU log ===\n");
	save_host_keep(&s);
	show_log_tail(40);
}

/*
 * Do the timers reach EL1 here? The virtual timer's PPI 27 is what XNU uses, and its interrupt
 * never arrives: the kernel idles for ever waiting for a root device that no timeout ever wakes.
 * Set up the GIC as XNU does, arm each timer in turn and see which one is taken.
 */
#define GICD_BASE   0x0c000000ULL
#define GICR_SGI    (0x0c040000ULL + 0x10000)

#if TIMER_PROBE
static void gic_cpu_prepare(void)
{
	uint64_t sre, ctlr;

	/*
	 * ICC_CTLR_EL1.EOImode: with it set, ICC_EOIR1_EL1 only drops the priority and the
	 * interrupt stays active until ICC_DIR_EL1 -- and XNU never writes that, so its first
	 * timer interrupt would also be its last. Clear it for whoever runs on this core next.
	 */
	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out("  ICC_CTLR_EL1 ");
	out_hex(ctlr);
	out(ctlr & 2 ? " (EOImode=1: EOI does not deactivate)" : " (EOImode=0)");
	__asm__ volatile("msr ICC_CTLR_EL1, %0; isb" : : "r"(ctlr & ~2ULL));
	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out(" -> ");
	out_hex(ctlr);
	out("\n");

	__asm__ volatile("mrs %0, ICC_SRE_EL1" : "=r"(sre));
	__asm__ volatile("msr ICC_SRE_EL1, %0; isb" : : "r"(sre | 1));
	__asm__ volatile("msr ICC_AP1R0_EL1, xzr");
	__asm__ volatile("msr ICC_PMR_EL1, %0" : : "r"(0xffUL));
	__asm__ volatile("msr ICC_BPR1_EL1, xzr");
	__asm__ volatile("msr ICC_IGRPEN1_EL1, %0; isb" : : "r"(1UL));
}
#endif

/*
 * EOImode (ICC_CTLR_EL1 bit 1) is what ATF/GenieZone leaves set on this board: ICC_EOIR1_EL1
 * then only drops the running priority, and the interrupt stays *active* until a write to
 * ICC_DIR_EL1. XNU writes only EOIR, so with EOImode set it takes one timer interrupt and never
 * sees another: it idles for ever, waiting for timeouts that do not come. Clear it here, on the
 * core the kernel is about to run on.
 */
static void gic_fix_eoimode(void)
{
	uint64_t ctlr;

	__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
	out("ICC_CTLR_EL1 ");
	out_hex(ctlr);
	out(ctlr & 2 ? " (EOImode set: clearing)" : " (EOImode clear)");
	if (ctlr & 2) {
		__asm__ volatile("msr ICC_CTLR_EL1, %0; isb" : : "r"(ctlr & ~2ULL));
		__asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
		out(" -> ");
		out_hex(ctlr);
	}
	out("\n");
}

#if TIMER_PROBE
static int timer_try(int ppi, int virt)
{
	uint64_t f = dbg_freq(), now, grp;
	uint32_t before;

	/* Group 1 NS, default priority, enabled: the same as XNU's gic_v3_irq_cpu_init(). */
	wr32(GICR_SGI + 0x080, rd32(GICR_SGI + 0x080) | (1u << ppi));
	wr32(GICR_SGI + 0xd00, rd32(GICR_SGI + 0xd00) & ~(1u << ppi));
	*(volatile uint8_t *)(GICR_SGI + 0x400 + ppi) = 0xa0;
	wr32(GICR_SGI + 0x100, 1u << ppi);
	grp = rd32(GICR_SGI + 0x080);
	wr32(GICR_SGI + 0x380, 1u << ppi); /* nothing of an earlier try left active */
	irq_count = 0;
	irq_intid = 0;

  again:
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
	if (virt) {
		__asm__ volatile("msr cntv_cval_el0, %0; msr cntv_ctl_el0, %1; isb" : : "r"(now + f / 10), "r"(1UL));
	} else {
		__asm__ volatile("msr cntp_cval_el0, %0; msr cntp_ctl_el0, %1; isb" : : "r"(now + f / 10), "r"(1UL));
	}
	before = rd32(GICR_SGI + 0x200);
	irq_wait(now + f / 2);

	out(virt ? "  virtual timer  PPI " : "  physical timer PPI ");
	out_dec((uint64_t)ppi);
	out(": IGROUPR0 ");
	out_hex(grp);
	out(grp & (1u << ppi) ? " (group 1)" : " (GROUP 0: not ours)");
	out(", ISPENDR0 ");
	out_hex(before);
	out("->");
	out_hex(rd32(GICR_SGI + 0x200));
	out(", ISACTIVER0 after EOI ");
	out_hex(rd32(GICR_SGI + 0x300));
	out(", irqs ");
	out_dec(irq_count);
	if (irq_count) {
		out(" intid ");
		out_dec(irq_intid);
	}
	out(", ISACTIVER0 ");
	out_hex(rd32(GICR_SGI + 0x300));
	out("\n");
	if (irq_count == 1) {
		goto again;     /* a second one proves the first was deactivated */
	}
	__asm__ volatile("msr cntv_ctl_el0, %0; msr cntp_ctl_el0, %0; isb" : : "r"(2UL));
	/* Leave this PPI as XNU must find it: disabled, not pending, not active. */
	wr32(GICR_SGI + 0x180, 1u << ppi); /* ICENABLER0 */
	wr32(GICR_SGI + 0x280, 1u << ppi); /* ICPENDR0   */
	wr32(GICR_SGI + 0x380, 1u << ppi); /* ICACTIVER0 */
	__asm__ volatile("dsb sy; isb");
	return irq_count != 0;
}

static void timer_probe(void)
{
	out("timer probe at EL1:\n");
	gic_cpu_prepare();
	timer_try(27, 1);
	timer_try(30, 0);
	/* and the CPU interface as it was, so nothing of ours is left in it */
	__asm__ volatile("msr ICC_IGRPEN1_EL1, xzr; msr ICC_AP1R0_EL1, xzr; isb");
	out("  GICR after cleanup: ISENABLER0 ");
	out_hex(rd32(GICR_SGI + 0x100));
	out(" ISPENDR0 ");
	out_hex(rd32(GICR_SGI + 0x200));
	out(" ISACTIVER0 ");
	out_hex(rd32(GICR_SGI + 0x300));
	out("\n");
}
#endif /* TIMER_PROBE */

/* ---- the watcher on the second core ---- */

static uint64_t watcher_l1[512] __attribute__((aligned(4096)));
static volatile uint64_t watcher_started __attribute__((aligned(64)));

static void plog_flush(void)
{
	dcache_clean_range(RAMOOPS_CONSOLE, RAMOOPS_CONSOLE_SIZE);
	dcache_clean_range(MARKER_PA, 192);
}

/*
 * XNU never came back (no timer, a hang): with its caches visible through our own cacheable
 * mapping, take what it shows and has written, put it into ramoops and reset the board.
 */
void watcher_main(void)
{
	for (int i = 0; i < 512; i++) {
		uint64_t pa = (uint64_t)i << 30;
		if (i == 0) {
			watcher_l1[i] = pa | (1u << 10) | (0u << 2) | 1;            /* MMIO: device */
		} else if (i < 8) {
			watcher_l1[i] = pa | (1u << 10) | (3u << 8) | (1u << 2) | 1; /* DRAM: normal WB, inner shareable */
		} else {
			watcher_l1[i] = 0;
		}
	}
	mmu_on((uint64_t)watcher_l1);
	watcher_started = 1;
	dcache_clean_range((uint64_t)&watcher_started, 8);

	uint64_t end = dbg_ticks() + dbg_freq() * XNU_WATCH_SECONDS;
	while (dbg_ticks() < end) {
		dcache_clean_range((uint64_t)&xnu_back, 8);
		if (xnu_back) {
			for (;;) {
				__asm__ volatile("wfe");
			}
		}
		dbg_delay_ms(100);
	}
	dcache_clean_range((uint64_t)&xnu_back, 8);
	if (xnu_back) {
		for (;;) {
			__asm__ volatile("wfe");
		}
	}

	fbc.base = 0; /* the screen is XNU's: read it, do not draw on it */
	marker_set(MARK_DONE);
	dbg_puts("\n=== watcher: XNU still running after " );
	dbg_dec(XNU_WATCH_SECONDS);
	dbg_puts(" s, snapshot ===\n");
	if (xsyms.cpu_ttep) {
		xnu_fp[3] = *(volatile uint64_t *)kva_to_pa(xsyms.cpu_ttep);
		xnu_fp[2] = 0x22a51a251aULL;
	}
	dbg_puts("cpu_ttep ");
	dbg_hex(xnu_fp[3], 10);
	if (xsyms.live) {
		dbg_puts(" heartbeat ");
		dbg_dec(*(volatile uint64_t *)kva_to_pa(xsyms.live + 8));
	}
	if (xsyms.log_len) {
		dbg_puts(" loader_log_len ");
		dbg_dec(rd32(kva_to_pa(xsyms.log_len)));
	}
	/* Where the first core is: find its PMU in the cpu_dbgapb window, sample PMPCSR. */
	{
		const uint64_t win = 0x0e010000ULL; /* cpu_dbgapb, core 0 */
		uint64_t fb_saved = fbc.base, pmu = 0;
		out("\ncpu_dbgapb components:");
		for (uint64_t off = 0; off < 0x100000; off += 0x10000) {
			uint64_t b = win + off;
			uint32_t cidr1 = rd32(b + 0xff4), devarch = rd32(b + 0xfbc), devtype = rd32(b + 0xfcc);
			out("\n  +");
			out_hex(off);
			out(" CIDR1 ");
			out_hex(cidr1);
			out(" DEVARCH ");
			out_hex(devarch);
			out(" DEVTYPE ");
			out_hex(devtype);
			if ((devarch & 0xffff) == 0x2a16) { /* ARM PMU v3 */
				pmu = b;
			}
		}
		out("\n");
		if (pmu) {
			wr32(pmu + 0xfb0, 0xc5acce55u);
			out("cpu0 PC samples (PMPCSR):\n");
			for (int i = 0; i < 24; i++) {
				uint32_t lo = rd32(pmu + 0x200);
				uint32_t hi = rd32(pmu + 0x204);
				uint64_t pc = ((uint64_t)hi << 32 | lo) & 0x00ffffffffffffffULL;
				if (pc >> 47) {
					pc |= 0xff00000000000000ULL;
				}
				out("  ");
				out_sym(pc);
				out("\n");
				dbg_delay_ms(15);
			}
		}
		fbc.base = fb_saved;
	}
	/*
	 * Is the virtual timer's PPI 27 even reaching the first core? GICR frame 0 is its
	 * redistributor (SGI/PPI page at +0x10000); pending but not active means the GIC latched
	 * the timer and the CPU interface refused it, nothing pending means no timer at all.
	 */
	{
		const uint64_t gicd = 0x0c000000ULL, gicr = 0x0c040000ULL, sgi = gicr + 0x10000;
		dbg_puts("GICD_CTLR ");
		dbg_hex(rd32(gicd + 0x000), 8);
		dbg_puts(" TYPER ");
		dbg_hex(rd32(gicd + 0x004), 8);
		dbg_puts("\nGICR_CTLR ");
		dbg_hex(rd32(gicr + 0x000), 8);
		dbg_puts(" WAKER ");
		dbg_hex(rd32(gicr + 0x014), 8);
		dbg_puts(" TYPER ");
		dbg_hex(rd32(gicr + 0x008), 8);
		dbg_putc(' ');
		dbg_hex(rd32(gicr + 0x00c), 8);
		dbg_puts("\nGICR_SGI: IGROUPR0 ");
		dbg_hex(rd32(sgi + 0x080), 8);
		dbg_puts(" IGRPMODR0 ");
		dbg_hex(rd32(sgi + 0xd00), 8);
		dbg_puts(" ISENABLER0 ");
		dbg_hex(rd32(sgi + 0x100), 8);
		dbg_puts("\n          ISPENDR0 ");
		dbg_hex(rd32(sgi + 0x200), 8);
		dbg_puts(" ISACTIVER0 ");
		dbg_hex(rd32(sgi + 0x300), 8);
		dbg_puts(" IPRIORITY27 ");
		dbg_hex(*(volatile uint8_t *)(sgi + 0x400 + 27), 2);
		dbg_puts(" ICFGR1 ");
		dbg_hex(rd32(sgi + 0xc04), 8);
		dbg_puts("\n");
	}
	if (xsyms.gic_unhandled_count) {
		dbg_puts("kernel: gic_unhandled_count ");
		dbg_dec(*(volatile uint64_t *)kva_to_pa(xsyms.gic_unhandled_count));
		dbg_puts(" last_unhandled ");
		dbg_dec(rd32(kva_to_pa(xsyms.gic_last_unhandled)));
		dbg_puts(" active_iar[0] ");
		dbg_hex(*(volatile uint64_t *)kva_to_pa(xsyms.gic_active_iar), 16);
		dbg_puts("\n");
	}

	dbg_puts("\n=== what the screen shows ===\n");
	read_screen();
	show_panic_string(&xsyms);
	if (xsyms.msgbufp && xnu_fp[3]) {
		uint64_t mb = xnu_rd64(xsyms.msgbufp);
		uint64_t w0 = xnu_rd64(mb), w1 = xnu_rd64(mb + 8), bufc = xnu_rd64(mb + 16);
		int32_t size = (int32_t)(w0 >> 32), bufx = (int32_t)w1;
		dbg_puts("--- kernel message buffer ---\n");
		if (size > 0 && size <= 1024 * 1024 && bufx >= 0 && bufx <= size) {
			for (int pass = 0; pass < 2; pass++) {
				int from = pass == 0 ? bufx : 0, to = pass == 0 ? size : bufx;
				for (int i = from; i < to; i++) {
					char c = xnu_rd8(bufc + i);
					if (c) {
						dbg_putc(c);
					}
				}
			}
		}
		dbg_puts("\n--- end of message buffer ---\n");
	}
	if (xsyms.log && xsyms.log_len) {
		uint32_t len = rd32(kva_to_pa(xsyms.log_len));
		struct span sp = { (const volatile char *)kva_to_pa(xsyms.log), len > 256 * 1024 ? 256 * 1024 : len };
		dbg_puts("--- loader_log (head) ---\n");
		save_log(&sp, 1);
	}
	save_host_keep(&xsyms);
	dbg_puts("=== end of watcher snapshot ===\n");
	plog_flush();
	psci_system_reset();
	wdt_reset();
}

static void watcher_start(void)
{
	if (!XNU_WATCH_SECONDS) {
		return;
	}
	watcher_started = 0;
	int64_t r = psci_cpu_on((uint64_t)WATCH_CORE << 8, (uint64_t)watcher_entry, 0);
	out("watcher on cpu");
	out_dec(WATCH_CORE);
	out(": PSCI CPU_ON ");
	out_dec((uint64_t)r);
	for (int i = 0; i < 100 && !watcher_started; i++) {
		dbg_delay_ms(10);
	}
	out(watcher_started ? ", running\n" : ", not seen\n");
}

/* ---- starting XNU ---- */

/* ---- how fast the cores are running ---- */

/*
 * What the boot loader left the cores at, in megahertz. The system counter runs at a fixed rate
 * whatever the cores do, so counting core cycles between two of its ticks gives the core's clock
 * directly. Nothing here changes a frequency -- it only asks, because a kernel that finds itself
 * on a core the boot loader parked at a third of its speed is worth knowing about before anyone
 * sets about raising it.
 */
static uint32_t cpu_mhz(void)
{
	uint64_t pmcr, cycles_before, cycles_after, ticks_before, ticks_after, hz = dbg_freq();

	__asm__ volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
	__asm__ volatile("msr pmcr_el0, %0" : : "r"((pmcr | 5u) & ~2u));   /* enable, reset the count */
	__asm__ volatile("msr pmcntenset_el0, %0" : : "r"(1ull << 31));
	__asm__ volatile("isb");

	ticks_before = dbg_ticks();
	__asm__ volatile("mrs %0, pmccntr_el0" : "=r"(cycles_before));
	dbg_delay_ms(20);
	__asm__ volatile("mrs %0, pmccntr_el0" : "=r"(cycles_after));
	ticks_after = dbg_ticks();

	if (cycles_after <= cycles_before || ticks_after <= ticks_before) {
		return 0;                       /* the counter is not ours to read */
	}
	return (uint32_t)(((cycles_after - cycles_before) * hz) /
	    ((ticks_after - ticks_before) * 1000000ull));
}

/* ---- the touch screen, before the kernel wants it ---- */

#if TOUCH_NEEDS_FIRMWARE
/*
 * Room for the firmware and the fourteen header bytes in front of it: plain DRAM that nothing
 * else wants. The loader's image ends before 0x400c0000, XNU's log ring sits at 0x47b1c9c0 and
 * ramoops at 0x4d0e0000, XNU's own memory starts at 0xc0000000, and DRAM covers all of it.
 */
#define TOUCH_STAGE         0x50000000ULL

/*
 * The controller keeps its firmware in RAM and loses it at every reset, so whoever boots the
 * phone has to send it afresh -- Android does this at every start, and so must we before a
 * kernel of ours can expect to read a finger. This is that sequence: open the bus, reset the
 * chip into its ROM bootloader, send the image as one message, pause, and give the go command,
 * after which the chip introduces itself unasked saying what it now runs.
 *
 * Returns the mode it reached: 1 or 2 mean the firmware is up. Nothing here is fatal -- a phone
 * whose screen cannot be touched still boots.
 */
static uint8_t touch_bring_up_once(void)
{
	uint8_t buf[64], code = 0;
	uint32_t got = 0;
	uint8_t *stage = (uint8_t *)TOUCH_STAGE;

	/*
	 * No infra gate is written here. The whole-group writes this used to make closed clocks it
	 * did not name as well as opening the one it did, and on 25 November that took the phone
	 * down at boot. SPI2's clock is left as Android and the preloader set it.
	 */
	spi_pins_to_spi2();
	spi_setup();

	tcm_reset();
	if (tcm_read_patiently(&code, buf, sizeof(buf), &got) != 1 || got < 2) {
		out("touch: the controller said nothing after a reset (code ");
		out_hex(code);
		out(")\n");
		return 0;
	}
	out("touch: after a reset, code ");
	out_hex(code);
	out(", mode ");
	out_hex(buf[1]);
	out("\n");
	if (buf[1] != TCM_MODE_ROMBOOT) {
		out("touch: not in its ROM bootloader (mode ");
		out_hex(buf[1]);
		out("), leaving it alone\n");
		return buf[1];
	}

	/* The message whole in DRAM -- command, length, header, image -- to go out in one breath. */
	memcpy(stage + TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER, touch_fw, TOUCH_FW_SIZE);
	tcm_load_firmware(stage);
	if (tcm_read_patiently(&code, buf, sizeof(buf), &got) != 1 || code != TCM_STATUS_OK) {
		out("touch: the image was not taken (");
		out_hex(code);
		out(")\n");
		return 0;
	}
	out("touch: the image was taken\n");
	tcm_run_firmware();
	for (uint32_t waited = 0; waited < 4000; waited += 10) {
		if (!tcm_irq()) {
			dbg_delay_ms(10);
			continue;
		}
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			dbg_delay_ms(10);
			waited += 10;
			continue;
		}
		out("touch: it said code ");
		out_hex(code);
		out(" after ");
		out_hex(waited);
		out(" ms\n");
		if (code == TCM_REPORT_IDENTIFY && got >= 2) {
			out("touch: ");
			for (uint32_t i = 2; i < got && i < 18; i++) {
				out_putc(buf[i] >= 0x20 && buf[i] < 0x7f ? (char)buf[i] : ' ');
			}
			out(" is up, mode ");
			out_hex(buf[1]);
			out("\n");
			return buf[1];
		}
	}
	out("touch: it never said it was up\n");
	return 0;
}

/*
 * The whole sequence, up to six times, waiting a little longer between tries each time. Now and then the chip takes the image and then says
 * nothing after the go command -- two runs in four did -- and a fresh start from a reset brings
 * it up; this was what left iOS without a touch screen.
 */
static uint8_t touch_bring_up(void)
{
	for (int attempt = 1; attempt <= 6; attempt++) {
		uint8_t mode = touch_bring_up_once();

		if (mode == TCM_MODE_APPLICATION || mode == TCM_MODE_HOSTDOWNLOAD) {
			return mode;
		}
		out("touch: attempt ");
		out_dec((uint32_t)attempt);
		out(" failed, starting over\n");
		dbg_delay_ms(100 * (uint32_t)attempt);  /* a little longer each time for the chip to settle */
	}
	return 0;
}

#else /* !TOUCH_NEEDS_FIRMWARE */

/*
 * A board whose chip runs from its own flash only needs the reset pulse (that is the Infinix's
 * TD4160 path); a board whose chip is loaded by Android into SRAM must be left alone
 * (TOUCH_NO_RESET, the lake FT8057M). The SPI bus and the report parser are the kernel driver's
 * job either way.
 */
static uint8_t touch_bring_up(void)
{
#if TOUCH_NO_RESET
	/*
	 * A chip of this board whose application Android loaded into SRAM: a reset pulse would take
	 * it away and leave the ROM bootloader behind. So no pulse -- but the line itself has to be
	 * released: LK leaves it low, and a chip held in reset drives nothing, which is exactly what
	 * the kernel read on 2 December (ten zeros for 0xa3, no matter what the bus did). High, a
	 * short wait, and the chip inside keeps its application.
	 */
	out("touch: " BOARD_TOUCH_NAME " on " BOARD_NAME ", no reset pulse (the application is in "
	    "SRAM, put there by Android); releasing the line\n");
	pin_mode_gpio(TOUCH_RESET_PIN);
	pin_output(TOUCH_RESET_PIN);
	pin_set(TOUCH_RESET_PIN, 1);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(TOUCH_RESET_BOOT_MS);
	out("touch: reset line is high (GPIO");
	out_dec(TOUCH_RESET_PIN);
	out(pin_get(TOUCH_RESET_PIN) ? ", reads high)\n" : ", still reads LOW)\n");
	return TCM_MODE_APPLICATION;
#else
	out("touch: " BOARD_TOUCH_NAME " on " BOARD_NAME ", reset GPIO");
	out_dec(TOUCH_RESET_PIN);
	out(" (");
	out_dec(TOUCH_RESET_LOW_MS);
	out(" ms low); its firmware is in the chip's own flash, nothing to download\n");
	touch_reset();
	out("touch: reset released, the controller boots by itself\n");
	return TCM_MODE_APPLICATION;
#endif
}

#endif /* TOUCH_NEEDS_FIRMWARE */

#if !TOUCH_NEEDS_FIRMWARE
/*
 * One chip-ID read, no reset and no handshake: exactly what the kernel's driver will do, a few
 * milliseconds earlier. The 2 December runs had the kernel read ten zero bytes for 0xa3, while
 * the loader's own probe (which runs before the eMMC ladder) reads the chip fine, so this says
 * which of the loader's later steps takes the bus down.
 */
static void ft_alive(const char *when)
{
	uint8_t tx[10], rx[10];

	memset(tx, 0, sizeof(tx));
	tx[0] = 0xa3;                   /* register: the application chip ID */
	tx[1] = 0xa0;                   /* read */
	tx[3] = 1;
	memset(rx, 0, sizeof(rx));
	spi_set_mode(SPI_MODE0);
	spi_setup();
	out("touch bus ");
	out(when);
	if (!spi_xfer(tx, rx, sizeof(tx))) {
		out(": the transfer did not run\n");
		return;
	}
	out(": 0xa3 reads ");
	for (unsigned i = 0; i < sizeof(rx); i++) {
		out_hex(rx[i]);
		out(" ");
	}
	out("\n");
}
#endif /* !TOUCH_NEEDS_FIRMWARE */

/* ---- the big cores' clock ---- */
/*
 * LK leaves the big cluster (Cortex-A75) at 1087 MHz with its rail at 800 mV. MediaTek's own table
 * for this chip (cpufreq_v1, mach/mt6768, "OPP table B") runs it at 1176 MHz at that very voltage,
 * so it goes there: no rail is touched. The cluster is still off while the loader runs -- XNU wakes
 * those cores later -- so nothing is executing on the PLL while it is reprogrammed.
 *
 * ARMPLL_CON1 (apmixedsys + 0x20c): bit 31 asks for the new value, bits 24..26 the post divider
 * (here /2), bits 0..21 the multiplier of 26 MHz / 2^14 -- the same write the vendor's GPU driver
 * makes to its PLL.
 */
#define APMIXED_BASE        0x1000c000ULL
#define ARMPLL_CON1         0x20c
#define BIG_MHZ             1176u

static void big_cores_clock(void)
{
	uint32_t before = rd32(APMIXED_BASE + ARMPLL_CON1), post = (before >> 24) & 7u;
	uint32_t pcw = (uint32_t)(((uint64_t)BIG_MHZ << post) * 16384u / 26u);

	if (post != 1 || (before & 0x3fffffu) >= pcw) {
		return;                         /* not what LK is known to leave: leave it alone */
	}
	wr32(APMIXED_BASE + ARMPLL_CON1, (1u << 31) | (post << 24) | pcw);
	__asm__ volatile("dsb sy");
	dbg_delay_us(20);
	out("big cores: ");
	out_dec((uint32_t)(((26ull * (before & 0x3fffffu)) >> 14) >> post));
	out(" -> ");
	out_dec((uint32_t)(((26ull * (rd32(APMIXED_BASE + ARMPLL_CON1) & 0x3fffffu)) >> 14) >> post));
	out(" MHz at the same 800 mV\n");
}

#if EMMC_PROBE
/*
 * The kernel's eMMC driver (bsd/dev/redwood_emmc.c) does not initialise the card: it expects LK
 * to have left MSDC0 powered, clocked, with the card selected and in the transfer state. On lake
 * the kernel's first read came back "command 0x200" -- that is bit 9, an *active* CMDTMO: the
 * controller waited for a response and heard none -- and the same request made here also got
 * CMDTMO while CMD13 (R1, no data) is answered. So commands get through, but the data commands do
 * not, which is what a controller left in DDR/HS400 with the card out of it looks like.
 *
 * The probe reads out the controller state, tries a CMD17 on the bus exactly as LK left it, and
 * then walks the card back out of HS400 by the JEDEC and Linux route:
 *
 *     stop the clock -> CMD0 (reset to 1 bit, default speed) -> CMD1 -> CMD2 -> CMD3 -> CMD7
 *     -> CMD16 (blklen 512) -> CMD9/CMD8, then HS_TIMING=BW=0 check, then CMD17 at 400 kHz, then
 *     the same at 25 MHz, and the GPT header is read at each step so the working state is named.
 *
 * CMD6 writes the card's EXT_CSD (HS_TIMING/BUS_WIDTH), which is the card's own state and nothing
 * on the flash; CMD0 resets it to the default. LK re-establishes HS400 on the next boot.
 *
 * Read only on the flash apart from that, which is what a handover to XNU needs: this is what the
 * kernel then reads xnusys through.
 */

static uint32_t emmc_buf[128] __attribute__((aligned(16)));

/* The controller's clock, bus width and pad delays: the numbers behind a failed read. */
static void emmc_show_cfg(const char *when)
{
	out("eMMC (");
	out(when);
	out("): CFG ");
	out_hex(rd32(MSDC0_BASE + MSDC_CFG));
	out(", SDC_CFG ");
	out_hex(rd32(MSDC0_BASE + SDC_CFG));
	out(", IOCON ");
	out_hex(rd32(MSDC0_BASE + MSDC_IOCON));
	out(", PAD_TUNE ");
	out_hex(rd32(MSDC0_BASE + MSDC_PAD_TUNE0));
	out(", STS ");
	out_hex(rd32(MSDC0_BASE + SDC_STS));
	out("\n");
}

/* CMD17 of block 1, the GPT header the kernel asks for first: "EFI PART" if it is there. */
static int emmc_block1(const char *when)
{
	memset(emmc_buf, 0, sizeof(emmc_buf));
	if (!msdc_read(1, 1, emmc_buf)) {
		out("eMMC CMD17 block 1 (");
		out(when);
		out("): ");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out(", data ");
		out_dec(msdc_data_done);
		out(" words, SDC_CFG ");
		out_hex(rd32(MSDC0_BASE + SDC_CFG));
		out("\n");
		return 0;
	}
	out("eMMC CMD17 block 1 (");
	out(when);
	out("): \"");
	for (uint32_t i = 0; i < 8; i++) {
		char c = ((const char *)emmc_buf)[i];
		out_putc(c >= 0x20 && c < 0x7f ? c : '.');
	}
	out("\"\n");
	return 1;
}

/* One init command: on failure it says which one and why, and the caller stops the ladder. */
static int emmc_init_cmd(uint32_t opcode, uint32_t arg, uint32_t rsp, const char *name)
{
	if (msdc_cmd(opcode, arg, rsp, name)) {
		return 1;
	}
	out("eMMC ");
	out(name);
	out(": ");
	out(msdc_last.what);
	out(", status ");
	out_hex(msdc_last.status);
	out("\n");
	return 0;
}

/* All four response words: for a 136-bit CID/CSD that is the whole thing, for R6/R1 the
 * first. Printed so a card that answers something unexpected can be named from the log. */
static void emmc_show_resp(const char *what)
{
	out("eMMC ");
	out(what);
	out(": RESP ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0));
	out(" ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP1));
	out(" ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP2));
	out(" ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP3));
	out("\n");
}

static int emmc_reinit(void)
{
	uint32_t ocr = 0, status, rca = 0;
	int ready = 0;

	out("eMMC: putting the card back to 1-bit default speed, as at power-on\n");

	if (!msdc_reset()) {
		out("eMMC: the controller did not reset\n");
		return 0;
	}
	msdc_bus_width(MSDC_BUS_1BIT);
	/* A controller reset zeroes SDC_CFG, and with it the data timeout: put back the fields LK
	 * had (8 bits is applied later by the ladder; DTOC 9 is what makes a slow data phase
	 * possible at 400 kHz). */
	msdc_set_bus_cfg(MSDC_BUS_1BIT, 9);
	if (!msdc_set_clock(0xff, 0)) {
		out("eMMC: the 400 kHz clock is not stable\n");
	}
	dbg_delay_ms(10);

	/* CMD0 is the JEDEC way out of HS400; it has no response, the controller just sends it. */
	if (!emmc_init_cmd(MMC_GO_IDLE, 0, CMD_RSP_NONE, "CMD0")) {
		return 0;
	}
	out("eMMC CMD0: the card is idle\n");

	/* CMD1 is answered while the card is still powering up; OCR bit 31 says it is ready. */
	for (uint32_t i = 0; i < 100; i++) {
		if (!msdc_cmd(MMC_SEND_OP_COND, 0x40ff8080u, CMD_RSP_R3, "CMD1")) {
			break;
		}		ocr = rd32(MSDC0_BASE + SDC_RESP0);
		if (ocr & (1u << 31)) {
			ready = 1;
			break;
		}
		dbg_delay_ms(10);
	}
	if (!ready) {
		out("eMMC CMD1: the card did not come back, OCR ");
		out_hex(ocr);
		out("\n");
		return 0;
	}
	out("eMMC CMD1: OCR ");
	out_hex(ocr);
	out("\n");

	/* CMD2's 128-bit CID: RESP0 is its last word, so the manufacturer is its top byte. The
	 * whole CID goes to the log so the card can be named from a datasheet. */
	if (!emmc_init_cmd(MMC_ALL_SEND_CID, 0, CMD_RSP_R2, "CMD2")) {
		return 0;
	}
	emmc_show_resp("CMD2: CID");
	out("eMMC CMD2: CID read, manufacturer ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0) >> 24);
	out("\n");

	/* In identification mode the card has no address yet, so a status request at RCA 0
	 * should go unanswered; if it is answered, the state bits say where the card thinks
	 * it is. Cheap, and it tells the two apart in the log. */
	if (emmc_init_cmd(MMC_SEND_STATUS, 0, CMD_RSP_R1, "CMD13 at RCA 0")) {
		status = rd32(MSDC0_BASE + SDC_RESP0);
		out("eMMC CMD13 at RCA 0: status ");
		out_hex(status);
		out(", state ");
		out_dec((status >> 9) & 0xfu);
		out("\n");
	} else {
		out("eMMC CMD13 at RCA 0: no answer, as it should be\n");
	}

	/*
	 * CMD3 for an MMC is SET_RELATIVE_ADDR and answers R1, not R6: R6 belongs to the SD
	 * protocol, where the card picks the address itself and reports it back. On an MMC the
	 * host picks it, and R1's bits 31:16 are device status, not an address -- reading an RCA
	 * out of them is what produced "RCA 64" in the 17 November run, and then a CMD9 that could
	 * not be answered. So the address is the one asked for, and CMD13 at it is the proof that
	 * the card took it.
	 */
	if (!emmc_init_cmd(MMC_SET_RCA, 1u << 16, CMD_RSP_R1, "CMD3")) {
		return 0;
	}
	rca = 1;
	out("eMMC CMD3: asked for RCA ");
	out_dec(rca);
	out(", R1 status ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0));
	out("\n");
	if (!emmc_init_cmd(MMC_SEND_STATUS, rca << 16, CMD_RSP_R1, "CMD13 at the new RCA")) {
		out("eMMC: the card does not answer at RCA ");
		out_dec(rca);
		out("\n");
		return 0;
	}
	status = rd32(MSDC0_BASE + SDC_RESP0);
	out("eMMC CMD13: status ");
	out_hex(status);
	out(", state ");
	out_dec((status >> 9) & 0xfu);
	out((((status >> 9) & 0xfu) == 4) ? " (transfer)\n" : " (not transfer)\n");

	if (!emmc_init_cmd(MMC_SEND_CSD, rca << 16, CMD_RSP_R2, "CMD9")) {
		return 0;
	}
	emmc_show_resp("CMD9: CSD");
	/* R1 rather than R1b: the response is the same 48 bits, and the card's DAT0 busy time is
	 * covered by the delay below and by CMD16 being answered only once it is in transfer. */
	if (!emmc_init_cmd(MMC_SELECT_CARD, rca << 16, CMD_RSP_R1, "CMD7")) {
		return 0;
	}
	dbg_delay_ms(2);
	/*
	 * CMD16 is SET_BLKLEN, which exists for SD cards only: an MMC's block length is always
	 * 512 and the command is not valid there (Linux's mmc_set_blocklen() is never called on
	 * mmcblk). Asking for it on an eMMC leaves the card in an error state, and every command
	 * after it comes back with status 0x200 -- which is what the CMD9 after this failed with in
	 * the 17 November run. So it is not sent.
	 */
	if (!emmc_init_cmd(MMC_SEND_STATUS, rca << 16, CMD_RSP_R1, "CMD13")) {
		return 0;
	}
	status = rd32(MSDC0_BASE + SDC_RESP0);
	out("eMMC: the card is selected, status ");
	out_hex(status);
	out(", state ");
	out_dec((status >> 9) & 0xfu);
	out("\n");
	return ((status >> 9) & 0xfu) == 4;     /* 4: transfer, ready for data */
}

/* The card's EXT_CSD: its own timing and bus width (bytes 185, 183), read with CMD8 once the card
 * is in the transfer state. CMD8 is an ADTC command in the vendor's encoding, so it carries the
 * data-type bit as well as R1 -- without it the controller treats the command as having no data
 * phase and the 512 bytes are never fetched. */
static uint8_t emmc_extcsd[512] __attribute__((aligned(16)));

static void emmc_show_extcsd(void)
{
	if (!msdc_data_read(MMC_SEND_EXT_CSD, 0, CMD_RSP_R1 | CMD_DTYPE_SINGLE, 1, emmc_extcsd)) {
		out("eMMC CMD8 (EXT_CSD): ");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out("\n");
		return;
	}
	out("eMMC EXT_CSD: HS_TIMING ");
	out_dec(emmc_extcsd[185] & 0xf);
	out(", BUS_WIDTH ");
	out_dec(emmc_extcsd[183] & 0xf);
	out(", CARD_TYPE ");
	out_hex(emmc_extcsd[196]);
	out(", REV ");
	out_dec(emmc_extcsd[192]);
	out("\n");
}

/* Ask the card itself for HS_TIMING = 0 (default speed) with CMD6, the written twin of the check
 * above. Argument as Linux's mmc_switch(): access 3 (write byte) at bits 25:24, index at 23:16,
 * value at 15:8, cmd set at 7:0 -- so index 185 (HS_TIMING), value 0. */
static int emmc_switch_default(void)
{
	uint32_t arg = (3u << 24) | (185u << 16) | (0u << 8) | 0u;

	if (!emmc_init_cmd(MMC_SWITCH, arg, CMD_RSP_R1B, "CMD6 HS_TIMING=0")) {
		return 0;
	}
	out("eMMC CMD6: HS_TIMING 0 accepted, status ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0));
	out("\n");
	return 1;
}

/*
 * The same write with value 1: high speed, the timing that allows 52 MHz where default speed stops
 * at 26. The card's own limit is what decides; the controller follows with the divider.
 */
static int
emmc_switch_highspeed(void)
{
	uint32_t arg = (3u << 24) | (185u << 16) | (1u << 8) | 0u;

	if (!emmc_init_cmd(MMC_SWITCH, arg, CMD_RSP_R1B, "CMD6 HS_TIMING=1")) {
		return 0;
	}
	out("eMMC CMD6: HS_TIMING 1 accepted, status ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0));
	out("\n");
	return 1;
}

/* CMD6, BUS_WIDTH: 0 = 1 bit, 1 = 4 bits, 2 = 8 bits (EXT_CSD byte 183). The card is told first
 * and the controller follows, the order Linux's mmc_select_bus_width() uses: CMD6 is answered on
 * DAT0 during the command phase, so it does not matter that the other lines are not in use yet,
 * and switching the controller before the card would leave the card answering on one line into a
 * controller that is sampling eight. */
static int emmc_switch_bus(uint32_t width)
{
	/* EXT_CSD byte 183 takes 0 (1 bit), 1 (4 bits) or 2 (8 bits) -- not the width itself: with
	 * 4 or 8 there the card refuses the switch and stays on one line, while the controller goes
	 * to four or eight and reads nothing but CRC errors (the 22 November runs, "status 0x8000,
	 * data 0 words"). */
	uint32_t value = width == 8 ? 2u : width == 4 ? 1u : 0u;
	uint32_t arg = (3u << 24) | (183u << 16) | (value << 8);

	if (!emmc_init_cmd(MMC_SWITCH, arg, CMD_RSP_R1B, "CMD6 BUS_WIDTH")) {
		return 0;
	}
	/* The switch takes effect after the response; the controller follows the card. SDC_CFG came
	 * back with a controller reset, so its data-timeout field is set here too. */
	msdc_set_bus_cfg(width == 8 ? MSDC_BUS_8BIT : width == 4 ? MSDC_BUS_4BIT : MSDC_BUS_1BIT, 9);
	dbg_delay_ms(2);
	out("eMMC CMD6: BUS_WIDTH ");
	out_dec(value);
	out(" (");
	out_dec(width);
	out(" lines) accepted, status ");
	out_hex(rd32(MSDC0_BASE + SDC_RESP0));
	out("\n");
	return 1;
}

/*
 * The clock and bus-width ladder. A card left at HS400 cannot be read at 400 kHz on one line (that
 * is about 14 hours for the 2.5 GB the kernel wants), so once the card is out of HS400 the probe
 * walks the width and speed up, checking a real CMD17 at every step and stopping at the highest
 * state that works. The state it stops in is the state the kernel's driver inherits.
 *
 * Two rules here come straight from Linux's drivers/mmc/host/mtk-sd.c, and the 22 November run
 * shows what happens without them:
 *
 *  1. After ANY failed command or data phase the controller is reset (msdc_reset_hw() in
 *     msdc_cmd_done() and msdc_data_xfer_done(); msdc_request_done() does it for host->error).
 *     Without it the next command comes back "controller busy, status 0x100001" -- which is
 *     exactly what the 8-bit read left behind, and it made CMD6 BUS_WIDTH 1 fail too, so the
 *     ladder gave up and printed "not readable even at 392 kHz on one line" while one line was
 *     in fact fine. Worse, that early return meant 25 MHz on one line was never tried at all,
 *     and that alone is 64 times the 392 kHz it settled for.
 *
 *  2. A width change is undone on the card as well as the controller when the read fails: a card
 *     told "8 bits" while the bus is driven one bit cannot be talked to at all.
 */
static uint32_t emmc_width_now = 1;     /* what the card and SDC_CFG are set to */
static uint32_t emmc_best_div = 0xff;   /* the divider the ladder proved: 0xff 392 kHz, 4 = 25 MHz, 2 = 50 MHz */

/* The divider, in the words the log uses. The parent is 100 MHz: 0xff is 392 kHz, 4 is 25, 2 is 50. */
static const char *
emmc_clock_name(uint32_t div)
{
	return div == 2 ? "50 MHz" : div == 4 ? "25 MHz" : "392 kHz";
}

/*
 * One rung: a clean controller, this width and divider, then a real CMD17 as the proof.
 *
 * "Proof" is the GPT header arriving whole -- all 128 words of it -- and not merely the absence
 * of an error bit. The 22 November run showed why: at 4 and 8 bits the data phase ends with
 * DATCRCERR (0x8000) even though every byte arrived, and a check that treats that as a failure
 * threw away a working 25 MHz bus. A CRC error on a *read* is a sampling-window complaint, and
 * the window is what PAD_TUNE is for; whether the bytes are right is answered by the bytes.
 */
static int
emmc_rung(const char *name, uint32_t width, uint32_t div)
{
	msdc_reset();                   /* whatever the previous rung left behind */
	msdc_set_bus_cfg(width == 8 ? MSDC_BUS_8BIT : width == 4 ? MSDC_BUS_4BIT : MSDC_BUS_1BIT, 9);
	if (!msdc_set_clock(div, 0)) {
		out("eMMC: the clock is not stable at ");
		out(name);
		out("\n");
		return 0;
	}
	dbg_delay_ms(2);

	memset(emmc_buf, 0, sizeof(emmc_buf));
	/*
	 * The return value of msdc_read() is deliberately not the test: a data phase that ends with
	 * DATCRCERR still delivers every byte, and that is what the 22 November run showed
	 * ("transfer end, status 0x8000, data 128 words"). msdc_read() reports that as a failure, so
	 * asking it alone threw away a working 25 MHz bus. The proof is the bytes themselves: the
	 * buffer was zeroed, so a read that delivered nothing cannot look like the header.
	 */
	(void)msdc_read(1, 1, emmc_buf);
	if (memcmp_n((const uint8_t *)emmc_buf, "EFI PART", 8) == 0) {
		out("eMMC CMD17 block 1 (");
		out(name);
		out("): \"EFI PART\"");
		if (msdc_last.status & INT_DATCRCERR) {
			out(" (with DATCRCERR, but the header is whole)");
		}
		out("\n");
		return 1;
	}
	/* the bytes are not the header (or none arrived): say what came, so the next run can tell them apart */
	out("eMMC CMD17 block 1 (");
	out(name);
	out("): ");
	out(msdc_last.what ? msdc_last.what : "wrong data");
	out(", status ");
	out_hex(msdc_last.status);
	out(", data ");
	out_dec(msdc_data_done);
	out(" words\n");
	return 0;
}

/* Tell the card a new width with CMD6 and let the controller follow; on failure both go back. */
static int
emmc_set_width(uint32_t width)
{
	if (width == emmc_width_now) {
		return 1;
	}
	if (!emmc_switch_bus(width)) {
		/* the CMD6 did not go through: neither side changed */
		return 0;
	}
	emmc_width_now = width;
	return 1;
}

static void emmc_ladder(void)
{
	emmc_best_div = 0xff;

	/* Where the reset left us: one line at 392 kHz, proved. */
	if (!emmc_rung("1 bit, 392 kHz", 1, 0xff)) {
		out("eMMC: not readable even at 392 kHz on one line\n");
		return;
	}
	emmc_width_now = 1;

	/*
	 * The clock first, at the width that already works. 25 MHz on one line is 64 times what
	 * the probe settled for on 22 November, and it needs nothing but a divider.
	 */
	if (emmc_rung("1 bit, 25 MHz", 1, 4)) {
		emmc_best_div = 4;
		out("eMMC: the card reads at 25 MHz on one line\n");
	} else {
		out("eMMC: 25 MHz did not work on one line; staying at 392 kHz\n");
	}

	/*
	 * Then the widths, at whatever clock just proved itself. 4 bits is tried before 8: it is
	 * the step that works on most cards, and a failure there says nothing about 8.
	 *
	 * After a width change that does not hold, msdc_reset() is not enough: it resets the
	 * CONTROLLER, while the card is left having sent a data phase it believes finished, and the
	 * next CMD17 on one line comes back as 128 words of something that is not the header (23
	 * November, twice). So the card is brought up again from CMD0 -- emmc_reinit(), the same
	 * ladder the probe uses at the start -- and the clock that had been proved is set again after
	 * it, because CMD0 drops the card to default speed.
	 */
	for (int i = 0; i < 2; i++) {
		uint32_t width = i == 0 ? 4 : 8;
		int ok;

		if (!emmc_set_width(width)) {
			out("eMMC: CMD6 BUS_WIDTH ");
			out_dec(width);
			out(" did not go through\n");
			ok = 0;
		} else {
			out("eMMC: trying ");
			out_dec(width);
			out(" bits at ");
			out(emmc_clock_name(emmc_best_div));
			out("\n");
			ok = emmc_rung(width == 4 ? "4 bit" : "8 bit", width, emmc_best_div);
			if (ok) {
				out("eMMC: the card reads ");
				out_dec(width);
				out("-bit at ");
				out(emmc_clock_name(emmc_best_div));
				out("\n");
				continue;
			}
			out("eMMC: ");
			out_dec(width);
			out(" bits did not hold; the card and the bus go back to one line\n");
		}

		/*
		 * Bring the card up from CMD0 rather than nudging the width back: a card that answered
		 * a failed data phase is not in the state a CMD6 can be trusted to fix.
		 */
		if (!emmc_reinit()) {
			out("eMMC: the card did not come back after ");
			out_dec(width);
			out(" bits\n");
			emmc_best_div = 0xff;
			emmc_width_now = 1;
			continue;
		}
		emmc_width_now = 1;
		/* CMD0 left it at default speed: put the clock back to what was proved, and say if it holds */
		if (!emmc_rung("1 bit again", 1, emmc_best_div)) {
			emmc_best_div = 0xff;
			(void)emmc_rung("1 bit, 392 kHz again", 1, 0xff);
		}
	}

	/*
	 * Then the faster timing. Default speed tops out at 26 MHz; high speed (HS_TIMING = 1, EXT_CSD
	 * byte 185) is what allows 52, and 50 is the divider's next step down from 25 (2 instead of 4
	 * off the 100 MHz parent). The card is told first and the read at the wider bus is the proof;
	 * if it does not come back whole, both go back to the timing and clock that did.
	 */
	if (emmc_width_now == 4 || emmc_width_now == 8) {
		uint32_t width = emmc_width_now;

		if (emmc_switch_highspeed()) {
			if (emmc_rung("50 MHz", width, 2)) {
				emmc_best_div = 2;
				out("eMMC: the card reads at 50 MHz\n");
			} else {
				out("eMMC: 50 MHz did not hold; back to 25 MHz\n");
				(void)emmc_switch_default();
				if (!emmc_rung("25 MHz again", width, 4)) {
					out("eMMC: 25 MHz did not hold either; the card is brought up again\n");
					(void)emmc_reinit();
					emmc_width_now = 1;
					emmc_best_div = 0xff;
					(void)emmc_rung("1 bit", 1, 0xff);
				}
			}
		} else {
			out("eMMC: the card did not take HS_TIMING=1; staying at 25 MHz\n");
		}
	}
}

static void emmc_probe(void)
{
	uint32_t cfg = rd32(MSDC0_BASE + MSDC_CFG);

	out("\neMMC (MSDC0) before XNU: CFG ");
	out_hex(cfg);
	out(cfg & MSDC_CFG_CKPDN ? ", clock on" : ", clock OFF");
	out(cfg & MSDC_CFG_CKSTB ? ", stable" : ", NOT stable");
	out(cfg & MSDC_CFG_CKDRVEN ? ", clock driven" : ", clock NOT driven");
	out(cfg & MSDC_CFG_MODE ? ", MMC" : ", SD");
	out(cfg & MSDC_CFG_PIO ? ", PIO" : ", DMA");
	out(", CKDIV ");
	out_dec((cfg >> 8) & 0xfffu);
	out(", CKMOD ");
	out_dec((cfg >> 20) & 3u);
	out(cfg & MSDC_CFG_HS400_CK_MODE_EXTRA ? ", HS400 clock" : "");
	out(", PS ");
	out_hex(rd32(MSDC0_BASE + MSDC_PS));
	out(", SDC_CFG ");
	out_hex(rd32(MSDC0_BASE + SDC_CFG));
	out(", STS ");
	out_hex(rd32(MSDC0_BASE + SDC_STS));
	out(", INT ");
	out_hex(rd32(MSDC0_BASE + MSDC_INT));
	out("\n");

	if (!(cfg & MSDC_CFG_CKPDN)) {
		out("eMMC: the card clock is off; turning it on\n");
		wr32(MSDC0_BASE + MSDC_CFG, cfg | MSDC_CFG_CKPDN);
		__asm__ volatile("dsb sy");
		dbg_delay_ms(10);
	}
	if (!(rd32(MSDC0_BASE + MSDC_CFG) & MSDC_CFG_CKSTB)) {
		/*
		 * The gates are not touched: writing 0xffffffff to a whole group closed clocks that
		 * were running, and the eMMC was one of them (25 November, the phone went down at
		 * boot). A clock that is not stable here is reported, not forced.
		 */
		out("eMMC: the card clock is not stable (gates left alone)\n");
	}

	/* What LK left: status is answered, the block read times out. */
	if (msdc_wait_idle()) {
		if (emmc_init_cmd(MMC_SEND_STATUS, 1u << 16, CMD_RSP_R1, "CMD13 (as LK left it)")) {
			out("eMMC CMD13: the card answered, status ");
			out_hex(rd32(MSDC0_BASE + SDC_RESP0));
			out("\n");
		}
	} else {
		out("eMMC: the controller is busy, STS ");
		out_hex(rd32(MSDC0_BASE + SDC_STS));
		out("\n");
	}
	/* Was a stuck interrupt already latched before this run touches anything? reading it clears
	 * it, so this is the one chance to see it. */
	out("eMMC INT before the read: ");
	out_hex(rd32(MSDC0_BASE + MSDC_INT));
	out(", data ");
	out_dec(msdc_data_done);
	out(" words\n");
	emmc_block1("as LK left it");
	out("eMMC CMD17 left ");
	out_dec(msdc_data_done);
	out(" words, last ");
	out(msdc_last.what ? msdc_last.what : "ok");
	out("\n");

	/* The card's own timing, if CMD8 gets through: the other half of the mismatch. */
	emmc_show_extcsd();

	if (!emmc_reinit()) {
		out("eMMC: the card was not brought back; left as it was\n");
		emmc_block1("after the failed reset");
		emmc_show_cfg("after the probe");
		return;
	}
	emmc_show_extcsd();

	if (!emmc_block1("1 bit, 392 kHz")) {
		/* CMD17 fails even now: the card may still be in HS_TIMING 1 from before CMD1,
		 * so ask it for default speed explicitly and try again. */
		out("eMMC: asking the card for default speed (CMD6)\n");
		if (emmc_switch_default()) {
			emmc_block1("after CMD6 HS_TIMING=0");
		}
	}

	emmc_ladder();
	emmc_show_extcsd();

	/*
	 * Whatever the ladder ended on is what XNU gets: the driver in the kernel
	 * (bsd/dev/redwood_emmc.c) initialises nothing and reads through MSDC0 exactly as it is
	 * left here, so the speed the ladder proved is the speed the boot gets.
	 *
	 * Until 22 November this block threw that away: it reset the controller and set one line at
	 * 392 kHz "for XNU", so a ladder that had found 25 MHz was undone on the last line of the
	 * probe, and every run after it read the system image at 45 KB/s. It is only a fallback
	 * now, for the case where the ladder could not leave anything readable behind.
	 */
	msdc_reset();
	msdc_set_bus_cfg(emmc_width_now == 8 ? MSDC_BUS_8BIT :
	    emmc_width_now == 4 ? MSDC_BUS_4BIT : MSDC_BUS_1BIT, 9);
	msdc_set_clock(emmc_best_div, 0);
	dbg_delay_ms(10);
	if (emmc_block1("left for XNU")) {
		out("eMMC: left for XNU at ");
		out_dec(emmc_width_now);
		out(" bit, ");
		out(emmc_clock_name(emmc_best_div));
		out("\n");
	} else {
		/* the ladder's state did not survive being re-applied: go back to what is certain */
		out("eMMC: WARNING the ladder's state does not read; back to 392 kHz on one line\n");
		msdc_reset();
		msdc_set_bus_cfg(MSDC_BUS_1BIT, 9);
		msdc_set_clock(0xff, 0);
		dbg_delay_ms(10);
		emmc_width_now = 1;
		emmc_best_div = 0xff;
		if (emmc_block1("left for XNU")) {
			out("eMMC: left readable at 392 kHz on one line\n");
		} else {
			out("eMMC: WARNING the state left for XNU does not read\n");
		}
	}
	emmc_show_cfg("after the probe");
}
#endif /* EMMC_PROBE */

static void __attribute__((noreturn)) run_xnu(void)
{
	struct payload_info pi;
	struct xnu_syms s;

	if (!parse_payload(&pi)) {
		out("ERROR: no XNU payload in this image\n");
		dbg_delay_ms(5000);
		chain_android();
	}
	out("XNU kernel ");
	out_dec(pi.kernel_size);
	out(" bytes, ramdisk ");
	out_dec(pi.ramdisk_size);
	out(" bytes\n");

	const struct mach_header_64 *mh = (const struct mach_header_64 *)pi.kernel;
	uint64_t vm_hi = 0, entry_va = 0, entry_off = 0;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *sg = (const void *)lc;
			if (sg->vmsize == 0) {
				continue;
			}
			if (sg->vmaddr + sg->vmsize > vm_hi) {
				vm_hi = sg->vmaddr + sg->vmsize;
			}
			uint64_t dst_pa = kva_to_pa(sg->vmaddr);
			memset((void *)dst_pa, 0, sg->vmsize);
			memcpy((void *)dst_pa, pi.kernel + sg->fileoff, sg->filesize);
		} else if (lc->cmd == LC_UNIXTHREAD) {
			entry_va = ((const uint64_t *)((const uint8_t *)lc + 16))[32];
		} else if (lc->cmd == LC_MAIN) {
			/* LLVM's ld64.lld writes LC_MAIN (a file offset) where Apple's ld64 writes
			 * LC_UNIXTHREAD (the address); a kernel linked with it needs this branch. */
			entry_off = *(const uint64_t *)((const uint8_t *)lc + 8);
		}
	}
	if (!entry_va && entry_off) {
		lc = (const struct load_command *)(mh + 1);
		for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
			const struct segment_command_64 *sg = (const void *)lc;
			if (lc->cmd == LC_SEGMENT_64 && entry_off >= sg->fileoff &&
			    entry_off < sg->fileoff + sg->filesize) {
				entry_va = sg->vmaddr + (entry_off - sg->fileoff);
				break;
			}
		}
	}
	out("kernel at ");
	out_hex(kva_to_pa(0xfffffff007004000ULL));
	out(", entry ");
	out_hex(kva_to_pa(entry_va));
	out("\n");

	find_syms(pi.kernel, &s);
	xsyms = s;
	xkernel = pi.kernel;

	/* XNU's console colors (32 bpp column) opaque. */
	if (s.vc_colors) {
		volatile uint32_t *c = (volatile uint32_t *)kva_to_pa(s.vc_colors);
		for (int i = 0; i < 8; i++) {
			c[i * 4 + 2] |= 0xff000000u;
		}
		out("vc_colors: alpha set\n");
	}

	/*
	 * This kernel's serial console is a PL011 driver (vmapple_uart): its transmit_ready waits
	 * for a flag the MediaTek UART does not have, so "serial=3" hangs there forever. Make
	 * transmit_ready return 1 and transmit_data do nothing; kprintf then reaches loader_log
	 * (and mt6577_uart_putc, which the kernel calls as well and which drives this UART right).
	 */
	if (s.uart_tx_ready && s.uart_tx_data) {
		volatile uint32_t *r = (volatile uint32_t *)kva_to_pa(s.uart_tx_ready);
		volatile uint32_t *d = (volatile uint32_t *)kva_to_pa(s.uart_tx_data);
		r[0] = 0x52800020u; /* mov w0, #1 */
		r[1] = 0xd65f03c0u; /* ret        */
		d[0] = 0xd65f03c0u; /* ret        */
		/*
		 * ... and the byte itself goes to loader_log_putc, which keeps it in the kernel's log
		 * buffer: that is how anything the first programs print reaches us at all. (This
		 * build of loader_log_putc calls nothing, so there is no way back round.)
		 */
		if (s.log_putc) {
			int64_t rel = (int64_t)(s.log_putc - s.uart_tx_data) >> 2;

			if (rel >= -(1 << 25) && rel < (1 << 25)) {
				d[0] = 0x14000000u | ((uint32_t)rel & 0x03ffffffu);
			}
		}
		/* and no input: the kernel's serial keyboard would otherwise read this UART's
		 * receive register, which here is another register entirely, for ever. */
		if (s.uart_rx_ready) {
			volatile uint32_t *rx = (volatile uint32_t *)kva_to_pa(s.uart_rx_ready);
			rx[0] = 0x52800000u; /* mov w0, #0 */
			rx[1] = 0xd65f03c0u; /* ret        */
		}
		out("vmapple_uart: transmit_ready patched, transmit_data -> loader_log_putc, receive off\n");
	}

	/*
	 * Everything userland writes to /dev/console goes through uart_putc_options, the console's
	 * own putc; on this phone that is a PL011 driver writing into nothing. Send it to
	 * loader_log_putc instead (same argument, a character in w0), which keeps the byte in the
	 * kernel's log buffer and puts it out of the MediaTek UART as well. Without it the first
	 * programs have no voice at all.
	 *
	 * uart_putc -- kprintf's way out -- is NOT patched: the kernel's serial_putc_crlf() calls
	 * loader_log_putc itself (xnu/hakios.patch, pexpert/arm/pe_kprintf.c), so patching it too
	 * made every line arrive twice, interleaved with itself ("[ ok ] fork[ ok ] fork").
	 * Likewise uart_putc_options must not be double-counted: one patch, one line.
	 */
	if (s.log_putc && s.uart_putc_options) {
		volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(s.uart_putc_options);
		int64_t rel = (int64_t)(s.log_putc - s.uart_putc_options) >> 2;

		if (rel >= -(1 << 25) && rel < (1 << 25)) {
			at[0] = 0x14000000u | ((uint32_t)rel & 0x03ffffffu); /* b loader_log_putc */
			out("uart_putc_options -> loader_log_putc\n");
		}
	}

	/*
	 * EOImode is per processor, and gic_fix_eoimode() below only reaches the one this code runs
	 * on. Every other core comes out of PSCI CPU_ON with the bit set again, takes one timer
	 * interrupt and goes deaf: with four cores iOS crawled on the one that worked, and the
	 * kernel's own heartbeat beat 3 times in 840 seconds.
	 *
	 * Each core calls gic_v3_irq_cpu_init() for itself, and in it writes zero to ICC_BPR1_EL1.
	 * That instruction becomes a write of zero to ICC_CTLR_EL1, which clears EOImode (and CBPR,
	 * which wants to be zero anyway). What is given up is BPR1 = 0, the preemption grouping,
	 * which keeps its reset value -- a small thing beside a core whose timer never fires again.
	 */
	if (s.gic_cpu_init) {
		volatile uint32_t *at = (volatile uint32_t *)kva_to_pa(s.gic_cpu_init);
		int done = 0;

		for (int i = 0; i < 256 && !done; i++) {
			if (at[i] == 0xd518cc7fu) {          /* msr ICC_BPR1_EL1, xzr */
				at[i] = 0xd518cc9fu;         /* msr ICC_CTLR_EL1, xzr */
				done = 1;
			}
		}
		out(done ? "gic_v3_irq_cpu_init: every core clears EOImode\n" :
		    "gic_v3_irq_cpu_init: the BPR1 write is not where it was -- EOImode stays set\n");
	}

	/* Have XNU come back here on a panic or an early exception. */
	if (s.stub_slot) {
		volatile uint64_t *slot = (volatile uint64_t *)kva_to_pa(s.stub_slot);
		if (slot[0] == 0x545352444c554e58ULL) { /* "XNULDRST" */
			slot[1] = (uint64_t)xnu_return_stub;
			slot[2] = XNU_CHECKPOINT;
			slot[3] = XNU_SLIDE;
			out("return stub at ");
			out_hex(slot[1]);
			out("\n");
		}
	}

	uint64_t kern_hi = (kva_to_pa(vm_hi) + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	if (rd_size) {
		memset((void *)rd_pa, 0, rd_size);
		memcpy((void *)rd_pa, pi.ramdisk, pi.ramdisk_size);
	}
	/* and the big one off the flash, if it is there (with XNU_ROOT_EMMC the kernel reads it itself) */
	uint64_t sys_size = XNU_ROOT_EMMC ? 0 : load_system_image();
	uint64_t sys_pa = sys_size ? SYSTEM_PA : 0;
	uint64_t sys_span = (sys_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);

	uint64_t dt_pa = sys_size ? sys_pa + sys_span : rd_pa + rd_size;
	uint32_t dt_len = build_device_tree(dt_pa, rd_pa, rd_size, sys_pa, sys_span);
	uint64_t ba_pa = (dt_pa + dt_len + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	struct boot_args *ba = (struct boot_args *)ba_pa;
	memset(ba, 0, sizeof(*ba));
	ba->revision = 2;
	ba->version = 2;
	ba->physBase = XNU_PHYS_BASE;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->memSize = XNU_MEM_SIZE;
	ba->memSizeActual = XNU_MEM_SIZE;
	ba->topOfKernelData = top;
	ba->deviceTreeP = dt_pa - XNU_SLIDE;
	ba->deviceTreeLength = dt_len;
	ba->video.v_baseAddr = fb_base;
	ba->video.v_display = XNU_VERBOSE ? 0 : 1; /* 0: the kernel's text console, 1: for iOS to draw */
	ba->video.v_rowBytes = fb_pitch;
	ba->video.v_width = PANEL_W;
	ba->video.v_height = PANEL_H;
	ba->video.v_depth = 32;
	memcpy(ba->commandLine, XNU_BOOT_ARGS, sizeof(XNU_BOOT_ARGS));

	out("md0 ");
	out_hex(sys_size ? sys_pa : rd_pa);
	out(sys_size ? " (the system image), md1 " : XNU_ROOT_EMMC ? " is none: md1 (root.packfs), the system image on the eMMC" :
	    " (root.packfs only)");
	if (sys_size) {
		out_hex(rd_pa);
	}
	out("\nboot-args: " XNU_BOOT_ARGS "\nframebuffer ");
	out_hex(fb_base);
	out(" pitch ");
	out_dec(fb_pitch);
	out(", XNU memory ");
	out_hex(XNU_PHYS_BASE);
	out("+");
	out_hex(XNU_MEM_SIZE);
	out("\n");
	display_alpha_off();

	if (XNU_WDT_SECONDS) {
		uint32_t t = XNU_WDT_SECONDS > 31 ? 31 : XNU_WDT_SECONDS;
		marker_set(MARK_RUNNING);
		wr32(TOPRGU_LENGTH, ((t * 32768u / 512u) << 5) | 0x8u);
		wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
		wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);
		out("watchdog: back to Android in ");
		out_dec(t);
		out(" s\n");
	} else {
		marker_set(0);
	}
	/* The timers XNU will use: a virtual counter offset by EL2 (MediaTek's GenieZone) would
	 * leave its deadlines forever in the future, and the kernel idle with nothing to wake it. */
	{
		uint64_t pct, vct, frq, kctl, pfr0;
		__asm__ volatile("isb; mrs %0, cntpct_el0; mrs %1, cntvct_el0; mrs %2, cntfrq_el0;"
		    "mrs %3, cntkctl_el1; mrs %4, id_aa64pfr0_el1"
		    : "=r"(pct), "=r"(vct), "=r"(frq), "=r"(kctl), "=r"(pfr0));
		out("timers: CNTPCT ");
		out_hex(pct);
		out(" CNTVCT ");
		out_hex(vct);
		out(" delta ");
		out_hex(pct - vct);
		out(" CNTFRQ ");
		out_dec(frq);
		out(" CNTKCTL ");
		out_hex(kctl);
		out(" EL2 ");
		out_dec((pfr0 >> 8) & 0xf);
		out("\n");
	}

	{
		uint32_t mhz = cpu_mhz();

		out("this core is running at ");
		if (mhz) {
			out_dec(mhz);
			out(" MHz\n");
		} else {
			out("a speed its cycle counter will not say\n");
		}
	}

	/* must happen on the core the kernel runs on, and before it sets its GIC up */
	gic_fix_eoimode();
#if TIMER_PROBE
	timer_probe();
#endif
	watcher_start();
	/*
	 * The touch screen, while there is still a console to complain to. On the Infinix the
	 * controller (TD4160) keeps its firmware in RAM and has to be handed it here: the kernel is
	 * a bad place to do it from, it would have to carry those hundred kilobytes itself. On the
	 * POCO C75 (FT8057M) the firmware is in the chip's own flash, so only the reset pulse is
	 * owed here and the bus is the kernel driver's (ft8057_tcm.c).
	 */
	touch_bring_up();
#if !TOUCH_NEEDS_FIRMWARE
	ft_alive("after the touch step");
#endif
	big_cores_clock();
#if !TOUCH_NEEDS_FIRMWARE
	ft_alive("after the big cores' clock");
#endif
	/*
	 * Nothing of ours is left on the panel: iOS paints only what it draws, and where it does not
	 * reach, what LK wrote there stays -- its "Orange State: your device has been unlocked"
	 * showed through the home screen.
	 */
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	for (uint64_t at = fb_base; at < fb_base + (uint64_t)PANEL_H * fb_pitch; at += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(at));
	}
	__asm__ volatile("dsb sy");
#if !TOUCH_NEEDS_FIRMWARE
	ft_alive("after the framebuffer clear");
#endif
#if EMMC_PROBE
	emmc_probe();
#endif
#if !TOUCH_NEEDS_FIRMWARE
	ft_alive("after the eMMC ladder");
#endif
	/* Read-only, and the last word before the kernel: the same two registers the probe prints,
	 * where SPI0's clock mux is 0x1000101 (syspll3_d2, 109.2 MHz) and CG1_STA's bit 1 is clear
	 * while the gate is open. If the kernel's first transfer afterwards still moves no byte,
	 * these two lines say whether the clock changed between the probe and the jump. */
	out("SPI0 before XNU: clock mux ");
	out_hex(rd32(TOPCKGEN_BASE + CLK_CFG_2));
	out(" CG1_STA ");
	out_hex(rd32(INFRACFG_BASE + 0x98));
	out(" CFG2 ");
	out_hex(rd32(TOUCH_SPI_BASE + 0x28));
	out("\n");
#if !TOUCH_NEEDS_FIRMWARE
	/*
	 * And the bus itself, milliseconds before the kernel gets it: the same transfer the driver
	 * makes first. If this shows the ID and the kernel's does not, the state changes across the
	 * jump; if it shows zeros, the loader has already lost the chip.
	 */
	ft_alive("right before XNU");
#endif
	out("Jumping to XNU...\n");
	/*
	 * And clear it once more, after the last line this program draws: every message printed after
	 * the clear above (the eMMC's, the SPI0 check, this one) sits on the panel, and with fbfit=3
	 * the picture does not cover the panel's top eight rows -- the 6 December run left "rdar" and
	 * a version string up there, the tail of "Darwin Kernel Version ...". Nothing of ours is shown
	 * from here on: iOS paints its own picture over the rest.
	 */
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	for (uint64_t at = fb_base; at < fb_base + (uint64_t)PANEL_H * fb_pitch; at += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(at));
	}
	__asm__ volatile("dsb sy");
	jump_to_kernel(kva_to_pa(entry_va), ba_pa);
	__builtin_unreachable();
}

#if MSDC_TEST
/*
 * Can we read the phone's eMMC with what LK left set up? Checked against bytes we know: the GPT
 * header at block 1 ("EFI PART") and the start of boot_a, which holds the image this very
 * program came from ("ANDROID!"). Reads only.
 */
static void msdc_dump(const char *name, uint64_t lba, const uint8_t *b, int ok)
{
	out(name);
	out(" lba ");
	out_hex(lba);
	if (!ok) {
		out(": FAILED at ");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out("\n");
		return;
	}
	out(": ");
	for (int i = 0; i < 16; i++) {
		out_hex(b[i]);
		out_putc(' ');
	}
	out(" |");
	for (int i = 0; i < 24; i++) {
		out_putc(b[i] >= 0x20 && b[i] < 0x7f ? (char)b[i] : '.');
	}
	out("|\n");
}

/*
 * The SD card slot (MSDC1). LK never touches it, so its clock may be gated and the card
 * unpowered (vmmc = MT6358 VMCH, vqmmc = ldo_vmc, both over PWRAP). This only looks: it reads
 * MSDC1's registers and tries the first commands of the SD sequence. If the card answers, the
 * rails and clocks are already on and no PMIC work is needed; if nothing answers, they are not.
 */
static void msdc1_probe(void)
{
	uint32_t resp;
	int ok;

	msdc_base = MSDC1_BASE;
	out("\nSD slot (MSDC1) as LK leaves it: CFG ");
	out_hex(rd32(MSDC1_BASE + MSDC_CFG));
	out(" PS ");
	out_hex(rd32(MSDC1_BASE + MSDC_PS));
	out(" SDC_CFG ");
	out_hex(rd32(MSDC1_BASE + SDC_CFG));
	out(" STS ");
	out_hex(rd32(MSDC1_BASE + SDC_STS));
	out(" INT ");
	out_hex(rd32(MSDC1_BASE + MSDC_INT));
	out("\n");
	if (rd32(MSDC1_BASE + MSDC_CFG) == 0 && rd32(MSDC1_BASE + MSDC_PS) == 0) {
		out("  all zero: the controller looks unclocked\n");
	}

	/* CMD0 (go idle, no answer), then CMD8 (which voltages do you take, R7) */
	wr32(MSDC1_BASE + MSDC_INT, rd32(MSDC1_BASE + MSDC_INT));
	msdc_int_seen = 0;
	wr32(MSDC1_BASE + SDC_ARG, 0);
	wr32(MSDC1_BASE + SDC_CMD, CMD_OPC(0));
	msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "CMD0");
	dbg_delay_ms(10);

	wr32(MSDC1_BASE + SDC_ARG, 0x1aa);
	wr32(MSDC1_BASE + SDC_CMD, CMD_OPC(8) | CMD_RSP_R1);
	ok = msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "CMD8");
	resp = rd32(MSDC1_BASE + SDC_RESP0);
	out("  CMD8 (interface condition): ");
	if (ok) {
		out("answered ");
		out_hex(resp);
		out(resp == 0x1aa ? " -- an SD card is powered and listening" : "");
	} else {
		out("no answer (");
		out(msdc_last.what);
		out(", status ");
		out_hex(msdc_last.status);
		out(") -- the slot needs its clock and power set up");
	}
	out("\n");
	msdc_base = MSDC0_BASE;
}

static void msdc_self_test(void)
{
	static uint8_t buf[4096] __attribute__((aligned(16)));
	const uint64_t boot_a_lba = 0xf5000; /* from LK's partition table */
	int ok;

	/* a hang in here must not keep the phone: the watchdog brings Android back */
	wr32(TOPRGU_LENGTH, ((31u * 32768u / 512u) << 5) | 0x8u);
	wr32(TOPRGU_RESTART, TOPRGU_RESTART_KEY);
	wr32(TOPRGU_MODE, TOPRGU_MODE_KEY | 0x1u);

	out("eMMC (MSDC0) as LK left it: CFG ");
	out_hex(rd32(MSDC0_BASE + MSDC_CFG));
	out(" PS ");
	out_hex(rd32(MSDC0_BASE + MSDC_PS));
	out(" SDC_CFG ");
	out_hex(rd32(MSDC0_BASE + SDC_CFG));
	out(" STS ");
	out_hex(rd32(MSDC0_BASE + SDC_STS));
	out(" INT ");
	out_hex(rd32(MSDC0_BASE + MSDC_INT));
	out("\n");

	/* the card's state, before touching the data lines at all */
	if (msdc_wait_idle()) {
		wr32(MSDC0_BASE + MSDC_INT, rd32(MSDC0_BASE + MSDC_INT));
		wr32(MSDC0_BASE + SDC_ARG, 1u << 16); /* RCA 1, as LK sets it */
		wr32(MSDC0_BASE + SDC_CMD, CMD_OPC(MMC_SEND_STATUS) | CMD_RSP_R1);
		ok = msdc_wait_int(INT_CMDRDY, INT_CMDTMO | INT_RSPCRCERR, "status");
		out("CMD13 (card status): ");
		if (ok) {
			out_hex(rd32(MSDC0_BASE + SDC_RESP0));
		} else {
			out("failed at ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
		}
		out("\n");
	}

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(1, 1, buf);
	msdc_dump("GPT header ", 1, buf, ok);

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(boot_a_lba, 1, buf);
	msdc_dump("boot_a     ", boot_a_lba, buf, ok);

	memset(buf, 0, sizeof(buf));
	ok = msdc_read(boot_a_lba, 8, buf);
	out("boot_a 8 blocks: ");
	if (ok) {
		uint32_t ksize = *(volatile uint32_t *)(buf + 8);
		out(buf[0] == 'A' ? "ANDROID! kernel_size " : "NOT a boot image, ");
		out_hex(ksize);
		out(", block 7 starts ");
		for (int i = 0; i < 8; i++) {
			out_hex(buf[7 * 512 + i]);
			out_putc(' ');
		}
	} else {
		out("FAILED at ");
		out(msdc_last.what);
		out(" status ");
		out_hex(msdc_last.status);
	}
	out("\n");

	/* How fast, how far, and is what comes back right: a checksum of 4 MB of boot_a, which
	 * is the image this program was flashed in, so the host can check it (tools/msdc-test.sh). */
	for (uint32_t blocks = 256; blocks <= 8192; blocks *= 4) {
		const uint64_t at = 0xa0000000ULL;
		uint64_t total = 4u * 1024 * 1024, t0, t1, f = dbg_freq();
		uint32_t rounds = (uint32_t)(total / (blocks * 512));
		uint32_t sum = 0;
		int fine = 1;

		t0 = dbg_ticks();
		for (uint32_t r = 0; r < rounds && fine; r++) {
			fine = msdc_read(boot_a_lba + (uint64_t)r * blocks, blocks, (void *)at);
			for (uint32_t i = 0; fine && i < blocks * 512 / 4; i++) {
				sum = sum * 31u + *(volatile uint32_t *)(at + 4 * i);
			}
		}
		t1 = dbg_ticks();
		out("read 4 MB in ");
		out_dec(blocks);
		out("-block chunks: ");
		if (!fine) {
			out("FAILED at ");
			out(msdc_last.what);
			out(" status ");
			out_hex(msdc_last.status);
		} else {
			out_dec((t1 - t0) * 1000 / f);
			out(" ms, ");
			out_dec(total * f / ((t1 - t0) ? (t1 - t0) : 1) / 1024 / 1024);
			out(" MB/s (the checksum takes part of that), sum ");
			out_hex(sum);
		}
		out("\n");
	}
	msdc1_probe();
}
#endif /* MSDC_TEST */


#if TOUCH_PROBE
#if TOUCH_NEEDS_FIRMWARE
/*
 * Room for the firmware and the fourteen header bytes in front of it: plain DRAM that nothing
 * else keeps. The loader's image ends before 0x400c0000, XNU's log ring sits at 0x47b1c9c0 and
 * ramoops at 0x4d0e0000, and DRAM reaches well past this. Growing the loader instead would walk
 * it into the 256 KB chainboot gives it.
 */

/* What an identify report says about itself: the mode it is in, which part it is, which build. */
static void touch_say_identify(const uint8_t *buf, uint32_t got)
{
	if (got < 2) {
		out("  too short to say anything\n");
		return;
	}
	out("  mode ");
	out_hex(buf[1]);
	out(" (");
	out(buf[1] == TCM_MODE_ROMBOOT ? "the ROM bootloader, no firmware" :
	    buf[1] == TCM_MODE_HOSTDOWNLOAD ? "running what it was given" :
	    buf[1] == TCM_MODE_APPLICATION ? "running its application" : "something else");
	out("), part ");
	for (uint32_t i = 2; i < got && i < 18; i++) {
		out_putc(buf[i] >= 0x20 && buf[i] < 0x7f ? (char)buf[i] : ' ');
	}
	if (got >= 22) {
		out(", build ");
		out_hex((uint32_t)buf[18] | ((uint32_t)buf[19] << 8) |
		    ((uint32_t)buf[20] << 16) | ((uint32_t)buf[21] << 24));
	}
	out("\n");
}

/*
 * Wait for the chip to speak, and only then listen.
 *
 * After the go command the chip restarts into the firmware and introduces itself unasked, so
 * there is nothing to ask for and nothing to gain by clocking at it meanwhile -- reading a chip
 * that is not ready only puts its SPI side out of step. So this watches the interrupt line and
 * reads one message each time it goes low, printing whatever comes, until an identify report
 * arrives or the patience runs out. Returns the mode it found, or 0.
 */
static uint8_t touch_wait_identify(uint32_t patience_ms)
{
	static uint8_t buf[320];
	uint8_t code = 0;
	uint32_t got = 0, waited = 0;
	int heard = 0;

	while (waited < patience_ms) {
		if (!tcm_irq()) {
			dbg_delay_ms(10);
			waited += 10;
			continue;
		}
		heard = 1;
		out("  after ");
		out_hex(waited);
		out(" ms: ");
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			out("the interrupt was up but the message was not readable (");
			out_hex(code);
			out(")\n");
			dbg_delay_ms(20);
			waited += 20;
			continue;
		}
		out("code ");
		out_hex(code);
		out(", ");
		out_hex(got);
		out(" bytes\n");
		if (code == TCM_REPORT_IDENTIFY) {
			touch_say_identify(buf, got);
			return got >= 2 ? buf[1] : 0;
		}
	}
	out(heard ? "  nothing more\n" : "  the interrupt line never went low\n");
	return 0;
}

/*
 * Bits out of a touch report, least significant first within each byte and on across the bytes,
 * which is how the chip packs them (touch_get_report_data in the driver).
 */
static uint32_t touch_bits(const uint8_t *buf, uint32_t at, uint32_t bits)
{
	uint32_t v = 0;

	for (uint32_t i = 0; i < bits; i++) {
		uint32_t bit = at + i;

		v |= (uint32_t)((buf[bit / 8] >> (bit % 8)) & 1u) << i;
	}
	return v;
}

/*
 * What a touch report holds, from the layout the chip itself describes when asked with 0x25:
 *
 *   0x0f 0x01   the capacitive buttons, one bit
 *   0x04        pad to the next byte, so the first byte is theirs alone
 *   0x01        and then, for each finger it can see:
 *   0x06 0x04     which finger      4 bits
 *   0x07 0x04     what it is        4 bits (0 lifted, 1 a finger, 2 a gloved one)
 *   0x08 0x0c     x                12 bits
 *   0x09 0x0c     y                12 bits
 *   0x0a 0x08     pressure          8 bits
 *   0x0b 0x08     width across      8 bits
 *   0x0c 0x08     width down        8 bits
 *   0x0d 0x10     column            16 bits
 *   0x0e 0x10     row               16 bits
 *   0x03 0x00   end of the list, end of the layout
 *
 * Eighty-eight bits a finger, and the report is as long as it has fingers to talk about.
 */
#define TOUCH_FINGER_BITS   88

static int touch_say_report(const uint8_t *buf, uint32_t got)
{
	uint32_t at = 8;                                /* the button byte comes first */
	int fingers = 0;

	while (at + TOUCH_FINGER_BITS <= got * 8) {
		uint32_t which = touch_bits(buf, at, 4);
		uint32_t kind = touch_bits(buf, at + 4, 4);
		uint32_t x = touch_bits(buf, at + 8, 12);
		uint32_t y = touch_bits(buf, at + 20, 12);
		uint32_t pressure = touch_bits(buf, at + 32, 8);

		at += TOUCH_FINGER_BITS;
		if (kind == 0) {
			continue;                       /* that finger has lifted */
		}
		out("  finger ");
		out_hex(which);
		out(" at ");
		out_hex(x);
		out(",");
		out_hex(y);
		out(" pressure ");
		out_hex(pressure);
		out("\n");
		fingers++;
	}
	return fingers;
}

/*
 * Is the touch screen reachable from here, and can it be made to run? The controller keeps its
 * firmware in RAM and loses it at every reset, so Android sends it afresh at every boot and so
 * must we. This walks that same sequence, printing what the chip says at each step: reset into
 * the ROM bootloader, the image as one message, the pause, the go command, and then listen until
 * it introduces itself with the mode it reached.
 */
static void touch_probe(void)
{
	static uint8_t buf[320];
	uint8_t code = 0, mode;
	uint32_t got = 0;
	int r;

	/* No infra gate is written: SPI2's clock is as Android and the preloader set it. */
	spi_pins_to_spi2();
	spi_setup();
	out("\nSPI2: pins ");
	out_hex(rd32(GPIO_BASE + 0x330));      /* GPIO_MODE3: the four pins' function */
	out(", clock mux ");
	out_hex(rd32(TOPCKGEN_BASE + CLK_CFG_2));
	out(", interrupt ");
	out(tcm_irq() ? "asserted\n" : "idle\n");

	/*
	 * A reset first, so the chip is where the sequence expects it however the reboot left it,
	 * and it answers a reset by introducing itself.
	 */
	tcm_reset();
	r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
	if (r != 1) {
		out("nothing after a reset (");
		out_hex(code);
		out(")\n");
		return;
	}
	out("after a reset: code ");
	out_hex(code);
	out("\n");
	touch_say_identify(buf, got);
	if (got < 2 || buf[1] != TCM_MODE_ROMBOOT) {
		out("not the ROM bootloader, so there is nothing to send\n");
		return;
	}

	/*
	 * The message, laid out whole in DRAM so it can go out in one breath: the command, its two
	 * length bytes, the fourteen of header, and the image. Read it back afterwards, because an
	 * address that is not really ours would turn the download into noise.
	 */
	uint8_t *message = (uint8_t *)TOUCH_STAGE;
	uint32_t total = TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER + TOUCH_FW_SIZE, bad = 0;

	memcpy(message + TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER, touch_fw, TOUCH_FW_SIZE);
	for (uint32_t i = 0; i < TOUCH_FW_SIZE; i++) {
		if (message[TCM_MESSAGE_HEAD + TCM_ROMBOOT_HEADER + i] != touch_fw[i]) {
			bad++;
		}
	}
	if (bad) {
		out("the staged image came back wrong in ");
		out_hex(bad);
		out(" bytes, so that DRAM is not ours\n");
		return;
	}

	out("sending ");
	out_hex(total);
	out(" bytes in one transfer\n");
	tcm_load_firmware(message);
	r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
	out("  answered ");
	if (r == 1) {
		out_hex(code);
		out(code == TCM_STATUS_OK ? " (taken)" : " (not a plain yes)");
		out(", ");
		out_hex(got);
		out(" bytes:");
		for (uint32_t k = 0; k < got && k < 8; k++) {
			out_putc(' ');
			out_hex(buf[k]);
		}
		if (code == TCM_STATUS_OK && got >= 2) {
			out(", blocks written ");
			out_hex((uint32_t)buf[0] | ((uint32_t)buf[1] << 8));
			out(" of ");
			out_hex(TOUCH_FW_SIZE / 16);
		}
	} else {
		out("nothing");
	}
	out("\n");

	out("go: ");
	tcm_run_firmware();
	mode = touch_wait_identify(3000);
	if (mode == TCM_MODE_APPLICATION || mode == TCM_MODE_HOSTDOWNLOAD) {
		out("the firmware is up\n");
	} else {
		out("it did not come up\n");
		return;
	}

	/* What it can do, and how it will lay out a touch report. */
	static const uint8_t asks[2] = { TCM_CMD_GET_APP_INFO, TCM_CMD_GET_REPORT_CONF };

	for (int i = 0; i < 2; i++) {
		if (!tcm_write(asks[i], 0, 0, 0, 0)) {
			continue;
		}
		/*
		 * The chip pushes reports of its own between answers -- a status report, a touch --
		 * and those are not what was asked for, so read past them.
		 */
		for (int skip = 0; skip < 4; skip++) {
			r = tcm_read_patiently(&code, buf, sizeof(buf), &got);
			if (r != 1 || code < 0x10) {
				break;
			}
			out("  (a report on the way: code ");
			out_hex(code);
			out(")\n");
		}
		out("answer to ");
		out_hex(asks[i]);
		out(": code ");
		out_hex(code);
		out(", ");
		out_hex(got);
		out(" bytes:");
		for (uint32_t k = 0; k < got && k < 48; k++) {
			out_putc(' ');
			out_hex(buf[k]);
		}
		out("\n");
	}

	/*
	 * Ask for touch reports. The phone's driver leaves this to the chip's own configuration and
	 * the log shows it never sending the command, but asking costs one message and a chip that
	 * was already reporting does not mind being told again.
	 */
	{
		uint8_t which = TCM_REPORT_TOUCH;

		out("asking for touch reports: ");
		if (tcm_write(TCM_CMD_ENABLE_REPORT, &which, 1, 0, 0) &&
		    tcm_read_patiently(&code, buf, sizeof(buf), &got) == 1) {
			out("code ");
			out_hex(code);
		} else {
			out("no answer");
		}
		out("\n");
	}

	/*
	 * And now the thing itself: a finger on the glass, and whether the chip says so.
	 */
	out("\n>>> TOUCH THE SCREEN NOW -- forty-five seconds <<<\n\n");

	uint32_t fingers = 0, reports = 0;

	for (uint32_t waited = 0; waited < 45000; waited += 5) {
		if (!tcm_irq()) {
			dbg_delay_ms(5);
			continue;
		}
		if (tcm_read(&code, buf, sizeof(buf), &got) != 1) {
			dbg_delay_ms(5);
			waited += 5;
			continue;
		}
		if (code != TCM_REPORT_TOUCH) {
			out("  (code ");
			out_hex(code);
			out(")\n");
			continue;
		}
		reports++;
		fingers += (uint32_t)touch_say_report(buf, got);
	}
	out("\nheard ");
	out_hex(reports);
	out(" reports, ");
	out_hex(fingers);
	out(" of them with a finger on the glass\n");
}

#endif /* TOUCH_NEEDS_FIRMWARE: the TD4160 half */

/*
 * Android's driver expects this chip where a power-on leaves it: in its ROM bootloader, with the
 * bus as the preloader set it. Finding anything else it gives up on the touch screen for that
 * whole boot -- "Failed to detect the sensor" -- and the phone comes up unable to be touched. So
 * a probe that has started firmware in the chip, or borrowed its pins, puts both back before
 * Android runs.
 */
static void touch_hand_back(void)
{
	/* The clock mux is no longer touched, so there is nothing to give back that way. */
#if TOUCH_NEEDS_FIRMWARE
	spi_pins_to_spi2();
	__asm__ volatile("dsb sy");
	tcm_reset();
#else
	/*
	 * The FT8057M half: SPI0's pads are the preloader's and this probe never borrowed them, and
	 * the chip runs from its own flash, so nothing has to be reset back into a ROM bootloader.
	 * The clock mux above is the whole of what the probe changed.
	 */
	__asm__ volatile("dsb sy");
#endif
}
#if !TOUCH_NEEDS_FIRMWARE
/*
 * The POCO C75's FocalTech FT8057M: find out, from the loader, whether SPI0 and the chip's
 * register protocol work at all. This is the lake counterpart of touch_probe() above and it exists
 * for the same reason -- the loader's cycle is four minutes and the kernel's is a rebuild on a Mac
 * (docs/touch-handover.md). It writes nothing to the chip: only reads attend it.
 *
 * The framing is FTS 5.x, the one this port already uses for the same family on the other phone
 * (drivers/input/hakios.goodix.c, focaltech_read): four header bytes, three dummy bytes, then the
 * data, then a CRC-16/Kermit of the data. The first probe here tried "register, one dummy, data"
 * and every register came back 0x85 -- the chip never saw its address. That header is below.
 */
#define FT_READ_CTRL        0xa0        /* READ_CMD, data CRC enabled */
#define FT_HEADER_LEN       7           /* 4 header bytes + 3 dummy */
#define FT_MAX_DATA         23          /* 7 header + 21 report + 2 CRC = 32, the SPI FIFO */

/* CRC-16/Kermit (polynomial 0x8408 reflected, initial 0xffff), as the vendor's rckit_crc16(). */
__attribute__((unused)) static uint16_t
ft_crc16(const uint8_t *data, uint32_t length)
{
	uint16_t crc = 0xffff;

	for (uint32_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

/* Every byte that crossed the wire, so an answer can be read rather than guessed at. */
__attribute__((unused)) static void
ft_show(const char *tag, const uint8_t *tx, const uint8_t *rx, uint32_t n)
{
	out(tag);
	out("\n      out:");
	for (uint32_t i = 0; i < n; i++) {
		out(" ");
		out_hex(tx[i]);
	}
	out("\n      in :");
	for (uint32_t i = 0; i < n; i++) {
		out(" ");
		out_hex(rx[i]);
	}
	out("\n");
}

/*
 * Framing A: the FTS 5.x header this port already uses for the same family on the other phone
 * (drivers/input/hakios.goodix.c): four header bytes, three dummy bytes, the data, and a
 * CRC-16/Kermit of the data at the end. Returns 1 when the chip's status byte is clean and the CRC
 * matches, 0 otherwise, with `status` and `crc_ok` saying which of the two failed.
 */
__attribute__((unused)) static int
ft_read_fts5(uint8_t reg, uint8_t *data, uint32_t length, uint8_t *status, int *crc_ok)
{
	uint8_t tx[FT_HEADER_LEN + FT_MAX_DATA + 2];
	uint8_t rx[FT_HEADER_LEN + FT_MAX_DATA + 2];
	uint32_t total = FT_HEADER_LEN + length + 2;
	uint16_t expected, received;

	if (status)
		*status = 0;
	if (crc_ok)
		*crc_ok = 0;
	if (length == 0 || length > FT_MAX_DATA) {
		return 0;
	}
	memset(tx, 0, sizeof(tx));
	memset(rx, 0, sizeof(rx));
	tx[0] = reg;
	tx[1] = FT_READ_CTRL;
	tx[2] = (uint8_t)(length >> 8);
	tx[3] = (uint8_t)length;

	if (!spi_xfer(tx, rx, total)) {
		return 0;
	}
	if (status)
		*status = rx[3];
	if (rx[3] & 0xa0) {             /* bit 7 busy, bit 5 CRC error */
		return 0;
	}
	expected = ft_crc16(rx + FT_HEADER_LEN, length);
	received = (uint16_t)(rx[FT_HEADER_LEN + length] | (rx[FT_HEADER_LEN + length + 1] << 8));
	memcpy(data, rx + FT_HEADER_LEN, length);
	if (expected == received) {
		return 1;
	}
	if (crc_ok)
		*crc_ok = 1;                /* the bytes came, the CRC in them did not match */
	return 0;
}

/*
 * The same frame the driver builds in fts_write(): register, the three-byte length, three more
 * header bytes, then the payload. fts_write_reg(reg, value) is length 1 with one payload byte.
 */
__attribute__((unused)) static int
ft_write_fts5(uint8_t reg, const uint8_t *data, uint32_t length)
{
	uint8_t tx[FT_HEADER_LEN + FT_MAX_DATA];

	if (length == 0 || length > FT_MAX_DATA) {
		return 0;
	}
	memset(tx, 0, sizeof(tx));
	tx[0] = reg;
	tx[1] = 0;
	tx[2] = (uint8_t)(length >> 8);
	tx[3] = (uint8_t)length;
	memcpy(tx + FT_HEADER_LEN, data, length);
	return spi_xfer(tx, NULL, FT_HEADER_LEN + length);
}

/*
 * fts_hid2std() in the phone's driver. Register 0xeb answers eb aa 08 when the panel is already
 * speaking the standard register protocol. If not, writing aa 09 to 0xeb switches it over; ten to
 * twelve milliseconds later register 0x00 carries that same eb aa 08 signature. Until this
 * happens every register except the chip ID reads as 0xef filler and no report ever arrives.
 */
__attribute__((unused)) static int
ft_hid2std(void)
{
	uint8_t answer[3];

	memset(answer, 0, sizeof(answer));
	if (ft_read_fts5(0xeb, answer, sizeof(answer), NULL, NULL)) {
		out("   hid2std: register 0xeb:");
		for (uint32_t i = 0; i < sizeof(answer); i++) {
			out(" ");
			out_hex(answer[i]);
		}
		out("\n");
		if (answer[0] == 0xeb && answer[1] == 0xaa && answer[2] == 0x08)
			return 1;
	} else {
		out("   hid2std: reading register 0xeb failed\n");
	}

	{
		static const uint8_t cmd[2] = { 0xaa, 0x09 };

		if (!ft_write_fts5(0xeb, cmd, sizeof(cmd))) {
			out("   hid2std: write failed\n");
			return 0;
		}
	}
	dbg_delay_ms(12);
	memset(answer, 0, sizeof(answer));
	if (!ft_read_fts5(0x00, answer, sizeof(answer), NULL, NULL)) {
		out("   hid2std: read failed\n");
		return 0;
	}
	out("   hid2std answer:");
	for (uint32_t i = 0; i < sizeof(answer); i++) {
		out(" ");
		out_hex(answer[i]);
	}
	out("\n");
	return answer[0] == 0xeb && answer[1] == 0xaa && answer[2] == 0x08;
}

/*
 * enter_work_mode() in the phone's driver: register 0x00 is 0 in work mode, 0x40 in factory mode.
 * Write 0x00 = 0, wait 18 ms, read it back (20 times), then settle for 200 ms. Without this the
 * chip answers register reads with its firmware's idle bytes and never sends a touch report.
 */
__attribute__((unused)) static int
ft_enter_work_mode(void)
{
	uint8_t value = 0xff;
	uint8_t zero = 0;

	if (ft_read_fts5(0x00, &value, 1, NULL, NULL) && value == 0) {
		out("   work mode already on (register 0x00 = 0)\n");
		return 1;
	}
	out("   register 0x00 = ");
	out_hex(value);
	out(" -- entering work mode\n");
	for (uint32_t attempt = 1; attempt <= 5; attempt++) {
		(void)ft_write_fts5(0x00, &zero, 1);
		dbg_delay_ms(18);
		for (uint32_t poll = 0; poll < 20; poll++) {
			if (ft_read_fts5(0x00, &value, 1, NULL, NULL) && value == 0) {
				out("   work mode after ");
				out_dec(attempt);
				out(" write(s)\n");
				dbg_delay_ms(200);
				return 1;
			}
			dbg_delay_ms(18);
		}
	}
	out("   work mode failed (register 0x00 = ");
	out_hex(value);
	out(")\n");
	return 0;
}

/*
 * The sequence fts_ts_probe_entry() in the phone's own ft8057m_spi.ko runs, up to four times if
 * the chip does not answer (that retry loop is why this one is a loop too):
 *
 *   1. the reset line high, then low for 2-4 ms, then high again;
 *   2. 12-13 ms -- the chip loads its firmware out of its own flash;
 *   3. a write of 0x55 = 0xaa: the bytes 55 00 00 01 00 00 00 aa. Without it the chip answers
 *      every read with a well-formed frame of the same bytes (0xef, "crc ok"), which reads like a
 *      broken bus and is not one: on 26 November the id only appeared once this write was there;
 *   4. 12-14 ms, then register 0x90, two bytes: 0x80 0x57.
 */
__attribute__((unused)) static void
ft_handshake(void)
{
	static const uint8_t handshake[8] = { 0x55, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xaa };
	uint8_t rx[8];

	pin_mode_gpio(TOUCH_RESET_PIN);
	pin_output(TOUCH_RESET_PIN);
	pin_set(TOUCH_RESET_PIN, 1);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(1);

	pin_set(TOUCH_RESET_PIN, 0);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(3);

	pin_set(TOUCH_RESET_PIN, 1);
	__asm__ volatile("dsb sy");
	dbg_delay_us(12000);

	spi_setup();
	memset(rx, 0, sizeof(rx));
	(void)spi_xfer(handshake, rx, sizeof(handshake));
	dbg_delay_us(13000);
}

/*
 * One register read, printed on a line: the bytes, whether the chip's status byte is clean, and
 * whether the CRC of those bytes matches.
 */
__attribute__((unused)) static int
ft_read_show(const char *name, uint8_t reg, uint32_t length, const uint8_t *want)
{
	uint8_t data[32];
	uint8_t status = 0;
	int crc_bad = 0;
	int ok;

	if (length > sizeof(data)) {
		length = sizeof(data);
	}
	memset(data, 0, sizeof(data));
	ok = ft_read_fts5(reg, data, length, &status, &crc_bad);
	out("   ");
	out(name);
	out(":");
	for (uint32_t i = 0; i < length; i++) {
		out(" ");
		out_hex(data[i]);
	}
	if (!ok && !crc_bad && status == 0) {
		out(" -- nothing came back\n");
		return 0;
	}
	out(ok ? " ok" : " BAD");
	if (want) {
		uint32_t differs = 0;

		for (uint32_t i = 0; i < length; i++) {
			differs |= data[i] != want[i];
		}
		if (!differs) {
			goto same;
		}
		out(" (want");
		for (uint32_t i = 0; i < length; i++) {
			out(" ");
			out_hex(want[i]);
		}
		out(")");
	}
same:
	out(", status ");
	out_hex(status);
	out(", crc ");
	out(crc_bad ? "bad" : "ok");
	out("\n");
	return ok;
}

/*
 * The touch reports themselves, the way the driver will read them: register 0x00, 21 bytes (three
 * of header and three points of six). The line goes low while a report waits, and the driver reads
 * only then; this also reads on a timer, so that a run where nobody touched the screen still says
 * whether the register answers and what it answers with.
 */
__attribute__((unused)) static void
ft8057_reports(void)
{
	uint8_t buf[2 + 10 * 6];
	uint32_t seen = 0, lows = 0, reads = 0, raw_shown = 0;

	out("\n=== TOUCH THE SCREEN NOW: 20 seconds ===\n");
	for (uint32_t tick = 0; tick < 200; tick++) {
		if (!pin_get(TOUCH_IRQ_PIN)) {
			lows++;
			/*
			 * fts_irq_handler() reads while the line stays low, not once a tick: the
			 * chip keeps reporting until the last finger is up.
			 */
			for (uint32_t burst = 0; burst < 16 && !pin_get(TOUCH_IRQ_PIN); burst++) {
				uint32_t proto, n, need, off, reg;
				uint32_t point_at, point_len;

				memset(buf, 0, sizeof(buf));
				if (!ft_read_fts5(0x01, buf, 21, NULL, NULL)) {
					break;
				}
				reads++;
				/*
				 * Protocol A carries the points in six bytes after a two-byte
				 * header; protocol B in eight after four.  The first read always
				 * returns 21 bytes (two points); fts_irq_handler() then asks for
				 * the rest from the next register in the report window, 21 bytes
				 * at a time here because the controller's FIFO is 32.
				 */
				proto = buf[1] >> 4;
				n = buf[1] & 0x0fu;
				if (proto == 2) {
					point_at = 4;
					point_len = 8;
				} else {
					point_at = 2;
					point_len = 6;
				}
				need = point_at + n * point_len;
				if (need > sizeof(buf)) {
					need = sizeof(buf);
				}
				for (off = 21, reg = 0x16; off < need; reg += 21) {
					uint32_t chunk = need - off;

					if (chunk > 21) {
						chunk = 21;
					}
					if (!ft_read_fts5((uint8_t)reg, buf + off, chunk, NULL, NULL)) {
						break;
					}
					off += chunk;
				}
				if (raw_shown < 6) {
					out("raw ");
					out_dec(raw_shown + 1);
					out(":");
					for (uint32_t i = 0; i < need && i < 12; i++) {
						out(" ");
						out_hex(buf[i]);
					}
					out("\n");
					raw_shown++;
				}
				if (n == 0) {
					continue;
				}
				out("report ");
				out_dec(seen + 1);
				out(": ");
				out_dec(n);
				out(" point(s)");
				for (uint32_t i = 0; i < n; i++) {
					const uint8_t *p = buf + point_at + i * point_len;

					if (p + point_len > buf + sizeof(buf)) {
						break;
					}
					out(" (");
					if (proto == 2) {
						out_dec(p[1] | ((uint32_t)(p[0] & 0x0fu) << 8));
						out(", ");
						out_dec(p[3] | ((uint32_t)(p[2] & 0x0fu) << 8));
						out(") e");
						out_dec(p[0] >> 6);
						out(" i");
						out_dec(p[2] >> 4);
						out(" p");
						out_dec(p[5]);
					} else {
						out_dec(p[3] | ((uint32_t)(p[2] & 0x0fu) << 8));
						out(", ");
						out_dec(p[1] | ((uint32_t)(p[0] & 0x0fu) << 8));
						out(") e");
						out_dec(p[0] >> 6);
						out(" i");
						out_dec(p[2] >> 4);
						out(" p");
						out_dec(p[4]);
					}
				}
				out("\n");
				seen++;
			}
		} else if (tick % 10 == 0) {
			memset(buf, 0, sizeof(buf));
			if (ft_read_fts5(0x01, buf, 21, NULL, NULL)) {
				reads++;
			}
		}
		if (tick % 50 == 49) {
			out("... ");
			out_dec((200 - tick - 1) / 10);
			out(" s left, ");
			out_dec(lows);
			out(" low samples, ");
			out_dec(reads);
			out(" reads\n");
		}
		dbg_delay_ms(100);
	}
	out("reports read: ");
	out_dec(seen);
	out(", times the line was low: ");
	out_dec(lows);
	out(", register reads: ");
	out_dec(reads);
	out("\n");
}

/*
 * The FT8057M runs no application out of its own flash. Android's driver downloads
 * focaltech_fw_hkc.bin on every boot: reset, 0x55 = 0xaa into the boot ROM, then the image in
 * 0x7ff0-byte pieces -- register 0xad carries the address of the piece, 0xae the piece itself --
 * and finally command 0x08 starts it. The loader has to do the same, or every register except
 * the boot ID (0x90 = 0x80 0x57) reads 0xef and no report ever arrives.
 *
 * The pieces are far larger than the controller's 32-byte FIFO, so they go out over the same
 * four pins driven by hand (spi_bitbang_xfer_mode0), which holds chip select for the whole
 * frame. At a few microseconds a bit the 70 KB take a couple of seconds -- once per boot.
 */
#define FT_FW_BLOCK 0x7ff0u

static uint8_t ft_fw_frame[7 + FT_FW_BLOCK];

static void
ft_fw_raw(const uint8_t *tx, uint32_t len)
{
	spi_xfer_stream(tx, NULL, len);
}

static int
ft_fw_block(uint32_t addr, const uint8_t *data, uint32_t len)
{
	uint8_t where[3];

	if (len == 0 || len > FT_FW_BLOCK) {
		return 0;
	}
	where[0] = (uint8_t)(addr >> 16);
	where[1] = (uint8_t)(addr >> 8);
	where[2] = (uint8_t)addr;
	if (!ft_write_fts5(0xad, where, sizeof(where))) {
		return 0;
	}
	ft_fw_frame[0] = 0xae;
	ft_fw_frame[1] = 0;
	ft_fw_frame[2] = (uint8_t)(len >> 8);
	ft_fw_frame[3] = (uint8_t)len;
	ft_fw_frame[4] = 0;
	ft_fw_frame[5] = 0;
	ft_fw_frame[6] = 0;
	memcpy(ft_fw_frame + 7, data, len);
	ft_fw_raw(ft_fw_frame, 7 + len);
	return 1;
}

/* FocalTech's ECC: CRC-16, polynomial 0x8408 reflected, initial 0, over big-endian 16-bit words. */
static uint16_t
ft_ecc16(const uint8_t *data, uint32_t len)
{
	uint16_t crc = 0;

	for (uint32_t i = 0; i + 1 < len; i += 2) {
		crc ^= (uint16_t)((data[i] << 8) | data[i + 1]);
		for (int bit = 0; bit < 16; bit++) {
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

/* The same read frame as ft_read_fts5, but over the four hand-driven pins. */
static int
ft_bb_read(uint8_t reg, uint8_t *data, uint32_t len)
{
	uint8_t tx[7 + 16 + 2];
	uint8_t rx[7 + 16 + 2];
	uint32_t total = 7 + len + 2;

	if (len > 16) {
		return 0;
	}
	memset(tx, 0, sizeof(tx));
	memset(rx, 0, sizeof(rx));
	tx[0] = reg;
	tx[1] = 0xa0;
	tx[2] = (uint8_t)(len >> 8);
	tx[3] = (uint8_t)len;
	spi_xfer_stream(tx, rx, total);
	memcpy(data, rx + 7, len);
	return (rx[3] & 0xa0) ? 0 : 1;
}

/*
 * fts_ecc_check() in the phone's driver: command 0xcc is given an address and a length, the
 * chip answers at 0xce (status) and 0xcd (its CRC, two bytes, big-endian). A matching CRC says
 * the piece really is in the chip's RAM; a mismatch says the download never arrived.
 */
static void
ft_fw_verify(const char *what, uint32_t addr, const uint8_t *data, uint32_t len)
{
	uint8_t cmd[6], status = 0, ecc[2] = { 0, 0 };
	uint16_t host, chip;

	cmd[0] = (uint8_t)(addr >> 16);
	cmd[1] = (uint8_t)(addr >> 8);
	cmd[2] = (uint8_t)addr;
	cmd[3] = (uint8_t)(len >> 16);
	cmd[4] = (uint8_t)(len >> 8);
	cmd[5] = (uint8_t)len;
	if (!ft_write_fts5(0xcc, cmd, sizeof(cmd))) {
		out("   ");
		out(what);
		out(" ecc: command failed\n");
		return;
	}
	dbg_delay_ms(2);
	(void)ft_read_fts5(0xce, &status, 1, NULL, NULL);
	if (!ft_read_fts5(0xcd, ecc, 2, NULL, NULL)) {
		out("   ");
		out(what);
		out(" ecc: read failed\n");
		return;
	}
	host = ft_ecc16(data, len);
	chip = (uint16_t)((ecc[0] << 8) | ecc[1]);
	out("   ");
	out(what);
	out(" ecc: chip 0x");
	out_hex(chip);
	out(", host 0x");
	out_hex(host);
	out(", status 0x");
	out_hex(status);
	out(chip == host ? " -- match\n" : " -- MISMATCH\n");
}

static int
ft_fw_download(void)
{
	static const uint8_t start[7] = { 0x08, 0, 0, 0, 0, 0, 0 };
	uint32_t off, len;
	uint8_t id = 0;

	if (FT8057_FW_SIZE == 0 ||
	    FT8057_PRAM_SIZE + FT8057_DRAM_SIZE > FT8057_FW_SIZE) {
		out("   no FT8057M firmware in this build\n");
		return 0;
	}
	out("   firmware download: pram ");
	out_dec(FT8057_PRAM_SIZE);
	out(" bytes, dram ");
	out_dec(FT8057_DRAM_SIZE);
	out(" bytes\n");
	for (off = 0; off < FT8057_PRAM_SIZE; off += FT_FW_BLOCK) {
		len = FT8057_PRAM_SIZE - off;
		if (len > FT_FW_BLOCK) {
			len = FT_FW_BLOCK;
		}
		if (!ft_fw_block(off, ft8057_fw + off, len)) {
			out("   pram write failed at ");
			out_dec(off);
			out("\n");
			return 0;
		}
	}
	for (off = 0; off < FT8057_DRAM_SIZE; off += FT_FW_BLOCK) {
		len = FT8057_DRAM_SIZE - off;
		if (len > FT_FW_BLOCK) {
			len = FT_FW_BLOCK;
		}
		if (!ft_fw_block(0xd00000u + off, ft8057_fw + FT8057_PRAM_SIZE + off, len)) {
			out("   dram write failed at ");
			out_dec(off);
			out("\n");
			return 0;
		}
	}
	ft_fw_verify("pram", 0, ft8057_fw, FT8057_PRAM_SIZE);
	ft_fw_verify("dram", 0xd00000u, ft8057_fw + FT8057_PRAM_SIZE, FT8057_DRAM_SIZE);

	ft_fw_raw(start, sizeof(start));
	dbg_delay_ms(10);

	/*
	 * fts_wait_tp_to_valid() in the phone's driver polls the application chip ID (0xA3) for
	 * about a second; 0x80 means the image is running.
	 */
	for (uint32_t i = 1; i <= 40; i++) {
		id = 0;
		if (ft_read_fts5(0xa3, &id, 1, NULL, NULL) && id != 0x00 && id != 0xef) {
			out("   firmware running, chip id 0x");
			out_hex(id);
			out(" after ");
			out_dec(i * 50);
			out(" ms\n");
			return 1;
		}
		dbg_delay_ms(50);
	}
	out("   firmware did not start (0xa3 = ");
	out_hex(id);
	out(")\n");
	return 0;
}

static void
ft8057_probe(void)
{
	static const uint8_t want_id[2] = { 0x80, 0x57 };      /* FT8057; 0x80 0xa7 is some of the family */
	uint8_t id[2];
	uint8_t status = 0;
	int crc_bad = 0;

	out("\nSPI0 clock gate: CG1_STA ");
	out_hex(rd32(INFRACFG_BASE + 0x98));
	out(" (bit 1 clear means the clock was already on; nothing is written here)\n");

	out("SPI0: clock mux ");
	out_hex(rd32(TOPCKGEN_BASE + CLK_CFG_2));
	out(", pins 25-28 function ");
	for (uint32_t pin = TOUCH_SPI_PIN_CS; pin <= TOUCH_SPI_PIN_MI; pin++) {
		uint32_t reg = rd32(GPIO_BASE + 0x300u + 0x10u * (pin / 8u));
		uint32_t f = (reg >> ((pin % 8u) * 4u)) & 0xfu;

		out_dec(f);
	}

	out("\ninterrupt (GPIO");
	out_dec(TOUCH_IRQ_PIN);
	out(") ");
	pin_mode_gpio(TOUCH_IRQ_PIN);
	pin_input(TOUCH_IRQ_PIN);
	out(pin_get(TOUCH_IRQ_PIN) ? "high\n" : "LOW (a report may be waiting)\n");

	spi_set_mode(SPI_MODE0);
#if TOUCH_NO_RESET
	/*
	 * Release reset if LK left it low, but do not pulse it: a pulse loses the application
	 * Android downloaded into the chip's SRAM. High and a short wait is all this path does.
	 */
	pin_mode_gpio(TOUCH_RESET_PIN);
	pin_output(TOUCH_RESET_PIN);
	pin_set(TOUCH_RESET_PIN, 1);
	__asm__ volatile("dsb sy");
	dbg_delay_ms(TOUCH_RESET_BOOT_MS);
	out("   no reset pulse: reset high, using the firmware Android left running\n");
#else
	for (uint32_t attempt = 1; attempt <= 3; attempt++) {
		out("attempt ");
		out_dec(attempt);
		out(": reset, 12 ms, write 0x55 = 0xaa, 13 ms, then reads\n");
		ft_handshake();

		if (ft_read_show("read 0x90", 0x90, 2, want_id)) {
			out("   the chip is answering\n");
			break;
		}
		ft_read_show("read 0xa3", 0xa3, 1, NULL);
		ft_read_show("read 0xa8", 0xa8, 1, NULL);
	}
	{
		uint8_t bb[2] = { 0, 0 };

		if (ft_bb_read(0x90, bb, 2)) {
			out("   stream read 0x90: ");
			out_hex(bb[0]);
			out(" ");
			out_hex(bb[1]);
			out("\n");
		} else {
			out("   stream read 0x90: no answer\n");
		}
	}

	/*
	 * The boot ROM answers 0x90 with 0x80 0x57; every other register is 0xef until the
	 * application is downloaded (see ft_fw_download). After that 0xA3 reads 0x80, 0xA6 the
	 * firmware version and 0xA8 the vendor ID, as fts_dump_reg shows under Android.
	 */
	if (!ft_fw_download()) {
		out("   the chip is still in its boot ROM\n");
	}
#endif /* TOUCH_NO_RESET */
	ft_read_show("read 0xa3 (app id)", 0xa3, 1, NULL);
	ft_read_show("read 0x00 (power)", 0x00, 1, NULL);
	ft_read_show("read 0x90 (boot id)", 0x90, 2, NULL);
	ft_read_show("read 0xa6", 0xa6, 1, NULL);       /* firmware version */
	ft_read_show("read 0xa8", 0xa8, 1, NULL);       /* vendor id */
	(void)id;
	(void)status;
	(void)crc_bad;

	ft8057_reports();

	out("transfers that never ran: ");
	out_dec(spi_act_stuck);
	out("\n");

	touch_hand_back();
}

#endif /* !TOUCH_NEEDS_FIRMWARE */
#endif /* TOUCH_PROBE */

/* ---- choosing what to boot ---- */

/*
 * Android unless asked for XNU, once. The keypad's state registers change by themselves (a scan
 * pattern), so keys are not used. The request is a line written to /dev/pmsg0 under Android
 * (tools/boot-xnu.sh): ramoops keeps it in its pmsg zone across the reboot, where this finds it
 * and wipes it, so the boot after XNU is Android again.
 */
static const char boot_xnu_flag[] = "DARWIN-REDWOOD:BOOT-XNU";

/*
 * Whether Android left `flag` in the pmsg zone before rebooting, and if so wipe it, so it is taken
 * once: a run that hangs costs one reboot, after which the loader finds nothing and starts Android.
 */
static int pmsg_take(const char *flag, uint32_t n)
{
	volatile struct ramoops_hdr *h = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	volatile char *d = (volatile char *)(RAMOOPS_PMSG + sizeof(struct ramoops_hdr));
	uint32_t cap = RAMOOPS_PMSG_SIZE - sizeof(struct ramoops_hdr);
	int found = 0;

	if (h->sig != RAMOOPS_SIG || h->size > cap) {
		return 0;
	}
	for (uint32_t at = 0; at + n <= cap; at++) {
		uint32_t k = 0;
		while (k < n && d[at + k] == flag[k]) {
			k++;
		}
		if (k == n) {
			for (k = 0; k < n; k++) {
				d[at + k] = '-';
			}
			found = 1;
		}
	}
	return found;
}

static int xnu_requested(void)
{
	return pmsg_take(boot_xnu_flag, sizeof(boot_xnu_flag) - 1);
}

static int boot_choice(void)
{
	int xnu = MENU_DEFAULT_XNU || xnu_requested();
	uint64_t screen = fbc.base;

	fbc.base = 0;
	dbg_puts(xnu ? "boot: Darwin / XNU (requested)\n" : "boot: Android\n");
	fbc.base = screen;
	fb_rect(0, 600, PANEL_W, 160, 0xff000000u);
	fbc.scale = 3;
	fbc.x = 48;
	fbc.y = 640;
	fbc.fg = xnu ? 0xff40ff40u : 0xffffffffu;
	for (const char *c = xnu ? "Booting Darwin / XNU" : "Booting Android"; *c; c++) {
		fbcon_putc(*c);
	}
	fbc.scale = 1;
	fbc.fg = 0xffffffffu;
	dbg_delay_ms(1000);
	return xnu;
}

#if GPU_PROBE
#include "mtkpwrap.h"
#include "mtkmali.h"

static const char gpu_probe_flag[] = "DARWIN-REDWOOD:GPU-PROBE";

static void say_mv(const char *name, int on, uint16_t selector)
{
	out(name);
	out(on ? " on at " : " off, set for ");
	out_dec(mt6358_millivolts(selector));
	out(" mV");
}

/*
 * Wake the GPU and ask it what it is. Each step names what it is about to touch before touching
 * it, so if one hangs the panel keeps its last line; and whatever this switches on it switches
 * off again before Android runs, which expects the GPU as the preloader left it.
 */
static void gpu_probe(void)
{
	uint16_t hwcid = 0, vgpu_con = 0, vgpu_dbg = 0, vgpu_sel = 0, vsram_con = 0, vsram_dbg = 0, vsram_sel = 0;
	int we_lit_vgpu = 0, we_lit_vsram = 0, up = 0, stage = 0;
	uint32_t status, status2, clk_cfg1;

	/* ---- the rails ---- */
	out("PMIC: ");
	if (!pwrap_read(MT6358_HWCID, &hwcid)) {
		out("the wrapper does not answer (WACS2_EN ");
		out_hex(rd32(PWRAP_BASE + PWRAP_WACS2_EN));
		out(")\n");
		return;
	}
	out("chip ");
	out_hex(hwcid);
	out("\n  ");
	pwrap_read(MT6358_BUCK_VGPU_CON0, &vgpu_con);
	pwrap_read(MT6358_BUCK_VGPU_DBG1, &vgpu_dbg);
	pwrap_read(MT6358_BUCK_VGPU_ELR0, &vgpu_sel);
	pwrap_read(MT6358_LDO_VSRAM_GPU_CON0, &vsram_con);
	pwrap_read(MT6358_LDO_VSRAM_GPU_DBG1, &vsram_dbg);
	pwrap_read(MT6358_LDO_VSRAM_CON3, &vsram_sel);
	say_mv("VGPU", vgpu_dbg & 1, vgpu_sel);
	out(", ");
	say_mv("VSRAM_GPU", vsram_dbg & 1, vsram_sel);
	out("\n");

	/*
	 * A rail that is off is switched on at the voltage it is already set for -- but only a
	 * voltage a GPU can sensibly run at: nothing here chooses one.
	 */
	if (!(vsram_dbg & 1) || !(vgpu_dbg & 1)) {
		uint32_t mv_gpu = mt6358_millivolts(vgpu_sel), mv_sram = mt6358_millivolts(vsram_sel);

		if (mv_gpu < 575 || mv_gpu > 900 || mv_sram < 750 || mv_sram > 1000) {
			out("  a rail is off and set for a voltage I will not switch on: stopping\n");
			return;
		}
		if (!(vsram_dbg & 1)) {
			out("  switching VSRAM_GPU on\n");
			pwrap_write(MT6358_LDO_VSRAM_GPU_CON0, vsram_con | 1);
			we_lit_vsram = 1;
		}
		if (!(vgpu_dbg & 1)) {
			out("  switching VGPU on\n");
			pwrap_write(MT6358_BUCK_VGPU_CON0, vgpu_con | 1);
			we_lit_vgpu = 1;
		}
		dbg_delay_ms(2);
		pwrap_read(MT6358_BUCK_VGPU_DBG1, &vgpu_dbg);
		pwrap_read(MT6358_LDO_VSRAM_GPU_DBG1, &vsram_dbg);
		out("  now VGPU ");
		out(vgpu_dbg & 1 ? "on" : "STILL OFF");
		out(", VSRAM_GPU ");
		out(vsram_dbg & 1 ? "on" : "STILL OFF");
		out("\n");
		if (!(vgpu_dbg & 1) || !(vsram_dbg & 1)) {
			goto rails_off;
		}
	}

	/*
	 * ---- the processor, as LK left it: read only ----
	 * The three CPU PLLs (Linux clk-mt6768.c: CON1 holds a 22-bit multiplier of 26 MHz / 2^14 and
	 * a power-of-two post divider in bits 24..26) and the two PMIC rails the clusters run on.
	 */
	{
		static const struct { const char *name; uint32_t con1; } plls[3] = {
			{ "ARMPLL (big)", 0x20c }, { "ARMPLL_L (little)", 0x21c }, { "CCIPLL (bus)", 0x22c },
		};
		uint16_t v11 = 0, v12 = 0, s11 = 0, s12 = 0;

		for (int i = 0; i < 3; i++) {
			uint32_t c = rd32(0x1000c000ULL + plls[i].con1);
			uint64_t mhz = (26ull * (c & 0x3fffffu)) >> 14;

			mhz >>= (c >> 24) & 7u;
			out(plls[i].name);
			out(": CON1 ");
			out_hex(c);
			out(" = ");
			out_dec((uint32_t)mhz);
			out(" MHz\n");
		}
		pwrap_read(0x139e, &v11);               /* VPROC11_DBG0: the voltage it is at */
		pwrap_read(0x141e, &v12);               /* VPROC12_DBG0 */
		pwrap_read(0x1b60, &s11);               /* VSRAM_PROC11_DBG0 (bits 14..8) */
		out("VPROC11 ");
		out_dec(mt6358_millivolts(v11));
		out(" mV, VPROC12 ");
		out_dec(mt6358_millivolts(v12));
		out(" mV, VSRAM_PROC11 ");
		out_dec(mt6358_millivolts((uint16_t)(s11 >> 8)));
		out(" mV\n");
		(void)s12;
	}

	/* ---- what the preloader left ---- */
	status = rd32(SPM_BASE + SPM_PWR_STATUS);
	status2 = rd32(SPM_BASE + SPM_PWR_STATUS_2ND);
	clk_cfg1 = rd32(TOPCKGEN_BASE + CLK_CFG_1);
	out("SPM power status ");
	out_hex(status);
	out(" / ");
	out_hex(status2);
	out(", mfg_sel ");
	out_hex(clk_cfg1 & 0xff);
	out(", bus protection ");
	out_hex(rd32(INFRACFG_BASE + INFRA_TOPAXI_PROTECTEN_STA1));
	out("\n");
	for (int i = 0; i < 4; i++) {
		if (status & mali_domains[i].status) {
			out("  ");
			out(mali_domains[i].name);
			out(" is on already; leaving the GPU alone\n");
			goto rails_off;
		}
	}

	/* ---- the clock, then the power ---- */
	out("mfg_sel to syspll_d3 (364 MHz)\n");
	wr32(TOPCKGEN_BASE + CLK_CFG_1_CLR, MFG_SEL_FIELD | MFG_SEL_PDN);
	wr32(TOPCKGEN_BASE + CLK_CFG_1_SET, MFG_SEL_SYSPLL_D3);
	__asm__ volatile("dsb sy");
	dbg_delay_us(10);

	for (up = 0; up < 4; up++) {
		const struct mali_domain *d = &mali_domains[up];

		out("  powering ");
		out(d->name);
		out(": ");
		if (!mali_domain_on(d, &stage)) {
			out("stalled at step ");
			out_dec((uint32_t)stage);
			out(", its control ");
			out_hex(rd32(SPM_BASE + d->con));
			out(", status ");
			out_hex(rd32(SPM_BASE + SPM_PWR_STATUS));
			out("\n");
			mali_domain_off(d);             /* whatever half of it did come up */
			break;
		}
		out("on\n");
		if (up == 1) {
			out("  opening the bus to the GPU block\n");
			mali_bus_open();
		}
	}
	if (up < 4) {
		goto power_off;
	}

	/* ---- inside the block ---- */
	out("mfgcfg clock gates ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	wr32(MFGCFG_BASE + MFG_CG_CLR, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");
	out(" -> ");
	out_hex(rd32(MFGCFG_BASE + MFG_CG_CON));
	out("\n");

	{
		uint32_t id = rd32(MALI_BASE + GPU_ID);
		uint32_t shaders = rd32(MALI_BASE + GPU_SHADER_PRESENT);
		uint32_t tiler = rd32(MALI_BASE + GPU_TILER_PRESENT);
		uint32_t l2 = rd32(MALI_BASE + GPU_L2_PRESENT);

		out("GPU_ID ");
		out_hex(id);
		out(": ");
		out(mali_name(id));
		out(" r");
		out_dec((id >> 12) & 0xf);
		out("p");
		out_dec((id >> 4) & 0xff);
		out("\n  L2 features ");
		out_hex(rd32(MALI_BASE + GPU_L2_FEATURES));
		out(", tiler ");
		out_hex(rd32(MALI_BASE + GPU_TILER_FEATURES));
		out(", memory ");
		out_hex(rd32(MALI_BASE + GPU_MEM_FEATURES));
		out(", MMU ");
		out_hex(rd32(MALI_BASE + GPU_MMU_FEATURES));
		out("\n  address spaces ");
		out_hex(rd32(MALI_BASE + GPU_AS_PRESENT));
		out(", job slots ");
		out_hex(rd32(MALI_BASE + GPU_JS_PRESENT));
		out(", threads ");
		out_dec(rd32(MALI_BASE + GPU_THREAD_MAX));
		out("\n  shader cores ");
		out_hex(shaders);
		out(", tiler ");
		out_hex(tiler);
		out(", L2 ");
		out_hex(l2);
		out("\n");

		/* A soft reset: what any driver does first, and the GPU answers it with an interrupt bit. */
		wr32(MALI_BASE + GPU_INT_MASK, 0);
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);
		wr32(MALI_BASE + GPU_CMD, GPU_CMD_SOFT_RESET);
		out("soft reset: ");
		out(mali_wait(MALI_BASE + GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100) ?
		    "done\n" : "NO ANSWER\n");
		wr32(MALI_BASE + GPU_INT_CLEAR, 0xffffffffu);

		/* Its parts, each asked to power up and watched until it says it is ready. */
		out("L2 power: ");
		wr32(MALI_BASE + GPU_L2_PWRON, l2);
		out(mali_wait(MALI_BASE + GPU_L2_READY, l2, l2, 50) ? "ready" : "NOT READY");
		out(", tiler: ");
		wr32(MALI_BASE + GPU_TILER_PWRON, tiler);
		out(mali_wait(MALI_BASE + GPU_TILER_READY, tiler, tiler, 50) ? "ready" : "NOT READY");
		out(", shader cores: ");
		wr32(MALI_BASE + GPU_SHADER_PWRON, shaders);
		out(mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, shaders, 50) ? "ready" : "NOT READY");
		out(" (");
		out_hex(rd32(MALI_BASE + GPU_SHADER_READY));
		out(")\n");

		/*
		 * The first job. Address space 0 is put in identity mode -- no page tables yet, a
		 * GPU address is the physical one -- and slot 1 is given one job: write 0xc0ffee01
		 * into a word of DRAM that the processor cleared. The processor reading it back is
		 * the GPU's job manager, its MMU and its path to memory all working at once.
		 */
		{
			volatile uint32_t *job = (volatile uint32_t *)0x50000000ULL;
			volatile uint32_t *target = (volatile uint32_t *)0x50001000ULL;
			uint64_t as = MALI_BASE + AS0_BASE, js = MALI_BASE + JS_BASE(1);
			uint32_t raw;

			for (int i = 0; i < 16; i++) {
				job[i] = 0;
			}
			*target = 0;
			job[4] = (MALI_JOB_WRITE_VALUE << 1) | 1u;        /* 64-bit pointers */
			job[4] |= 1u << 16;                                /* job index 1 */
			job[8] = 0x50001000u;                              /* where */
			job[9] = 0;
			job[10] = MALI_WRITE_IMM32;                        /* what kind of value */
			job[12] = 0xc0ffee01u;                             /* the value */
			__asm__ volatile("dsb sy");

			wr32(as + AS_TRANSCFG_LO, AS_TRANSCFG_IDENTITY);
			wr32(as + AS_TRANSCFG_HI, 0);
			wr32(as + AS_MEMATTR_LO, 0x88888888u);
			wr32(as + AS_MEMATTR_HI, 0x88888888u);
			wr32(as + AS_COMMAND, AS_COMMAND_UPDATE);
			out("MMU address space 0 (identity): ");
			out(mali_wait(as + AS_STATUS, AS_STATUS_ACTIVE, 0, 50) ? "set\n" : "STILL BUSY\n");

			wr32(MALI_BASE + JOB_INT_MASK, 0);
			wr32(MALI_BASE + JOB_INT_CLEAR, 0xffffffffu);
			wr32(js + JS_HEAD_NEXT_LO, 0x50000000u);
			wr32(js + JS_HEAD_NEXT_HI, 0);
			wr32(js + JS_AFFINITY_NEXT_LO, shaders);
			wr32(js + JS_AFFINITY_NEXT_HI, 0);
			wr32(js + JS_CONFIG_NEXT, JS_CONFIG_AS0_FLUSHED);
			wr32(js + JS_COMMAND_NEXT, JS_COMMAND_START);
			mali_wait(MALI_BASE + JOB_INT_RAWSTAT, (1u << 1) | (1u << 17), 0xffffffffu, 100);
			raw = rd32(MALI_BASE + JOB_INT_RAWSTAT);
			out("job: interrupts ");
			out_hex(raw);
			out(", slot status ");
			out_hex(rd32(js + JS_STATUS));
			out(", MMU fault ");
			out_hex(rd32(as + AS_FAULTSTATUS));
			out(" at ");
			out_hex(rd32(as + AS_FAULTADDRESS_LO));
			out(", job's own status ");
			out_hex(job[0]);
			out("\n  the word the GPU was to write: ");
			out_hex(*target);
			out(*target == 0xc0ffee01u ? "  <- THE GPU RAN A JOB\n" : "  (not written)\n");
			wr32(MALI_BASE + JOB_INT_CLEAR, 0xffffffffu);
		}

		/* And back down, inside out. */
		wr32(MALI_BASE + GPU_SHADER_PWROFF, shaders);
		mali_wait(MALI_BASE + GPU_SHADER_READY, shaders, 0, 50);
		wr32(MALI_BASE + GPU_TILER_PWROFF, tiler);
		mali_wait(MALI_BASE + GPU_TILER_READY, tiler, 0, 50);
		wr32(MALI_BASE + GPU_L2_PWROFF, l2);
		mali_wait(MALI_BASE + GPU_L2_READY, l2, 0, 50);
	}
	wr32(MFGCFG_BASE + MFG_CG_SET, MFG_CG_BG3D);
	__asm__ volatile("dsb sy");

power_off:
	/* Everything that came up goes down again, the cores first and the bridge last. */
	while (up-- > 0) {
		const struct mali_domain *d = &mali_domains[up];

		if (up == 1 && !mali_bus_close()) {
			out("  the bus protection did not close; leaving MFG up\n");
			break;
		}
		out("  powering ");
		out(d->name);
		out(mali_domain_off(d) ? " off\n" : " off: NO ANSWER\n");
	}
	wr32(TOPCKGEN_BASE + CLK_CFG_1_CLR, MFG_SEL_FIELD | MFG_SEL_PDN);
	wr32(TOPCKGEN_BASE + CLK_CFG_1_SET, clk_cfg1 & (MFG_SEL_FIELD | MFG_SEL_PDN));
	__asm__ volatile("dsb sy");

rails_off:
	if (we_lit_vgpu) {
		pwrap_write(MT6358_BUCK_VGPU_CON0, vgpu_con & ~1u);
	}
	if (we_lit_vsram) {
		pwrap_write(MT6358_LDO_VSRAM_GPU_CON0, vsram_con & ~1u);
	}
	out("GPU probe done\n");
}
#endif /* GPU_PROBE */

#if CAM_PROBE
#include "mtkcam.h"

static const char cam_probe_flag[] = "DARWIN-REDWOOD:CAM-PROBE";
#endif /* CAM_PROBE */

void mtkloader_main(uint64_t dtb)
{
	/*
	 * Ramoops first of all, before the watchdog and before any device is touched: this record
	 * is what Android shows after the next boot as /sys/fs/pstore/console-ramoops-0, and it has
	 * to survive the loader dying anywhere below. Every line goes into the zone as it is
	 * produced, and plog_flush() puts it in DRAM before anything that can hang.
	 */
	/* What the previous boot left in the two zones, before this one touches them. The addresses
	 * are only right if these are the kernel's own headers: sig "DBGC" and the length its last
	 * boot wrote. A zero sig means this program is writing where ramoops is not. */
	uint32_t was_c_sig = PLOG_HDR->sig, was_c_start = PLOG_HDR->start, was_c_size = PLOG_HDR->size;
	volatile struct ramoops_hdr *was_pm = (volatile struct ramoops_hdr *)RAMOOPS_PMSG;
	uint32_t was_p_sig = was_pm->sig, was_p_start = was_pm->start, was_p_size = was_pm->size;

	/* The XNU log may already be in pmsg from the run that just reset the phone. */
	pmsg_has_host_keep = pmsg_has_keep();
	uint32_t mark = marker_get();

	/*
	 * When the previous run came back from XNU, its log is still in the console zone
	 * (xnu_returned or the watcher wrote it there before the reset). Do not reset that zone:
	 * the kernel's ramoops probe is the only reader left, and it runs after this program. A
	 * normal boot gets the old reset, so the zone starts with this run's lines.
	 */
	int console_valid = was_c_sig == RAMOOPS_SIG && was_c_start <= was_c_size &&
			    was_c_size <= PLOG_CAP;
	int keep_console = console_valid &&
			   (pmsg_has_host_keep || mark == MARK_DONE || mark == MARK_RUNNING);
	if (!keep_console) {
		plog_reset();
	}
	out("== mtkloader: early log, board " BOARD_NAME "\n");
	out("stage 1: entered, LK dtb ");
	out_hex(dtb);
	out("\n");
	out("zones before us: console ");
	out_hex(was_c_sig);
	out(" ");
	out_dec(was_c_start);
	out(" ");
	out_dec(was_c_size);
	out(", pmsg ");
	out_hex(was_p_sig);
	out(" ");
	out_dec(was_p_start);
	out(" ");
	out_dec(was_p_size);
	out("\n");
	out(keep_console ? "console: the previous log is kept for pstore\n" :
	    "console: reset for this boot\n");
	plog_flush();

	wdt_disable();
	out("stage 2: watchdog off, marker ");
	out_hex(mark);
	out(" at ");
	out_hex(MARKER_PA);
	out("\n");

	lk_dtb = dtb;
	display_find();
	/*
	 * lake's panel has a waterdrop notch and rounded corners over its first pixels: text drawn
	 * from y=0 is written where the panel shows nothing, which is why the first lines of an
	 * earlier run could not be read. Start below them, so a photograph of the screen has the
	 * whole log, the first stage included.
	 */
#if defined(BOARD_LAKE)
	fbcon_init(fb_base, fb_pitch, 160, 1);
#else
	fbcon_init(fb_base, fb_pitch, 0, 1);
#endif
	/* Stages 1 and 2 were logged before the panel was found, so they reached ramoops but never
	 * the screen. Draw what is already in the log now, and carry on below it. */
	for (uint32_t i = 0; i < PLOG_HDR->size; i++) {
		fbcon_putc(PLOG_DATA[i]);
	}
	out("stage 3: ramoops console ");
	out_hex(RAMOOPS_CONSOLE);
	out(" len ");
	out_hex(RAMOOPS_CONSOLE_SIZE);
	out(", pmsg ");
	out_hex(RAMOOPS_PMSG);
	out(" len ");
	out_hex(RAMOOPS_PMSG_SIZE);
	out("\n");
	plog_flush();

#if EARLY_LOG_ONLY
	/*
	 * Nothing else: no touch, no payload, no XNU. The point of this build is to find out
	 * whether LK -> this program -> Android's Image works at all; the log says how far it got
	 * even if the Image then fails.
	 */
	out("stage 4: early-log build, nothing else is brought up\n");
	out("stage 5: handing over to Android\n");
	chain_android();
#endif

	if (mark == MARK_DONE) {
		/* XNU's log was saved when it came back; leave ramoops as it is. The pmsg zone holds
		 * the kernel's lines (save_host_keep), not this boot's loader log, so chain_android()
		 * must not replace them. They are what Android is about to read as pmsg-ramoops-0. */
		pmsg_has_host_keep = 1;
		chain_android();
	}
	if (mark == MARK_RUNNING) {
		rescue_log();
		dbg_delay_ms(5000);
		chain_android();
	}

	plog_reset();
#if EMMC_PROBE && EMMC_PROBE_ONLY
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("== mtkloader: eMMC probe (back to Android afterwards) ==\n");
	emmc_probe();
	dbg_delay_ms(3000);
	chain_android();
#endif
#if TOUCH_PROBE
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("== mtkloader: touch screen probe ==\n");
#if TOUCH_NEEDS_FIRMWARE
	touch_probe();                  /* the TD4160's TCM protocol (SPI2, firmware in RAM) */
#else
	ft8057_probe();                 /* the FT8057M's register protocol (SPI0, flash firmware) */
#endif
	dbg_delay_ms(4000);
	chain_android();
#endif
#if GPU_PROBE
	if (pmsg_take(gpu_probe_flag, sizeof(gpu_probe_flag) - 1)) {
		fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
		fbc.x = 0;
		fbc.y = fbc.top = 0;
		out("== mtkloader: GPU probe ==\n");
		gpu_probe();
		dbg_delay_ms(4000);
	}
	chain_android();
#endif
#if CAM_PROBE
	if (pmsg_take(cam_probe_flag, sizeof(cam_probe_flag) - 1)) {
		fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
		fbc.x = 0;
		fbc.y = fbc.top = 0;
		out("== mtkloader: CAM probe ==\n");
		cam_probe();
		dbg_delay_ms(4000);
	}
	chain_android();
#endif
#if MSDC_TEST
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	out("== mtkloader: eMMC read test ==\n");
	msdc_self_test();
	dbg_delay_ms(4000);
	wdt_disable();
	chain_android();
#endif
	if (!boot_choice()) {
		chain_android();
	}
	fb_rect(0, 0, PANEL_W, PANEL_H, 0xff000000u);
	fbc.x = 0;
	fbc.y = fbc.top = 0;
	fbc.fg = 0xff40ff40u;
	out("== mtkloader: Darwin/XNU on X6826B (MT6768) ==\n");
	fbc.fg = 0xffffffffu;
	out("LK dtb ");
	out_hex(dtb);
	out("\n");
	connsys_dt_report(dtb);         /* Wi-Fi step 1: what Android's tree says of CONNSYS (mtkconnsys.h) */
	run_xnu();
}
