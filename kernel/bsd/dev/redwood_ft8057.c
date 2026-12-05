/*
 * The POCO C75 4G / Redmi 14C (lake) touch screen: a FocalTech FT8057M on SPI0 (0x1100a000),
 * chip select 0, reset on GPIO92, interrupt on GPIO1 (EINT1, low while a report waits). Only with
 * boot-arg touchscreen=3 (2 is the Infinix's TD4160).
 *
 * The FT8057M runs no application out of its own flash. Android's driver downloads
 * focaltech_fw_hkc.bin into its SRAM on every boot, and the normal way into XNU here is a warm
 * reboot from Android: the touch rail stays up and the application survives the reboot, so this
 * driver must not reset the chip. It reads the application chip ID (0xA3 = 0x80) and, when it is
 * there, reads reports; when it is not (a cold boot, before Android has run once), it says so and
 * leaves the chip alone rather than wiping the SRAM with a reset.
 *
 * The bus and framing come from the loader probe that made the chip answer on 26 November. This
 * driver is the lake twin of bsd/dev/redwood_tcm.c: that one drives the Infinix Hot 20's
 * OmniVision TD4160 on SPI2 with TCM framing; on this phone the controller is a FocalTech part
 * speaking fts_ts over SPI0. The two have nothing in common below the pins.
 *
 * There is no clock, pinctrl or SPI framework in this kernel, so the driver reaches the registers
 * itself, as the TD4160 driver beside it does:
 *   pins     SPI0 is the controller's own four pins and its device tree carries no pinctrl state
 *            (the preloader muxes them): what the driver has to set up is the timing registers.
 *            GPIO1 is the interrupt; GPIO92 is left alone.
 *   SPI      the controller in FIFO mode, polled, 32 bytes at a time, mode 0.
 *   chip     FTS 5.x framing: {reg, 0xa0, length_hi, length_lo, 0, 0, 0}, the data, then a
 *            CRC-16/Kermit of the data. Reports are register 0x01: a two-byte header whose second
 *            byte is 0x0N for protocol A (N points) or 0x2N for protocol B, then six bytes a
 *            point (eight for protocol B). The first read returns 21 bytes (two points); the rest
 *            of a longer report comes from register 0x16 and on, 21 bytes at a time, because the
 *            FIFO holds 32.
 *
 * A point in protocol A is six bytes after the two-byte header:
 *   [0] event (bits 7:6) | X[11:8]
 *   [1] X[7:0]
 *   [2] id (bits 7:4) | Y[11:8]
 *   [3] Y[7:0]
 *   [4] pressure
 *   [5] area
 * The event is 0 down, 1 up, 2 contact (a move); the id is the finger's slot.
 *
 * No interrupt is used: a thread looks at the interrupt line 125 times a second (boot-arg
 * touch_poll_us=N: every N microseconds instead of 8000), the same shape as the TD4160 driver.
 *
 * Register layouts: Linux drivers/spi/spi-mt65xx.c and drivers/pinctrl/mediatek, and for the
 * chip's own language the vendor fts_ts driver. docs/lake-touch.md says what each line means.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

/* ---- the addresses this board's touch screen is at (mtkloader/board.h, same values) ---- */

#define TOUCH_SPI_PHYS      0x1100A000
#define TOUCH_SPI_SIZE      0x1000
#define GPIO_PHYS           0x10005000
#define GPIO_SIZE           0x1000

#define PIN_IRQ             1               /* low while a report waits */

/*
 * The source is what Android leaves running, syspll3_d2 at 109.2 MHz (mtkloader/mtkspi.h measured
 * it: CLK_CFG_2 = 0x1000101). Sixty-four ticks a period divide that by thirty-two: 3.4 MHz, the
 * same setup the loader's probe read the chip with.
 */
#define SPI_TICKS           16              /* 109.2 MHz over 32: 3.4 MHz */

/* ---- registers: Linux's drivers/spi/spi-mt65xx.c, "mediatek,mt6765-spi" ---- */

