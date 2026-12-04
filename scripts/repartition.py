#!/usr/bin/env python3
"""Merge or restore the Glass eMMC data partitions. Read docs/repartition.md first.

  scripts/repartition.py check [--rescue-test]   read-only: show the layout
  scripts/repartition.py merge                   system + cache + userdata -> one userdata
  scripts/repartition.py restore                 back to stock system / cache / userdata
  scripts/repartition.py restore-data DIR        recreate /data from DIR, keep the current table

merge and restore back up /data to the host, RAM-boot the rescue image, rewrite
only partition table entries 8-10, recreate userdata as ext4, restore /data and
compare it against the backup, then reboot into NixOS.

Environment: GLASS_SSH_KEY (ssh identity), GLASS_HOST (default 172.16.42.1).
"""

import argparse
import hashlib
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
HOST = os.environ.get("GLASS_HOST", "172.16.42.1")
KEY = os.environ.get("GLASS_SSH_KEY")
SECTOR = 512
TABLE_SECTORS = 34  # protective MBR, GPT header, 128 entries of 128 bytes
ENTRY_SIZE = 128
BASIC_DATA = uuid.UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7")

# Stock XE-C layout: (name, first LBA, last LBA). userdata runs to the last
# sector of the eMMC; the stock table has no backup GPT.
STOCK = [
    ("xloader", 256, 511),
    ("bootloader", 512, 1023),
    ("fpga", 1024, 2047),
    ("bootconfig", 2048, 2559),
    ("misc", 2560, 3071),
    ("recovery", 3072, 19455),
    ("boot", 19456, 35839),
    ("system", 35840, 2132991),
    ("cache", 2132992, 3705855),
    ("userdata", 3705856, None),
]
MERGED_START = 35840


# --- partition table ---------------------------------------------------------


class Table:
    def __init__(self, raw: bytes):
        if len(raw) != TABLE_SECTORS * SECTOR:
            raise ValueError("partition table dump has the wrong size")
        self.raw = bytearray(raw)
        h = self.raw[SECTOR : 2 * SECTOR]
        if h[:8] != b"EFI PART":
            raise ValueError("no GPT header at LBA 1")
        self.header_size = struct.unpack_from("<I", h, 12)[0]
        self.last_lba = struct.unpack_from("<Q", h, 48)[0]
        entries_lba, self.count, esize = struct.unpack_from("<QII", h, 72)
        if entries_lba != 2 or esize != ENTRY_SIZE or self.count != 128:
            raise ValueError("unexpected GPT entry array")
        if not self.crcs_ok():
            raise ValueError("GPT CRCs do not match")

    def _entries(self) -> bytes:
        return bytes(self.raw[2 * SECTOR : 2 * SECTOR + self.count * ENTRY_SIZE])

    def _header_crc(self) -> int:
        h = bytearray(self.raw[SECTOR : SECTOR + self.header_size])
        h[16:20] = b"\0\0\0\0"
        return zlib.crc32(bytes(h))

    def crcs_ok(self) -> bool:
        h = self.raw[SECTOR : 2 * SECTOR]
        return (
            struct.unpack_from("<I", h, 88)[0] == zlib.crc32(self._entries())
            and struct.unpack_from("<I", h, 16)[0] == self._header_crc()
        )

    def fix_crcs(self):
        struct.pack_into("<I", self.raw, SECTOR + 88, zlib.crc32(self._entries()))
        struct.pack_into("<I", self.raw, SECTOR + 16, self._header_crc())

    def _off(self, number: int) -> int:
        return 2 * SECTOR + (number - 1) * ENTRY_SIZE

    def entry(self, number: int):
        e = self.raw[self._off(number) : self._off(number) + ENTRY_SIZE]
        if e[:16] == b"\0" * 16:
            return None
        first, last = struct.unpack_from("<QQ", e, 32)
        name = e[56:128].decode("utf-16-le").rstrip("\0")
        return name, first, last

    def layout(self):
        return {n: self.entry(n) for n in range(1, 11) if self.entry(n)}

    def state(self) -> str:
        lay = self.layout()
        if any(self.entry(n) for n in range(11, self.count + 1)):
            return "unknown"
        for n, (name, first, last) in enumerate(STOCK[:7], 1):
            if lay.get(n) != (name, first, last):
                return "unknown"
        end = (None, None, self.last_lba)
        if lay.get(10, end)[2] != self.last_lba:
            return "unknown"
        stock_tail = all(
            lay.get(n) == (name, first, last if last else self.last_lba)
            for n, (name, first, last) in enumerate(STOCK[7:], 8)
        )
        if stock_tail:
            return "stock"
        if 8 not in lay and 9 not in lay and lay.get(10) == ("userdata", MERGED_START, self.last_lba):
            return "merged"
        return "unknown"

    def merged(self) -> "Table":
        t = Table(bytes(self.raw))
        for n in (8, 9):
            t.raw[t._off(n) : t._off(n) + ENTRY_SIZE] = b"\0" * ENTRY_SIZE
        struct.pack_into("<Q", t.raw, t._off(10) + 32, MERGED_START)
        t.fix_crcs()
        return t

    def stock(self) -> "Table":
        t = Table(bytes(self.raw))
        for n in (8, 9):
            name, first, last = STOCK[n - 1]
            e = bytearray(ENTRY_SIZE)
            e[0:16] = BASIC_DATA.bytes_le
            e[16:32] = uuid.uuid4().bytes_le
            struct.pack_into("<QQ", e, 32, first, last)
            e[56 : 56 + 2 * len(name)] = name.encode("utf-16-le")
            t.raw[t._off(n) : t._off(n) + ENTRY_SIZE] = e
        struct.pack_into("<Q", t.raw, t._off(10) + 32, STOCK[9][1])
        t.fix_crcs()
        return t

    def describe(self) -> str:
        lines = []
        for n, (name, first, last) in sorted(self.layout().items()):
            lines.append(f"  p{n:<3}{name:<12}{first:>10} {last:>10} {(last - first + 1) / 2048:>10.1f} MiB")
        return "\n".join(lines)


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# --- host helpers --------------------------------------------------------------


