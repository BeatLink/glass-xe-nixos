#!/glass/bin/sh
# Stage 1 for Glass: kexecs the kernel and initrd of a system installed with
# glass.boot.loader = "kexec", boots the NixOS system installed under
# /data/nixos on Android's userdata partition, or falls back to a USB rescue
# shell.
#
# Kexec loader: a system installed with glass.boot.loader = "kexec" keeps
# loader entries (zImage, dtb, initrd, cmdline) under loader/ on the partition
# named nixos-boot, or under /data/nixos/boot on userdata. loader/default
# links to the entry to boot, loader/previous to the one before it
# (glass.entry=previous on the command line boots that one).
#
# Root layout handed to NixOS:
#   /      tmpfs
#   /data  userdata partition (ext4, shared with stock Android)
#   /nix /var /home /root  bind mounts of /data/nixos/{nix,var,home,root}
#
# The system to boot is /data/nixos/system (a symlink to a /nix/store/...-nixos-system-*
# path), or nixos.system=<store path> on the kernel command line.
#
# Kernel command line switches:
#   glass.rescue   skip NixOS and start the rescue shell
#
# Every step is logged to /dev/kmsg, so it lands in ramoops and shows up as
# /proc/last_kmsg after rebooting into stock Android.

export PATH=/glass/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null

log() { echo "glass-stage1: $*" > /dev/kmsg; }
log "started, kernel $(uname -r)"

cmdline_value() {
	for word in $(cat /proc/cmdline); do
		case "$word" in "$1"=*) echo "${word#*=}"; return 0 ;; esac
	done
	return 1
}
cmdline_flag() { grep -qw "$1" /proc/cmdline; }

rescue() {
	log "rescue: $*"
	mkdir -p /dev/pts && mount -t devpts devpts /dev/pts
	mount -t configfs configfs /sys/kernel/config
	mount -t pstore pstore /sys/fs/pstore 2>/dev/null
	mount -t tmpfs tmpfs /tmp

	udc=""
	for i in $(seq 1 50); do
		udc=$(ls /sys/class/udc 2>/dev/null | head -n 1)
		[ -n "$udc" ] && break
		sleep 0.2
	done
	if [ -z "$udc" ]; then
		log "rescue: no UDC appeared, USB gadget not started"
	else
		g=/sys/kernel/config/usb_gadget/rescue
		mkdir -p $g/strings/0x409 $g/configs/c.1/strings/0x409 $g/functions/ncm.usb0 $g/functions/acm.GS0
		echo 0x1d6b > $g/idVendor	# Linux Foundation
		echo 0x0104 > $g/idProduct	# Multifunction Composite Gadget
		echo 0x0200 > $g/bcdUSB
		echo "Google Glass (rescue)" > $g/strings/0x409/product
		echo "notle" > $g/strings/0x409/manufacturer
		echo "glass-rescue" > $g/strings/0x409/serialnumber
		echo "NCM + ACM" > $g/configs/c.1/strings/0x409/configuration
		echo 250 > $g/configs/c.1/MaxPower
		echo 02:00:00:47:4c:01 > $g/functions/ncm.usb0/host_addr
		echo 02:00:00:47:4c:02 > $g/functions/ncm.usb0/dev_addr
		ln -s $g/functions/ncm.usb0 $g/configs/c.1/
		ln -s $g/functions/acm.GS0 $g/configs/c.1/
		echo "$udc" > $g/UDC && log "rescue: gadget bound to $udc"

		for i in $(seq 1 25); do
			ip link show usb0 >/dev/null 2>&1 && break
			sleep 0.2
		done
		ip addr add 172.16.42.1/24 dev usb0
		ip link set usb0 up
		mkdir -p /var/lib/misc && touch /var/lib/misc/udhcpd.leases
		udhcpd /glass/etc/udhcpd.conf
		telnetd -l /glass/bin/sh
		log "rescue: usb0 172.16.42.1 up, telnetd running"
		# Only a working USB link keeps the watchdog (omap_wdt.early_enable) fed;
		# otherwise it warm-resets the Glass after 60 s and the log can be read
		# from stock Android's /proc/last_kmsg.
		watchdog -T 60 -t 10 /dev/watchdog && log "rescue: feeding watchdog"
	fi

	(while true; do
		[ -e /dev/ttyGS0 ] && setsid sh -c 'exec sh </dev/ttyGS0 >/dev/ttyGS0 2>&1'
		sleep 1
	done) &

	log "rescue: ready"
	while true; do sleep 3600; done
}

# --- reboot reason ---
# The Glass bootloader picks what to boot from a string in SAR RAM
# (0x4a326a0c, 15 bytes: "recovery" boots the recovery partition, which holds
# this image; "bootloader" stays in fastboot). It survives warm resets, so like
# the stock kernel clear it at every boot: a crash or watchdog reset then boots
# the boot partition. NixOS writes it again on an orderly reboot (glass-reboot-reason).
reason_addr=0x4a326a0c
log "reboot reason word was $(devmem $reason_addr 32)"
for off in 0 4 8 12; do devmem $((reason_addr + off)) 32 0; done

