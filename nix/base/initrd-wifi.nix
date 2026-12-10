# Wi-Fi in the NixOS initrd (glass.boot.loader = "kexec"), so the initrd can
# reach the network before the root is open: a tang server for clevis, or an
# initrd sshd to type a passphrase into.
#
# The BCM4330 firmware, NVRAM and the wpa_supplicant configuration are not in
# the store (the firmware is not redistributable, the configuration holds the
# key), so they go into the initrd as boot.initrd.secrets: the kexec loader's
# install hook appends them from the running system to the loader entry's copy
# of the initrd. They sit unencrypted on the boot partition from then on.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.glass.initrd.wifi;
  fw = config.glass.firmwareDir;
  # Where the secrets land in the initrd; the kernel's firmware search path
  # is pointed here before brcmfmac loads.
  fwDir = "/etc/glass-firmware";
  interface = "wlan0";
in
{
  options.glass.initrd.wifi = {
    enable = lib.mkEnableOption ''
      Wi-Fi in the NixOS initrd: brcmfmac with the Glass's own firmware,
      wpa_supplicant and DHCP through systemd-networkd. Needs
      glass.boot.loader = "kexec"'';

    configFile = lib.mkOption {
      type = lib.types.str;
      example = "/run/secrets/wpa_supplicant-initrd.conf";
      description = ''
        wpa_supplicant configuration on the running system, read when a
        loader entry is installed and carried in the initrd. Keep it to the
        networks the initrd needs.
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    assertions = [
      {
        assertion = config.glass.boot.loader == "kexec";
        message = ''glass.initrd.wifi needs glass.boot.loader = "kexec".'';
      }
    ];

    boot.initrd = {
      # Loaded by glass-initrd-wifi below, once the firmware is in place; clk_twl
      # provides the 32 kHz clock the chip's power sequence waits for.
      availableKernelModules = [
        "clk_twl"
        "brcmfmac"
        "brcmfmac_wcc"
      ];

      secrets = {
        "${fwDir}/brcm/brcmfmac4330-sdio.bin" = "${fw}/fw_bcmdhd.bin";
        "${fwDir}/brcm/brcmfmac4330-sdio.google,notle.txt" = "${fw}/bcmdhd.cal";
        "/etc/wpa_supplicant-initrd.conf" = cfg.configFile;
      };

      systemd = {
        contents = {
          "/etc/modprobe.d/glass-initrd-wifi.conf".text = "blacklist brcmfmac\n";
          # brcmfmac cannot create the P2P device wpa_supplicant asks for by default.
          "/etc/wpa_supplicant-initrd-base.conf".text = ''
            ctrl_interface=/run/wpa_supplicant
            p2p_disabled=1
          '';
        };
        storePaths = [
          "${pkgs.wpa_supplicant}/bin/wpa_supplicant"
          "${pkgs.kmod}/bin/modprobe"
        ];

        services.glass-initrd-wifi = {
          description = "Load the BCM4330 Wi-Fi driver with the Glass's firmware";
          wantedBy = [ "initrd.target" ];
          after = [ "initrd-nixos-copy-secrets.service" ];
          requires = [ "initrd-nixos-copy-secrets.service" ];
          unitConfig.DefaultDependencies = false;
          serviceConfig = {
            Type = "oneshot";
            RemainAfterExit = true;
          };
          # Blacklisted below so udev cannot load it before the firmware is
          # here; reloaded if it got in anyway.
          script = ''
            echo -n ${fwDir} > /sys/module/firmware_class/parameters/path
            if [ -d /sys/module/brcmfmac ]; then
              ${pkgs.kmod}/bin/modprobe -r brcmfmac_wcc brcmfmac || true
            fi
            ${pkgs.kmod}/bin/modprobe clk_twl
            ${pkgs.kmod}/bin/modprobe brcmfmac
          '';
        };

        services.wpa_supplicant-initrd = {
          description = "Associate with Wi-Fi in the initrd";
          bindsTo = [ "sys-subsystem-net-devices-${interface}.device" ];
          after = [
            "sys-subsystem-net-devices-${interface}.device"
            "initrd-nixos-copy-secrets.service"
          ];
          wantedBy = [ "sys-subsystem-net-devices-${interface}.device" ];
          before = [ "systemd-networkd.service" ];
          unitConfig = {
            DefaultDependencies = false;
            StartLimitIntervalSec = 0;
          };
          serviceConfig = {
            Restart = "on-failure";
            RestartSec = 2;
            ExecStart = "${pkgs.wpa_supplicant}/bin/wpa_supplicant -i ${interface} -c /etc/wpa_supplicant-initrd-base.conf -I /etc/wpa_supplicant-initrd.conf";
          };
        };

        network = {
          enable = true;
          wait-online.timeout = lib.mkDefault 30;
          networks."20-${interface}" = {
            matchConfig.Name = interface;
            networkConfig.DHCP = "yes";
            linkConfig.RequiredForOnline = "routable";
          };
        };
      };
    };

    # The initrd's networkd leaves its link state in /run, which the system's
    # own network manager never updates.
    systemd.services.glass-clear-initrd-networkd-state = {
      description = "Discard the initrd's systemd-networkd state";
      wantedBy = [ "sysinit.target" ];
      # Removing it under a running networkd takes its leases and DHCP server
      # state with it.
      before = [ "systemd-networkd.service" ];
      unitConfig = {
        DefaultDependencies = false;
        ConditionPathExists = "/run/systemd/netif";
      };
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        # Only the state: networkd's sockets live in the same directory.
        ExecStart = "${pkgs.coreutils}/bin/rm -rf /run/systemd/netif/links /run/systemd/netif/leases /run/systemd/netif/lldp /run/systemd/netif/state";
      };
    };
  };
}
