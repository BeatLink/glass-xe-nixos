# Merging the system, cache and userdata partitions

Without Android, the Glass's `system` (1 GiB) and `cache` (768 MiB) partitions hold nothing NixOS
needs. `scripts/repartition.py merge` folds them into `userdata`, so `/data` grows from 12.9 GiB to
14.7 GiB as one filesystem. `scripts/repartition.py restore` puts the stock layout back.

This is optional. The same space is usable without touching the partition table: the README's
[Running without Android](../README.md#running-without-android) section reformats the two partitions as
`/srv` and swap. Only merge if you want one filesystem and accept the risk below.

## What it changes

The stock XE-C partition table (GPT on the eMMC):

| # | Name | Sectors | Size |
|---|---|---|---|
| 1-5 | xloader, bootloader, fpga, bootconfig, misc | 256-3071 | 1.4 MiB |
| 6 | recovery | 3072-19455 | 8 MiB |
| 7 | boot | 19456-35839 | 8 MiB |
| 8 | system | 35840-2132991 | 1 GiB |
| 9 | cache | 2132992-3705855 | 768 MiB |
| 10 | userdata | 3705856-end | 12.9 GiB |

`merge` empties entries 8 and 9 and moves the start of entry 10 to sector 35840. Nothing else in the
table changes: the protective MBR, the header (including its pointer to a backup table, which the stock
layout does not actually have), entries 1-7 and the partition GUIDs stay byte for byte as they were, and
userdata keeps its number, so `/dev/mmcblk0p10` and stage 1 work unchanged. The two checksums are
recomputed. No partitioning tool is used: `sgdisk` and `fdisk` would "repair" the missing backup table
and rewrite more than this.

`restore` does the reverse: entries 8 and 9 come back as `system` and `cache` at their stock offsets
(new random partition GUIDs, or the original ones with `--stock-table`), and userdata starts at
sector 3705856 again. `system` and `cache` come back empty.

## Requirements

- NixOS from this repository installed and booting, with Android already removed
  (README, [Running without Android](../README.md#running-without-android)). Anything left in the
  system or cache partitions is lost; `/data` is kept.
- The Glass on USB, reachable over ssh as `root@172.16.42.1` (set `GLASS_SSH_KEY` if your key is not the
  default identity), and `fastboot` on the host.
- About as much free disk on the host as `/data` uses (`df -h /data` on the Glass), for the backup.
- A charged battery: the run takes 10-15 minutes and must not lose power while the table is rewritten.

## Use

```sh
scripts/repartition.py check                 # read-only: prints the layout ("stock" or "merged")
scripts/repartition.py check --rescue-test   # also RAM-boots the rescue image and runs the tools; writes nothing
scripts/repartition.py merge                 # stock -> merged
scripts/repartition.py restore --stock-table repartition-backup-<date>/table-before.bin   # merged -> stock
```

`merge` and `restore` do the same steps:

1. Read the partition table over ssh and refuse to continue unless it is exactly the expected layout.
2. Save the table (`table-before.bin`) and a tar of all of `/data` (`data.tar`) in a new
   `repartition-backup-<date>/` directory on the host. Keep this directory.
3. Ask you to type `rewrite`.
4. Reboot to fastboot and RAM-boot the rescue image (`fastboot boot`; nothing is flashed). Copy
   `mke2fs`, `blockdev` and GNU tar from the NixOS store into the rescue shell's RAM.
5. Check that the table on the eMMC is still the one from step 1, write the new one, read it back and
   compare, and have the kernel re-read it.
6. Create a new ext4 filesystem (label `glass-data`) on userdata, restore `data.tar` into it, then
   compare every file against the archive (contents, owners, modes, attributes). Any difference stops
   the run with the Glass left in the rescue shell.
7. Reboot into NixOS.

## Risk

The partition table is read by the bootloader, and this Glass has no serial console. The ways it can go
wrong, and what each leaves you with:

- **The bootloader rejects the new table.** It needs it to find `boot` and `recovery`, so no image would
  boot. The merge only changes entries after the boot chain and keeps the header as the bootloader
  wrote it, and on the Glass it was tested on, the bootloader booted the merged layout and `fastboot
  flash boot` / `recovery` still worked. Fastboot itself and `fastboot boot` do not depend on the table,
  so the recovery path below stays open. A Glass whose bootloader differs from stock XE24 has not been
  tested.
- **Power loss or a crash during step 5.** The table is 17 KiB written in one `dd`; if it is cut off,
  the checksums will not match. Same recovery path.
- **Failure during steps 6-7** (transfer error, compare mismatch). The new table is in place but
  `/data` is empty or incomplete. Re-run with `--resume`; the backup is on the host.
- **The backup on the host is lost or bad before step 6 finishes.** Then `/data` is gone. Do not
  delete the backup directory until the Glass has booted the new layout.

No bootloader, `boot`, `recovery` or other early partition is written by the script. The OMAP4430 in
the Glass is a high-security part that only boots signed code, so there is no USB ROM recovery for
damage to those; the script stays away from them.

The bootloader has no command to recreate the factory table (`fastboot oem format` does not exist on
the Glass), so keep the original `table-before.bin`.

## If something goes wrong

The rescue path needs fastboot. Get there with `systemctl reboot --reboot-argument=bootloader` from
NixOS, or from power-off: hold the camera button, tap power, and let go of the camera button about 2 s
after the LED lights. A slowly blinking LED with the display off means fastboot; holding the camera
button for about 10 s boots the recovery partition instead.

- **The run stopped partway** (Glass in the rescue shell, or NixOS's stage 1 fell back to it because
  `/data` is empty): `scripts/repartition.py merge --resume repartition-backup-<date>` (or `restore
  --resume ...`). It skips the backup, writes the table only if it is still the old one, and redoes
  steps 6-7.
- **Nothing boots after the table was written:** from fastboot, `fastboot boot` the rescue image
  (`nix build .#rescue-bootimg`), `telnet 172.16.42.1`, and write the saved table back:
  `nc -l -p 9000 > /tmp/t.bin` on the Glass, `nc -N 172.16.42.1 9000 < table-before.bin` on the host,
  then `dd if=/tmp/t.bin of=/dev/mmcblk0 bs=512 count=34 conv=fsync`, `sync` and `reboot -f`. The old
  userdata filesystem was overwritten, so stage 1 falls back to the rescue shell; recreate `/data` on
  the old layout with `scripts/repartition.py restore-data repartition-backup-<date>`.
- **`restore-data DIR`** recreates userdata and restores `DIR/data.tar` while keeping whichever of the
  two saved tables is on the eMMC. It refuses to run if the table matches neither.

In the rescue shell use `reboot -f`; a plain `reboot` does nothing there.
