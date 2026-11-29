# The touch screen on the POCO C75 (lake)

What is established about this phone's touch controller and its bus, how it was found out, and what
is still open. Everything here was read off the phone itself, not taken from a vendor's tree.

## The part

Android's own driver answers this, through the sysfs node the vendor's `fts_ts` keeps per device:

```sh
P=/sys/devices/platform/1100a000.spi0/spi_master/spi0/spi0.0
cat $P/fts_driver_info
```

```
Driver Ver:FocalTech V4.2 20240407
Resolution:(0,0)~(719,1639)
Max Touchs:10
reset gpio:604,int gpio:513,irq:29
IC ID:0x8057
```

and

```sh
cat /proc/tp_info        # [Vendor]HKC_3rd,[FW]0x26,[IC]ft8057m
ls -l /sys/bus/spi/devices/spi0.0/driver   # -> .../drivers/fts_ts
```

So: a **FocalTech FT8057M** on **SPI0 (0x1100a000), chip select 0**, in a 720x1640 panel
(`focaltech,display-coords` in the device tree says the same: 719 x 1639), ten points.

The device tree's `compatible` is a list -- `novatek,NVT-ts-spi`, `focaltech,fts`, `chipone-tddi` --
so it names three possible parts and settles nothing; the bound driver does.

## The pins

Two of them the device tree gives, and `su`-less debugfs confirms the same numbers:

| signal | GPIO | device tree | `/sys/kernel/debug/gpio` |
| --- | --- | --- | --- |
| reset | 92 | `focaltech,reset-gpio = <&pio 92 0>` | `gpio-604 (fts_reset_gpio)` |
| interrupt | 1 | `focaltech,irq-gpio = <&pio 1 0x2001>` | `gpio-513 (fts_irq_gpio)` |

