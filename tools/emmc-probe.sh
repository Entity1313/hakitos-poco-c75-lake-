#!/bin/bash
# Build mtkloader with the eMMC probe, put it in boot_a, run it once and print what the probe
# found. The probe reads the card and changes only the card's own state (HS_TIMING, BUS_WIDTH);
# nothing on the flash is written. docs/lake-emmc.md says what the lines mean.
#
# boot_a only, as always: never boot_b, never any other partition.
set -e
S=${HAKIOS_SERIAL:?set HAKIOS_SERIAL to the serial of your phone, as adb devices shows it}
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT=${EMMC_LOG_OUT:-$ROOT/logs/emmc-probe.log}
mkdir -p "$(dirname "$OUT")"

echo "==> building the loader with -DEMMC_PROBE=1 -DEMMC_PROBE_ONLY=1 (read the card, back to Android)"
# EMMC_PROBE_ONLY is what makes a run a minute instead of ten: the probe reads the card and
# chains Android, so nothing waits for XNU to boot iOS off a one-line, 25 MHz card.
export LOADER_FLAGS="-DEMMC_PROBE=1 -DEMMC_PROBE_ONLY=1"
make -C "$ROOT" loader >/dev/null

echo "==> packing boot_a (header v4, 64 MB partition)"
make -C "$ROOT" bootimg

echo "==> flashing boot_a"
[ "$(adb -s "$S" get-state 2>/dev/null)" = device ] && adb -s "$S" reboot bootloader
for i in $(seq 1 120); do fastboot devices | grep -q "$S" && break; sleep 1; done
fastboot devices | grep -q "$S" || { echo "the phone did not come up in fastboot"; exit 1; }
slot=$(fastboot -s "$S" getvar current-slot 2>&1 | sed -n 's/^current-slot: //p')
[ "$slot" = a ] || { echo "the current slot is '$slot', not a: refusing to flash"; exit 1; }
fastboot -s "$S" flash boot_a "$ROOT/build/boot.img"
fastboot -s "$S" reboot

echo "==> waiting for Android to come back"
for i in $(seq 1 150); do [ "$(adb -s "$S" get-state 2>/dev/null)" = device ] && break; sleep 3; done

echo "==> reading the probe out of pstore"
# console-ramoops-0 is what the loader writes; pmsg-ramoops-0 is the copy Linux takes at boot.
# Either may carry it, depending on how far Linux got before it refilled the console ring.
for f in console-ramoops-0 pmsg-ramoops-0; do
	adb -s "$S" shell "su -c 'cat /sys/fs/pstore/$f 2>/dev/null'" > "$OUT.$f" 2>/dev/null || true
done
cat "$OUT".* > "$OUT" 2>/dev/null || true
rm -f "$OUT".console-ramoops-0 "$OUT".pmsg-ramoops-0

if grep -q 'eMMC' "$OUT"; then
	sed -n '/eMMC/,$p' "$OUT"
	echo
	echo "log: $OUT"
else
	echo "no eMMC lines in $OUT: the loader did not get that far, or pstore was not readable"
	echo "check that the build really had EMMC_PROBE on:  grep -c emmc_probe $ROOT/mtkloader/mtkloader.o"
	exit 1
fi