def log(msg: str):
    print(f"[repartition] {msg}", flush=True)


def die(msg: str):
    print(f"[repartition] ERROR: {msg}", file=sys.stderr, flush=True)
    sys.exit(1)


def sh(*cmd, **kw) -> str:
    return subprocess.run(cmd, check=True, text=True, stdout=subprocess.PIPE, **kw).stdout


def ssh_cmd(remote: str):
    cmd = ["ssh", "-o", "ConnectTimeout=5", "-o", "BatchMode=yes"]
    if KEY:
        cmd += ["-i", KEY]
    return cmd + [f"root@{HOST}", remote]


def ssh(remote: str, **kw) -> bytes:
    return subprocess.run(ssh_cmd(remote), check=True, stdout=subprocess.PIPE, **kw).stdout


def wait_for(what: str, probe, timeout: int) -> bool:
    end = time.time() + timeout
    while time.time() < end:
        if probe():
            return True
        time.sleep(2)
    log(f"timed out waiting for {what}")
    return False


def ssh_up() -> bool:
    return subprocess.run(ssh_cmd("true"), capture_output=True).returncode == 0


def fastboot_up() -> bool:
    r = subprocess.run(["fastboot", "devices"], capture_output=True, text=True)
    return bool(r.stdout.strip())


def port_open(port: int) -> bool:
    try:
        socket.create_connection((HOST, port), timeout=2).close()
        return True
    except OSError:
        return False


def build(attr: str) -> str:
    return sh("nix", "build", f"{HERE}#{attr}", "--no-link", "--print-out-paths").strip()


def tools_tar(path: Path) -> dict:
    """mke2fs, blockdev and GNU tar with their closures, from the system's store."""
    closure = sh("nix-store", "-qR", build("system")).split()
    picks = {
        "mke2fs": (r"-e2fsprogs-[^/]*-bin$", "bin/mke2fs"),
        "blockdev": (r"-util-linux-[^/]*-bin$", "bin/blockdev"),
        "tar": (r"-gnutar-[^/]*$", "bin/tar"),
    }
    tools, roots = {}, []
    for name, (pattern, rel) in picks.items():
        hits = [p for p in closure if re.search(pattern, p)]
        if not hits:
            die(f"{name} not found in the system closure")
        roots.append(hits[0])
        tools[name] = f"{hits[0]}/{rel}"
    paths = sh("nix-store", "-qR", *roots).split()
    subprocess.run(["tar", "-cf", str(path), *paths], check=True, stderr=subprocess.DEVNULL)
    return tools


