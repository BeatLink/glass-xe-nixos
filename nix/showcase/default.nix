# glass-showcase: a card-based tour of the Glass hardware (LVGL on /dev/fb0).
{
  lib,
  stdenv,
  fetchFromGitHub,
  montserrat,
}:

let
  lvgl = fetchFromGitHub {
    owner = "lvgl";
    repo = "lvgl";
    rev = "v9.2.2";
    hash = "sha256-a/UWO12xuNNJSVYHUxkav/raVNotCBX3cTjvBTEH87U=";
  };
in
stdenv.mkDerivation {
  pname = "glass-showcase";
  version = "0.1";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./main.c
      ./lv_conf.h
      ./Makefile
      ./font.S
    ];
  };

  postUnpack = ''
    cp -r ${lvgl} $sourceRoot/lvgl
    chmod -R u+w $sourceRoot/lvgl
  '';

  makeFlags = [
    "CC=${stdenv.cc.targetPrefix}cc"
    "PREFIX=$(out)"
    # Text font, linked into the binary (font.S).
    "FONT=${montserrat}/share/fonts/ttf/Montserrat-Medium.ttf"
  ];
  enableParallelBuilding = true;

  meta = {
    description = "Card-based tour and test of the Google Glass hardware";
    license = lib.licenses.mit;
    platforms = lib.platforms.linux;
    mainProgram = "glass-showcase";
  };
}
