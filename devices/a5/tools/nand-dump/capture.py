#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Stream both PPN row views from a read-only RAM kernel to the host."""
import argparse
from collections import Counter
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid

RAW_PAGE = 16448
SEGMENT = 256
PROFILES = {(1064, 256, 128), (2088, 128, 64)}
CHECK_READ_ONLY = """
set -eu
case "$(uname -r)" in *-nand-ro*) ;; *) exit 1;; esac
test "$(cat /sys/module/apple_ppn/parameters/allow_write)" = N
test "$(cat /sys/module/apple_ftl/parameters/enable_write)" = N
for name in ftl0 ftl0p0 ftl0p1; do
    test "$(cat /sys/class/block/$name/ro)" = 1
done
test -c /dev/ppndump && test -c /dev/ppndump_st
"""


def file_digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def capture_segment(ssh, path, bank, first, count, pages, slc, boot_id, expected=None):
    bus, cau = bank % 2, bank // 2
    command = CHECK_READ_ONLY + f"""
test "$(cat /proc/sys/kernel/random/boot_id)" = '{boot_id}'
timeout 900 flock -x /run/ppndump.lock sh -ec '
echo "{bus} {cau} {first} {count} {int(slc)}" > /dev/ppndump
cat /dev/ppndump
cat /dev/ppndump_st
'
"""
    digest = hashlib.sha256()
    raw_size = count * pages * RAW_PAGE
    status_size = count * pages
    tmp = path.with_suffix(".part")
    status = path.with_suffix(".bin.st")
    status_tmp = status.with_suffix(".part")
    with subprocess.Popen([*ssh, command], stdout=subprocess.PIPE) as process:
        try:
            with tmp.open("wb") if expected is None else open("/dev/null", "wb") as out:
                remaining = raw_size
                while remaining:
                    data = process.stdout.read(min(remaining, 1 << 20))
                    if not data:
                        raise ValueError(f"{path.name}: truncated data at {raw_size - remaining}")
                    digest.update(data)
                    out.write(data)
                    remaining -= len(data)
                if expected is None:
                    out.flush()
                    os.fsync(out.fileno())
            statuses = process.stdout.read(status_size)
            if len(statuses) != status_size or process.stdout.read(1) or process.wait():
                raise ValueError(f"{path.name}: incomplete or oversized capture")
        finally:
            if process.poll() is None:
                process.kill()
    info = {
        "bytes": raw_size,
        "sha256": digest.hexdigest(),
        "status_bytes": status_size,
        "status_sha256": hashlib.sha256(statuses).hexdigest(),
        "status_counts": {f"{key:02x}": value for key, value in sorted(Counter(statuses).items())},
    }
    if expected is not None:
        if info != expected:
            raise ValueError(f"{path.name}: repeat differs: {info}, expected {expected}")
    else:
        status_tmp.write_bytes(statuses)
        tmp.replace(path)
        status_tmp.replace(status)
    return info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--geometry", required=True, nargs=3, type=int,
                        metavar=("BLOCKS", "MLC_PAGES", "SLC_PAGES"))
    parser.add_argument("--verify", action="store_true", help="re-read all segments and compare")
    parser.add_argument("ssh", nargs="+", help="SSH command including options and destination")
    args = parser.parse_args()
    geometry = tuple(args.geometry)
    if geometry not in PROFILES:
        parser.error("unsupported geometry")
    blocks, mlc, slc = geometry
    geometry_check = f"""
cat /proc/sys/kernel/random/boot_id
dmesg | grep -aF 'geometry {blocks} blocks x {mlc} MLC pages (SLC {slc})' | tail -1
"""
    lines = subprocess.check_output([*args.ssh, CHECK_READ_ONLY + geometry_check],
                                    text=True).splitlines()
    if len(lines) != 2:
        raise ValueError("running kernel did not report the selected geometry and boot ID")
    boot_id = str(uuid.UUID(lines[0]))
    root = args.directory
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (root / ".capture.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run(args, boot_id, lines[1])


def run(args, boot_id, probe):
    root = args.directory
    blocks, mlc, slc = args.geometry
    manifest = root / "manifest.json"
    boot_file = root / "boot-id"
    if manifest.exists():
        record = json.loads(manifest.read_text())
        if record["geometry"] != args.geometry:
            raise ValueError("existing capture uses a different geometry")
        if not args.verify and boot_file.read_text().strip() != boot_id:
            raise ValueError("cannot resume acquisition across RAM boots")
    elif args.verify:
        raise ValueError("no capture manifest to verify")
    else:
        record = {"geometry": args.geometry, "segments": {}}
        if boot_file.exists() and boot_file.read_text().strip() != boot_id:
            raise ValueError("capture directory belongs to a different RAM boot")
        boot_file.write_text(boot_id + "\n")
    segments = record["segments"]
    work = []
    for is_slc, pages in ((False, mlc), (True, slc)):
        for bank in range(4):
            for first in range(0, blocks, SEGMENT):
                count = min(SEGMENT, blocks - first)
                path = Path(f"bus{bank % 2}-cau{bank // 2}.b{first}.bin")
                work.append((Path("slc") / path if is_slc else path, bank,
                             first, count, pages, is_slc))
    required = sum(count * pages * (RAW_PAGE + 1)
                   for path, _, _, count, pages, _ in work if str(path) not in segments)
    available = shutil.disk_usage(root).free
    if required > available:
        raise ValueError(f"capture needs {required} bytes, only {available} available")
    print(probe, flush=True)
    for relative, bank, first, count, pages, is_slc in work:
        path = root / relative
        existing = segments.get(str(relative))
        if existing is not None:
            for candidate, size, sha in (
                (path, existing["bytes"], existing["sha256"]),
                (path.with_suffix(".bin.st"), existing["status_bytes"], existing["status_sha256"]),
            ):
                if candidate.stat().st_size != size or file_digest(candidate) != sha:
                    raise ValueError(f"{candidate}: file does not match its manifest")
            if not args.verify:
                continue
        elif args.verify:
            raise ValueError(f"{relative}: missing from manifest")
        print(f"{'Verifying' if args.verify else 'Reading'} {relative} ({count} blocks)", flush=True)
        path.parent.mkdir(mode=0o700, exist_ok=True)
        info = capture_segment(args.ssh, path, bank, first, count, pages, is_slc,
                               boot_id, existing)
        if not args.verify:
            segments[str(relative)] = info
            tmp = manifest.with_suffix(".tmp")
            tmp.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n")
            tmp.replace(manifest)
        print(f"  {info['sha256']} status {info['status_counts']}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
