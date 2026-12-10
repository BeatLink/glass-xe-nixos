# Stage 1 initramfs (static busybox, kexec + init.sh): kexecs a system's own
# kernel and initrd, boots NixOS from /data/nixos, or brings up the USB rescue shell. Same image for both; see init.sh.
{
  busybox,
  buildPackages,
  glibc,
  kexec-tools,
  runCommand,
}:

let
  # Static against glibc, with the same cross compiler as the kernel. (pkgsStatic
  # would pull in a separate musl cross toolchain just for this.)
  busyboxStatic = busybox.override { enableStatic = true; };
  # The kexec loader (init.sh); busybox has no kexec applet. Static the same
  # way, and without zlib/lzma: the loader passes an uncompressed zImage.
  kexecStatic = kexec-tools.overrideAttrs (old: {
    buildInputs = [ glibc.static ];
    configureFlags = (old.configureFlags or [ ]) ++ [
      "--without-zlib"
      "--without-lzma"
    ];
    LDFLAGS = "-static";
  });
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
    # Everything but /init sits under /glass: the kernel unpacks a kexec'd
    # system's NixOS initrd over this one, and a /bin here would shadow its own.
    mkdir -p glass/bin glass/etc proc sys dev tmp data sysroot var/lib/misc
    cp ${busyboxStatic}/bin/busybox glass/bin/busybox
    cp ${kexecStatic}/sbin/kexec glass/bin/kexec
    for applet in $(cat ${./applets}); do
      ln -s busybox glass/bin/$applet
    done
    install -m 0755 ${./init.sh} init
    cp ${udhcpdConf} glass/etc/udhcpd.conf
    find . -print0 | sort -z | cpio --null -o -H newc --owner=0:0 --reproducible > $out
  ''
