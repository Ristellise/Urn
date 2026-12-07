#!/usr/bin/env python3
"""
Urn PE & Packer/Protector Probe (MIT License).

Zero-dependency Python 3 utility for inspecting Windows PE32/PE64 binaries
and game directories: architecture, PE timestamp, section entropy, and
static packer/protector/bundler signatures (including Enigma Protector
versions via legacy ENIGMA markers and IEEE ICSG Taggant System headers).
"""

from __future__ import annotations

import argparse
import datetime
import json
import math
import re
import struct
import sys
from pathlib import Path
from typing import Any


TAGGANT_VENDOR_IDS = {
    0x26: "The Enigma Protector",
    0x01: "VMProtect",
    0x02: "Oreans (Themida/WinLicense)",
    0x18: "ASPack / ASProtect",
}

TAGGANT_ENIGMA_RE = re.compile(
    rb"\x01\x00\x00\x00(.)\x00(.)\x00\x00\x00\x00\x00\x26\x00\x00\x00\x01",
    re.DOTALL,
)
CERT_TS_RE = re.compile(rb"(\d{12})Z")


def shannon_entropy(buf: bytes) -> float:
    if not buf:
        return 0.0
    counts = [0] * 256
    for b in buf:
        counts[b] += 1
    n = len(buf)
    ent = 0.0
    for c in counts:
        if c:
            p = c / n
            ent -= p * math.log2(p)
    return ent


def parse_pe(data: bytes) -> dict[str, Any] | None:
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if lfanew + 0x18 > len(data) or data[lfanew : lfanew + 4] != b"PE\x00\x00":
        return None

    machine, num_sec, ts, _, _, opt_sz, chars = struct.unpack_from(
        "<HHIIIHH", data, lfanew + 4
    )
    opt_off = lfanew + 24
    if opt_off + opt_sz > len(data) or opt_sz < 24:
        return None

    magic = struct.unpack_from("<H", data, opt_off)[0]
    is_64 = magic == 0x20B
    arch = "x86_64 (PE32+)" if is_64 else ("x86 (PE32)" if magic == 0x10B else f"unknown(0x{magic:x})")
    linker_maj, linker_min = struct.unpack_from("<BB", data, opt_off + 2)
    ep_rva = struct.unpack_from("<I", data, opt_off + 16)[0]

    dd_off = opt_off + (112 if is_64 else 96)
    num_rvas = struct.unpack_from("<I", data, dd_off - 4)[0] if dd_off <= len(data) else 0
    clr_rva = 0
    if num_rvas > 14 and dd_off + 15 * 8 <= len(data):
        clr_rva = struct.unpack_from("<I", data, dd_off + 14 * 8)[0]

    sec_off = opt_off + opt_sz
    sections: list[dict[str, Any]] = []
    for i in range(num_sec):
        off = sec_off + i * 40
        if off + 40 > len(data):
            break
        raw_name, vsize, vaddr, rsize, roff, _, _, _, _, schars = struct.unpack_from(
            "<8sIIIIIIHHI", data, off
        )
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        blob = data[roff : roff + rsize] if rsize > 0 and roff + rsize <= len(data) else b""
        sections.append(
            {
                "name": name,
                "vaddr": vaddr,
                "vsize": vsize,
                "raw_off": roff,
                "raw_size": rsize,
                "entropy": round(shannon_entropy(blob), 2),
                "exec": bool(schars & 0x20000000),
                "write": bool(schars & 0x80000000),
            }
        )

    ts_str = (
        datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")
        if ts
        else "0"
    )
    return {
        "arch": arch,
        "is_dll": bool(chars & 0x2000),
        "is_clr": clr_rva != 0,
        "timestamp": ts_str,
        "linker": f"{linker_maj}.{linker_min:02d}",
        "entry_rva": f"0x{ep_rva:x}",
        "sections": sections,
    }


def detect_enigma(data: bytes) -> dict[str, Any] | None:
    info: dict[str, Any] = {}

    # Method 1: IEEE ICSG Taggant System header (Enigma Protector 5.00+)
    tagg_pos = data.find(b"TAGG")
    if tagg_pos != -1:
        m = TAGGANT_ENIGMA_RE.search(data, max(0, tagg_pos - 64))
        if m:
            maj = m.group(1)[0]
            minor = m.group(2)[0]
            info["version"] = f"{maj}.{minor:02d}"
            info["method"] = "taggant-v2 (TAGG + vendor 0x26)"

    # Method 2: Legacy ENIGMA<maj><min> header (< 5.00)
    if "version" not in info:
        idx = data.find(b"ENIGMA")
        while idx != -1 and idx + 8 <= len(data):
            maj, minor = data[idx + 6], data[idx + 7]
            if 1 <= maj <= 9 and minor <= 99:
                info["version"] = f"{maj}.{minor:02d}"
                info["method"] = "legacy ENIGMA header"
                break
            idx = data.find(b"ENIGMA", idx + 6)

    # Check Enigma Protector CA / Virtual Box strings as corroboration
    has_ca = b"Enigma Protector CA" in data or b"Enigma Protector" in data
    has_evb = b"EVB\x00" in data
    if has_ca:
        ca_pos = data.find(b"Enigma Protector CA")
        window = data[max(0, ca_pos - 512) : min(len(data), ca_pos + 2048)]
        stamps = [m.group(1).decode("ascii") for m in CERT_TS_RE.finditer(window)]
        if stamps:
            info["cert_timestamps"] = sorted(set(stamps))
    if has_evb:
        info["virtual_box"] = True

    if info or has_ca:
        info.setdefault("version", "unknown")
        return info
    return None