(gpio numbers in debugfs are the pin plus the pinctrl chip's base of 512.)

The four bus pins are **not** in the device tree: there is no `pinctrl-0` on `touch@0` and none on
`spi0@1100a000`. Linux never muxes them, so the preloader (and LK) must have, and the pins Android's
pinctrl debug shows as unclaimed say nothing about them. The loader's own probe dumps every pin's
function straight out of `GPIO_MODE<n>` (`0x10005300 + 0x10 * (pin / 8)`) and prints the ones that
are not plain GPIO; that is how the pads are identified rather than guessed.

## The registers

Read through the vendor driver on a running phone, which is the reference every loader reading is
compared against:

```sh
echo a3 > $P/fts_rw_reg; cat $P/fts_rw_reg     # Read A3: 80
echo 9f > $P/fts_rw_reg; cat $P/fts_rw_reg     # Read 9F: 57     -> IC ID 0x8057
echo a6 > $P/fts_rw_reg; cat $P/fts_rw_reg     # Read A6: 26     -> firmware 0x26
echo a8 > $P/fts_rw_reg; cat $P/fts_rw_reg     # Read A8: AE     -> vendor 0xae
cat $P/fts_dump_reg
```

```
Power Mode:0x01   FW Ver:0x26   Vendor ID:0xae   Gesture Mode:0x00
```

So a working driver must see **0xa3 = 0x80, 0xa6 = 0x26, 0xa8 = 0xae**. These are the numbers the
loader's probe prints and the kernel driver will be judged by.

## What the runs settled

* **The clock gate was never closed.** `CG1_STA` (0x10001098) reads `0x3e70`: bit 1 is clear, so
  LK hands SPI0's clock over already running. Nothing in `INFRACFG_AO` is written any more -- the
  first version wrote `0xffffffff` to four gate registers at once, which closed clocks it did not
  name (the eMMC's among them) and took the phone down at boot on 25 November.
* **The register map is the "old" one.** Linux's spi-mt65xx.c for `mediatek,mt6765-spi` (mt6768
  runs the same compatible) puts command at 0x18, status at 0x1c, pad select at 0x24 and the
  timing at 0x28 -- exactly the map this file was written from. The "new" map (0x20/0x24/0x2c) was
  a guess from newer SoCs; on the phone it never started a transfer (act stuck set, status 0).
* **STATUS0 (0x1c) is read-only.** Writing `0xffffffff` to it -- as the first `spi_xfer()` did --
  went nowhere. The register that clears by a read is STATUS1 (0x20), and the end of a transfer
  reads that one now.
* **The clock is left at what Android runs it**: the `spi_sel` mux is not written (writing
  CLK_CFG_2's companions is the same group-write mistake the gates were), so the source is
  syspll3_d2 at 109.2 MHz; 16 ticks a half-period (CFG2 = 0x00100010) make 3.4 MHz.
* **The read framing carries 0xc0.** fts_ts's V4 read is `reg, 0xc0, addr_hi, addr_lo` with the
  chip select low for the whole exchange, ten bytes out on lake; the earlier plain `reg, dummy`
  got nothing. After reset the chip gets the full 200 ms (`TOUCH_RESET_BOOT_MS`) to load its
  firmware from its own flash before the first read.

## Two bugs of the loader's SPI code, found this way

1. **The status bit was read as a done flag.** Bit 1 of `SPI_STATUS0` is the controller's *busy*
   flag: set while a transfer runs, cleared when it ends. `spi_xfer()` waited for bit 0 to be *set*,
   so it returned at once -- before a byte had left -- and the receive FIFO handed back whatever
   the previous transfer had left in it. The symptom is unmistakable once seen: the same bytes for
   every register, the same bytes in both clock modes, six `0x85` in a row with zeros on MOSI.
2. **The clock mode was mode 3.** The TCM controller of the Infinix Hot 20 wants CPOL = CPHA = 1;
   FocalTech's parts want **mode 0** (the same driver in `drivers/input/hakios.goodix.c` writes
   `SPI_CPHA = SPI_CPOL = 0` for the FT3680). `spi_mode` is held separately and both are tried.

## Framing

Three are tried by the loader's probe, and the bytes of each are printed:

| | what goes out | who uses it |
| --- | --- | --- |
| A | `reg, 0xa0, len, 3 dummies, data..., CRC-16/Kermit` | FTS 5.x, the FT3680 in `hakios.goodix.c` |
| B | `reg, dummy, data...` | this family on this phone (`fts_ts`, FocalTech V4.2) |
| C | `reg` on one chip select, `data` on the next | some parts |

`ft8057_tcm.c` (the reference driver at the top of this repository) is written for B: read flag 0,
one dummy byte, data from `rx[2]`.

## Running the probe

```sh
export HAKIOS_SERIAL=...            # adb devices
tools/touch-probe.sh                # ~4 minutes, Android comes back by itself
```

It flashes the loader with `TOUCH_PROBE=1` to `boot_a`, prints the pin functions, the SPI
registers, the interrupt and reset lines, then each framing in both clock modes, and reads the log
back through `adb exec-out` -- no root on the phone is needed.

## What it actually is (29 November)

The chip does **not** run an application out of its own flash. Android's `ft8057m_spi.ko` uploads
`/vendor/firmware/focaltech_fw_hkc.bin` into the chip's SRAM on every boot: 65472 bytes of PRAM,
then 4032 bytes of DRAM, in 0x7ff0-byte pieces (register `0xad` carries the address, `0xae` the
piece), then command `0x08` starts it (`fts_fwupg_work`, `fts_fw_download`, `fts_dpram_write`).
Until that happens every register except the boot ID reads `0xef`:

| register | boot ROM | application |
| --- | --- | --- |
| `0x90` | `0x80 0x57` (boot id) | `0x00 0x07` |
| `0xA3` | `0xef` | `0x80` (chip id) |
| `0xA6` | `0xef` | `0x26` (firmware) |
| `0xA8` | `0x70` | `0xae` (vendor) |
| `0x00` | `0xef` | `0x00` |

A **warm reboot from Android keeps the application**: the touch rail stays up, LK does not pulse
reset, and the loader finds `0xA3 = 0x80`, `0xA6 = 0x26`, `0xA8 = 0xae` with no reset and no
download. That is the normal way into XNU here (`tools/boot-xnu.sh`), so the loader and the kernel
driver must **not reset the chip**. A cold boot finds the boot ROM and touch waits until Android
has run once.

Reports use FTS 5.x framing (`reg, 0xa0, len_hi, len_lo, 0, 0, 0`, data, CRC-16/Kermit) at
register `0x01`, not `0x00` and not framing B. The first read returns 21 bytes (two points);
`fts_irq_handler()` asks for the rest from register `0x16` and on, 21 bytes at a time. Protocol A
is the one this panel uses (`buf[1] & 0xf` = points, high nibble 0); a point is six bytes from
`buf + 2`:

```
[0] event (7:6) | X[11:8]      event 0 down, 1 up, 2 contact/move
[1] X[7:0]
[2] id (7:4)    | Y[11:8]
[3] Y[7:0]
[4] pressure
[5] area
```

The raw axes fit the panel as `X 0..719`, `Y 0..1639` (an earlier line printed them swapped).
Boot-arg **`touchscreen=3`** selects `bsd/dev/redwood_ft8057.c`; `2` stays the Infinix's TD4160.
The driver reads `0xA3 = 0x80` before touching the bus, then polls GPIO1 and reads the reports
above, posting `REDWOOD_TOUCH_DOWN/MOVE/UP` with the same picture mapping as the TD4160 driver.

The 29 November probe, warm reboot, one finger:

```
read 0xa3 (app id): 0x80 ok
read 0xa6: 0x26 ok
read 0xa8: 0xae ok
raw 1: 0x90 0x1 0x80 0xb3 0x4 0x2e 0x19 0x30
report 1: 1 point(s) (179, 1070) e2 i0 p25
raw 2: 0x90 0x3 0x82 0x52 0x2 0x86 0x18 0x30 0x81 0x77 0x12 0x9a
report 2: 3 point(s) (594, 646) e2 i0 p24 (375, 666) e2 i1 p24 (190, 727) e2 i2 p22
```

(The probe line prints `(X, Y)` after the axes were corrected; the earlier run's
`(1070, 179)` was `(Y, X)`.)

## The large-transfer dead ends

The firmware upload needs a 32752-byte chip-select cycle, while the controller's FIFO is 32
bytes. Two paths were tried and neither works on lake:

* the four pins driven by hand (`spi_bitbang_xfer_mode0`) -- pins 25..28 are the SPI2 pins of the
  Infinix, not SPI0's own pads; the chip does not answer at all (`stream read 0x90: 0x0 0x0`);
* the controller's pause/resume streaming (`spi_xfer_stream`, `SPI_CMD_PAUSE_EN`) -- the pause
  flag was never seen and the ECC of the uploaded PRAM did not match (`chip 0xcdd, host 0xa2e2`).

Neither is needed on the warm-reboot path; a cold-boot upload would need the controller's DMA or
a correct SPI0 pad map.

## In XNU: the bus answers, then the first real read stops (29 November)

The driver in `bsd/dev/redwood_ft8057.c` came up in four runs, each one narrowing the point where
it stops:

* **300 s, 29 November** -- no `ft8057:` line at all. The loader still pulsed reset on GPIO92
  (`touch: ... reset GPIO92 (15 ms low)`), which throws away the application Android had put in
  the chip's SRAM, and the driver's first print came only after the chip ID read, so nothing said
  where it went. Fixed: lake sets `TOUCH_NO_RESET=1` (the loader now prints
  `no reset: its application is in SRAM`) and the driver prints at thread start, after the
  mappings and after the bus setup.
* **600 s** -- `thread running`, `spi mapped`, `the bus is set up`, then nothing, not even the
  `waiting` line the spin limit prints: the thread was inside `spi_xfer`, before its poll. A read
  of a register whose module clock is off need not return, and the time limit inside the poll never
  gets a chance to fire.
* **600 s, steps printed** -- the first register read is healthy (`CMD 0 STATUS0 0`), `CMD` reads
  back `0x3000`, `CFG1 0x9000f`, and after `act` is written `CMD` is still `0x3000`: the state
  machine cleared `act` without moving a byte, and the thread then stuck in the drain of the
  receive FIFO (an empty FIFO is not a read that returns).
* **450 s, the loader's way** -- `spi_setup()` before every transfer, the fixed delay instead of a
  poll of `STATUS0`'s busy bit, `STATUS1` read to clear it, and no drain when `act` is still set:
  `a transfer of 10 bytes ran, STATUS1 0x1` twice, and then silence again. So the command is
  accepted and `act` clears, but the FIFO never fills and the drain still waits on the bus.

What that says: the controller's *register* interface is clocked (reads and writes work) while the
*shift engine* is not -- the functional clock of SPI0 is off by the time a kernel thread runs. In
the loader's probe it still ran, because there the bus was used straight after LK, with LK's clock
state intact; XNU's own early boot (cpufreq, scp) has moved on since.

The next step, in this order:

1. drain only as many words as `STATUS1` says are there, so an empty FIFO can never hold a thread
   again, and print what `STATUS1` held;
2. enable SPI0's functional clock from the driver -- the single gate bit for the module in
   INFRA_AO, never a whole `CG*_CLR` group (25 November: group writes closed other clocks' gates
   and the phone bootlooped) -- and read `CLK_CFG_2` back to say what the mux really is;
3. or hand the bus over already clocked: the loader knows how to read the chip (it does, in probe
   mode), so in the release path it could bring SPI0 up, make one transfer and leave the clock on,
   and the kernel would find exactly the state that worked.
