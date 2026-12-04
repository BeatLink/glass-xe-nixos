# Audio: the TWL6040 sound card ("Glass"). Playback goes to the earpiece
# output, which drives the bone-conduction speaker; capture is DMIC1.
{ pkgs, ... }:

let
  # The stock alsa-utils bundles the ALSA plugins and PipeWire, which pull
  # ffmpeg, GTK and gstreamer into the cross build, and its fftw (for alsabat)
  # cross-builds a Fortran compiler; the card's hw: devices need none of it.
  alsa-utils = pkgs.alsa-utils.override {
    withPipewireLib = false;
    alsa-plugins = pkgs.runCommand "alsa-plugins-none" { } "mkdir -p $out/lib/alsa-lib";
    fftwFloat = pkgs.fftwFloat.overrideAttrs (old: {
      nativeBuildInputs = [ ];
      configureFlags = old.configureFlags ++ [ "--disable-fortran" ];
    });
  };
in
{
  environment.systemPackages = [ alsa-utils ];

  # Stock routing: the left headset DAC feeds the earpiece amplifier, which
  # drives the bone-conduction speaker. 12 of 15 leaves headroom. The card
  # only takes S32_LE at 88.2/96 kHz (McPDM), so play through plughw:0,0.
  systemd.services.glass-audio-defaults = {
    description = "Route Glass audio to the bone-conduction speaker";
    wantedBy = [ "sound.target" ];
    after = [ "sound.target" ];
    unitConfig.ConditionPathExists = "/proc/asound/Glass";
    serviceConfig = {
      Type = "oneshot";
      ExecStart = [
        "${alsa-utils}/bin/amixer -q -c Glass sset 'Headset Left Playback' 'HS DAC'"
        "${alsa-utils}/bin/amixer -q -c Glass sset Earphone 12 on"
      ];
    };
  };
}
