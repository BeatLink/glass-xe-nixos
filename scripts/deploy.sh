#!/usr/bin/env bash
# Copy the Glass NixOS system to the device and make it the one stage 1 boots.
#
#   scripts/deploy.sh adb     # Glass running stock Android (rooted adb): first install
#   scripts/deploy.sh ssh     # Glass running this NixOS over USB (172.16.42.1): updates
#
# Only store paths missing on the device are sent. The device needs no Nix:
# the closure is a tar of /nix/store paths, unpacked under /data/nixos.
# With "ssh" the new system is registered with switch-to-configuration boot
# (a new kernel only takes effect after a reboot anyway).
set -euo pipefail

mode=${1:?usage: deploy.sh adb|ssh}
here=$(cd "$(dirname "$0")/.." && pwd)
key=${GLASS_SSH_KEY:-}
ssh_opts=()
[ -n "$key" ] && ssh_opts=(-i "$key")
host=${GLASS_HOST:-172.16.42.1}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

echo "building system..."
system=$(nix build "$here#system" --no-link --print-out-paths)
echo "system: $system"
nix-store -qR "$system" | sort > "$work/closure"

case "$mode" in
adb)
	run() { adb shell "$*" | tr -d '\r'; }
	run id | grep -q "uid=0(" || { echo "adb is not root"; exit 1; }
	run 'mkdir -p /data/nixos/nix/store /data/nixos/var /data/nixos/home /data/nixos/root'
	run 'ls /data/nixos/nix/store' | sed 's|^|/nix/store/|' | sort > "$work/present"
	;;
ssh)
	run() { ssh "${ssh_opts[@]}" -o StrictHostKeyChecking=accept-new "root@$host" "$*"; }
	run 'ls /nix/store' | sed 's|^|/nix/store/|' | sort > "$work/present"
	;;
*)
	echo "unknown mode $mode"; exit 1 ;;
esac

comm -23 "$work/closure" "$work/present" > "$work/missing"
echo "$(wc -l < "$work/missing") of $(wc -l < "$work/closure") store paths to send"

if [ -s "$work/missing" ]; then
	sed 's|^/||' "$work/missing" | tar -C / --owner=0 --group=0 -cf - -T - | zstd -T0 -6 > "$work/closure.tar.zst"
	echo "closure archive: $(du -h "$work/closure.tar.zst" | cut -f1)"
	case "$mode" in
	adb)
		# Stock Android has no zstd; unpack on the host side into a plain tar.
		zstd -dc "$work/closure.tar.zst" > "$work/closure.tar"
		adb push "$work/closure.tar" /data/nixos/closure.tar
		run 'cd /data/nixos && busybox tar -xf closure.tar && rm closure.tar'
		;;
	ssh)
		# NixOS bind-mounts /nix/store read-only; unpack into the writable
		# directory underneath it.
		ssh "${ssh_opts[@]}" "root@$host" 'zstd -dc | tar -C /data/nixos -xf -' < "$work/closure.tar.zst"
		;;
	esac
fi

case "$mode" in
adb)
	run "busybox ln -sfn $system /data/nixos/system"
	echo "installed; boot it with: adb reboot recovery (flashed) or fastboot boot <glass-boot.img>"
	;;
ssh)
	run "ln -sfn $system /data/nixos/system && $system/bin/switch-to-configuration boot"
	echo "installed $system; it starts on the next boot"
	;;
esac
