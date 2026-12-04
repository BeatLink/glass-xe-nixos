# BCM4330 combo chip: Wi-Fi (brcmfmac on MMC5) and Bluetooth (hci_uart BCM on
# UART2). Firmware, NVRAM and Bluetooth patch RAM are the Glass's own: stage 1
# copies them from the stock Android system partition to
# /var/lib/glass-firmware on first boot. No Broadcom file is committed here. linux-firmware's
# brcmfmac4330-sdio.bin (5.90.195.114) never starts on this chip (F2 timeout);
# stock's fw_bcmdhd.bin (5.90.195.122) does.
{ pkgs, ... }:

let
  fw = "/var/lib/glass-firmware";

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

  # wpa_supplicant + networkd DHCP. Networks are added by hand to
  # /etc/wpa_supplicant/imperative.conf (README), which lives in /var because
  # the root filesystem is tmpfs.
  networking.wireless = {
    enable = true;
    interfaces = [ "wlan0" ];
    userControlled.enable = true;
    allowAuxiliaryImperativeNetworks = true;
    # brcmfmac cannot create the P2P device wpa_supplicant asks for.
    extraConfig = "p2p_disabled=1";
  };
  environment.etc."wpa_supplicant/imperative.conf".source = "/var/lib/wpa_supplicant/imperative.conf";
  # The service's sandbox only sees /etc and /nix/store; let it reach the target.
  systemd.services.wpa_supplicant-wlan0.serviceConfig.BindPaths = [ "/var/lib/wpa_supplicant" ];
  systemd.tmpfiles.rules = [
    "d /var/lib/wpa_supplicant 0750 wpa_supplicant wpa_supplicant -"
    "f /var/lib/wpa_supplicant/imperative.conf 0660 wpa_supplicant wpa_supplicant -"
  ];

  systemd.network.networks."20-wlan0" = {
    matchConfig.Name = "wlan0";
    networkConfig.DHCP = "ipv4";
    # USB networking to the host stays the way in; Wi-Fi only adds a route.
    dhcpV4Config.RouteMetric = 600;
  };

  environment.systemPackages = with pkgs; [
    iw
    bluez
  ];

  hardware.bluetooth = {
    enable = true;
    powerOnBoot = true;
  };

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
