# Stage 1 initramfs (static busybox + init.sh): boots NixOS from /data/nixos,
# or brings up the USB rescue shell. Same image for both; see init.sh.
{
  busybox,
  buildPackages,
  runCommand,
}:

let
  # Static against glibc, with the same cross compiler as the kernel. (pkgsStatic
  # would pull in a separate musl cross toolchain just for this.)
  busyboxStatic = busybox.override { enableStatic = true; };
  udhcpdConf = builtins.toFile "udhcpd.conf" ''
    start 172.16.42.2
    end 172.16.42.2
    interface usb0
    lease_file /var/lib/misc/udhcpd.leases
    option subnet 255.255.255.0
    option lease 86400
  '';
in
# Uncompressed cpio: the kernel embeds it (CONFIG_INITRAMFS_SOURCE) and the
# whole zImage is compressed anyway.
runCommand "glass-initramfs.cpio"
  {
    nativeBuildInputs = with buildPackages; [ cpio ];
    passthru.busybox = busyboxStatic;
  }
  ''
    root=$(mktemp -d)
    cd $root
    mkdir -p bin sbin etc proc sys dev tmp data sysroot var/lib/misc
    cp ${busyboxStatic}/bin/busybox bin/busybox
    for applet in $(cat ${./applets}); do
      ln -s busybox bin/$applet
    done
    install -m 0755 ${./init.sh} init
    cp ${udhcpdConf} etc/udhcpd.conf
    find . -print0 | sort -z | cpio --null -o -H newc --owner=0:0 --reproducible > $out
  ''