#define SPI_CFG0            0x00
#define SPI_CFG1            0x04
#define SPI_TX_DATA         0x10
#define SPI_RX_DATA         0x14
#define SPI_CMD             0x18
#define SPI_STATUS0         0x1c
#define SPI_STATUS1         0x20
#define SPI_PAD_SEL         0x24
#define SPI_CFG2            0x28

#define SPI_CFG0_CS_HOLD_SHIFT    0
#define SPI_CFG0_CS_SETUP_SHIFT   16
#define SPI_CFG1_CS_IDLE_SHIFT    0
#define SPI_CFG1_PACKET_LOOP_SHIFT 8
#define SPI_CFG1_PACKET_LEN_SHIFT 16
#define SPI_CFG2_SCK_HIGH_SHIFT   0
#define SPI_CFG2_SCK_LOW_SHIFT    16

#define SPI_CMD_ACT         (1u << 0)
#define SPI_CMD_RESUME      (1u << 1)
#define SPI_CMD_RST         (1u << 2)
#define SPI_CMD_DEASSERT    (1u << 5)
#define SPI_CMD_SAMPLE_SEL  (1u << 6)
#define SPI_CMD_CPHA        (1u << 8)
#define SPI_CMD_CPOL        (1u << 9)
#define SPI_CMD_TXMSBF      (1u << 12)
#define SPI_CMD_RXMSBF      (1u << 13)
#define SPI_CMD_TX_ENDIAN   (1u << 14)
#define SPI_CMD_RX_ENDIAN   (1u << 15)

#define SPI_STATUS0_DONE    (1u << 0)
#define SPI_STATUS0_BUSY    (1u << 1)

#define SPI_FIFO_BYTES      32

/*
 * INFRA's clock gates, read only for now: CG1_STA bit 1 is SPI0. The loader's probe prints the
 * same register (mtkloader/mtkloader.c, ft8057_probe) and saw 0x3e70 there, bit 1 clear: the gate
 * was open because LK had left it open. If the kernel sees it set, the shift engine has no clock
 * and that, not the framing, is why every transfer reports itself done and moves no byte.
 */
#define INFRA_PHYS          0x10001000
#define INFRA_SIZE          0x1000
#define INFRA_CG1_STA       0x98
#define INFRA_CG1_SPI0_BIT  (1u << 1)

/* ---- the GPIO block (mtkloader/mtkspi.h has the same, with the bank arithmetic spelled out) ---- */

#define GPIO_MODE(pin)      (0x300u + 0x10u * ((uint32_t)(pin) / 8u))
#define GPIO_MODE_SHIFT(pin) (((uint32_t)(pin) % 8u) * 4u)
#define GPIO_DIR_BANK(pin)  (0x000u + 0x10u * ((uint32_t)(pin) / 32u))
#define GPIO_OUT_BANK(pin)  (0x100u + 0x10u * ((uint32_t)(pin) / 32u))
#define GPIO_IN_BANK(pin)   (0x200u + 0x10u * ((uint32_t)(pin) / 32u))
#define GPIO_BIT(pin)       (1u << ((uint32_t)(pin) % 32u))

/* ---- FocalTech registers and report geometry ---- */

#define FT_REG_TOUCH_DATA   0x01            /* first byte of the report window */
#define FT_REG_NEXT_READ    0x16            /* 0x01 + 21: the second 21-byte piece */
#define FT_REG_CHIP_ID      0xA3            /* 0x80 when the application is running */
#define FT_REG_BOOT_ID      0x90            /* 0x80 0x57 in the boot ROM */
#define FT_REG_FW_VER       0xA6
#define FT_REG_VENDOR_ID    0xA8

#define FT_READ_CTRL        0xa0
#define FT_HEADER_LEN       7
#define FT_FIRST_READ       21              /* two protocol-A points */
#define FT_PIECE            21              /* what one FIFO-sized read carries */

#define FT_PROTO_A          0
#define FT_PROTO_B          2
#define FT_POINT_A          6
#define FT_POINT_B          8
#define FT_MAX_POINTS       10
#define FT_REPORT_MAX       (4 + FT_MAX_POINTS * FT_POINT_B)    /* 84, protocol B */

#define FT_TIMEOUT_MS       300
#define FT_STEP_MS          20