# --- rescue shell (stage 1 telnet on the RAM-booted rescue image) -------------


class Rescue:
    def __init__(self):
        self.sock = socket.create_connection((HOST, 23), timeout=10)
        self.n = 0
        self.run("stty -echo; export PS1=")

    def _read_until(self, pattern: re.Pattern, timeout: float) -> str:
        buf, end = b"", time.time() + timeout
        self.sock.settimeout(1)
        while time.time() < end:
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                break
            buf += re.sub(rb"\xff[\xfb-\xfe].|\xff[\xf0-\xfa]", b"", chunk)
            text = buf.decode("utf-8", "replace").replace("\r", "")
            if pattern.search(text):
                return text
        raise TimeoutError(f"rescue shell did not answer within {timeout:.0f} s")

    def run(self, cmd: str, timeout: float = 60, check: bool = True) -> str:
        self.n += 1
        tag = f"__done{self.n}_"
        self.sock.sendall(f"{cmd}\necho {tag}$?__\n".encode())
        text = self._read_until(re.compile(re.escape(tag) + r"(\d+)__"), timeout)
        m = re.search(re.escape(tag) + r"(\d+)__", text)
        out = text[: m.start()].strip()
        if check and m.group(1) != "0":
            raise RuntimeError(f"rescue command failed ({m.group(1)}): {cmd}\n{out}")
        return out

    def push(self, src: Path, consumer: str, port: int, timeout: float = 1800) -> str:
        """Stream src into `consumer` (a shell pipeline reading stdin) on the Glass."""
        rc = f"/tmp/push{port}.rc"
        # nc must not read the telnet terminal, or it swallows the next commands.
        self.run(f"rm -f {rc}; (nc -l -p {port} </dev/null | {consumer}; echo $? > {rc}) >/dev/null 2>&1 &")
        # busybox nc -l accepts a single connection, so no probing: retry until it listens.
        for _ in range(20):
            try:
                s = socket.create_connection((HOST, port), timeout=30)
                break
            except ConnectionRefusedError:
                time.sleep(0.5)
        else:
            raise RuntimeError("rescue nc listener did not start")
        with s, open(src, "rb") as f:
            s.settimeout(None)
            while chunk := f.read(1 << 20):
                s.sendall(chunk)
            s.shutdown(socket.SHUT_WR)
        end = time.time() + timeout
        while time.time() < end:
            out = self.run(f"cat {rc} 2>/dev/null || true")
            if out.strip().isdigit():
                return out.strip()
            time.sleep(2)
        raise TimeoutError(f"{consumer} did not finish")


def enter_rescue() -> Rescue:
    if port_open(23):
        log("rescue shell already running")
        return Rescue()
    if ssh_up():
        log("rebooting the Glass to fastboot")
        subprocess.run(ssh_cmd("systemctl reboot --reboot-argument=bootloader"), capture_output=True)
    if not wait_for("fastboot", fastboot_up, 90):
        die("Glass not in fastboot: hold the camera button, tap power, let go ~2 s after the LED lights")
    img = build("rescue-bootimg")
    log("RAM-booting the rescue image (nothing is flashed)")
    subprocess.run(["fastboot", "boot", img], check=True)
    if not wait_for("rescue shell", lambda: port_open(23), 120):
        die("rescue shell did not come up")
    time.sleep(2)
    return Rescue()


def leave_rescue(r: Rescue):
    log("rebooting into NixOS")
    try:
        r.sock.sendall(b"sync; reboot -f\n")
    except OSError:
        pass
    if not wait_for("NixOS (ssh)", ssh_up, 240):
        die("NixOS did not come back; see docs/repartition.md, 'If something goes wrong'")


# --- the layout change --------------------------------------------------------


def read_table_ssh() -> Table:
    return Table(ssh(f"dd if=/dev/mmcblk0 bs={SECTOR} count={TABLE_SECTORS} 2>/dev/null"))


def backup_data(dest: Path):
    if not ssh_up():
        die(f"cannot ssh to root@{HOST}; boot NixOS first (set GLASS_SSH_KEY if needed)")
    if ssh("test -e /data/nixos/system && echo ok").strip() != b"ok":
        die("/data/nixos/system missing: this only runs from a working NixOS install")
    log(f"backing up /data to {dest} (about 1 GB per GB used)")
    part = dest.with_suffix(".part")
    with open(part, "wb") as f:
        subprocess.run(
            ssh_cmd("sync; tar --numeric-owner --xattrs --acls -C /data --exclude=./lost+found -cf - ."),
            check=True,
            stdout=f,
        )
    part.rename(dest)
    n = sum(1 for _ in sh("tar", "-tf", str(dest)).splitlines())
    log(f"backup has {n} entries")


