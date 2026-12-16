#!/usr/bin/env python3
"""Win32Metadata (.winmd) parity auditor & C++20 shim scaffolder for Urn.

Uses the cached MIT-licensed Microsoft.Windows.SDK.Win32Metadata (`Windows.Win32.winmd`)
from `tools/verify_abi_winmd.py` to:
  --audit                  Report missing *A/*W twins and 64-bit <-> 32-bit export parity gaps
  --list-dll <dll>         List all exports of a Windows DLL in .winmd and Urn's coverage
  --scaffold <dll> <fn..>  Emit ABI-exact URN_MS_ABI + reg32_fwd C++20 scaffolding
"""
from __future__ import annotations

import argparse
import re
import sys
from collections import defaultdict
from pathlib import Path
from typing import Dict, List, Set, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
import verify_abi_winmd as vm  # noqa: E402

REPO_ROOT = vm.REPO_ROOT
REG64_RE = re.compile(r'\.register_api\(\s*"([^"]+)"\s*,\s*"([^"]+)"')
REG_BOTH_RE = re.compile(r'\.register_api_both\(\s*"([^"]+)"\s*,\s*"([^"]+)"')
REG32_RE = vm.REG32_RE


def scan_urn_exports() -> Tuple[Dict[str, Set[str]], Dict[str, Set[str]]]:
    """Return (exports64_by_dll, exports32_by_dll) across src/."""
    exp64: Dict[str, Set[str]] = defaultdict(set)
    exp32: Dict[str, Set[str]] = defaultdict(set)
    for cpp in sorted((REPO_ROOT / "src").rglob("*.cpp")):
        text = vm.strip_comments(cpp.read_text(encoding="utf-8", errors="replace"))
        for m in REG64_RE.finditer(text):
            exp64[m.group(1).lower()].add(m.group(2))
        for m in REG_BOTH_RE.finditer(text):
            dll_l = m.group(1).lower()
            exp64[dll_l].add(m.group(2))
            exp32[dll_l].add(m.group(2))
        for m in REG32_RE.finditer(text):
            exp32[m.group(2).lower()].add(m.group(3))
    return exp64, exp32


def build_winmd_dll_map(md: vm.WinMD) -> Dict[str, Dict[str, int]]:
    """Map dll_lower -> {api_name: x86_stack_dwords}."""
    by_dll: Dict[str, Dict[str, int]] = defaultdict(dict)
    for mrow, (dll_raw, imp_name) in md.impl_map.items():
        dll = dll_raw.lower()
        if not dll.endswith(".dll") and "." not in dll:
            dll += ".dll"
        try:
            n = md.method_x86_dwords(mrow)
        except Exception:
            n = -1
        by_dll[dll][imp_name] = n
    return by_dll


def cmd_audit(md: vm.WinMD, dll_filter: str | None) -> int:
    exp64, exp32 = scan_urn_exports()
    wmap = build_winmd_dll_map(md)
    all_dlls = sorted(set(exp64.keys()) | set(exp32.keys()))
    if dll_filter:
        all_dlls = [d for d in all_dlls if d == dll_filter.lower()]

    missing_a64: List[Tuple[str, str]] = []
    missing_a32: List[Tuple[str, str]] = []
    only32: List[Tuple[str, str]] = []
    only64: List[Tuple[str, str]] = []

    for dll in all_dlls:
        s64 = exp64.get(dll, set())
        s32 = exp32.get(dll, set())
        w_exports = wmap.get(dll, {})
        for fn in sorted(s64):
            if fn.endswith("W"):
                a = fn[:-1] + "A"
                if a in w_exports and a not in s64:
                    missing_a64.append((dll, a))
        for fn in sorted(s32):
            if fn.endswith("W"):
                a = fn[:-1] + "A"
                if a in w_exports and a not in s32:
                    missing_a32.append((dll, a))
        for fn in sorted(s32 - s64):
            if not fn.startswith("ord_") and fn in w_exports:
                only32.append((dll, fn))
        for fn in sorted(s64 - s32):
            if not fn.startswith("ord_") and fn in w_exports:
                only64.append((dll, fn))

    print(f"Urn Export Parity Audit (Win32Metadata {vm.PINNED_VERSION})")
    print(f"  64-bit registered exports : {sum(len(v) for v in exp64.values())} across {len(exp64)} DLLs")
    print(f"  32-bit registered exports : {sum(len(v) for v in exp32.values())} across {len(exp32)} DLLs")
    print(f"  Missing 64-bit *A twins (where *W exists): {len(missing_a64)}")
    for dll, fn in missing_a64[:40]:
        print(f"    [64-A] {dll}!{fn}")
    if len(missing_a64) > 40:
        print(f"    ... +{len(missing_a64) - 40} more")

    print(f"  Missing 32-bit *A twins (where *W exists): {len(missing_a32)}")
    for dll, fn in missing_a32[:20]:
        print(f"    [32-A] {dll}!{fn}")
    if len(missing_a32) > 20:
        print(f"    ... +{len(missing_a32) - 20} more")

    print(f"  In 32-bit but missing in 64-bit (in .winmd): {len(only32)}")
    for dll, fn in only32[:40]:
        print(f"    [32->64] {dll}!{fn}")
    if len(only32) > 40:
        print(f"    ... +{len(only32) - 40} more")

    print(f"  In 64-bit but missing in 32-bit (in .winmd): {len(only64)}")
    return 0


