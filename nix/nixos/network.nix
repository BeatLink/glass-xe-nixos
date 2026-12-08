# Wi-Fi client and Bluetooth for the standalone image: wpa_supplicant with
# networkd DHCP, Bluetooth powered at boot. The chip itself (firmware, address)
# is set up in nix/hardware/wifi.nix.
{ pkgs, ... }:

{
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
  # brcmfmac tears wlan0 down and registers it again on every resume from
  # suspend; start wpa_supplicant whenever the interface appears, not only at boot.
  systemd.services.wpa_supplicant-wlan0.wantedBy = [ "sys-subsystem-net-devices-wlan0.device" ];
  # When brcmfmac re-registers wlan0 on resume, wpa_supplicant exits on its own
  # and the device hook does not fire again; restart it instead.
  systemd.services.wpa_supplicant-wlan0.serviceConfig = { Restart = "always"; RestartSec = 2; };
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
}