def change_layout(target: Table | None, before: Table, backup: Path, work: Path, assume_yes: bool, keep=()):
    """Write target over before (or, with target None, keep whichever table in
    `keep` is on the eMMC), then recreate userdata and restore data.tar."""
    data_tar = backup / "data.tar"
    if target is None:
        assume_yes = True
    if not assume_yes:
        print(
            "\nThis rewrites the eMMC partition table and recreates /data. The bootloader,\n"
            "boot and recovery partitions are not touched. Read docs/repartition.md first.\n"
            f"Backup: {backup}\n\nNew layout:\n{target.describe()}\n"
        )
        if input("Type 'rewrite' to continue: ").strip() != "rewrite":
            die("aborted, nothing changed")

    log("collecting mke2fs, blockdev and tar for the rescue shell")
    tools = tools_tar(work / "tools.tar")
    r = enter_rescue()
    r.run("mkdir -p /tmp && cd /")
    rc = r.push(work / "tools.tar", "tar -x -C /", 9100)
    if rc != "0":
        die(f"unpacking tools in the rescue shell failed ({rc})")
    r.run(f"{tools['mke2fs']} -V 2>&1 | head -1; {tools['tar']} --version | head -1")
    r.run("umount /data 2>/dev/null || true", check=False)

    on_disk = r.run(f"dd if=/dev/mmcblk0 bs={SECTOR} count={TABLE_SECTORS} 2>/dev/null | sha256sum").split()[0]
    if target is None:
        target = next((t for t in keep if sha(t.raw) == on_disk), None)
        if target is None:
            die("partition table on the eMMC matches neither saved table; nothing written")
        log(f"keeping the {target.state()} partition table on the eMMC")
    elif on_disk == sha(target.raw):
        log("partition table already rewritten (resumed run)")
    elif on_disk == sha(before.raw):
        (work / "table.bin").write_bytes(target.raw)
        if r.push(work / "table.bin", "cat > /tmp/table.bin", 9101) != "0":
            die("sending the partition table failed")
        if r.run("sha256sum /tmp/table.bin").split()[0] != sha(target.raw):
            die("partition table corrupted in transfer; nothing written")
        log("writing the partition table")
        r.run(f"dd if=/tmp/table.bin of=/dev/mmcblk0 bs={SECTOR} count={TABLE_SECTORS} conv=fsync && sync")
        back = r.run(f"dd if=/dev/mmcblk0 bs={SECTOR} count={TABLE_SECTORS} 2>/dev/null | sha256sum").split()[0]
        if back != sha(target.raw):
            die("read-back of the partition table differs; see docs/repartition.md")
    else:
        die("partition table on the eMMC is neither the expected old nor new one; nothing written")

    r.run(f"{tools['blockdev']} --rereadpt /dev/mmcblk0")
    sectors = int(r.run("cat /sys/class/block/mmcblk0p10/size"))
    name, first, last = target.entry(10)
    if sectors != last - first + 1:
        die(f"kernel sees userdata as {sectors} sectors, expected {last - first + 1}")

    log("creating ext4 on userdata")
    r.run(f"{tools['mke2fs']} -q -F -t ext4 -L glass-data /dev/mmcblk0p10", timeout=600)
    r.run("mkdir -p /data && mount -t ext4 -o noatime /dev/mmcblk0p10 /data")

    log("restoring /data from the backup")
    tar = tools["tar"]
    rc = r.push(data_tar, f"{tar} -x --numeric-owner --xattrs --acls -C /data 2>/tmp/extract.log", 9102)
    warnings = r.run("cat /tmp/extract.log", check=False)
    if warnings:
        log(f"tar warnings during restore (rc {rc}):\n{warnings}")
    log("comparing /data against the backup")
    r.push(data_tar, f"{tar} -d --numeric-owner --xattrs --acls -C /data >/tmp/diff.log 2>&1", 9103)
    diff = r.run("cat /tmp/diff.log", check=False)
    if diff:
        die(f"/data differs from the backup; Glass left in the rescue shell:\n{diff[:4000]}")
    r.run("sync; umount /data")
    leave_rescue(r)
    log("done:\n" + ssh("lsblk -o NAME,SIZE,PARTLABEL /dev/mmcblk0; df -h /data").decode())