cmdline_flag glass.rescue && rescue "requested on the kernel command line"

# --- kexec loader ---
# Loads loader/<entry> below $1 (partition $2, directory $3 on it); kexec -e
# then boots it. glass.loader= tells the initrd where the loader lives, so it
# can credit loader/random-seed to the kernel's RNG.
kexec_load() {
	entry=$(cmdline_value glass.entry) || entry=default
	dir="$1/loader/$entry"
	[ -e "$dir" ] || return 1
	for f in zImage dtb initrd cmdline; do
		[ -s "$dir/$f" ] || { log "kexec: $dir/$f missing"; return 1; }
	done
	# The bootloader's serial number and MAC addresses go on to the next kernel.
	extra=""
	for word in $(cat /proc/cmdline); do
		case "$word" in androidboot.*) extra="$extra $word" ;; esac
	done
	extra="$extra glass.loader=$2:$3"
	log "kexec: loading $entry ($(readlink "$dir"))"
	kexec -l "$dir/zImage" --dtb="$dir/dtb" --initrd="$dir/initrd" \
		--command-line="$(cat "$dir/cmdline")$extra" || { log "kexec: load failed"; return 1; }
}

kexec_boot() {
	log "kexec: booting"
	umount /proc /sys 2>/dev/null
	sync
	exec kexec -e
}

data_dev=/dev/mmcblk0p10
for i in $(seq 1 50); do
	[ -b $data_dev ] && break
	sleep 0.2
done
[ -b $data_dev ] || rescue "$data_dev did not appear"

boot_dev=""
for uevent in /sys/class/block/mmcblk0p*/uevent; do
	# No basename or dirname in the applet list: cut the path with the shell.
	part=${uevent%/uevent}
	grep -qx PARTNAME=nixos-boot "$uevent" && boot_dev=/dev/${part##*/}
done
if [ -n "$boot_dev" ]; then
	mkdir -p /boot
	mount -t ext4 -o ro $boot_dev /boot || rescue "cannot mount $boot_dev"
	kexec_load /boot $boot_dev / || rescue "nothing to kexec on $boot_dev"
	umount /boot
	kexec_boot
	rescue "kexec failed"
fi

# --- userdata ---
mkdir -p /data
mount -t ext4 -o noatime $data_dev /data || rescue "cannot mount $data_dev"
log "mounted $data_dev on /data"
if kexec_load /data/nixos/boot $data_dev /nixos/boot; then
	umount /data
	kexec_boot
	rescue "kexec failed"
fi

# --- system ---
system=$(cmdline_value nixos.system) || system=$(readlink /data/nixos/system)
[ -n "$system" ] || rescue "no NixOS system installed (/data/nixos/system missing)"
[ -x "/data/nixos$system/init" ] || rescue "$system/init not found under /data/nixos"
log "booting $system"

# --- root ---
mkdir -p /sysroot
mount -t tmpfs -o mode=0755,size=64m tmpfs /sysroot || rescue "cannot mount tmpfs root"
mkdir -p /sysroot/data
mount --move /data /sysroot/data || rescue "cannot move /data"
for dir in nix var home root; do
	mkdir -p /sysroot/data/nixos/$dir /sysroot/$dir
	mount --bind /sysroot/data/nixos/$dir /sysroot/$dir || rescue "cannot bind /$dir"
done
chmod 0700 /sysroot/root

# machine-id: the root is a tmpfs, so keep one on /data (via /var) and copy it
# in; otherwise journald and systemd treat every boot as a first boot.
mid=/sysroot/var/lib/machine-id
if ! [ -s $mid ]; then
	mkdir -p /sysroot/var/lib
	tr -d '-' < /proc/sys/kernel/random/uuid > $mid
	log "generated machine-id"
fi
mkdir -p /sysroot/etc
cp $mid /sysroot/etc/machine-id

# BCM4330 firmware, NVRAM and Bluetooth patch RAM (nix/nixos/wifi.nix) live in
# /var/lib/glass-firmware. On first boot they are copied there from stock
# Android's system partition, which can then be wiped. Done here so the files
# are in place before udev loads brcmfmac / hci_uart.
fw=/sysroot/var/lib/glass-firmware
if ! [ -s $fw/fw_bcmdhd.bin ] || ! [ -s $fw/bcmdhd.cal ] || ! [ -s $fw/bcm4330.hcd ]; then
	mkdir -p /android $fw
	if mount -t ext4 -o ro /dev/mmcblk0p8 /android 2>/dev/null; then
		if cp /android/vendor/firmware/fw_bcmdhd.bin /android/etc/wifi/bcmdhd.cal \
			/android/vendor/firmware/bcm4330.hcd $fw/; then
			log "copied Wi-Fi/BT firmware from the Android system partition"
		else
			log "Android system partition has no Wi-Fi/BT firmware"
		fi
		umount /android
	else
		log "no Wi-Fi/BT firmware in $fw and no Android system partition"
	fi
fi

log "switching root to $system/init"
umount /proc /sys 2>/dev/null
mkdir -p /sysroot/dev
mount --move /dev /sysroot/dev 2>/dev/null || umount /dev
exec switch_root /sysroot "$system/init"