def detect_protectors(data: bytes, pe: dict[str, Any]) -> list[dict[str, Any]]:
    hits: list[dict[str, Any]] = []
    sec_names = {s["name"].lower() for s in pe["sections"]}

    enigma = detect_enigma(data)
    if enigma:
        hits.append({"name": "The Enigma Protector", **enigma})
    elif any(n.startswith(".enigma") for n in sec_names):
        hits.append({"name": "The Enigma Protector", "version": "unknown", "method": "section name"})

    if {"upx0", "upx1"} & sec_names or b"UPX!" in data[:4096]:
        hits.append({"name": "UPX"})
    if {".aspack", ".adata"} & sec_names:
        hits.append({"name": "ASPack"})
    if any(n.startswith(".vmp") for n in sec_names):
        hits.append({"name": "VMProtect"})
    if {".themida", ".winlice"} & sec_names:
        hits.append({"name": "Themida / WinLicense"})
    if any(n.startswith(".mpress") for n in sec_names):
        hits.append({"name": "MPRESS"})
    if ".bind" in sec_names:
        hits.append({"name": "SteamStub"})

    # Also flag generic IEEE Taggant headers from other vendors
    if b"TAGG" in data and not enigma:
        hits.append({"name": "IEEE Taggant Signed Packer", "method": "TAGG header"})

    return hits


def inspect_file(path: Path) -> dict[str, Any] | None:
    try:
        data = path.read_bytes()
    except OSError:
        return None
    pe = parse_pe(data)
    if not pe:
        return None
    pe["path"] = str(path)
    pe["size_bytes"] = len(data)
    pe["protectors"] = detect_protectors(data, pe)
    return pe


def print_report(res: dict[str, Any], show_sections: bool) -> None:
    kind = "DLL" if res["is_dll"] else "EXE"
    clr = " [CLR/.NET]" if res["is_clr"] else ""
    print(f"==> {res['path']}  ({res['arch']} {kind}{clr}, {res['size_bytes'] / 1048576:.2f} MB)")
    print(f"    Timestamp : {res['timestamp']}  |  Linker: {res['linker']}  |  EP: {res['entry_rva']}")
    if res["protectors"]:
        for p in res["protectors"]:
            extra = []
            if "version" in p:
                extra.append(f"v{p['version']}")
            if "method" in p:
                extra.append(p["method"])
            if p.get("virtual_box"):
                extra.append("+EVB")
            suffix = f" ({', '.join(extra)})" if extra else ""
            print(f"    Protector : {p['name']}{suffix}")
    else:
        max_ent = max((s["entropy"] for s in res["sections"]), default=0.0)
        note = " [high entropy — possibly packed]" if max_ent >= 7.2 else ""
        print(f"    Protector : none detected (max section entropy {max_ent:.2f}){note}")

    if show_sections:
        for s in res["sections"]:
            flags = ("X" if s["exec"] else "-") + ("W" if s["write"] else "-")
            print(
                f"      sec {s['name'] or '<unnamed>':10s}  "
                f"rva=0x{s['vaddr']:08x}  raw=0x{s['raw_size']:07x}  ent={s['entropy']:4.2f}  [{flags}]"
            )


def main() -> int:
    ap = argparse.ArgumentParser(description="Inspect PE32/PE64 binaries and detect packers/protectors.")
    ap.add_argument("targets", nargs="+", type=Path, help="PE file(s) or game directory(ies)")
    ap.add_argument("-s", "--sections", action="store_true", help="Print section table and entropy")
    ap.add_argument("-r", "--recursive", action="store_true", help="Scan directories recursively")
    ap.add_argument("--json", action="store_true", help="Emit JSON report")
    args = ap.parse_args()

    files: list[Path] = []
    for t in args.targets:
        if t.is_file():
            files.append(t)
        elif t.is_dir():
            it = t.rglob("*") if args.recursive else t.iterdir()
            for p in sorted(it):
                if p.is_file() and p.suffix.lower() in {".exe", ".dll"}:
                    files.append(p)
        else:
            print(f"warning: path not found: {t}", file=sys.stderr)

    results = []
    for f in files:
        r = inspect_file(f)
        if r:
            results.append(r)

    if args.json:
        print(json.dumps(results, indent=2))
    else:
        for r in results:
            print_report(r, args.sections)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
