# Mainline kernel for Glass, cross-built for armv7l.
# Outputs zImage, dtbs/ and zImage-dtb (zImage with the Glass DTB appended,
# which is what the stock bootloader can boot).
#
# The stage 1 initramfs is built into the kernel. The bootloader loads an
# external ramdisk at 0x81000000, but the decompressed kernel ends above that
# (about 0x8112_0000 with BSS), so an external ramdisk would be overwritten
# during boot. boot.img therefore carries an empty ramdisk.
{
  lib,
  stdenv,
  buildPackages,
  linux_6_18,
  linuxManualConfig,
  applyPatches,
  callPackage,
  initramfs ? callPackage ../initramfs { },
  # linuxPackagesFor overrides kernels with extra arguments (features, ...).
  ...
}:

let
  base = linux_6_18;

  src = applyPatches {
    name = "linux-${base.version}-glass-src";
    inherit (base) src;
    # Bring-up aid without serial: boot-stage breadcrumbs at phys 0xa6600000,
    # WDT2 armed in the decompressor, and a warm reset at a stage selected at
    # run time (scripts/try-boot.sh). See init/glass_trace.c in the patches.
    patches = [
      ./glass-boot-trace.patch
      ./glass-reset-stage.patch
      ./glass-wdt-keepalive.patch
      # The bootloader leaves VUSIM (touchpad supply) at selector 0.
      ./glass-twl6030-ldo-unset.patch
      # Bootloader reboot target in SAR RAM (stock omap-reboot-reason.c).
      ./glass-reboot-reason.patch
      # For the out-of-tree PowerVR SGX driver (nix/sgx-driver).
      ./glass-export-vmalloc-node-range.patch
      # Bluetooth UART: no CPU latency limit with hardware flow control.
      ./glass-8250-omap-flow-control-qos.patch
      # TWL6030 wake sources (RTC, power button) must reach the CPU in s2idle.
      ./glass-twl6030-irq-s2idle-wake.patch
      # Charger monitor work must stop before the I2C bus suspends.
      ./glass-twl6030-charger-suspend.patch
      # OMAP suspend hooks force idle polling, which s2idle runs too: CPUs spin all sleep.
      ./glass-omap-s2idle-no-poll.patch
      # MUSB: gadget I/O queued during system suspend must wait for resume.
      ./glass-musb-system-suspend-flag.patch
      # omap_wdt: no register access between suspend and resume.
      ./glass-omap-wdt-suspend-guard.patch
    ];
    postPatch = ''
      cat >> init/Kconfig <<'EOF'

      config GLASS_BOOT_TRACE
      	bool "Google Glass bring-up boot trace (watchdog + RAM breadcrumbs)"
      	depends on ARCH_OMAP4
      EOF
      cp ${../../dts/omap4-glass-notle.dts} arch/arm/boot/dts/ti/omap/omap4-glass-notle.dts
      echo 'dtb-$(CONFIG_ARCH_OMAP4) += omap4-glass-notle.dtb' >> arch/arm/boot/dts/ti/omap/Makefile
    '';
  };

  makeFlags = [
    "ARCH=arm"
    "CROSS_COMPILE=${stdenv.cc.targetPrefix}"
  ];

  # omap2plus_defconfig + glass.config, resolved with olddefconfig.
  configfile = stdenv.mkDerivation {
    name = "linux-${base.version}-glass-config";
    inherit src;
    depsBuildBuild = [ buildPackages.stdenv.cc ];
    nativeBuildInputs = with buildPackages; [
      bison
      flex
      perl
      bc
    ];
    dontConfigure = true;
    buildPhase = ''
      make ${lib.escapeShellArgs makeFlags} omap2plus_defconfig
      {
        cat ${./glass.config}
        echo 'CONFIG_INITRAMFS_SOURCE="${initramfs}"'
        # zImage is XZ-compressed as a whole already.
        echo 'CONFIG_INITRAMFS_COMPRESSION_NONE=y'
      } > glass-full.config
      scripts/kconfig/merge_config.sh -m .config glass-full.config
      make ${lib.escapeShellArgs makeFlags} olddefconfig
      grep -q '^CONFIG_INITRAMFS_SOURCE="${initramfs}"' .config
      # Fail loudly if Kconfig dropped anything the first boot depends on.
      missing=0
      for opt in ARM_APPENDED_DTB ARM_ATAG_DTB_COMPAT PSTORE_RAM PSTORE_CONSOLE \
                 USB_MUSB_OMAP2PLUS TWL6030_USB USB_CONFIGFS_NCM USB_CONFIGFS_ACM \
                 MMC_OMAP_HS REGULATOR_TWL4030 DEVTMPFS_MOUNT KERNEL_XZ GLASS_BOOT_TRACE \
                 DRM_OMAP DRM_PANEL_SIMPLE SPI_SPIDEV PREEMPT WLAN BRCMFMAC_SDIO BT_HCIUART_BCM; do
        grep -q "^CONFIG_$opt=y" .config || { echo "missing CONFIG_$opt=y"; missing=1; }
      done
      for opt in KEXEC BLK_DEV_DM DM_CRYPT BTRFS_FS CRYPTO_XTS CRYPTO_ADIANTUM CRYPTO_USER_API_SKCIPHER \
                 WIREGUARD CGROUP_PIDS CGROUP_BPF PSI USER_NS SECURITY_YAMA SECURITY_LANDLOCK \
                 EXT4_FS_POSIX_ACL OVERLAY_FS FUSE_FS SQUASHFS IP_MULTIPLE_TABLES TUN VETH \
                 NET_SCH_FQ_CODEL ZSWAP LRU_GEN; do
        grep -qE "^CONFIG_$opt=(y|m)" .config || { echo "missing CONFIG_$opt"; missing=1; }
      done
      for opt in ARCH_OMAP3 SOC_OMAP5 SOC_AM33XX; do
        grep -q "^CONFIG_$opt=y" .config && { echo "unexpected CONFIG_$opt=y"; missing=1; }
      done
      [ $missing = 0 ]
    '';
    installPhase = "cp .config $out";
  };

  kernel = linuxManualConfig {
    inherit src configfile;
    inherit (base) version modDirVersion;
    allowImportFromDerivation = true;
  };
in
kernel.overrideAttrs (old: {
  passthru = (old.passthru or { }) // {
    inherit configfile initramfs;
  };
  postInstall = (old.postInstall or "") + ''
    dtb=$(find $out/dtbs -name omap4-glass-notle.dtb)
    cat $out/zImage $dtb > $out/zImage-dtb
  '';
})