/* ---- state ---- */

static vm_offset_t spi, gpio, infra;
static uint64_t touch_reports, touch_points, touch_stalls;
static uint32_t last_x, last_y;
static uint32_t irq_seen_low;
static const char *touch_failed;
static bool finger_down[FT_MAX_POINTS];

/* ---- register access ---- */

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
}

/* ---- the interrupt pin: read only, the reset is the loader's and Android's ---- */

static void
pin_mode_gpio(uint32_t pin)
{
	uint32_t at = GPIO_MODE(pin);

	wr(gpio, at, rd(gpio, at) & ~(0xfu << GPIO_MODE_SHIFT(pin)));
	__asm__ volatile("dsb sy");
}

static void
pin_input(uint32_t pin)
{
	wr(gpio, GPIO_DIR_BANK(pin) + 8, GPIO_BIT(pin));
}

static int
pin_get(uint32_t pin)
{
	return (rd(gpio, GPIO_IN_BANK(pin)) >> ((uint32_t)pin % 32u)) & 1u;
}

/* ---- the bus: SPI0 in FIFO mode, polled ---- */

static void
spi_setup(void)
{
	wr(spi, SPI_CMD, SPI_CMD_RST);          /* whatever the last transfer left behind */
	wr(spi, SPI_CMD, 0);                    /* mode 0: CPOL = CPHA = 0, what FocalTech wants */
	wr(spi, SPI_CFG2, ((SPI_TICKS - 1) << SPI_CFG2_SCK_HIGH_SHIFT) |
	    ((SPI_TICKS - 1) << SPI_CFG2_SCK_LOW_SHIFT));
	wr(spi, SPI_CFG0, ((SPI_TICKS - 1) << SPI_CFG0_CS_HOLD_SHIFT) |
	    ((SPI_TICKS - 1) << SPI_CFG0_CS_SETUP_SHIFT));
	wr(spi, SPI_PAD_SEL, 0);
}

static int
spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	static uint32_t xfers;          /* the first two transfers say what the bus does */
	bool trace = xfers < 5;

	if (len == 0 || len > SPI_FIFO_BYTES) {
		return 0;
	}
	if (trace) {
		xfers++;
	}
	/*
	 * The controller is set up again for every transfer: the last one leaves its FIFO and its
	 * command (act, the mode bits) behind, and the loader's probe found this out on 26 November
	 * -- with one setup for the first transfer only, every read came back as the same bytes.
	 */
	spi_setup();
	wr(spi, SPI_CMD, SPI_CMD_TXMSBF | SPI_CMD_RXMSBF);
	wr(spi, SPI_CFG1, ((len - 1) << SPI_CFG1_PACKET_LEN_SHIFT) |
	    (0 << SPI_CFG1_PACKET_LOOP_SHIFT) | ((SPI_TICKS - 1) << SPI_CFG1_CS_IDLE_SHIFT));

	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t word = 0;

		for (uint32_t k = 0; k < 4 && i + k < len; k++) {
			word |= (uint32_t)(tx ? tx[i + k] : 0xff) << (k * 8);
		}
		wr(spi, SPI_TX_DATA, word);
	}
	wr(spi, SPI_CMD, rd(spi, SPI_CMD) | SPI_CMD_ACT);

	/*
	 * Wait by the clock, not by the status register: bit 0 of STATUS0 is the controller's *busy*
	 * flag (set while a transfer runs, cleared when it is done), so polling for it to be set
	 * returns at once and the receive FIFO then hands back whatever the last transfer left.
	 * Ten bytes at 3.4 MHz take under 30 us; forty microseconds a byte is the loader's margin.
	 */
	delay(20 + 40 * len);

	if (rd(spi, SPI_CMD) & SPI_CMD_ACT) {
		/*
		 * The state machine never ran -- the functional clock is off, and the command register
		 * keeps act set. Reading the receive FIFO here is what ended the 29 November run's
		 * thread without a word: an empty FIFO is not a read that returns, and the thread waited
		 * on the bus for ever. So: count it, say it once, and leave the FIFO alone.
		 */
		touch_stalls++;
		touch_failed = "the SPI controller does not run (act stays set): its clock is off";
		if (touch_stalls <= 3) {
			printf("ft8057: the transfer did not run: CMD %#x STATUS0 %#x CFG2 %#x\n",
			    rd(spi, SPI_CMD), rd(spi, SPI_STATUS0), rd(spi, SPI_CFG2));
		}
		wr(spi, SPI_CMD, SPI_CMD_RST);
		return 0;
	}
	(void)rd(spi, SPI_STATUS1);     /* this one clears by a read; STATUS0 is read-only */
	if (trace) {
		printf("ft8057: a transfer of %u bytes ran, STATUS0 %#x STATUS1 %#x, "
		    "the receive FIFO is next\n", len, rd(spi, SPI_STATUS0), rd(spi, SPI_STATUS1));
	}
	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t word = rd(spi, SPI_RX_DATA);

		for (uint32_t k = 0; k < 4 && i + k < len; k++) {
			if (rx) {
				rx[i + k] = (uint8_t)(word >> (k * 8));
			}
		}
	}
	if (trace) {
		printf("ft8057: the receive FIFO gave the %u bytes\n", len);
	}
	return 1;
}

