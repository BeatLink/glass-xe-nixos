# BCM4330 combo chip: Wi-Fi (brcmfmac on MMC5) and Bluetooth (hci_uart BCM on
# UART2). Firmware, NVRAM and Bluetooth patch RAM are the Glass's own, copied
# from the stock Android system partition into glass.firmwareDir (the
# standalone image's stage 1 does that on first boot). No Broadcom file is
# committed here. How Wi-Fi and Bluetooth are used (wpa_supplicant or
# NetworkManager, Bluetooth on at boot) is left to the system. linux-firmware's
# brcmfmac4330-sdio.bin (5.90.195.114) never starts on this chip (F2 timeout);
# stock's fw_bcmdhd.bin (5.90.195.122) does.
{ config, pkgs, ... }:

let
  fw = config.glass.firmwareDir;

  firmware = pkgs.runCommand "glass-bcm4330-firmware" { } ''
    mkdir -p $out/lib/firmware/brcm
    ln -s ${fw}/fw_bcmdhd.bin $out/lib/firmware/brcm/brcmfmac4330-sdio.bin
    # brcmfmac tries <chip>.<root compatible>.txt, then <chip>.txt.
    ln -s ${fw}/bcmdhd.cal $out/lib/firmware/brcm/brcmfmac4330-sdio.google,notle.txt
    ln -s ${fw}/bcmdhd.cal $out/lib/firmware/brcm/brcmfmac4330-sdio.txt
    # btbcm tries <name>.<root compatible>.hcd, then <name>.hcd.
    ln -s ${fw}/bcm4330.hcd $out/lib/firmware/brcm/BCM4330B1.hcd
  '';
in
{
  hardware.firmware = [ firmware ];
  # The NVRAM/patch RAM are symlinks out of the store; compression would
  # follow them at build time, where they do not exist.
  hardware.firmwareCompression = "none";

  # The BCM4330 comes up with Broadcom's default address (43:30:B1:00:1F:AC);
  # the bootloader passes the Glass's own as androidboot.bdaddr. Set it while
  # the controller is still off, before bluetoothd powers it on.
  systemd.services.glass-bt-address = {
    description = "Set the Glass Bluetooth address from androidboot.bdaddr";
    wantedBy = [ "bluetooth.target" ];
    before = [ "bluetooth.service" ];
    after = [ "sys-subsystem-bluetooth-devices-hci0.device" ];
    wants = [ "sys-subsystem-bluetooth-devices-hci0.device" ];
    path = [ pkgs.bluez ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    script = ''
      addr=$(sed -n 's/.*androidboot\.bdaddr=\([0-9A-Fa-f:]\{17\}\).*/\1/p' /proc/cmdline)
      if [ -z "$addr" ]; then
        echo "no androidboot.bdaddr on the command line; keeping the default address"
        exit 0
      fi
      btmgmt --index 0 power off
      btmgmt --index 0 public-addr "$addr"
    '';
  };
}
