#!/usr/bin/env bash
# Glass display controls on top of the notle-display kernel module.
#
#   glass-display brightness [0-255]  show or set the LED brightness (255 = stock max)
#   glass-display blank|unblank       display off (scanout, panel, LEDs) / back on
#   glass-display idle [seconds]      blank after that long without touchpad input
#   glass-display pattern [0-7]       FPGA test pattern (0 = video, 3 = colour bars)
set -euo pipefail

bl=/sys/class/backlight/notle-display
dev=/sys/bus/spi/drivers/notle-display/spi0.0

wait_for() {
	for _ in $(seq 1 300); do
		[ -e "$1" ] && return 0
		sleep 0.2
	done
	echo "glass-display: $1 did not appear (is notle-display loaded?)" >&2
	exit 1
}

# fb0 blank 4 is DPMS off: omapdrm stops scanout and the panel driver powers
# down the LCoS and the LEDs. Unblank powers it back up; bl_power 0 then
# relights the LEDs at the current brightness.
fb=/sys/class/graphics/fb0
blank() { echo 4 > $fb/blank; }
unblank() {
	echo 0 > $fb/blank
	echo 0 > $bl/bl_power
}

# The touchpad's event device (RMI4 bus).
touchpad() {
	local d
	for d in /sys/class/input/event*; do
		if grep -qs '^rmi4' "$d/device/phys"; then
			echo "/dev/input/${d##*/}"
			return 0
		fi
	done
	return 1
}

# Blank after <seconds> without touchpad input; any touch unblanks. Blocks on
# reading the event device (evdev reads take whole events, hence bs=64), so an
# idle Glass gets no wakeups from this loop.
idle() {
	local timeout=${1:-60} ev rc
	wait_for $bl
	wait_for $fb
	until ev=$(touchpad); do sleep 1; done
	while true; do
		rc=0
		timeout "$timeout" dd if="$ev" of=/dev/null bs=64 count=1 status=none || rc=$?
		case $rc in
		0) ;;
		124)
			blank
			dd if="$ev" of=/dev/null bs=64 count=1 status=none || true
			unblank
			;;
		*) exit 1 ;;
		esac
	done
}

case "${1:-}" in
brightness)
	if [ -n "${2:-}" ]; then echo "$2" > $bl/brightness; else cat $bl/brightness; fi
	;;
blank) blank ;;
unblank) unblank ;;
idle) idle "${2:-60}" ;;
pattern)
	if [ -n "${2:-}" ]; then echo "$2" > $dev/test_pattern; else cat $dev/test_pattern; fi
	;;
*)
	echo "usage: glass-display brightness [0-255] | blank | unblank | idle [seconds] | pattern [0-7]" >&2
	exit 2
	;;
esac
