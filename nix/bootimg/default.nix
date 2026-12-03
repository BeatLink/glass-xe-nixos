# Package a kernel (zImage with appended DTB) as boot.img. The stage 1
# initramfs is built into the kernel, so the ramdisk is empty (see nix/kernel).
{ runCommand, python3 }:

{
  name,
  kernel,
  cmdline,
}:

runCommand "${name}.img" { nativeBuildInputs = [ python3 ]; } ''
  python3 ${./mkbootimg.py} \
    --kernel ${kernel}/zImage-dtb \
    --cmdline ${builtins.toJSON cmdline} \
    -o $out
''
