#!/usr/bin/env bash
# Glass display controls on top of the notle-display kernel module.
#
#   glass-display brightness [0-255]  show or set the LED brightness (255 = stock max)
#   glass-display blank|unblank       display off (scanout, panel, LEDs) / back on
#   glass-display idle [seconds]      blank after that long without touchpad input,
#                                     and while the Glass is not worn
#   glass-display worn                1 while worn, 0 when not (glasshub)
#   glass-display hold [on|off]       keep the display on: no idle or not-worn
#                                     blanking while held (e.g. a setup screen)
#   glass-display pattern [0-7]       FPGA test pattern (0 = video, 3 = colour bars)
#   glass-display auto [on|off]       automatic brightness from the light sensor
#                                     (off by default; off sets full brightness)
#   glass-display lux                 light sensor reading (raw counts)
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
blanked=/run/glass-display/blanked
held=/run/glass-display/hold
blank() {
	mkdir -p "${blanked%/*}"
	: > $blanked
	echo 4 > $fb/blank
}
unblank() {
	rm -f $blanked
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

# The glasshub's input device and its sysfs directory (worn = 0/1).
input_named() {
	local d name
	for d in /sys/class/input/event*; do
		read -r name < "$d/device/name" 2>/dev/null || continue
		if [ "$name" = "$1" ]; then
			echo "/dev/input/${d##*/}"
			return 0
		fi
	done
	return 1
}
hub=/sys/bus/i2c/drivers/glasshub/3-0035

# Taking the Glass off blanks the display, putting it on unblanks it. The
# glasshub sends an event only on a change; worn is read from sysfs.
worn_loop() {
	local ev state last="" i
	# The glasshub module may probe after the touchpad; without one (an older
	# kernel) there is nothing to do.
	for i in $(seq 1 30); do
		ev=$(input_named glasshub) && break
		[ "$i" = 30 ] && return 0
		sleep 1
	done
	while true; do
		read -r state < "$hub/worn" || return 1
		if [ "$state" != "$last" ]; then
			if [ "$state" = 1 ]; then unblank; elif [ ! -e $held ]; then blank; fi
			last=$state
		fi
		dd if="$ev" of=/dev/null bs=64 count=1 status=none || return 1
	done
}

# Blank after <seconds> without touchpad input; any touch unblanks, worn or
# not. Blocks on reading the event devices (evdev reads take whole events,
# hence bs=64), so an idle Glass gets no wakeups from these loops.
idle() {
	local timeout=${1:-60} ev rc
	wait_for $bl
	wait_for $fb
	until ev=$(touchpad); do sleep 1; done
	unblank
	worn_loop &
	while true; do
		rc=0
		timeout "$timeout" dd if="$ev" of=/dev/null bs=64 count=1 status=none || rc=$?
		case $rc in
		0) [ -e $blanked ] && unblank ;;
		124) [ -e $blanked ] || [ -e $held ] || blank ;;
		*) exit 1 ;;
		esac
	done
}

# Opt-in automatic brightness. The flag file persists across boots (/var is on
# /data); the glass-display-auto service only runs while it exists.
auto_flag=/var/lib/glass-display/auto-brightness

als() {
	local d name
	for d in /sys/bus/iio/devices/iio:device*; do
		read -r name < "$d/name" || continue
		if [ "$name" = ltr506 ]; then
			echo "$d/in_illuminance_raw"
			return 0
		fi
	done
	return 1
}

# Light counts to brightness on a log scale: dark rooms get a dim display
# (floor 40), daylight full. ~2 s steps, at most 24 per step, no forks: read
# -t on a pipe nobody writes to serves as the sleep.
auto_loop() {
	local file raw bits target cur=255 step fd
	until file=$(als); do sleep 2; done
	exec {fd}<> <(:)
	while true; do
		if read -r raw < "$file" 2>/dev/null; then
			bits=0
			while [ "$raw" -gt 0 ]; do
				raw=$((raw >> 1))
				bits=$((bits + 1))
			done
			target=$((40 + bits * 215 / 16))
			[ $target -gt 255 ] && target=255
			step=$((target - cur))
			[ $step -gt 24 ] && step=24
			[ $step -lt -24 ] && step=-24
			if [ $step -ne 0 ]; then
				cur=$((cur + step))
				echo $cur > $bl/brightness
			fi
		fi
		read -r -t 2 -u $fd _ || true
	done
}

case "${1:-}" in
auto)
	case "${2:-}" in
	on)
		mkdir -p "${auto_flag%/*}"
		touch $auto_flag
		systemctl start glass-display-auto
		;;
	off)
		rm -f $auto_flag
		systemctl stop glass-display-auto
		echo 255 > $bl/brightness
		;;
	"") if [ -e $auto_flag ]; then echo on; else echo off; fi ;;
	*) echo "usage: glass-display auto [on|off]" >&2; exit 2 ;;
	esac
	;;
auto-loop) auto_loop ;;
lux)
	f=$(als) || { echo "glass-display: no ltr506 light sensor" >&2; exit 1; }
	cat "$f"
	;;
brightness)
	if [ -n "${2:-}" ]; then echo "$2" > $bl/brightness; else cat $bl/brightness; fi
	;;
blank) blank ;;
unblank) unblank ;;
idle) idle "${2:-60}" ;;
worn) cat "$hub/worn" ;;
hold)
	case "${2:-}" in
	on)
		mkdir -p "${held%/*}"
		: > $held
		unblank
		;;
	off) rm -f $held ;;
	"") if [ -e $held ]; then echo on; else echo off; fi ;;
	*) echo "usage: glass-display hold [on|off]" >&2; exit 2 ;;
	esac
	;;
pattern)
	if [ -n "${2:-}" ]; then echo "$2" > $dev/test_pattern; else cat $dev/test_pattern; fi
	;;
*)
	echo "usage: glass-display brightness [0-255] | blank | unblank | idle [seconds] | worn | hold [on|off] | pattern [0-7] | auto [on|off] | lux" >&2
	exit 2
	;;
esac
