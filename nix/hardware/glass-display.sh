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
#   glass-display sleep               display off and suspend now
#   glass-display sleep-after [s|off|default]
#                                     suspend after that many seconds without
#                                     touchpad input (kept across boots)
#   glass-display auto-sleep [on|off] all automatic suspend (idle and taken
#                                     off) on or off, kept across boots
#
# Suspend (s2idle) is automatic when GLASS_SLEEP_IDLE / GLASS_SLEEP_REMOVED
# are set (seconds; the NixOS options glass.sleep.*): after that long without
# input, and that long after the Glass is taken off. A touch, putting the
# Glass on or the power button wakes it. Apps keep it awake with a logind
# sleep inhibitor (systemd-inhibit --what=sleep ...), as does "hold on".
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

# bl_power 1 turns the LEDs off. fb0 blank 4 is DPMS off: omapdrm stops
# scanout and the panel driver powers down the LCoS as well. While a DRM
# client (X-DE, kmscube) is master the kernel refuses the fbdev DPMS (EBUSY)
# and the CRTC stays active, so the blank is LEDs only and the client needs
# no modeset on wake. Unblank powers it back up; bl_power 0 then relights the
# LEDs at the current brightness.
fb=/sys/class/graphics/fb0
blanked=/run/glass-display/blanked
held=/run/glass-display/hold
blank() {
	mkdir -p "${blanked%/*}"
	: > $blanked
	echo 1 > $bl/bl_power
	echo 4 2>/dev/null > $fb/blank || true
}
unblank() {
	mkdir -p "${activity%/*}"
	: > $activity
	rm -f $blanked
	echo 0 2>/dev/null > $fb/blank || true
	echo 0 > $bl/bl_power
}

# --- Suspend ---
sleep_removed=${GLASS_SLEEP_REMOVED:-0}
sleep_idle_file=/var/lib/glass-display/sleep-idle
no_auto_sleep=/var/lib/glass-display/no-auto-sleep
[ -e $no_auto_sleep ] && sleep_removed=0
activity=/run/glass-display/activity

sleep_idle() {
	local v
	[ -e $no_auto_sleep ] && { echo 0; return; }
	if read -r v < $sleep_idle_file 2>/dev/null; then echo "$v"; else echo "${GLASS_SLEEP_IDLE:-0}"; fi
}

# Held, or an app holds a logind sleep inhibitor in block mode.
sleep_blocked() {
	[ -e $held ] && return 0
	systemd-inhibit --list --no-legend --no-pager 2>/dev/null |
		awk '$NF == "block" && /sleep/ { found = 1 } END { exit !found }'
}

# Display off, then s2idle. systemctl returns before the Glass sleeps; the
# short sleep spans the suspend, so the idle clock restarts at wake-up.
do_sleep() {
	blank
	systemctl suspend || return 0
	sleep 2
	: > $activity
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
		# Taken off: suspend after $sleep_removed seconds unless put back on.
		if [ "$state" = 0 ] && [ "$sleep_removed" -gt 0 ]; then
			rc=0
			timeout "$sleep_removed" dd if="$ev" of=/dev/null bs=64 count=1 status=none || rc=$?
			case $rc in
			0) ;;
			124)
				read -r state < "$hub/worn" || return 1
				[ "$state" = 0 ] && ! sleep_blocked && do_sleep
				;;
			*) return 1 ;;
			esac
			continue
		fi
		dd if="$ev" of=/dev/null bs=64 count=1 status=none || return 1
	done
}

# Blank after <seconds> without touchpad input; any touch unblanks, worn or
# not. Blocks on reading the event devices (evdev reads take whole events,
# hence bs=64), so an idle Glass gets no wakeups from these loops.
# With automatic sleep on, suspend once the touchpad has been idle for
# sleep-idle seconds (counted from the last touch or wake-up).
idle() {
	local timeout=${1:-60} ev rc idle_s since wait now
	wait_for $bl
	wait_for $fb
	until ev=$(touchpad); do sleep 1; done
	unblank
	worn_loop &
	idle_s=$(sleep_idle)
	[ "$idle_s" = off ] && idle_s=0
	while true; do
		now=$(date +%s)
		since=$(stat -c %Y $activity 2>/dev/null || echo "$now")
		if [ ! -e $blanked ]; then
			wait=$((timeout - (now - since)))
		elif [ "$idle_s" -gt 0 ]; then
			wait=$((idle_s - (now - since)))
		else
			wait=3600
		fi
		[ "$wait" -lt 1 ] && wait=1
		rc=0
		timeout "$wait" dd if="$ev" of=/dev/null bs=64 count=1 status=none || rc=$?
		case $rc in
		0)
			# The rest of the swipe that blanked the display (glass-showcase's
			# swipe down) is still queued after the marker appears: only a
			# touch 1-2 s later (whole-second mtime) turns it back on.
			if [ -e $blanked ]; then
				[ $(($(date +%s) - $(stat -c %Y $blanked))) -ge 2 ] && unblank
			else
				: > $activity
			fi
			;;
		124)
			now=$(date +%s)
			since=$(stat -c %Y $activity 2>/dev/null || echo "$now")
			if [ ! -e $blanked ]; then
				[ $((now - since)) -ge "$timeout" ] && { [ -e $held ] || blank; }
			elif [ "$idle_s" -gt 0 ] && [ $((now - since)) -ge "$idle_s" ]; then
				sleep_blocked || do_sleep
			fi
			;;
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
sleep)
	do_sleep
	;;
auto-sleep)
	case "${2:-}" in
	on) rm -f $no_auto_sleep; systemctl restart glass-display-idle ;;
	off)
		mkdir -p "${no_auto_sleep%/*}"
		: > $no_auto_sleep
		systemctl restart glass-display-idle
		;;
	"") if [ -e $no_auto_sleep ]; then echo off; else echo on; fi ;;
	*) echo "usage: glass-display auto-sleep [on|off]" >&2; exit 2 ;;
	esac
	;;
sleep-after)
	case "${2:-}" in
	"") sleep_idle ;;
	default) rm -f $sleep_idle_file; systemctl restart glass-display-idle ;;
	off | [0-9]*)
		mkdir -p "${sleep_idle_file%/*}"
		echo "$2" > $sleep_idle_file
		systemctl restart glass-display-idle
		;;
	*) echo "usage: glass-display sleep-after [seconds|off|default]" >&2; exit 2 ;;
	esac
	;;
pattern)
	if [ -n "${2:-}" ]; then echo "$2" > $dev/test_pattern; else cat $dev/test_pattern; fi
	;;
*)
	echo "usage: glass-display brightness [0-255] | blank | unblank | idle [seconds] | worn | hold [on|off] | pattern [0-7] | auto [on|off] | lux | sleep | sleep-after [seconds|off|default] | auto-sleep [on|off]" >&2
	exit 2
	;;
esac