# --- commands -----------------------------------------------------------------


def cmd_check(args):
    t = read_table_ssh()
    print(f"layout: {t.state()}\n{t.describe()}")
    if args.rescue_test:
        work = Path(tempfile.mkdtemp(prefix="repartition-"))
        tools = tools_tar(work / "repartition-tools.tar")
        r = enter_rescue()
        if r.push(work / "repartition-tools.tar", "tar -x -C /", 9100) != "0":
            die("unpacking tools failed")
        print(r.run(f"{tools['mke2fs']} -V 2>&1 | head -1; {tools['blockdev']} --version; {tools['tar']} --version | head -1"))
        print(r.run(f"dd if=/dev/mmcblk0 bs={SECTOR} count={TABLE_SECTORS} 2>/dev/null | sha256sum"))
        leave_rescue(r)
        log("rescue path works; nothing was written")


def prepare(args, want_from: str) -> tuple[Table, Path, Table | None]:
    backup = Path(args.backup_dir or f"repartition-backup-{time.strftime('%Y%m%d-%H%M%S')}")
    if args.resume:
        backup = Path(args.resume)
        before = Table((backup / "table-before.bin").read_bytes())
        after = Table((backup / "table-after.bin").read_bytes())
        if not (backup / "data.tar").exists():
            die(f"{backup}/data.tar missing; cannot resume")
        return before, backup, after
    before = read_table_ssh()
    if before.state() != want_from:
        die(f"partition layout is '{before.state()}', expected '{want_from}':\n{before.describe()}")
    backup.mkdir(parents=True, exist_ok=False)
    (backup / "table-before.bin").write_bytes(before.raw)
    backup_data(backup / "data.tar")
    return before, backup, None


def cmd_merge(args):
    before, backup, after = prepare(args, "stock")
    target = after or before.merged()
    (backup / "table-after.bin").write_bytes(target.raw)
    change_layout(target, before, backup, backup, args.yes)


def same_head(a: Table, b: Table) -> bool:
    """Same MBR, header fields and entries 1-7 (the boot chain)."""
    lo, hi = 2 * SECTOR, 2 * SECTOR + 7 * ENTRY_SIZE
    return a.raw[lo:hi] == b.raw[lo:hi] and a.last_lba == b.last_lba and a.raw[:SECTOR] == b.raw[:SECTOR]


def cmd_restore(args):
    before, backup, after = prepare(args, "merged")
    target = after or before.stock()
    if args.stock_table and not after:
        saved = Table(Path(args.stock_table).read_bytes())
        if saved.state() != "stock" or not same_head(saved, before):
            die("--stock-table is not a stock table of this Glass")
        target = saved
    (backup / "table-after.bin").write_bytes(target.raw)
    change_layout(target, before, backup, backup, args.yes)


def cmd_restore_data(args):
    backup = Path(args.dir)
    tables = [Table((backup / f).read_bytes()) for f in ("table-before.bin", "table-after.bin") if (backup / f).exists()]
    if not (backup / "data.tar").exists() or not tables:
        die(f"{backup} has no data.tar or saved tables")
    change_layout(None, tables[0], backup, backup, True, keep=tables)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check", help="show the partition layout (read-only)")
    c.add_argument("--rescue-test", action="store_true", help="also RAM-boot the rescue image and run the tools")
    for name, fn in (("merge", cmd_merge), ("restore", cmd_restore)):
        s = sub.add_parser(name)
        s.add_argument("--backup-dir", help="where data.tar and the tables go (default: new dir here)")
        s.add_argument("--resume", metavar="DIR", help="continue an interrupted run from its backup dir")
        s.add_argument("--yes", action="store_true", help="do not ask for confirmation")
        if name == "restore":
            s.add_argument("--stock-table", help="saved stock table (table-before.bin of the merge run)")
        s.set_defaults(fn=fn)
    c.set_defaults(fn=cmd_check)
    d = sub.add_parser("restore-data", help="keep the table on the eMMC, recreate /data from a backup dir")
    d.add_argument("dir")
    d.set_defaults(fn=cmd_restore_data)
    args = p.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
