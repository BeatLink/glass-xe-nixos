#!/usr/bin/env bash
# Glass display controls on top of the notle-display kernel module.
#
#   glass-display brightness [0-255]  show or set the LED brightness (255 = stock max)
#   glass-display blank|unblank       LEDs off / back on (the panel stays powered)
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

# bl_power: 0 on, 4 powerdown (FB_BLANK_POWERDOWN)
blank() { echo 4 > $bl/bl_power; }
unblank() { echo 0 > $bl/bl_power; }

# Touchpad interrupts so far (the rmi4_i2c line, summed over CPUs).
touch_irqs() {
	awk '/rmi4_i2c/ { n = 0; for (i = 2; i <= NF && $i ~ /^[0-9]+$/; i++) n += $i; print n }' /proc/interrupts
}

# Blank after <seconds> without touchpad input; any touch unblanks. The LEDs
# are the main heat source; stock Glass blanks when idle too.
idle() {
	local timeout=${1:-60} last now quiet=0 asleep=0
	wait_for $bl
	last=$(touch_irqs)
	while true; do
		sleep 0.5
		now=$(touch_irqs)
		if [ "$now" != "$last" ]; then
			last=$now
			quiet=0
			if [ $asleep = 1 ]; then
				unblank
				asleep=0
			fi
		else
			quiet=$((quiet + 1))
			if [ $asleep = 0 ] && [ $quiet -ge $((timeout * 2)) ]; then
				blank
				asleep=1
			fi
		fi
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
