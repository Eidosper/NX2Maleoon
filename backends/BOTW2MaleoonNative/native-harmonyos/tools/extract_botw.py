#!/usr/bin/env python3
"""Extract a BOTW base container + 1.9.0 update container into exefs/ + merged romfs/.

    python extract_botw.py --base <base .xci/.nsp> --update <1.9.0 update .nsp> --keys <prod.keys folder> --out <dir>
                          [--hactool <hactool.exe>]

Base game: Program NCA ExeFS and its IVFC RomFS image are decrypted and verified in pure Python (vendored
nx2h.vendor.switchfs readers, cryptography only), then the RomFS image is unpacked file by file.
Update: ExeFS replaces the base's; a full IVFC RomFS update is unpacked over the base tree. If the update RomFS is a
BKTR patch NCA, hactool is called with the base RomFS image (--baseromfs) to materialize the merged tree; that path needs
a hactool executable (nx2h.local.json "hactool" or --hactool).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve()
REPO = HERE.parents[4]
if str(REPO) not in sys.path:
    sys.path.insert(0, str(REPO))

from cryptography.hazmat.primitives.ciphers import modes  # noqa: E402

from nx2h.vendor.switchfs.extract_exefs import (  # noqa: E402
    common_tickets, container_entries, decrypt, load_keys, nca_ctr_key, nca_inventory, read_at, record_offset,
    require,
)
from nx2h.vendor.switchfs.extract_romfs import index_romfs  # noqa: E402

BASE_TITLE = "01007EF00011E000"
UPDATE_TITLE = "01007EF00011E800"
MAIN_BUILD_ID = "cd57b23fa4bbad65803d9788c01821ee"
VERSION = "1.9.0"

_LOCKPICK_KEK_SOURCE = re.compile(r'(?:mariko_)?master_kek_source_[0-9a-f]{2}\Z')


def program_nca(records, update: bool):
    meta = [r for r, _ in records if r["content_type"] == 1]
    allowed = (BASE_TITLE, UPDATE_TITLE) if update else (BASE_TITLE,)
    require(all(r["title_id"] in allowed for r in meta), "container belongs to another title")
    programs = [(r, h) for r, h in records if r["content_type"] == 0 and r["title_id"] in allowed]
    require(len(programs) == 1, "expected one Program NCA (combined update packages are unsupported)")
    return programs[0]


def extract_exefs(f, record, hdr, keys, tickets, out_dir: Path):
    ctr_key = nca_ctr_key(hdr, keys, tickets)
    for i in range(4):
        start, end = struct.unpack_from("<II", hdr, 0x240 + 16 * i)
        if not start:
            continue
        fs = hdr[0x400 + 512 * i:0x600 + 512 * i]
        require(hashlib.sha256(fs).digest() == hdr[0x280 + 32 * i:0x2A0 + 32 * i], "FS header hash mismatch")
        if fs[2:4] != b"\x01\x02":
            continue
        require(fs[4] == 3, "Only AES-CTR ExeFS is supported")
        blocksize, levels = struct.unpack_from("<II", fs, 0x28)
        hashoff, hashsize, pfsoff, pfssize = struct.unpack_from("<QQQQ", fs, 0x30)
        secstart, secsize = start * 512, (end - start) * 512
        require(levels == 2 and blocksize > 0 and pfssize <= 512 * 1024 * 1024, "Unsupported ExeFS hash layout")

        def section_read(relative, size):
            require(relative >= 0 and relative + size <= secsize, "Section read out of bounds")
            absolute = secstart + relative
            aligned = absolute & ~15
            iv = fs[0x140:0x148][::-1] + (aligned // 16).to_bytes(8, "big")
            data = read_at(f, record_offset(record) + aligned, size + absolute - aligned)
            return decrypt(ctr_key, modes.CTR(iv), data)[absolute - aligned:]

        hashes = section_read(hashoff, hashsize)
        require(hashlib.sha256(hashes).digest() == fs[8:40], "ExeFS hash-table mismatch")
        pfs = section_read(pfsoff, pfssize)
        for index, pos in enumerate(range(0, pfssize, blocksize)):
            expected = hashes[index * 32:(index + 1) * 32]
            require(hashlib.sha256(pfs[pos:pos + blocksize]).digest() == expected,
                    f"ExeFS block hash mismatch: {index}")
        files = [(name, pfs[off:off + size]) for name, off, size in
                 partition_entries(io.BytesIO(pfs), 0, len(pfs))]
        require(any(name == "main.npdm" for name, _ in files), "PFS0 is not ExeFS")
        out_dir.mkdir(parents=True, exist_ok=True)
        for name, data in files:
            (out_dir / name).write_bytes(data)
        return i
    raise ValueError("No ExeFS section found")


def partition_entries(f, offset, bound):
    """Tiny local copy so this script does not depend on an import that may change."""
    hdr = read_at(f, offset, 16)
    require(hdr[:4] == b"PFS0", "Expected PFS0")
    count, strings_size = struct.unpack_from("<II", hdr, 4)
    size = 16 + count * 24 + strings_size
    raw = read_at(f, offset, size)
    strings = raw[16 + count * 24:]
    out = []
    for i in range(count):
        off, length, nameoff = struct.unpack_from("<QQI", raw, 16 + i * 24)
        end = strings.find(b"\0", nameoff)
        name = strings[nameoff:end].decode("utf-8")
        out.append((name, size + off, length))
    return out


def ivfc_romfs_section(hdr):
    for i in range(4):
        start, end = struct.unpack_from("<II", hdr, 0x240 + i * 16)
        if not start:
            continue
        fs = hdr[0x400 + 512 * i:0x600 + 512 * i]
        if fs[2:5] == bytes([0, 3, 3]):
            return i
    return None


def extract_ivfc_romfs(f, record, hdr, keys, tickets, section: int, image_path: Path, label: str) -> str:
    ctr_key = nca_ctr_key(hdr, keys, tickets)
    start, end = struct.unpack_from("<II", hdr, 0x240 + section * 16)
    fs = hdr[0x400 + 512 * section:0x600 + 512 * section]
    require(hashlib.sha256(fs).digest() == hdr[0x280 + 32 * section:0x2a0 + 32 * section], "FS header hash")
    require(fs[8:12] == b"IVFC" and struct.unpack_from("<III", fs, 12) == (0x20000, 32, 7), "Unsupported IVFC layout")
    levels = [struct.unpack_from("<QQII", fs, 0x18 + j * 24) for j in range(6)]

    def read(relative, size):
        require(0 <= relative <= relative + size <= (end - start) * 512, "Section bounds")
        absolute = start * 512 + relative
        aligned = absolute & ~15
        skip = absolute - aligned
        iv = fs[0x140:0x148][::-1] + (aligned // 16).to_bytes(8, "big")
        return decrypt(ctr_key, modes.CTR(iv), read_at(f, record_offset(record) + aligned, size + skip))[skip:]

    image_path.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    parent = fs[0xc8:0xe8]
    with image_path.open("wb") as image:
        for level, (offset, size, power, reserved) in enumerate(levels):
            require(12 <= power <= 24 and reserved == 0, "IVFC block size")
            block = 1 << power
            require(len(parent) >= (size + block - 1) // block * 32, "IVFC parent size")
            captured = bytearray() if level < 5 else None
            index = 0
            for pos in range(0, size, 8 * 1024 * 1024):
                chunk = read(offset + pos, min(8 * 1024 * 1024, size - pos))
                for j in range(0, len(chunk), block):
                    payload = chunk[j:j + block]
                    require(hashlib.sha256(payload + bytes(block - len(payload))).digest()
                            == parent[index * 32:index * 32 + 32], f"{label} IVFC level {level} block {index} failed")
                    index += 1
                if captured is not None:
                    captured.extend(chunk)
                else:
                    image.write(chunk)
                    digest.update(chunk)
            parent = bytes(captured) if captured is not None else parent
            print(f"{label}: IVFC level {level} ({index} blocks) verified", flush=True)
    return digest.hexdigest()


def unpack_romfs(image_path: Path, out_dir: Path, overlay: bool):
    files = index_romfs(image_path)
    out_dir.mkdir(parents=True, exist_ok=True)
    with image_path.open("rb") as f:
        for n, entry in enumerate(files):
            rel = entry["path"]
            require(not rel.startswith("/") and "\\" not in rel and ".." not in rel.split("/"), f"unsafe path {rel}")
            dst = out_dir / Path(*rel.split("/"))
            dst.parent.mkdir(parents=True, exist_ok=True)
            f.seek(entry["offset"])
            left = entry["size"]
            with dst.open("wb") as g:
                while left:
                    b = f.read(min(left, 8 << 20))
                    require(bool(b), f"truncated romfs at {rel}")
                    g.write(b)
                    left -= len(b)
            if (n + 1) % 2000 == 0:
                print(f"  unpacked {n + 1}/{len(files)} files", flush=True)
    print(f"  unpacked {len(files)} files into {out_dir}", flush=True)
    return len(files)


def _clean_keys(source: Path, target: Path):
    lines = []
    for number, line in enumerate(source.read_text(errors="replace").splitlines(), 1):
        body = line.split("#", 1)[0]
        if "=" not in body:
            continue
        name, value = (part.strip() for part in body.split("=", 1))
        if _LOCKPICK_KEK_SOURCE.fullmatch(name.lower()) is not None and len(value) == 34 and value[-2:].lower() == "00":
            value = value[:32]
        lines.append(f"{name} = {value}")
    target.write_text("\n".join(lines) + "\n", encoding="ascii")


def _copy_range(source: Path, offset: int, size: int, target: Path):
    with source.open("rb") as src, target.open("wb") as dst:
        src.seek(offset)
        left = size
        while left:
            b = src.read(min(left, 8 << 20))
            require(bool(b), "truncated NCA")
            dst.write(b)
            left -= len(b)


def _titlekey(hdr, keys, tickets):
    rights = hdr[0x230:0x240]
    if rights == bytes(16):
        return None
    require(rights in tickets, "missing common ticket for BKTR update NCA")
    gen = max(max(hdr[0x206], hdr[0x220]) - 1, 0)
    keyname = f"titlekek_{gen:02x}"
    require(keyname in keys, f"missing {keyname} in prod.keys")
    titlekey = decrypt(keys[keyname], modes.ECB(), tickets[rights])
    return titlekey.hex()


def extract_bktr_with_hactool(update_file: Path, record, hdr, keys_path: Path, keys, tickets,
                              base_image: Path, hactool: str, out_dir: Path):
    """Use hactool to apply a BKTR patch NCA over the decrypted base RomFS image."""
    require(hactool and Path(hactool).is_file(), "BKTR 更新需要 hactool.exe（nx2h.local.json 的 hactool 或 --hactool）")
    with tempfile.TemporaryDirectory(prefix="botw-bktr-", dir=str(out_dir.parent)) as tmp:
        tmp = Path(tmp)
        nca = tmp / "update.nca"
        _copy_range(update_file, record_offset(record), record["size"], nca)
        keyfile = tmp / "hactool.keys"
        _clean_keys(keys_path, keyfile)
        cmd = [hactool, "-x", "-y", "--disablekeywarns", "--suppresskeys", "-t", "nca", "-k", str(keyfile),
               f"--baseromfs={base_image}", f"--romfsdir={out_dir}", str(nca)]
        tk = _titlekey(hdr, keys, tickets)
        if tk:
            cmd.append(f"--titlekey={tk}")
        log = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        text = log.stdout + log.stderr
        bad = [l for l in text.splitlines()
               if re.search(r"\(FAIL\)|\(INVALID\)|Failed to|Error:", l)
               and not re.search(r"(Fixed-Key Signature|NPDM Signature) \(FAIL\)", l)]
        if log.returncode or bad:
            raise RuntimeError("hactool BKTR 合并失败：" + (bad[0] if bad else f"退出码 {log.returncode}"))


def verify_extracted(out_dir: Path):
    exefs = out_dir / "exefs"
    head = (exefs / "main").read_bytes()[:0x60]
    require(head[:4] == b"NSO0", "exefs/main is not an NSO0")
    bid = head[0x40:0x60].hex()[:32]
    require(bid == MAIN_BUILD_ID, f"exefs/main build id is {bid}, expected 1.9.0 {MAIN_BUILD_ID}")
    ver = (out_dir / "romfs" / "System" / "Version.txt").read_text(encoding="utf-8", errors="replace").strip()
    require(ver == VERSION, f"merged romfs System/Version.txt is {ver!r}, expected {VERSION}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base", type=Path, required=True)
    ap.add_argument("--update", type=Path, required=True)
    ap.add_argument("--keys", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--hactool", default="")
    a = ap.parse_args()
    keys_path = a.keys
    if keys_path.is_dir():
        keys_path = keys_path / "prod.keys"
    require(keys_path.is_file(), f"prod.keys not found: {keys_path}")
    keys = load_keys(keys_path)
    out = a.out.resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.parent / ".extract-tmp"
    if tmp.exists():
        shutil.rmtree(tmp)
    tmp.mkdir(parents=True)
    try:
        # ---- base
        print(f"base: {a.base.name}", flush=True)
        with a.base.open("rb") as f:
            kind, entries = container_entries(f, a.base.stat().st_size)
            tickets = common_tickets(f, entries)
            record, hdr = program_nca(nca_inventory(f, entries, keys), update=False)
            extract_exefs(f, record, hdr, keys, tickets, tmp / "exefs")
            sec = ivfc_romfs_section(hdr)
            require(sec is not None, "base Program NCA has no IVFC RomFS section")
            base_image = tmp / "base-romfs.bin"
            print("base: extracting + verifying RomFS", flush=True)
            extract_ivfc_romfs(f, record, hdr, keys, tickets, sec, base_image, "base")
            unpack_romfs(base_image, tmp / "romfs", overlay=False)
        # ---- update
        print(f"update: {a.update.name}", flush=True)
        with a.update.open("rb") as f:
            kind, entries = container_entries(f, a.update.stat().st_size)
            tickets = common_tickets(f, entries)
            record, hdr = program_nca(nca_inventory(f, entries, keys), update=True)
            extract_exefs(f, record, hdr, keys, tickets, tmp / "exefs")
            sec = ivfc_romfs_section(hdr)
            if sec is not None:
                update_image = tmp / "update-romfs.bin"
                print("update: extracting + verifying full RomFS update", flush=True)
                extract_ivfc_romfs(f, record, hdr, keys, tickets, sec, update_image, "update")
                unpack_romfs(update_image, tmp / "romfs", overlay=True)
                update_image.unlink(missing_ok=True)
            else:
                print("update: BKTR patch RomFS, merging over the base image with hactool", flush=True)
                extract_bktr_with_hactool(a.update, record, hdr, keys_path, keys, tickets,
                                          base_image, a.hactool, tmp / "romfs")
        verify_extracted(tmp)
        if out.exists():
            shutil.rmtree(out)
        os.replace(tmp, out)
        print(json.dumps({"status": "pass", "out": str(out)}, ensure_ascii=False), flush=True)
        return 0
    except Exception as e:  # noqa: BLE001
        shutil.rmtree(tmp, ignore_errors=True)
        print(f"extract_botw: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())