/* ---- FTS 5.x framing ---- */

/* CRC-16/Kermit: polynomial 0x8408 reflected, initial 0xffff, as the vendor's rckit_crc16(). */
static uint16_t
ft_crc16(const uint8_t *data, uint32_t len)
{
	uint16_t crc = 0xffff;

	for (uint32_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

static int
ft_read(uint8_t reg, void *dst, uint32_t len)
{
	uint8_t tx[FT_HEADER_LEN + FT_PIECE + 2];
	uint8_t rx[FT_HEADER_LEN + FT_PIECE + 2];
	uint32_t total = FT_HEADER_LEN + len + 2;
	uint16_t expected, received;
	static uint32_t bad;            /* the first three failures say why, the rest are counted */

	if (len == 0 || total > sizeof(tx)) {
		return 0;
	}
	memset(tx, 0, sizeof(tx));
	memset(rx, 0, sizeof(rx));
	tx[0] = reg;
	tx[1] = FT_READ_CTRL;
	tx[2] = (uint8_t)(len >> 8);
	tx[3] = (uint8_t)len;

	if (!spi_xfer(tx, rx, total)) {
		if (bad++ < 3) {
			printf("ft8057: register %#x: the transfer did not run\n", reg);
		}
		return 0;
	}
	if (rx[3] & 0xa0) {             /* bit 7 busy, bit 5 CRC error */
		if (bad++ < 3) {
			printf("ft8057: register %#x: the header says %#x (bit 7 busy, bit 5 CRC)\n",
			    reg, rx[3]);
		}
		return 0;
	}
	expected = ft_crc16(rx + FT_HEADER_LEN, len);
	received = (uint16_t)(rx[FT_HEADER_LEN + len] |
	    (rx[FT_HEADER_LEN + len + 1] << 8));
	if (expected != received) {
		if (bad++ < 3) {
			printf("ft8057: register %#x: CRC %#x, the chip said %#x; "
			    "bytes %#x %#x %#x %#x %#x %#x %#x\n", reg, expected, received,
			    rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6]);
		}
		return 0;
	}
	bad = 0;
	memcpy(dst, rx + FT_HEADER_LEN, len);
	return 1;
}

/* ---- the picture's proportions (the same as bsd/dev/redwood_tcm.c) ---- */

#define PANEL_W         720
#define PANEL_H         1640
#define PICTURE_H       (PANEL_W * 2436 / 1125)
#define PICTURE_TOP     ((PANEL_H - PICTURE_H) / 2)
#define PICTURE_W       (PANEL_H * 1125 / 2436)
#define PICTURE_CROP    ((PICTURE_W - PANEL_W) / 2)
#define ONE_W           750
#define ONE_H           1624
#define ONE_CROP        ((ONE_W - PANEL_W) / 2)
#define ONE_TOP         ((PANEL_H - ONE_H) / 2)

static uint32_t fit;

static uint32_t
picture_x(uint32_t x)
{
	if (fit == 3) {
		return (x + ONE_CROP) * 65535 / (ONE_W - 1);
	}
	if (fit != 2) {
		return x * 65535 / (PANEL_W - 1);
	}
	return (x + PICTURE_CROP) * 65535 / (PICTURE_W - 1);
}

static uint32_t
picture_y(uint32_t y)
{
	if (fit == 3) {
		y = y <= ONE_TOP ? 0 : y - ONE_TOP;
		return y >= ONE_H ? 65535 : y * 65535 / (ONE_H - 1);
	}
	if (fit != 1) {
		return y * 65535 / (PANEL_H - 1);
	}
	if (y <= PICTURE_TOP) {
		return 0;
	}
	y -= PICTURE_TOP;
	return y >= PICTURE_H ? 65535 : y * 65535 / (PICTURE_H - 1);
}

/* ---- one report ---- */

static void
ft_report(const uint8_t *buf, uint32_t length)
{
	bool seen[FT_MAX_POINTS] = { false };
	uint32_t proto = buf[1] >> 4;
	uint32_t n = buf[1] & 0x0fu;
	uint32_t at = proto == FT_PROTO_B ? 4 : 2;
	uint32_t step = proto == FT_PROTO_B ? FT_POINT_B : FT_POINT_A;

	if (n > FT_MAX_POINTS) {
		n = FT_MAX_POINTS;
	}
	if (at + n * step > length) {
		n = (length - at) / step;
	}
	touch_reports++;
	{
		static uint32_t shown;

		/* The 2 December run counted 338 reports while nobody touched the screen, so the raw
		 * frame matters more than the count: the first three say whether the chip sent a real
		 * report or the driver read something stale after a spurious interrupt. */
		if (shown < 3) {
			shown++;
			printf("ft8057: raw %u: %#x %#x %#x %#x %#x %#x %#x %#x (proto %u, %u points)\n",
			    length, buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7],
			    proto, n);
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *p = buf + at + i * step;
		uint32_t event = p[0] >> 6;
		uint32_t id = p[2] >> 4;
		uint32_t x = p[1] | ((uint32_t)(p[0] & 0x0fu) << 8);
		uint32_t y = p[3] | ((uint32_t)(p[2] & 0x0fu) << 8);

		if (id >= FT_MAX_POINTS) {
			continue;
		}
		if (event == 1) {               /* lifted */
			if (finger_down[id]) {
				redwood_touch_post(REDWOOD_TOUCH_UP, (int)id,
				    picture_x(last_x), picture_y(last_y));
				finger_down[id] = false;
			}
			continue;
		}
		if (x >= PANEL_W) {
			x = PANEL_W - 1;
		}
		if (y >= PANEL_H) {
			y = PANEL_H - 1;
		}
		last_x = x;
		last_y = y;
		seen[id] = true;
		touch_points++;
		redwood_touch_post(finger_down[id] ? REDWOOD_TOUCH_MOVE : REDWOOD_TOUCH_DOWN,
		    (int)id, picture_x(x), picture_y(y));
		finger_down[id] = true;
	}
	for (uint32_t id = 0; id < FT_MAX_POINTS; id++) {
		if (finger_down[id] && !seen[id]) {
			redwood_touch_post(REDWOOD_TOUCH_UP, (int)id,
			    picture_x(last_x), picture_y(last_y));
			finger_down[id] = false;
		}
	}
}

/* ---- the thread that watches the line ---- */

static void
ft_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t buf[FT_REPORT_MAX];
	uint32_t poll_us = 8000;
	uint8_t id = 0;

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	PE_parse_boot_argn("fbfit", &fit, sizeof(fit));
	if (poll_us < 250 || poll_us > 100000) {
		poll_us = 8000;
	}
	printf("ft8057: thread running, a report check every %u us\n", poll_us);

	spi = ml_io_map(TOUCH_SPI_PHYS, TOUCH_SPI_SIZE);
	gpio = ml_io_map(GPIO_PHYS, GPIO_SIZE);
	infra = ml_io_map(INFRA_PHYS, INFRA_SIZE);
	printf("ft8057: spi mapped at %#llx, gpio at %#llx\n", (unsigned long long)spi,
	    (unsigned long long)gpio);
	printf("ft8057: INFRA CG1_STA %#x (SPI0's gate %s)\n", rd(infra, INFRA_CG1_STA),
	    (rd(infra, INFRA_CG1_STA) & INFRA_CG1_SPI0_BIT) ? "is CLOSED" : "is open");
	printf("ft8057: a first read of the bus: CMD %#x STATUS0 %#x STATUS1 %#x\n",
	    rd(spi, SPI_CMD), rd(spi, SPI_STATUS0), rd(spi, SPI_STATUS1));
	pin_mode_gpio(PIN_IRQ);
	pin_input(PIN_IRQ);
	spi_setup();
	printf("ft8057: the bus is set up, the chip's ID is the next read\n");

	/*
	 * The reset is deliberately not touched: the application lives in the chip's SRAM, and
	 * Android put it there before the warm reboot into XNU. A cold boot finds the boot ROM
	 * (0x90 = 0x80 0x57, 0xA3 = 0xef) and there is nothing this kernel can do about it
	 * without the firmware image -- say so once and leave the bus alone.
	 */
	for (uint32_t i = 0; i < 50; i++) {
		int ok = ft_read(FT_REG_CHIP_ID, &id, 1);

		if (ok && id == 0x80) {
			break;
		}
		if (i < 4) {
			printf("ft8057: attempt %u: %s, id %#x\n", i,
			    ok ? "the read went through" : "the read did not", id);
		}
		delay(10 * 1000);
	}
	if (id != 0x80) {
		touch_failed = "the chip has no application: boot Android once after power-on";
		printf("ft8057: no application (0xa3 = 0x%02x); %s\n", id, touch_failed);
		return;
	}
	printf("ft8057: application running (0xa3 = 0x80), bus on SPI0, looking at GPIO%u every %u us\n",
	    PIN_IRQ, poll_us);

	for (unsigned tick = 1;; tick++) {
		if (!pin_get(PIN_IRQ)) {
			irq_seen_low++;
			for (uint32_t burst = 0; burst < 32 && !pin_get(PIN_IRQ); burst++) {
				uint32_t proto, n, need, off, reg;

				if (!ft_read(FT_REG_TOUCH_DATA, buf, FT_FIRST_READ)) {
					break;
				}
				proto = buf[1] >> 4;
				n = buf[1] & 0x0fu;
				need = (proto == FT_PROTO_B ? 4 : 2) +
				    n * (proto == FT_PROTO_B ? FT_POINT_B : FT_POINT_A);
				if (need > sizeof(buf)) {
					need = sizeof(buf);
				}
				for (off = FT_FIRST_READ, reg = FT_REG_NEXT_READ; off < need;
				    reg += FT_PIECE) {
					uint32_t chunk = need - off;

					if (chunk > FT_PIECE) {
						chunk = FT_PIECE;
					}
					if (!ft_read((uint8_t)reg, buf + off, chunk)) {
						break;
					}
					off += chunk;
				}
				ft_report(buf, need);
			}
		}
		if (tick % (60 * (1000000 / poll_us)) == 0) {
			uint32_t opens = 0, reads_ = 0;

			redwood_touch_stats(&opens, &reads_);
			printf("ft8057: so far %llu reports and %llu finger positions, the last at %u, "
			    "%u; the interrupt line has been low %u times; %llu transfers did not "
			    "finish; %s has been opened %u times and read %u%s%s\n",
			    touch_reports, touch_points, last_x, last_y, irq_seen_low, touch_stalls,
			    REDWOOD_TOUCH_DEVICE, opens, reads_,
			    touch_failed ? "; " : "", touch_failed ? touch_failed : "");
		}
		delay(poll_us);
	}
}

void
redwood_ft8057_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &which, sizeof(which)) || which != 3) {
		return;
	}
	printf("ft8057: touchscreen=3, starting the reader thread\n");
	if (kernel_thread_start(ft_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("ft8057: cannot start the thread that reads the touch screen\n");
	}
}
