# glass-battery-log: battery drain while awake and across each suspend.
#
#   glass-battery-log sample-loop [seconds]  one awake sample every <seconds> (default 60)
#   glass-battery-log pre-sleep              remember the charge before a suspend
#   glass-battery-log post-sleep             log the sleep: duration, charge used, wake IRQ
#   glass-battery-log report [days]          average drain, awake and asleep, on battery only
#
# The bq27520 gauge counts charge itself (charge_now, µAh), so the difference
# before and after a sleep is what the sleep cost, whatever the CPU did.
# Logs: /var/lib/glass-battery/awake.csv and sleep.csv (epoch seconds, µAh, µA, µV).

dir=/var/lib/glass-battery
awake=$dir/awake.csv
sleeplog=$dir/sleep.csv
pending=/run/glass-battery-sleep
gauge=/sys/class/power_supply/bq27520-0
usb=/sys/class/power_supply/twl6030_usb
bl=/sys/class/backlight/notle-display/bl_power

rd() { cat "$1" 2>/dev/null || echo ""; }

init() {
	mkdir -p $dir
	[ -s $awake ] || echo "time,status,usb,capacity,charge_uah,current_ua,voltage_uv,temp_dc,display,suspends" > $awake
	[ -s $sleeplog ] || echo "start,end,seconds,status_before,status_after,usb_before,usb_after,charge_before_uah,charge_after_uah,used_uah,avg_ma,capacity_before,capacity_after,wake_irq" > $sleeplog
}

# The display is on when bl_power is 0 (4 = powered down).
display() {
	if [ "$(rd $bl)" = 0 ]; then echo on; else echo off; fi
}

case "${1:-}" in
sample-loop)
	init
	every=${2:-60}
	while :; do
		echo "$(date +%s),$(rd $gauge/status),$(rd $usb/online),$(rd $gauge/capacity),$(rd $gauge/charge_now),$(rd $gauge/current_now),$(rd $gauge/voltage_now),$(rd $gauge/temp),$(display),$(rd /sys/power/suspend_stats/success)" >> $awake
		sleep "$every"
	done
	;;
pre-sleep)
	echo "$(date +%s) $(rd $gauge/status) $(rd $usb/online) $(rd $gauge/charge_now) $(rd $gauge/capacity)" > $pending
	;;
post-sleep)
	init
	[ -s $pending ] || exit 0
	read -r t0 st0 usb0 q0 cap0 < $pending
	rm -f $pending
	t1=$(date +%s)
	q1=$(rd $gauge/charge_now)
	irq=$(rd /sys/power/pm_wakeup_irq)
	name=""
	if [ -n "$irq" ]; then
		name=$(awk -v n="$irq:" '$1 == n { for (i = NF; i > 1 && $i !~ /^[0-9]+$/; i--) s = $i " " s; print s; exit }' /proc/interrupts | sed 's/ *$//')
	fi
	awk -v t0="$t0" -v t1="$t1" -v st0="$st0" -v st1="$(rd $gauge/status)" \
		-v u0="$usb0" -v u1="$(rd $usb/online)" -v q0="$q0" -v q1="$q1" \
		-v c0="$cap0" -v c1="$(rd $gauge/capacity)" -v irq="$irq ${name//,/ }" 'BEGIN {
		s = t1 - t0; used = q0 - q1
		avg = s > 0 ? used / s * 3600 / 1000 : 0
		printf "%d,%d,%d,%s,%s,%s,%s,%d,%d,%d,%.1f,%s,%s,%s\n", t0, t1, s, st0, st1, u0, u1, q0, q1, used, avg, c0, c1, irq
	}' >> $sleeplog
	;;
report)
	days=${2:-7}
	since=$(( $(date +%s) - days * 86400 ))
	echo "Last $days days, on battery only (USB unplugged at both ends)."
	# Awake: charge used between consecutive samples a minute apart with no
	# suspend in between, split by display state.
	awk -F, -v since="$since" 'NR > 1 && $1 >= since {
		if (pt != "" && $3 == 0 && pu == 0 && $10 == ps && $1 - pt <= 300 && $5 != "" && pq != "") {
			d = $1 - pt; t[pd] += d; q[pd] += pq - $5
		}
		pt = $1; pu = $3; ps = $10; pq = $5; pd = $9
	} END {
		for (k in t) if (t[k] > 0)
			printf "Awake, display %-3s: %6.1f min, %5.1f mA average\n", k, t[k] / 60, q[k] / t[k] * 3.6
	}' $awake
	awk -F, -v since="$since" 'NR > 1 && $1 >= since && $6 == 0 && $7 == 0 {
		n++; s += $3; q += $10
		if ($3 >= 600) { ln++; ls += $3; lq += $10 }
	} END {
		if (n) printf "Asleep: %d sleeps, %.1f min, %5.1f mA average\n", n, s / 60, q / s * 3.6
		if (ln) printf "  sleeps of 10 min or more: %d, %.1f min, %5.1f mA average\n", ln, ls / 60, lq / ls * 3.6
		if (!n) print "Asleep: no sleeps on battery yet"
	}' $sleeplog
	echo "Recent sleeps (start, seconds, mAh used, avg mA, wake IRQ):"
	tail -n 5 $sleeplog | awk -F, 'NR > 0 && $1 ~ /^[0-9]/ {
		cmd = "date -d @" $1 " +%m-%d_%H:%M"; cmd | getline when; close(cmd)
		printf "  %s %6d s %6.1f %6.1f  %s%s\n", when, $3, $10 / 1000, $11, $14, ($6 || $7) ? " (USB)" : ""
	}'
	;;
*)
	echo "usage: glass-battery-log sample-loop [seconds] | pre-sleep | post-sleep | report [days]" >&2
	exit 1
	;;
esac
