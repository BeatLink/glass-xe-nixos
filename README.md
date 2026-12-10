# glass-xe-nixos

Mainline Linux 6.18 and a small NixOS for Google Glass Explorer Edition (XE-C, TI OMAP4430, codename
`notle`). NixOS boots from the recovery partition and lives in a folder on the userdata partition, so stock
Android stays installed and is still what the Glass boots at power-on. Android can also be removed
entirely; see [Running without Android](#running-without-android).

Everything is built with Nix, cross-compiled from x86_64 Linux.

## Status

| Works | Notes |
|---|---|
| Boot, 2 CPUs, 1 GiB RAM | `mem=1024M` like stock; the upper GiB aborts on write |
| USB networking, ssh | USB NCM gadget: the Glass is `172.16.42.1` and hands the host `172.16.42.2` by DHCP |
| eMMC, persistent journal | Root is a tmpfs; `/nix`, `/var`, `/home`, `/root` are bind mounts from `/data/nixos` |
| Display | 640x360 through omapdrm and the `notle-display` panel/backlight driver; full brightness, blanks after 60 s idle |
| Touchpad | Synaptics RMI4, multitouch (3 slots) |
| GPU | PowerVR SGX540, OpenGL ES 2 via EGL/GBM (Maemo Leste's driver stack, closed user-mode libraries) |
| Wi-Fi | BCM4330, brcmfmac, wpa_supplicant + systemd-networkd |
| Bluetooth | BCM4330 on UART2, BlueZ; powered at boot with the Glass's own address (`androidboot.bdaddr`) |
| Power button | TWL6030 PWRON as `KEY_POWER`: a press shuts down cleanly (`nix/extra-drivers`) |
| Audio | TWL6040 card `Glass`: bone-conduction speaker (earpiece output, `plughw:0,0`); digital mic on `hw:0,1` (weak, see below) |
| Head detection | glasshub MCU: the display turns off when the Glass is taken off and on when it is put on (`glass-display worn`) |
| Light/proximity sensor | LTR-506 as IIO device `ltr506`; automatic brightness is opt-in: `glass-display auto on` |
| Battery | bq27520 gauge (`/sys/class/power_supply/bq27520-0`: capacity, status, voltage, current); charging over USB through mainline's `twl6030_charger` (4.2 V, up to 500 mA) |
| IMU | MPU9150 accelerometer/gyro/compass as IIO device `mpu9150`, with the Glass's mounting matrix |
| Showcase app | The display boots into `glass-showcase`: one card per feature, each showing it live and testing it (swipe forward/back between cards, tap for a card's actions, swipe down to go back or, on the home card, to turn the display off) |
| Suspend | Suspend-to-idle with RTC alarm, power-button, put-on and touch wake; sleeps after 5 min idle, 10 s after the Glass is taken off, or on swipe down from home (see [docs/roadmap.md](docs/roadmap.md#suspend) for what is still open) |
| Reboot targets | `systemctl reboot` → boot partition (Android); `--reboot-argument=recovery` → recovery; `--reboot-argument=bootloader` → fastboot |

Not yet: camera (OV5680; in progress and off by default, see `glass.camera.enable` below), wink input (the glasshub MCU's own wink detector stays silent without the stock per-user calibration; winks show clearly in its raw eye-sensor reading, `proximity` in sysfs). Known issue: the microphone records
only about 9 dB above its noise floor (speech near -54 dBFS); stock ran it through the ABE DSP, which mainline lacks. Also: killing a
GL client mid-frame and starting another at once has hung the Glass once (the hardware watchdog reset it).

Open work is tracked in [docs/roadmap.md](docs/roadmap.md).

Tested on one XE-C (board revision V1.5 PROTO, stock XE24). Other revisions may differ in GPIOs.

## Layout

| Path | What |
|---|---|
| `dts/omap4-glass-notle.dts` | Device tree, written from the downstream `board-notle.c` |
| `nix/kernel/` | Mainline 6.18 LTS: `omap2plus_defconfig` + `glass.config`, zImage with appended DTB, patches |
| `nix/initramfs/` | Stage 1, built into the kernel: kexecs a system's own kernel and NixOS initrd, boots NixOS from `/data/nixos`, or a USB rescue shell |
| `nix/bootimg/` | Android boot image (v0) packer with the stock XE24 load addresses |
| `nix/display-driver/` | `notle-display`: drm_panel + backlight for the iCE40 FPGA / LCoS display |
| `nix/showcase/` | `glass-showcase`, the card-based hardware tour on the display (C, LVGL on the framebuffer) |
| `nix/extra-drivers/` | Out-of-tree modules: TWL6030 power button, LTR-506 light/proximity sensor |
| `nix/iss-driver/` | Camera, work in progress: mainline's `omap4iss` staging driver (removed after 6.12) ported to 6.18, plus an OV5680 sensor driver |
| `nix/sgx-driver/` | `pvrsrvkm` for the SGX540, built out of tree from Maemo Leste's Droid 4 kernel |
| `nix/sgx-userspace/` | SGX DDK 1.17 user-mode libraries and Maemo Leste's Mesa fork |
| `nix/hardware/` | Hardware layer, exported as `nixosModules.default`: kernel, drivers, firmware links, display/GPU/audio/power services |
| `nix/base/` | Base module: the stage 1 boot chain and the `/data/nixos` layout, for any system on the Glass |
| `nix/nixos/` | The standalone image (a demo of the modules): USB gadget, ssh, Wi-Fi client, showcase |
| `keys/` | Your ssh public keys (see `keys/README.md`) |
| `scripts/repartition.py` | Optional: merge system + cache into userdata, or undo it ([docs/repartition.md](docs/repartition.md)) |
| `scripts/try-boot.sh` | RAM-boot an image from stock Android and report how far it got |
| `scripts/deploy.sh` | Copy the NixOS system to `/data/nixos` over adb or ssh |
| `scripts/nix-cache.sh` | Publish builds to, and prune, the armv7l binary cache (run in stages by `.github/workflows/cache.yml`) |

### Using the hardware layer in your own NixOS

The flake exports the Glass support as modules, and `nixosConfigurations.glass` (the standalone image
described below) is one system built from them:

| Module | What |
|---|---|
| `nixosModules.default` (`nix/hardware/`) | Makes the Glass work under any NixOS system: the kernel with its device tree and patches, the out-of-tree drivers, the BCM4330 firmware links, the display, GPU, audio and power services |
| `nixosModules.base` (`nix/base/`) | How NixOS boots and lives on the Glass with the stock bootloader: the busybox stage 1 in `boot.img` assembles a tmpfs root from `/data/nixos`, and `switch-to-configuration` points it at the new system. With `glass.boot.loader = "kexec"`, stage 1 kexecs the system's own kernel and NixOS initrd instead (loader entries on a partition named `nixos-boot`, or in `/data/nixos/boot`), so the root can be anything that initrd opens, such as LUKS + btrfs. Sets nothing else (users, ssh, network, locale are yours) |
| `nixosModules.usbGadget` | USB networking (the Glass at 172.16.42.1, the host gets 172.16.42.2) and a serial console |
| `nixosModules.wifiClient` | wpa_supplicant with networkd DHCP and Bluetooth, networks added by hand |
| `nixosModules.showcase` | The `glass-showcase` app on the display |

A system with the same storage and boot imports `default` and `base`, plus whatever else it wants; one with
its own storage or boot chain imports only `default`:

```nix
{
  inputs.glass.url = "github:BeatLink/glass-xe-nixos";
  outputs = { nixpkgs, glass, ... }: {
    nixosConfigurations.mine = nixpkgs.lib.nixosSystem {
      modules = [
        glass.nixosModules.default
        glass.nixosModules.base
        ./configuration.nix
      ];
    };
  };
}
```

Two options connect it to the system around it: `glass.firmwareDir` (where the Broadcom files from the stock
system partition live; default `/var/lib/glass-firmware`, which the standalone stage 1 fills) and
`glass.initramfs` (the stage 1 built into the kernel; default the standalone one). The stock bootloader
cannot load a separate ramdisk, so a system with its own stage 1 sets `glass.initramfs`.

`glass.boot.loader` picks how stage 1 starts the system: `"stage1"` (default) switches root into it with
no NixOS initrd, on the `/data/nixos` layout (`glass.boot.dataRoot`); `"kexec"` copies the system's kernel,
DTB, initrd and command line into a loader entry under `glass.boot.kexec.directory` (default `/boot`) on
every `switch-to-configuration boot`/`switch`, and stage 1 kexecs it. The kernel then changes with the system
without reflashing `boot.img`. `loader/previous` keeps the entry before it; `glass.entry=previous` on the
command line (`fastboot boot -c` / `fastboot -c ... boot`) boots that one.

With the kexec loader, `glass.initrd.wifi` brings Wi-Fi up in the NixOS initrd (for a tang server or an initrd
sshd before the root is open): brcmfmac with the Glass's firmware and the wpa_supplicant configuration in
`glass.initrd.wifi.configFile`, both carried as initrd secrets, so they sit unencrypted on the boot partition.
The loader keeps a random seed next to its entries (`loader/random-seed`), credited in the initrd and replaced
on every boot: without it the kernel's RNG takes about 50 s to start, since the Glass's hardware RNG belongs to
the secure world.

To use the binary cache (see [Install](#install)), build on this flake's nixpkgs: use
`glass.inputs.nixpkgs.lib.nixosSystem`, and don't make the `glass` input follow your own nixpkgs, since a
different revision changes every package. Keep the default build platform (`x86_64-linux`, cross-compiling),
and add the substituters and key from `nixConfig` in `flake.nix` to your Nix settings. Only what your system
adds or changes is then built.

`glass.batteryLog.enable` (on in the standalone image) logs the battery while awake, once a minute, and the
gauge's charge before and after every suspend, with its length and wake IRQ. `glass-battery-log report` sums
it up (average mA awake with the display on and off, and asleep, on battery only); the raw CSVs are in
`/var/lib/glass-battery`.

`glass.camera.enable` (off by default) adds the camera drivers in `nix/iss-driver/` and `v4l-utils`. The sensor
answers on I2C and its CSI-2 link decodes cleanly at about 56 fps, but the ISS stops writing to memory early in
the first frame, so no usable image comes out yet.

## Before you start

- A Glass Explorer Edition XE-C with an unlocked bootloader and stock XE24 with the rooted boot image (`adb
  root` works).
- Only adb and fastboot are needed; there is no serial console on the connector by default.
- **Never `fastboot flash` the `xloader` or `bootloader` partitions.** Without serial there is no way back.
- Back up the stock recovery partition before replacing it:
  `adb shell dd if=/dev/block/mmcblk0p6 > recovery-stock.img`.
- `fastboot boot` loads an image into RAM for one boot and changes nothing; always try an image that way
  before flashing it.

## Install

1. Add your ssh public key: `cp ~/.ssh/id_ed25519.pub keys/me.pub && git add keys/me.pub`.
2. Optional, to check the kernel on your Glass first: `nix build .#rescue-bootimg`, `adb reboot bootloader`,
   `fastboot boot result`, then `telnet 172.16.42.1` for a root shell. `fastboot reboot` (or holding power)
   goes back to Android.
3. With the Glass in stock Android: `scripts/deploy.sh adb` copies the system to `/data/nixos`.
4. `nix build .#bootimg`, `adb reboot bootloader`, `fastboot boot result` and check that NixOS comes up
   (`ssh root@172.16.42.1`, about 45 s). Then make it permanent with `fastboot flash recovery result`.
5. From Android, `adb reboot recovery` boots NixOS; from NixOS, `systemctl reboot` goes back to Android.

No public cache has armv7l packages, so CI builds the system and boot images and publishes them as a signed
binary cache in this repo's `nix-cache-0` to `nix-cache-3` releases; `flake.nix` names them in `nixConfig`, and
Nix asks whether to use them (or pass `--accept-flake-config`). Anything you change is built from source, which
can take hours. On a host with little free memory, add `--cores 4 --max-jobs 1`.

## Firmware

Nothing from Broadcom or Imagination is in this repository.

- Wi-Fi firmware, NVRAM and the Bluetooth patch RAM are the Glass's own: on first boot stage 1 copies them
  from the stock Android system partition to `/var/lib/glass-firmware`, and the firmware directory links
  there. linux-firmware's
  `brcmfmac4330-sdio.bin` does not start on this chip; the stock `fw_bcmdhd.bin` does.
- The SGX kernel driver, user-mode libraries and Mesa fork are fetched from Maemo Leste at pinned revisions.

## Wi-Fi networks

Networks live in `/var/lib/wpa_supplicant/imperative.conf`. To add one without the password echoing or being
stored in plain text:

```sh
ssh -t root@172.16.42.1 'read -rsp "Password: " p; echo; wpa_passphrase "SSID" "$p" | grep -v "#psk" >> /var/lib/wpa_supplicant/imperative.conf && systemctl restart wpa_supplicant-wlan0'
```

USB stays the primary route; Wi-Fi gets a higher route metric.

## Running without Android

Once NixOS works from recovery, Android can go. Stage 1 has already copied the Wi-Fi/BT firmware to
`/var/lib/glass-firmware` (check that the three files are there), so nothing else reads Android's partitions.

1. Back up anything you want from Android's part of `/data` (photos are in `/data/media/0/DCIM`).
2. RAM-test the current image with `fastboot boot`, then flash it to both `boot` and `recovery`. Power-on
   then starts NixOS; recovery keeps a known-good copy.
3. From NixOS, delete everything in `/data` except `nixos/` and `lost+found/`.
4. Optionally reuse the system and cache partitions, which NixOS mounts by label when present:
   `mkfs.ext4 -L glass-extra /dev/mmcblk0p8` (1 GiB at `/srv`) and
   `mkswap -L glass-swap /dev/mmcblk0p9` (768 MiB swap, used after zram).
   Or, instead, merge both into userdata for one 14.7 GiB `/data`: `scripts/repartition.py`, which
   rewrites the partition table; read [docs/repartition.md](docs/repartition.md) for the risk first.

Getting in without Android:

- Hold the camera button and tap power with the Glass off. Let go of the camera button about 2 s after the
  LED lights: fastboot (the LED then blinks slowly, the display stays off). Keep holding it for about 10 s:
  the recovery partition boots.
- From NixOS, `systemctl reboot --reboot-argument=bootloader` goes to fastboot.
- To put stock Android back, flash the original `boot`, `system` and `recovery` images with fastboot.

## Hardware notes

Things that differ from what a mainline OMAP4 board expects:

- The early initcall `__omap4430_phy_power_down` freezes the board (the bootloader leaves the USB PHY
  running); it is skipped with `initcall_blacklist=`.
- The bootloader hands the kernel all 2 GiB in its ATAGs, including secure carveouts that abort on access;
  `mem=1024M` plus a `no-map` reservation at `0xbc000000` keeps clear of them.
- The bootloader leaves the touchpad supply (TWL6030 VUSIM) at selector 0; a small patch makes the
  regulator core apply the device tree voltage instead of failing.
- The display needs the DSS functional clock set to 86.4 MHz through `assigned-clock-rates`.
- The Wi-Fi supply must be declared at 2.0 V: the BCM4330's SDIO OCR has no 1.8 V window.
- The SGX driver needs `CONFIG_PREEMPT` and an export of `__vmalloc_node_range_noprof`.
- The reboot target ("bootloader", "recovery") goes in SAR RAM at `0x4a326a0c`, as in the stock kernel.
- The power button is TWL6030 interrupt 0 (PWRON); mainline's `twl4030-pwrbutton` only covers the TWL4030.
- The LTR-506's first revision (part ID 0x90) needs the proximity side running for the light sensor, and
  its light reading comes from the raw clear channel, as in the stock driver.
- systemd-backlight is masked for the display so every boot starts at full brightness.
- The 8250 OMAP UART driver holds a CPU wakeup-latency limit sized to its RX FIFO; at the Bluetooth UART's
  3 Mbaud that is 170 µs, which kept the CPUs out of every idle state but C1. A patch drops the limit on ports
  with hardware flow control, where RTS stops the sender before the FIFO overruns.
- Never scan I2C bus 3 (i2c4 in the device tree): probing unknown addresses wedges the glasshub MCU, which
  then holds the bus across warm resets, and a scan under stock hung the Glass. Read only known addresses.
- The TWL6030 ignores writes to its RTC (time, alarm, alarm enable) while its MSECURE input is low. Mainline
  muxes that pad as `sys_drm_msecure`, which the secure world holds low on this HS OMAP4, so alarms were
  silently dropped while the driver reported them set. The device tree muxes it as `gpio_wk6`, held high.
- The glasshub interrupt sits on `sim_clk` (`gpio_wk1`), in the SIM pad bank. Those pads only read their input
  with the USIM I/O cell (`CONTROL_USIMIO`) and its bias cell (`CONTROL_PBIASLITE`, 1.8 V mode) powered, as
  the stock board file set them; mainline leaves both off. The line then reads low forever: no head-sensor
  interrupt ever arrives, and gpio-omap's edge replay on deep-idle exit fires a phantom one about 90 times
  a second. The glasshub driver powers both cells through syscon phandles.
- Mainline's `twl6030_charger` polls the charger every 10 s from a work item that keeps running during
  suspend, after the I2C bus has suspended, and the access ends in an external abort. A patch stops it on
  suspend and restarts it on resume.
- The mainline TWL6030 interrupt driver masks its line for the whole of system suspend, which s2idle can't
  survive: every PMIC wake source (RTC, power button) sits behind it. A patch keeps it live and wake-armed.
- OMAP's suspend hooks force idle polling for every suspend, and suspend-to-idle runs them too: both CPUs
  spun for the whole sleep (450 mA asleep against 261 mA awake). A patch limits the polling to
  suspend-to-RAM.
- ti-sysc resets and reprograms the GPMC on every exit from deep CPU idle (a quirk for other TI chips). In
  suspend-to-idle that write lands on an idle interconnect and ends in an asynchronous bus error, which
  then kills whatever runs first (systemd, D-Bus) with SIGBUS. Nothing uses the GPMC on the Glass; the
  device tree disables it.
- MUSB never marks itself suspended on system suspend, only on runtime suspend, so a gadget packet sent
  during suspend-to-idle (network timers keep running) read the unclocked controller. A patch sets the flag.
- brcmfmac registers `wlan0` anew on every resume; `wpa_supplicant-wlan0` is started whenever the
  interface appears, not only at boot.
- The display FPGA is configured by the bootloader; mainline's `ice40-spi` FPGA manager would reset it at probe.
- TWL6030 differences from stock not yet aligned: CLK32KG is off (stock on), VMMC (3.0 V) and VDAC are on
  (stock off). None of them affect anything that works today.
- Harmless boot messages: `ti-sysc 48091fe0... fck` missing, `twl6030_uv_to_vsel OUT OF RANGE 1375000`, and
  hardware breakpoints unavailable (secure device).

## Updating

- System only (packages, services, out-of-tree modules): `scripts/deploy.sh ssh`, then reboot.
- New kernel: `nix build .#bootimg`, RAM-test it with `fastboot boot` first, then
  `fastboot flash recovery` (and `boot`, without Android) and compare the partition's sha256 with the image. The deployed
  system's modules must match the kernel in recovery, so deploy and flash together.

## Boot test (no serial console)

`fastboot boot` loads the image into RAM for one boot and changes nothing on the eMMC.
Never `fastboot flash` the `xloader` or `bootloader` partitions: without serial there is no way back.

With the Glass running stock Android (rooted adb), `scripts/try-boot.sh` does the whole round:

```sh
nix build .#rescue-bootimg -o result-rescue-bootimg
scripts/try-boot.sh result-rescue-bootimg          # plain boot
scripts/try-boot.sh result-rescue-bootimg 33       # warm-reset when stage 0x33 is reached
```

It fastboot-boots the image and waits for one of:

- the rescue USB gadget "Google Glass (rescue)": success. Then `telnet 172.16.42.1` (the host
  gets 172.16.42.2 by DHCP) or `screen /dev/ttyACM0`;
- a warm reset: the Glass comes back in fastboot (the "reboot bootloader" reason survives a warm
  reset), the script runs `fastboot reboot`, and in Android reads the boot trace words and
  `/proc/last_kmsg`. That holds for the PRM software reset the script uses. After a WDT2
  (watchdog) reset with the "bootloader" reason set, the bootloader hangs instead (LED solid, no
  fastboot on USB) until a cold reset, so leave the reason unset for tests that may end in a
  watchdog reset;
- nothing: a hang. Hold the power button to reset; that is a cold reset and loses the RAM trace.

### Boot trace (`nix/kernel/glass-*.patch`)

Words at phys `0xa6600000`, inside a stock carveout that survives a warm reset and that stock
Android leaves alone at boot (read with `adb shell busybox devmem <addr> 32`):

| Offset | Content |
|---|---|
| +0 | breadcrumb `0x4753SSSS`: last stage reached |
| +4 | selector `0x4752SSSS`: warm-reset when stage SSSS is reached (set by `try-boot.sh`) |
| +8 | address of the last initcall started (look it up in `System.map`) |
| +12 | WDT2 counter when decompression finished |
| +16 | number of initcalls started |
| +20 | WDT2 counter seen at the last stage |

Stages, in boot order: `a0` first decompressor instruction, `1` decompress_kernel, `b` WDT2
armed, `2` decompressed, `3` after paging_init, `20` setup_arch, `21` smp_prepare_boot_cpu,
`22` trap_init, `4` mm_core_init, `23` sched_init, `24` rcu_init, `25` init_IRQ, `26`
tick_init, `27` timekeeping_init, `28` time_init, `29` local_irq_enable, `2a` console_init,
`2b` calibrate_delay, `2c` before rest_init, `30` smp_prepare_cpus, `31` workqueue_init, `32`
do_pre_smp_initcalls, `33` smp_init, `34` sched_init_smp, `5` before do_basic_setup, `1L`
initcall level L, `8000+N` initcall number N, `6` after do_basic_setup, `7` exec /init.

The decompressor arms WDT2 for 30 s and every kernel stage re-arms it, and the device tree stops
ti-sysc from resetting the WDT2 module at init. So a hang after `paging_init` should also end in
a warm reset, with the breadcrumb pointing at the stage or initcall that hung.

Mainline's ramoops console zone at `0xa0000000` uses the same `DBGC` header and ECC as the stock
`ram_console`, so stock Android can show it as `/proc/last_kmsg`. Mainline itself usually loses it:
the bootloader rewrites the header at `0xa0000000` on a warm boot, so the next kernel reports
`ramoops: error in header` and discards the log. NixOS's console log level of 4 also keeps most
messages out of it (`echo 8 > /proc/sys/kernel/printk` before a test). After a boot that did keep
a log, systemd-pstore moves it from `/sys/fs/pstore` to `/var/lib/systemd/pstore`.

## USB mux

The micro-USB data lines go through a mux (`cb0` = gpio46, `cb1` = gpio45): `cb0=1 cb1=0` is
USB, `cb0=0 cb1=1` routes UART3, the console, to the connector. Both low (the reset state) leaves
the lines floating, so the device tree holds the mux in USB mode. Switching the hogs to TTY mode
would give a real serial console (1.8 V levels, 115200 8N1) through a micro-USB breakout and a
USB-UART adapter.

## Licence

MIT (`LICENSE`), except the parts that run in or patch the Linux kernel, which are GPL-2.0-only
(`LICENSES/GPL-2.0.txt`): `dts/`, `nix/kernel/*.patch` and `nix/display-driver/notle-display.c`. Packages
fetched at build time keep their own licences; the SGX user-mode libraries are closed and redistributable
under Imagination's terms as shipped by Maemo Leste.

## Credits

- [Maemo Leste](https://maemo-leste.github.io/) for the Droid 4 SGX540 work this reuses: the `pvrsgx` kernel
  driver, `sgx-ddk-um` and the Mesa fork with the gallium SGX driver.
- Google's open-source release of the Glass 3.4 kernel (`board-notle*.c`, `panel-notle-dpi.c`), which the
  device tree and the display driver are written from.
