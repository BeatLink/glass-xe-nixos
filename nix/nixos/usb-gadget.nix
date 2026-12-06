# USB gadget, exported as nixosModules.usbGadget: NCM networking to the host
# (the Glass is 172.16.42.1 and hands the host 172.16.42.2 by DHCP) and an ACM
# serial console (ttyGS0). Needs systemd-networkd.
{ config, pkgs, ... }:

{
  systemd.services.usb-gadget = {
    description = "USB gadget (NCM + ACM)";
    wantedBy = [ "sysinit.target" ];
    after = [ "sys-kernel-config.mount" ];
    requires = [ "sys-kernel-config.mount" ];
    before = [
      "network-pre.target"
      "serial-getty@ttyGS0.service"
    ];
    unitConfig.DefaultDependencies = false;
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    path = [ pkgs.coreutils ];
    script = ''
      g=/sys/kernel/config/usb_gadget/glass
      [ -e $g/UDC ] && [ -n "$(cat $g/UDC)" ] && exit 0
      for i in $(seq 1 50); do
        udc=$(ls /sys/class/udc 2>/dev/null | head -n 1)
        [ -n "$udc" ] && break
        sleep 0.2
      done
      [ -n "$udc" ] || { echo "no UDC"; exit 1; }
      mkdir -p $g/strings/0x409 $g/configs/c.1/strings/0x409 $g/functions/ncm.usb0 $g/functions/acm.GS0
      echo 0x1d6b > $g/idVendor
      echo 0x0104 > $g/idProduct
      echo 0x0200 > $g/bcdUSB
      echo "Google Glass (NixOS)" > $g/strings/0x409/product
      echo "notle" > $g/strings/0x409/manufacturer
      echo "${config.networking.hostName}" > $g/strings/0x409/serialnumber
      echo "NCM + ACM" > $g/configs/c.1/strings/0x409/configuration
      echo 250 > $g/configs/c.1/MaxPower
      echo 02:00:00:47:4c:01 > $g/functions/ncm.usb0/host_addr
      echo 02:00:00:47:4c:02 > $g/functions/ncm.usb0/dev_addr
      ln -sf $g/functions/ncm.usb0 $g/configs/c.1/
      ln -sf $g/functions/acm.GS0 $g/configs/c.1/
      echo "$udc" > $g/UDC
    '';
  };

  systemd.services."serial-getty@ttyGS0" = {
    enable = true;
    wantedBy = [ "getty.target" ];
  };

  systemd.network.enable = true;
  systemd.network.networks."10-usb0" = {
    matchConfig.Name = "usb0";
    address = [ "172.16.42.1/24" ];
    networkConfig = {
      DHCPServer = true;
      ConfigureWithoutCarrier = true;
    };
    dhcpServerConfig = {
      # The pool counts from the network address: offset 2 is 172.16.42.2
      # (offset 1 would be the Glass itself, leaving an empty pool).
      PoolOffset = 2;
      PoolSize = 1;
      EmitDNS = false;
      EmitRouter = false;
    };
  };
  networking.firewall.allowedUDPPorts = [ 67 ];
}
