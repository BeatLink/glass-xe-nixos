{
  description = "Mainline Linux and a stripped-down NixOS for Google Glass Explorer Edition (notle)";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.05";

  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};

      # The standalone image: the hardware layer plus nix/nixos.
      glass = nixpkgs.lib.nixosSystem {
        modules = [
          self.nixosModules.default
          ./nix/nixos/configuration.nix
        ];
      };
      kernel = glass.config.boot.kernelPackages.kernel;
      initramfs = kernel.initramfs;
      mkBootImg = pkgs.callPackage ./nix/bootimg { };

      cmdline =
        extra:
        builtins.concatStringsSep " " (
          glass.config.boot.kernelParams ++ [ "rdinit=/init" "loglevel=7" ] ++ extra
        );
    in
    {
      # Hardware support for any NixOS system on the Glass: kernel, device
      # tree, drivers, firmware links, display/GPU/audio/power services.
      nixosModules.default = ./nix/hardware;
      # How NixOS boots and lives on the Glass (stage 1 in boot.img, the
      # system under /data/nixos); everything else is the system's own choice.
      nixosModules.base = ./nix/base;
      # Pieces of the standalone image, for systems that want them too.
      nixosModules.usbGadget = ./nix/nixos/usb-gadget.nix;
      nixosModules.wifiClient = ./nix/nixos/network.nix;
      nixosModules.showcase = ./nix/nixos/showcase.nix;

      nixosConfigurations.glass = glass;

      packages.${system} = {
        inherit kernel initramfs;
        kernel-config = kernel.configfile;
        system = glass.config.system.build.toplevel;
        showcase = glass.pkgs.callPackage ./nix/showcase { };
        sgx-driver = glass.config.boot.kernelPackages.callPackage ./nix/sgx-driver { };
        mesa-sgx = glass.pkgs.callPackage ./nix/sgx-userspace/mesa.nix { };
        sgx-ddk-um = glass.pkgs.callPackage ./nix/sgx-userspace/ddk-um.nix {
          inherit (self.packages.${system}) mesa-sgx;
        };

        # Boots whatever /data/nixos/system points at; falls back to the rescue shell.
        bootimg = mkBootImg {
          name = "glass-boot";
          inherit kernel;
          cmdline = cmdline [ ];
        };

        # Always the USB rescue shell; the first boot test.
        rescue-bootimg = mkBootImg {
          name = "glass-rescue-boot";
          inherit kernel;
          cmdline = cmdline [ "glass.rescue" ];
        };

        default = self.packages.${system}.rescue-bootimg;
      };

      devShells.${system}.default = pkgs.mkShell {
        packages = with pkgs; [
          android-tools
          dtc
          python3
        ];
      };
    };
}
