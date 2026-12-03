# PowerVR SGX DDK 1.17.4948957 user-mode libraries for OMAP4 (ti443x):
# Maemo Leste's sgx-ddk-um. The libraries are closed armhf glibc binaries
# (libsrv_um, libsrv_init, libusc, libglslcompiler, libGLES*_PVR_MESA,
# libpvr_dri_support, libpvr2d, pvrsrvctl); pvrsrvinit and libdbm are built
# from source here. The kernel driver must be the same DDK (../sgx-driver).
#
# pvrsrvinit loads the SGX microkernel and must run once per boot before any
# GL client (see nix/nixos/gpu.nix).
{
  lib,
  stdenv,
  fetchgit,
  autoreconfHook,
  autoPatchelfHook,
  pkg-config,
  libdrm,
  mesa-sgx,
}:

stdenv.mkDerivation {
  pname = "sgx-ddk-um-ti443x";
  version = "1.17.4948957";

  src = fetchgit {
    url = "https://git.maemo.org/leste/sgx-ddk-um.git";
    rev = "6fb7fa24d8aa3d7d97b835b42e464e95bbdf0588";
    hash = "sha256-LIq66qeDZzWjhcQmIaLl+vFk9XN7lwsN3wNAbbKZ7rA=";
  };

  # libdbm declares callbacks as `void (*free)()`, which C23 (GCC 15's
  # default) reads as taking no arguments.
  env.NIX_CFLAGS_COMPILE = "-std=gnu17";

  nativeBuildInputs = [
    autoreconfHook
    autoPatchelfHook
    pkg-config
  ];
  buildInputs = [
    libdrm
    mesa-sgx
    stdenv.cc.cc.lib # libstdc++ for libPVRScopeServices
  ];

  postInstall = ''
    cp -a ti443x/usr/lib/. $out/lib/
    cp -a ti443x/usr/bin/. $out/bin/
  '';

  # pvrsrvinit and the blobs dlopen each other by bare soname
  # (libsrv_init.so.1, and libsrv_um's PVRSRVLoadLibrary for
  # libGLESv2_PVR_MESA.so, ...), which glibc resolves through the calling
  # object's RUNPATH; fixup's --shrink-rpath would drop $out/lib from objects
  # that do not link it directly.
  appendRunpaths = [ "${placeholder "out"}/lib" ];
  dontPatchELF = true;

  meta = {
    description = "PowerVR SGX540 user-mode driver for OMAP4 (closed DDK 1.17 from Maemo Leste)";
    license = lib.licenses.unfreeRedistributable;
    platforms = [ "armv7l-linux" ];
  };
}
