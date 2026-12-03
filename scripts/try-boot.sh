#!/usr/bin/env bash
# RAM-boot an image on the Glass and report how far it got, without serial.
#
#   scripts/try-boot.sh <boot.img> [reset-stage] [timeout-seconds]
#
# reset-stage (hex, e.g. a0, 2, 33, 8123) makes the kernel warm-reset as soon
# as it reaches that boot trace stage; omit it (or "-") for a plain boot.
# Stage numbers are listed in the README.
#
# Needs the Glass in stock Android (rooted adb). Clears the breadcrumb at
# 0xa6600000, fastboot-boots the image, then waits for one of:
#   - the USB rescue gadget (1d6b:0104): success,
#   - fastboot again (a warm reset keeps the "reboot bootloader" reason):
#     reboots to Android to read the breadcrumb,
#   - stock adb: reads the breadcrumb.
# Prints the breadcrumb (0x4753_00NN = last stage reached, see n10/README) and
# saves /proc/last_kmsg next to the image name.
set -uo pipefail
img=${1:?usage: try-boot.sh <boot.img> [reset-stage] [timeout]}
stage=${2:--}
timeout=${3:-150}
out=${TRY_BOOT_OUT:-.}/last_kmsg-$(basename "$img").txt

adb wait-for-device
adb shell 'busybox devmem 0xa6600000 32 0x47530000' >/dev/null
if [ "$stage" = - ]; then
	adb shell 'busybox devmem 0xa6600004 32 0' >/dev/null
else
	adb shell "busybox devmem 0xa6600004 32 $(printf '0x4752%04x' "0x$stage")" >/dev/null
fi
adb shell 'busybox devmem 0xa6600008 32 0; busybox devmem 0xa6600010 32 0; busybox devmem 0xa6600014 32 0' >/dev/null
adb reboot bootloader
for _ in $(seq 1 30); do fastboot devices | grep -q . && break; sleep 1; done
t0=$(date +%s)
fastboot boot "$img" >/dev/null 2>&1 || { echo "fastboot boot failed"; exit 1; }
# Wait for the fastboot device to go away (the image is running) before
# watching for it to come back.
for _ in $(seq 1 30); do fastboot devices | grep -q . || break; sleep 1; done
result=""
while [ $(( $(date +%s) - t0 )) -lt "$timeout" ]; do
	if lsusb | grep -qi 1d6b:0104; then result=gadget; break; fi
	if fastboot devices | grep -q .; then result=fastboot; break; fi
	if adb get-state 2>/dev/null | grep -q device; then result=android; break; fi
	sleep 2
done
elapsed=$(( $(date +%s) - t0 ))
case "$result" in
gadget) echo "SUCCESS: rescue USB gadget after ${elapsed}s"; exit 0 ;;
"") echo "HUNG: nothing within ${timeout}s (needs a power-button reset; RAM will be lost)"; exit 2 ;;
fastboot) echo "reset after ${elapsed}s (came back in fastboot)"; fastboot reboot >/dev/null 2>&1 ;;
android) echo "reset after ${elapsed}s (came back in Android)" ;;
esac
adb wait-for-device
# shellcheck disable=SC2016 # $a expands on the device
words=$(adb shell 'for a in 0xa6600000 0xa6600004 0xa6600008 0xa660000c 0xa6600010 0xa6600014; do busybox devmem $a 32; done' | tr -d '\r' | tr '\n' ' ')
# shellcheck disable=SC2086 # split into the six words on purpose
set -- $words
echo "breadcrumb: $1  selector: $2  last initcall fn: $3  WDT2 WCRR (decompressor): $4  initcalls: $5  WDT2 WCRR (last stage): $6"
adb shell 'busybox devmem 0xa6600004 32 0' >/dev/null   # never leave a reset armed
adb shell cat /proc/last_kmsg > "$out" 2>/dev/null && echo "last_kmsg: $out ($(wc -c < "$out") bytes)"