def cmd_list_dll(md: vm.WinMD, dll: str) -> int:
    dll_l = dll.lower()
    if not dll_l.endswith(".dll"):
        dll_l += ".dll"
    exp64, exp32 = scan_urn_exports()
    wmap = build_winmd_dll_map(md)
    w_exports = wmap.get(dll_l, {})
    s64 = exp64.get(dll_l, set())
    s32 = exp32.get(dll_l, set())
    print(f"=== {dll_l}: {len(w_exports)} exports in Win32Metadata (Urn: 64-bit={len(s64)}, 32-bit={len(s32)}) ===")
    for fn in sorted(w_exports):
        tag = f"{'64' if fn in s64 else '--'}/{'32' if fn in s32 else '--'}"
        print(f"  [{tag}] {fn:48s} (x86 dwords={w_exports[fn]})")
    return 0


def cmd_scaffold(md: vm.WinMD, dll: str, funcs: List[str]) -> int:
    dll_l = dll.lower()
    if not dll_l.endswith(".dll"):
        dll_l += ".dll"
    wmap = build_winmd_dll_map(md)
    w_exports = wmap.get(dll_l, {})
    print(f"// Scaffolded from Windows.Win32.winmd ({vm.PINNED_VERSION}) for {dll_l}")
    reg64_lines: List[str] = []
    reg32_lines: List[str] = []
    for fn in funcs:
        dwords = w_exports.get(fn)
        if dwords is None:
            hits = md.lookup_api(fn)
            dwords = hits[0] if hits else -1
        args = ", ".join(f"uintptr_t a{i}" for i in range(max(0, dwords))) if dwords >= 0 else "/* unknown */"
        print(f"URN_MS_ABI uintptr_t shim_{fn}({args}) {{")
        print(f"  // TODO: implement {dll_l}!{fn}")
        print(f"  return 0;")
        print(f"}}\n")
        reg64_lines.append(f'  rt.register_api("{dll_l}", "{fn}", &shim_{fn});')
        if dwords >= 0:
            reg32_lines.append(f'  reg32_fwd("{dll_l}", "{fn}", {dwords});')
    print("// 64-bit registration:")
    print("\n".join(reg64_lines))
    print("\n// 32-bit registration:")
    print("\n".join(reg32_lines))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Win32Metadata parity auditor & scaffolder")
    ap.add_argument("--winmd", type=Path, default=vm.DEFAULT_WINMD)
    ap.add_argument("--audit", action="store_true", help="Audit *A/*W and 64<->32 parity")
    ap.add_argument("--dll", type=str, default=None, help="Filter --audit to one DLL")
    ap.add_argument("--list-dll", type=str, default=None, help="List all .winmd exports for a DLL")
    ap.add_argument("--scaffold", nargs="+", metavar=("DLL", "FN"), help="Emit C++20 scaffolding")
    args = ap.parse_args()

    md = vm.WinMD(vm.ensure_winmd(args.winmd))
    if args.list_dll:
        return cmd_list_dll(md, args.list_dll)
    if args.scaffold:
        return cmd_scaffold(md, args.scaffold[0], args.scaffold[1:])
    return cmd_audit(md, args.dll)


if __name__ == "__main__":
    raise SystemExit(main())
