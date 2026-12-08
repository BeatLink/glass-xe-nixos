# Mesa for the SGX540: Maemo Leste's fork (24.0.9, branch maemo/excalibur)
# with the gallium "sgx" driver, which hands GL work to the closed DDK's
# libpvr_dri_support.so (./ddk-um.nix). It installs as sgx_dri.so plus the
# aliases omapdrm_dri.so / pvr_dri.so, so the loader picks it for omapdrm.
#
# Minimal on purpose: EGL + GBM + GLES only (KMS clients such as kmscube or a
# Wayland compositor); no X11, no Vulkan, no LLVM.
{
  lib,
  stdenv,
  fetchgit,
  buildPackages,
  meson,
  ninja,
  pkg-config,
  bison,
  flex,
  libdrm,
  zlib,
}:

stdenv.mkDerivation {
  pname = "mesa-sgx";
  version = "24.0.9-leste";

  src = fetchgit {
    url = "https://git.maemo.org/leste-upstream-forks/mesa.git";
    # branch maemo/excalibur
    rev = "72c93be7aa29141dc53168bb5afbc814545ad0fc";
    hash = "sha256-mYBVGKxwhvTPn44zLX4YJcDPlR/KYqMNL7vgNKVPclY=";
  };

  # The DDK blob ships in a separate package that itself links this Mesa's
  # libgbm, so find it through the NixOS driver directory rather than a
  # store path.
  # Lets WebKit (WPE) share GPU frames with the display: exposes the frontend's dma-buf import to EGL
  # (EGL_EXT_image_dma_buf_import and _modifiers) and its fences (EGL_KHR_fence_sync), and makes creating a fence
  # kick SGX's deferred rendering, which glFlush alone does not, so a frame's dma-buf fence signals.
  patches = [ ./sgx-dmabuf-import.patch ];

  postPatch = ''
    substituteInPlace src/gallium/frontends/sgx/sgx_compat.c \
      --replace-fail '"libpvr_dri_support.so"' '"/run/opengl-driver/lib/libpvr_dri_support.so"'

    # Newer glibc declares C11's once_flag and call_once in <stdlib.h>; use
    # those, as upstream Mesa does since 25.x, instead of redefining them.
    substituteInPlace src/c11/threads.h \
      --replace-fail $'typedef pthread_once_t  once_flag;\n#  define ONCE_FLAG_INIT PTHREAD_ONCE_INIT' \
                     $'#ifndef __once_flag_defined\ntypedef pthread_once_t  once_flag;\n#  define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n#endif'
    substituteInPlace src/c11/impl/threads_posix.c \
      --replace-fail $'void\ncall_once(once_flag *flag, void (*func)(void))\n{\n    pthread_once(flag, func);\n}' \
                     $'#ifndef __once_flag_defined\nvoid\ncall_once(once_flag *flag, void (*func)(void))\n{\n    pthread_once(flag, func);\n}\n#endif'
  '';

  depsBuildBuild = [ buildPackages.stdenv.cc ];
  nativeBuildInputs = [
    meson
    ninja
    pkg-config
    bison
    flex
    (buildPackages.python3.withPackages (ps: [
      ps.mako
      ps.pyyaml
      ps.packaging
    ]))
  ];
  buildInputs = [
    libdrm
    zlib
  ];

  mesonFlags = [
    # nixpkgs passes auto_features=enabled; only what is listed here is wanted.
    "-Dauto_features=disabled"
    "-Dplatforms="
    "-Dgallium-drivers=sgx"
    "-Dvulkan-drivers="
    "-Dglx=disabled"
    "-Degl=enabled"
    "-Dgbm=enabled"
    "-Dgles1=enabled"
    "-Dgles2=enabled"
    "-Dopengl=true"
    "-Dshared-glapi=enabled"
    "-Dglvnd=false"
    "-Dllvm=disabled"
    "-Dvalgrind=disabled"
    "-Dlibunwind=disabled"
    "-Dzstd=disabled"
    "-Dexpat=disabled"
    "-Dxmlconfig=disabled"
    "-Dlmsensors=disabled"
    "-Dgallium-va=disabled"
    "-Dgallium-vdpau=disabled"
    "-Dgallium-xa=disabled"
    "-Dgallium-nine=false"
    "-Dgallium-opencl=disabled"
    "-Dvideo-codecs="
    "-Dbuild-tests=false"
    "-Dselinux=false"
    # The dri drivers go to the NixOS driver directory.
    "-Ddri-drivers-path=${placeholder "out"}/lib/dri"
  ];

  meta = {
    description = "Mesa with Maemo Leste's gallium SGX driver (PowerVR SGX via the closed DDK)";
    license = lib.licenses.mit;
    platforms = [ "armv7l-linux" ];
  };
}
