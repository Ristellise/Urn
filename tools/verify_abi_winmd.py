#!/usr/bin/env python3
"""
Urn 32-bit Win32 & COM ABI Verifier powered by MIT-licensed Microsoft Win32Metadata (.winmd).

Downloads & caches Microsoft.Windows.SDK.Win32Metadata from NuGet into
`.cache/win32metadata/Windows.Win32.winmd` (MIT-licensed), parses the ECMA-335
metadata directly in pure Python (zero third-party dependencies), and verifies:
  1. Every 32-bit Win32 export registered via `reg32_fwd` / `reg32_custom` across `src/`.
  2. Every 32-bit COM vtable slot & stdcall DWORD stack count built via `build_*vtbl32`.

Usage:
  python3 tools/verify_abi_winmd.py                  # Verify entire src/ tree
  python3 tools/verify_abi_winmd.py --inspect ID2D1DeviceContext
  python3 tools/verify_abi_winmd.py --inspect CreateFileW
"""

from __future__ import annotations

import argparse
import io
import json
import os
import re
import struct
import sys
import urllib.request
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
CACHE_DIR = REPO_ROOT / ".cache" / "win32metadata"
DEFAULT_WINMD = CACHE_DIR / "Windows.Win32.winmd"
NUGET_PKG = "microsoft.windows.sdk.win32metadata"
PINNED_VERSION = "71.0.45-preview"


def ensure_winmd(winmd_path: Path) -> Path:
    if winmd_path.exists():
        return winmd_path
    winmd_path.parent.mkdir(parents=True, exist_ok=True)
    url = f"https://api.nuget.org/v3-flatcontainer/{NUGET_PKG}/{PINNED_VERSION}/{NUGET_PKG}.{PINNED_VERSION}.nupkg"
    print(f"[winmd] Downloading MIT-licensed Win32Metadata {PINNED_VERSION} from NuGet...", file=sys.stderr)
    data = urllib.request.urlopen(url, timeout=60).read()
    with zipfile.ZipFile(io.BytesIO(data)) as zf:
        winmd_member = next((n for n in zf.namelist() if n.endswith("Windows.Win32.winmd")), None)
        if not winmd_member:
            raise RuntimeError("Windows.Win32.winmd not found inside NuGet package")
        winmd_path.write_bytes(zf.read(winmd_member))
        lic = next((n for n in zf.namelist() if n.upper().endswith("LICENSE") or n.upper().endswith("LICENSE.TXT")), None)
        if lic:
            (winmd_path.parent / "LICENSE.txt").write_bytes(zf.read(lic))
    print(f"[winmd] Cached -> {winmd_path} ({winmd_path.stat().st_size / (1024*1024):.1f} MB)", file=sys.stderr)
    return winmd_path


# ---------------------------------------------------------------------------
# Minimal Pure-Python ECMA-335 (.winmd) Metadata Reader
# ---------------------------------------------------------------------------

# ECMA-335 II.23.1.16 Element Types
ET_VOID = 0x01
ET_BOOLEAN = 0x02
ET_CHAR = 0x03
ET_I1 = 0x04
ET_U1 = 0x05
ET_I2 = 0x06
ET_U2 = 0x07
ET_I4 = 0x08
ET_U4 = 0x09
ET_I8 = 0x0A
ET_U8 = 0x0B
ET_R4 = 0x0C
ET_R8 = 0x0D
ET_STRING = 0x0E
ET_PTR = 0x0F
ET_BYREF = 0x10
ET_VALUETYPE = 0x11
ET_CLASS = 0x12
ET_ARRAY = 0x14
ET_GENERICINST = 0x15
ET_TYPEDBYREF = 0x16
ET_I = 0x18
ET_U = 0x19
ET_FNPTR = 0x1B
ET_OBJECT = 0x1C
ET_SZARRAY = 0x1D
ET_CMOD_REQD = 0x1F
ET_CMOD_OPT = 0x20
ET_PINNED = 0x45

# Table IDs
T_MODULE = 0x00
T_TYPEREF = 0x01
T_TYPEDEF = 0x02
T_FIELD = 0x04
T_METHODDEF = 0x06
T_PARAM = 0x08
T_INTERFACEIMPL = 0x09
T_MEMBERREF = 0x0A
T_CONSTANT = 0x0B
T_CUSTOMATTR = 0x0C
T_FIELDMARSHAL = 0x0D
T_DECLSECURITY = 0x0E
T_CLASSLAYOUT = 0x0F
T_FIELDLAYOUT = 0x10
T_STANDALONESIG = 0x11
T_EVENTMAP = 0x12
T_EVENT = 0x14
T_PROPERTYMAP = 0x15
T_PROPERTY = 0x17
T_METHODSEMANTICS = 0x18
T_METHODIMPL = 0x19
T_MODULEREF = 0x1A
T_TYPESPEC = 0x1B
T_IMPLMAP = 0x1C
T_FIELDRVA = 0x1D
T_ASSEMBLY = 0x20
T_ASSEMBLYPROC = 0x21
T_ASSEMBLYOS = 0x22
T_ASSEMBLYREF = 0x23
T_ASSEMBLYREFPROC = 0x24
T_ASSEMBLYREFOS = 0x25
T_FILE = 0x26
T_EXPORTEDTYPE = 0x27
T_MANIFESTRES = 0x28
T_NESTEDCLASS = 0x29
T_GENERICPARAM = 0x2A
T_METHODSPEC = 0x2B
T_GENERICPARAMCONSTRAINT = 0x2C


def _read_compressed_uint(buf: bytes, pos: int) -> Tuple[int, int]:
    b0 = buf[pos]
    if (b0 & 0x80) == 0:
        return b0, pos + 1
    if (b0 & 0xC0) == 0x80:
        return ((b0 & 0x3F) << 8) | buf[pos + 1], pos + 2
    return ((b0 & 0x1F) << 24) | (buf[pos + 1] << 16) | (buf[pos + 2] << 8) | buf[pos + 3], pos + 4


def _read_compressed_int(buf: bytes, pos: int) -> Tuple[int, int]:
    v, pos = _read_compressed_uint(buf, pos)
    if v & 1:
        return -(v >> 1) - 1, pos
    return v >> 1, pos


class WinMD:
    def __init__(self, path: Path):
        self.data = path.read_bytes()
        self._parse_pe_and_cli()
        self._struct_size_cache: Dict[int, Optional[int]] = {}
        self._type_arch_cache: Dict[int, Optional[int]] = {}
        self._interface_methods_cache: Dict[int, List[Tuple[str, int, int, str]]] = {}
        self._typedef_by_name: Dict[str, List[int]] = {}
        self._apis_by_name: Dict[str, List[Tuple[int, str]]] = {}
        self._build_indices()

    def _rva_to_off(self, rva: int) -> int:
        for va, vsz, raw, rsz in self.sections:
            if va <= rva < va + max(vsz, rsz):
                return raw + (rva - va)
        raise ValueError(f"RVA 0x{rva:x} not mapped")

    def _parse_pe_and_cli(self) -> None:
        d = self.data
        e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
        num_sec = struct.unpack_from("<H", d, e_lfanew + 6)[0]
        opt_sz = struct.unpack_from("<H", d, e_lfanew + 20)[0]
        opt_off = e_lfanew + 24
        magic = struct.unpack_from("<H", d, opt_off)[0]
        dd_off = opt_off + (96 if magic == 0x10B else 112)
        cli_rva = struct.unpack_from("<I", d, dd_off + 14 * 8)[0]

        sec_off = opt_off + opt_sz
        self.sections = []
        for i in range(num_sec):
            o = sec_off + i * 40
            vsz, va, rsz, raw = struct.unpack_from("<IIII", d, o + 8)
            self.sections.append((va, vsz, raw, rsz))

        cli_off = self._rva_to_off(cli_rva)
        md_rva = struct.unpack_from("<I", d, cli_off + 8)[0]
        md_off = self._rva_to_off(md_rva)
        ver_len = struct.unpack_from("<I", d, md_off + 12)[0]
        pos = md_off + 16 + ver_len + 2
        n_streams = struct.unpack_from("<H", d, pos)[0]
        pos += 2

        streams: Dict[str, Tuple[int, int]] = {}
        for _ in range(n_streams):
            s_off, s_sz = struct.unpack_from("<II", d, pos)
            pos += 8
            end = d.index(b"\x00", pos)
            name = d[pos:end].decode("ascii")
            pos = (end + 4) & ~3
            streams[name] = (md_off + s_off, s_sz)

        self.strings_off, self.strings_sz = streams["#Strings"]
        self.blob_off, self.blob_sz = streams["#Blob"]
        t_off, _ = streams["#~"]
        self._parse_tables(t_off)

    def _str(self, idx: int) -> str:
        o = self.strings_off + idx
        end = self.data.index(b"\x00", o)
        return self.data[o:end].decode("utf-8", errors="replace")

    def _blob(self, idx: int) -> bytes:
        o = self.blob_off + idx
        sz, p = _read_compressed_uint(self.data, o)
        return self.data[p:p + sz]

    def _parse_tables(self, off: int) -> None:
        d = self.data
        heap_sizes = d[off + 6]
        valid = struct.unpack_from("<Q", d, off + 8)[0]
        pos = off + 24

        self.row_counts = [0] * 64
        for tid in range(64):
            if (valid >> tid) & 1:
                self.row_counts[tid] = struct.unpack_from("<I", d, pos)[0]
                pos += 4

        s_sz = 4 if (heap_sizes & 1) else 2
        g_sz = 4 if (heap_sizes & 2) else 2
        b_sz = 4 if (heap_sizes & 4) else 2

        def t_sz(tid: int) -> int:
            return 4 if self.row_counts[tid] >= (1 << 16) else 2

        def ci_sz(tids: List[int], bits: int) -> int:
            mx = max((self.row_counts[t] for t in tids), default=0)
            return 4 if mx >= (1 << (16 - bits)) else 2

        tdor = ci_sz([T_TYPEDEF, T_TYPEREF, T_TYPESPEC], 2)
        hconst = ci_sz([T_FIELD, T_PARAM, T_PROPERTY], 2)
        hcattr = ci_sz([T_METHODDEF, T_FIELD, T_TYPEREF, T_TYPEDEF, T_PARAM, T_INTERFACEIMPL,
                        T_MEMBERREF, T_MODULE, T_DECLSECURITY, T_PROPERTY, T_EVENT, T_STANDALONESIG,
                        T_MODULEREF, T_TYPESPEC, T_ASSEMBLY, T_ASSEMBLYREF, T_FILE, T_EXPORTEDTYPE,
                        T_MANIFESTRES, T_GENERICPARAM, T_GENERICPARAMCONSTRAINT, T_METHODSPEC], 5)
        hfm = ci_sz([T_FIELD, T_PARAM], 1)
        hds = ci_sz([T_TYPEDEF, T_METHODDEF, T_ASSEMBLY], 2)
        mrp = ci_sz([T_TYPEDEF, T_TYPEREF, T_MODULEREF, T_METHODDEF, T_TYPESPEC], 3)
        hsem = ci_sz([T_EVENT, T_PROPERTY], 1)
        mdor = ci_sz([T_METHODDEF, T_MEMBERREF], 1)
        mfwd = ci_sz([T_FIELD, T_METHODDEF], 1)
        impl = ci_sz([T_FILE, T_ASSEMBLYREF, T_EXPORTEDTYPE], 2)
        cattr_type = ci_sz([T_METHODDEF, T_MEMBERREF], 3)
        res_scope = ci_sz([T_MODULE, T_MODULEREF, T_ASSEMBLYREF, T_TYPEREF], 2)
        tom = ci_sz([T_TYPEDEF, T_METHODDEF], 1)

        schemas: Dict[int, List[int]] = {
            T_MODULE: [2, s_sz, g_sz, g_sz, g_sz],
            T_TYPEREF: [res_scope, s_sz, s_sz],
            T_TYPEDEF: [4, s_sz, s_sz, tdor, t_sz(T_FIELD), t_sz(T_METHODDEF)],
            T_FIELD: [2, s_sz, b_sz],
            T_METHODDEF: [4, 2, 2, s_sz, b_sz, t_sz(T_PARAM)],
            T_PARAM: [2, 2, s_sz],
            T_INTERFACEIMPL: [t_sz(T_TYPEDEF), tdor],
            T_MEMBERREF: [mrp, s_sz, b_sz],
            T_CONSTANT: [2, hconst, b_sz],
            T_CUSTOMATTR: [hcattr, cattr_type, b_sz],
            T_FIELDMARSHAL: [hfm, b_sz],
            T_DECLSECURITY: [2, hds, b_sz],
            T_CLASSLAYOUT: [2, 4, t_sz(T_TYPEDEF)],
            T_FIELDLAYOUT: [4, t_sz(T_FIELD)],
            T_STANDALONESIG: [b_sz],
            T_EVENTMAP: [t_sz(T_TYPEDEF), t_sz(T_EVENT)],
            T_EVENT: [2, s_sz, tdor],
            T_PROPERTYMAP: [t_sz(T_TYPEDEF), t_sz(T_PROPERTY)],
            T_PROPERTY: [2, s_sz, b_sz],
            T_METHODSEMANTICS: [2, t_sz(T_METHODDEF), hsem],
            T_METHODIMPL: [t_sz(T_TYPEDEF), mdor, mdor],
            T_MODULEREF: [s_sz],
            T_TYPESPEC: [b_sz],
            T_IMPLMAP: [2, mfwd, s_sz, t_sz(T_MODULEREF)],
            T_FIELDRVA: [4, t_sz(T_FIELD)],
            T_ASSEMBLY: [4, 2, 2, 2, 2, 4, b_sz, s_sz, s_sz],
            T_ASSEMBLYPROC: [4],
            T_ASSEMBLYOS: [4, 4, 4],
            T_ASSEMBLYREF: [2, 2, 2, 2, 4, b_sz, s_sz, s_sz, b_sz],
            T_ASSEMBLYREFPROC: [4, t_sz(T_ASSEMBLYREF)],
            T_ASSEMBLYREFOS: [4, 4, 4, t_sz(T_ASSEMBLYREF)],
            T_FILE: [4, s_sz, b_sz],
            T_EXPORTEDTYPE: [4, 4, s_sz, s_sz, impl],
            T_MANIFESTRES: [4, 4, s_sz, impl],
            T_NESTEDCLASS: [t_sz(T_TYPEDEF), t_sz(T_TYPEDEF)],
            T_GENERICPARAM: [2, 2, tom, s_sz],
            T_METHODSPEC: [mdor, b_sz],
            T_GENERICPARAMCONSTRAINT: [t_sz(T_GENERICPARAM), tdor],
        }

        self.table_off: Dict[int, int] = {}
        self.table_stride: Dict[int, int] = {}
        self.table_cols: Dict[int, List[Tuple[int, str]]] = {}

        for tid in range(64):
            n = self.row_counts[tid]
            if n == 0:
                continue
            cols = schemas[tid]
            col_spec = []
            c_off = 0
            for sz in cols:
                fmt = "<H" if sz == 2 else "<I"
                col_spec.append((c_off, fmt))
                c_off += sz
            self.table_off[tid] = pos
            self.table_stride[tid] = c_off
            self.table_cols[tid] = col_spec
            pos += n * c_off

    def _row(self, tid: int, rid: int) -> Tuple[int, ...]:
        base = self.table_off[tid] + (rid - 1) * self.table_stride[tid]
        return tuple(struct.unpack_from(fmt, self.data, base + co)[0] for co, fmt in self.table_cols[tid])

    def _build_indices(self) -> None:
        # ClassLayout: typedef_rid -> (pack, class_size)
        self.class_layout: Dict[int, Tuple[int, int]] = {}
        for rid in range(1, self.row_counts[T_CLASSLAYOUT] + 1):
            pack, csz, td = self._row(T_CLASSLAYOUT, rid)
            self.class_layout[td] = (pack, csz)

        # FieldLayout: field_rid -> offset
        self.field_layout: Dict[int, int] = {}
        for rid in range(1, self.row_counts[T_FIELDLAYOUT] + 1):
            foff, fid = self._row(T_FIELDLAYOUT, rid)
            self.field_layout[fid] = foff

        # InterfaceImpl: typedef_rid -> [coded_tdor]
        self.iface_impls: Dict[int, List[int]] = {}
        for rid in range(1, self.row_counts[T_INTERFACEIMPL] + 1):
            cls, iface = self._row(T_INTERFACEIMPL, rid)
            self.iface_impls.setdefault(cls, []).append(iface)

        # ModuleRef names
        self.modref_names: Dict[int, str] = {}
        for rid in range(1, self.row_counts[T_MODULEREF] + 1):
            (nidx,) = self._row(T_MODULEREF, rid)
            self.modref_names[rid] = self._str(nidx)

        # ImplMap: method_rid -> (dll_name, export_name)
        self.impl_map: Dict[int, Tuple[str, str]] = {}
        for rid in range(1, self.row_counts[T_IMPLMAP] + 1):
            flags, mfwd, imp_name, modref = self._row(T_IMPLMAP, rid)
            if (mfwd & 1) == 1:  # MethodDef
                mrid = mfwd >> 1
                self.impl_map[mrid] = (self.modref_names.get(modref, "").lower(), self._str(imp_name))

        # CustomAttributes: SupportedArchitectureAttribute & NativeTypedefAttribute
        supported_arch_ctors = set()
        native_typedef_ctors = set()
        for rid in range(1, self.row_counts[T_MEMBERREF] + 1):
            parent, name_idx, _ = self._row(T_MEMBERREF, rid)
            if self._str(name_idx) != ".ctor":
                continue
            tag = parent & 7
            prid = parent >> 3
            if tag == 1:  # TypeRef
                _, tn, _ = self._row(T_TYPEREF, prid)
                tname = self._str(tn)
            elif tag == 0:  # TypeDef
                _, tn, _, _, _, _ = self._row(T_TYPEDEF, prid)
                tname = self._str(tn)
            else:
                continue
            if tname == "SupportedArchitectureAttribute":
                supported_arch_ctors.add((1, rid))  # MemberRef tag = 3 in CustomAttributeType
            elif tname == "NativeTypedefAttribute":
                native_typedef_ctors.add((1, rid))

        self.supported_arch: Dict[Tuple[int, int], int] = {}  # (table_id, rid) -> arch_mask (1=X86, 2=X64, 4=Arm64)
        self.native_typedefs: set[int] = set()
        for rid in range(1, self.row_counts[T_CUSTOMATTR] + 1):
            parent, ctype, val_idx = self._row(T_CUSTOMATTR, rid)
            ctag = ctype & 7
            crid = ctype >> 3
            if ctag == 3 and (1, crid) in supported_arch_ctors:
                ptag = parent & 0x1F
                prid = parent >> 5
                blob = self._blob(val_idx)
                if len(blob) >= 6:
                    mask = struct.unpack_from("<I", blob, 2)[0]
                    if ptag == 0:  # MethodDef
                        self.supported_arch[(T_METHODDEF, prid)] = mask
                    elif ptag == 3:  # TypeDef
                        self.supported_arch[(T_TYPEDEF, prid)] = mask
            elif ctag == 3 and (1, crid) in native_typedef_ctors:
                ptag = parent & 0x1F
                prid = parent >> 5
                if ptag == 3:
                    self.native_typedefs.add(prid)

        # NestedClass: (enclosing_typedef_rid, nested_name) -> nested_typedef_rid
        self.nested_enclosing: Dict[int, int] = {}
        for rid in range(1, self.row_counts[T_NESTEDCLASS] + 1):
            nested_td, enclosing_td = self._row(T_NESTEDCLASS, rid)
            self.nested_enclosing[nested_td] = enclosing_td

        # Index TypeDefs and Apis functions
        self.nested_by_parent: Dict[Tuple[int, str], int] = {}
        n_td = self.row_counts[T_TYPEDEF]
        for rid in range(1, n_td + 1):
            flags, nidx, nsidx, ext, flist, mlist = self._row(T_TYPEDEF, rid)
            name = self._str(nidx)
            self._typedef_by_name.setdefault(name, []).append(rid)
            if rid in self.nested_enclosing and self._is_x86_compatible_type(rid):
                self.nested_by_parent[(self.nested_enclosing[rid], name)] = rid
            if name == "Apis":
                m_end = self._row(T_TYPEDEF, rid + 1)[5] if rid < n_td else (self.row_counts[T_METHODDEF] + 1)
                for mrid in range(mlist, m_end):
                    _, _, _, mnidx, _, _ = self._row(T_METHODDEF, mrid)
                    mname = self._str(mnidx)
                    dll = self.impl_map.get(mrid, ("", mname))[0]
                    self._apis_by_name.setdefault(mname, []).append((mrid, dll))

    def _tdor_to_typedef(self, tdor: int) -> Optional[int]:
        tag = tdor & 3
        rid = tdor >> 2
        if tag == 0:
            return rid if rid > 0 else None
        if tag == 1 and rid > 0:
            res_scope, nidx, nsidx = self._row(T_TYPEREF, rid)
            name = self._str(nidx)
            # Nested TypeRef: ResolutionScope tag 3 = parent TypeRef!
            if (res_scope & 3) == 3 and (res_scope >> 2) > 0:
                parent_td = self._tdor_to_typedef(((res_scope >> 2) << 2) | 1)
                if parent_td is not None:
                    hit = self.nested_by_parent.get((parent_td, name))
                    if hit is not None:
                        return hit
            ns = self._str(nsidx)
            cands = self._typedef_by_name.get(name, [])
            for c in cands:
                if c in self.nested_enclosing or not self._is_x86_compatible_type(c):
                    continue
                _, _, cns, _, _, _ = self._row(T_TYPEDEF, c)
                if self._str(cns) == ns:
                    return c
            for c in cands:
                if self._is_x86_compatible_type(c):
                    _, _, cns, _, _, _ = self._row(T_TYPEDEF, c)
                    if self._str(cns) == ns:
                        return c
            return cands[0] if cands else None
        return None

    def _typedef_is_interface(self, td: int) -> bool:
        flags = self._row(T_TYPEDEF, td)[0]
        return (flags & 0x20) != 0  # TypeAttributes.Interface

    def _typedef_base_name(self, td: int) -> str:
        ext = self._row(T_TYPEDEF, td)[3]
        tag = ext & 3
        rid = ext >> 2
        if rid == 0:
            return ""
        if tag == 0:
            return self._str(self._row(T_TYPEDEF, rid)[1])
        if tag == 1:
            return self._str(self._row(T_TYPEREF, rid)[1])
        return ""

    def _is_x86_compatible_type(self, td: int) -> bool:
        mask = self.supported_arch.get((T_TYPEDEF, td))
        return mask is None or (mask & 1) != 0  # 1 = X86

    def _is_x86_compatible_method(self, mrid: int) -> bool:
        mask = self.supported_arch.get((T_METHODDEF, mrid))
        return mask is None or (mask & 1) != 0

    def _parse_type(self, blob: bytes, pos: int) -> Tuple[Tuple, int]:
        while pos < len(blob) and blob[pos] in (ET_CMOD_REQD, ET_CMOD_OPT, ET_PINNED):
            et = blob[pos]
            pos += 1
            if et in (ET_CMOD_REQD, ET_CMOD_OPT):
                _, pos = _read_compressed_uint(blob, pos)
        et = blob[pos]
        pos += 1
        if et in (ET_VOID, ET_BOOLEAN, ET_CHAR, ET_I1, ET_U1, ET_I2, ET_U2,
                  ET_I4, ET_U4, ET_I8, ET_U8, ET_R4, ET_R8, ET_STRING, ET_I, ET_U, ET_OBJECT, ET_TYPEDBYREF):
            return ("prim", et), pos
        if et in (ET_PTR, ET_BYREF, ET_SZARRAY):
            sub, pos = self._parse_type(blob, pos)
            return ("ptr", et, sub), pos
        if et in (ET_VALUETYPE, ET_CLASS):
            tdor, pos = _read_compressed_uint(blob, pos)
            return ("type", et, tdor), pos
        if et == ET_ARRAY:
            sub, pos = self._parse_type(blob, pos)
            rank, pos = _read_compressed_uint(blob, pos)
            nsz, pos = _read_compressed_uint(blob, pos)
            sizes = []
            for _ in range(nsz):
                sz, pos = _read_compressed_uint(blob, pos)
                sizes.append(sz)
            nlo, pos = _read_compressed_uint(blob, pos)
            for _ in range(nlo):
                _, pos = _read_compressed_int(blob, pos)
            return ("array", sub, sizes), pos
        if et == ET_FNPTR:
            cc = blob[pos]
            pos += 1
            n, pos = _read_compressed_uint(blob, pos)
            _, pos = self._parse_type(blob, pos)
            for _ in range(n):
                _, pos = self._parse_type(blob, pos)
            return ("ptr", ET_FNPTR, None), pos
        if et == ET_GENERICINST:
            sub, pos = self._parse_type(blob, pos)
            n, pos = _read_compressed_uint(blob, pos)
            for _ in range(n):
                _, pos = self._parse_type(blob, pos)
            return sub, pos
        return ("unknown", et), pos

    def _type_size_align_x86(self, tspec: Tuple) -> Tuple[int, int]:
        kind = tspec[0]
        if kind == "prim":
            et = tspec[1]
            if et == ET_VOID:
                return 0, 1
            if et in (ET_BOOLEAN, ET_I1, ET_U1):
                return 1, 1
            if et in (ET_CHAR, ET_I2, ET_U2):
                return 2, 2
            if et in (ET_I4, ET_U4, ET_R4, ET_I, ET_U, ET_STRING, ET_OBJECT):
                return 4, 4
            if et in (ET_I8, ET_U8, ET_R8):
                return 8, 8
            return 4, 4
        if kind == "ptr":
            return 4, 4
        if kind == "array":
            esz, eal = self._type_size_align_x86(tspec[1])
            cnt = 1
            for s in tspec[2]:
                cnt *= s
            return esz * cnt, eal
        if kind == "type":
            et, tdor = tspec[1], tspec[2]
            if et == ET_CLASS:
                return 4, 4  # COM interface or delegate pointer
            tag = tdor & 3
            rid = tdor >> 2
            if tag == 1 and rid > 0:
                _, nidx, nsidx = self._row(T_TYPEREF, rid)
                tname = self._str(nidx)
                if tname == "Guid":
                    return 16, 4
                if tname in ("IntPtr", "UIntPtr"):
                    return 4, 4
            td = self._tdor_to_typedef(tdor)
            if td is None:
                return 4, 4
            if self._typedef_is_interface(td):
                return 4, 4
            bname = self._typedef_base_name(td)
            if bname in ("MulticastDelegate", "Delegate"):
                return 4, 4
            sz, al = self._struct_size_align_x86(td)
            return sz, al
        return 4, 4

    def _struct_size_align_x86(self, td: int) -> Tuple[int, int]:
        if td in self._struct_size_cache:
            cached = self._struct_size_cache[td]
            if cached is not None:
                return cached
        # Guard recursion
        self._struct_size_cache[td] = (4, 4)

        flags, nidx, _, _, flist, _ = self._row(T_TYPEDEF, td)
        bname = self._typedef_base_name(td)
        n_td = self.row_counts[T_TYPEDEF]
        f_end = self._row(T_TYPEDEF, td + 1)[4] if td < n_td else (self.row_counts[T_FIELD] + 1)

        # Enum: size of value__ instance field
        if bname == "Enum":
            for fid in range(flist, f_end):
                fflags, fnidx, fsig = self._row(T_FIELD, fid)
                if (fflags & 0x10) == 0:  # not static
                    blob = self._blob(fsig)
                    ts, _ = self._parse_type(blob, 1)
                    res = self._type_size_align_x86(ts)
                    self._struct_size_cache[td] = res
                    return res
            self._struct_size_cache[td] = (4, 4)
            return 4, 4

        pack, explicit_csz = self.class_layout.get(td, (0, 0))
        is_explicit = (flags & 0x18) == 0x10  # ExplicitLayout

        cur_off = 0
        max_end = 0
        max_align = 1
        for fid in range(flist, f_end):
            fflags, _, fsig = self._row(T_FIELD, fid)
            if (fflags & 0x10) != 0:  # static/literal field
                continue
            blob = self._blob(fsig)
            ts, _ = self._parse_type(blob, 1)
            fsz, fal = self._type_size_align_x86(ts)
            eff_al = min(fal, pack) if pack > 0 else fal
            eff_al = max(1, eff_al)
            max_align = max(max_align, eff_al)
            if is_explicit:
                foff = self.field_layout.get(fid, 0)
                max_end = max(max_end, foff + fsz)
            else:
                if cur_off % eff_al != 0:
                    cur_off += eff_al - (cur_off % eff_al)
                cur_off += fsz
                max_end = max(max_end, cur_off)

        total = max(max_end, explicit_csz)
        if total == 0:
            total = 4
        if total % max_align != 0:
            total += max_align - (total % max_align)
        res = (total, max_align)
        self._struct_size_cache[td] = res
        return res

    def _type_is_struct_return_sret(self, ret_spec: Tuple) -> bool:
        """
        On Windows x86 COM ABI (MSVC), a COM method returning a struct (even <= 8 bytes,
        like D2D1_SIZE_F, D2D1_SIZE_U, D2D1_PIXEL_FORMAT, D2D1_COLOR_F, D2D1_MATRIX_3X2_F,
        D3D12_CPU_DESCRIPTOR_HANDLE) uses a hidden pointer parameter right after `this`!
        NativeTypedef handles (HRESULT, BOOL, HWND, HANDLE) and Enums return in EAX/EDX:EAX.
        """
        if ret_spec[0] != "type" or ret_spec[1] != ET_VALUETYPE:
            return False
        td = self._tdor_to_typedef(ret_spec[2])
        if td is None:
            return False
        if td in self.native_typedefs:
            return False
        bname = self._typedef_base_name(td)
        if bname == "Enum":
            return False
        # Check if it's a single-field wrapper like HRESULT / BOOL / PSTR / etc.
        name = self._str(self._row(T_TYPEDEF, td)[1])
        if name in ("HRESULT", "BOOL", "BOOLEAN", "NTSTATUS", "WIN32_ERROR", "LRESULT", "WPARAM", "LPARAM"):
            return False
        return True

    def _type_label(self, tspec: Tuple) -> str:
        k = tspec[0]
        if k == "prim":
            names = {ET_VOID: "void", ET_BOOLEAN: "bool", ET_CHAR: "char16", ET_I1: "i8", ET_U1: "u8",
                     ET_I2: "i16", ET_U2: "u16", ET_I4: "i32", ET_U4: "u32", ET_I8: "i64", ET_U8: "u64",
                     ET_R4: "f32", ET_R8: "f64", ET_I: "intptr", ET_U: "uintptr"}
            return names.get(tspec[1], f"et{tspec[1]}")
        if k == "ptr":
            return f"{self._type_label(tspec[2])}*" if tspec[2] else "fn*"
        if k == "type":
            td = self._tdor_to_typedef(tspec[2])
            if td:
                return self._str(self._row(T_TYPEDEF, td)[1])
            tag, rid = tspec[2] & 3, tspec[2] >> 2
            if tag == 1 and rid > 0:
                return self._str(self._row(T_TYPEREF, rid)[1])
        return str(tspec)

    def method_x86_dwords(self, mrid: int, is_com: bool) -> Tuple[int, str, bool]:
        """Returns (total_stack_dwords, human_signature, is_ret64)."""
        _, _, _, nidx, sig_idx, _ = self._row(T_METHODDEF, mrid)
        blob = self._blob(sig_idx)
        pos = 0
        cc = blob[pos]
        pos += 1
        if cc & 0x10:  # GENERIC
            _, pos = _read_compressed_uint(blob, pos)
        nparams, pos = _read_compressed_uint(blob, pos)
        ret_spec, pos = self._parse_type(blob, pos)
        params = []
        for _ in range(nparams):
            pt, pos = self._parse_type(blob, pos)
            params.append(pt)

        dwords = 0
        parts = []
        if is_com:
            dwords += 1  # `this`
            parts.append("this(1)")
            if self._type_is_struct_return_sret(ret_spec):
                dwords += 1  # hidden sret*
                parts.append(f"sret:{self._type_label(ret_spec)}*(1)")

        for pt in params:
            sz, _ = self._type_size_align_x86(pt)
            dw = max(1, (sz + 3) // 4)
            dwords += dw
            parts.append(f"{self._type_label(pt)}({dw})")

        ret_sz, _ = self._type_size_align_x86(ret_spec)
        ret64 = (ret_spec[0] == "prim" and ret_spec[1] in (ET_I8, ET_U8)) or (
            not is_com and ret_sz == 8 and ret_spec[0] == "type"
        )
        sig_str = f"{self._type_label(ret_spec)} ({', '.join(parts)})"
        return dwords, sig_str, ret64

    def get_com_vtable(self, iface_name: str) -> Optional[List[Tuple[str, int, str]]]:
        """Returns ordered vtable list [(method_name, stack_dwords, sig_str), ...] including IUnknown."""
        cands = [td for td in self._typedef_by_name.get(iface_name, []) if self._typedef_is_interface(td)]
        if not cands:
            return None
        # Prefer X86-compatible definition
        td = next((c for c in cands if self._is_x86_compatible_type(c)), cands[0])
        return self._collect_vtable(td)

    def _collect_vtable(self, td: int) -> List[Tuple[str, int, str]]:
        name = self._str(self._row(T_TYPEDEF, td)[1])
        # Base IUnknown slots (Win32Metadata interfaces don't explicitly list IUnknown in InterfaceImpl if root)
        bases = self.iface_impls.get(td, [])
        slots: List[Tuple[str, int, str]] = []
        if name == "IUnknown":
            slots = [
                ("QueryInterface", 3, "HRESULT (this(1), REFIID*(1), void**(1))"),
                ("AddRef", 1, "u32 (this(1))"),
                ("Release", 1, "u32 (this(1))"),
            ]
            return slots
        if bases:
            base_td = self._tdor_to_typedef(bases[0])
            if base_td:
                slots.extend(self._collect_vtable(base_td))
        else:
            # Implicit IUnknown base for COM interfaces in Win32Metadata
            slots = [
                ("QueryInterface", 3, "HRESULT (this(1), REFIID*(1), void**(1))"),
                ("AddRef", 1, "u32 (this(1))"),
                ("Release", 1, "u32 (this(1))"),
            ]

        n_td = self.row_counts[T_TYPEDEF]
        mlist = self._row(T_TYPEDEF, td)[5]
        m_end = self._row(T_TYPEDEF, td + 1)[5] if td < n_td else (self.row_counts[T_METHODDEF] + 1)
        for mrid in range(mlist, m_end):
            if not self._is_x86_compatible_method(mrid):
                continue
            _, _, _, mnidx, _, _ = self._row(T_METHODDEF, mrid)
            mname = self._str(mnidx)
            dw, sig, _ = self.method_x86_dwords(mrid, is_com=True)
            slots.append((mname, dw, sig))
        return slots

    def lookup_api(self, fn_name: str, dll_hint: str = "") -> Optional[Tuple[int, str, bool, str]]:
        """Returns (dwords, sig_str, ret64, matched_dll) for a Win32 export."""
        entries = self._apis_by_name.get(fn_name)
        if not entries:
            return None
        # Filter X86-compatible
        x86_entries = [(m, d) for m, d in entries if self._is_x86_compatible_method(m)]
        if not x86_entries:
            x86_entries = entries
        dll_hint_l = dll_hint.lower()
        chosen = next((e for e in x86_entries if e[1] == dll_hint_l), x86_entries[0])
        mrid, dll = chosen
        dw, sig, ret64 = self.method_x86_dwords(mrid, is_com=False)
        return dw, sig, ret64, dll


# ---------------------------------------------------------------------------
# Source Scanner for Urn's 32-bit Registrations & COM Vtables
# ---------------------------------------------------------------------------

# Maps Urn's short vtable names -> canonical Win32Metadata COM interface names
VTBL_NAME_MAP: Dict[str, str] = {
    "d2dctx": "ID2D1DeviceContext",
    "d2dhwndrt": "ID2D1HwndRenderTarget",
    "d2dbmprt": "ID2D1BitmapRenderTarget",
    "d2ddev": "ID2D1Device",
    "d2dfac": "ID2D1Factory1",
    "d2dbmp": "ID2D1Bitmap1",
    "d2dsbr": "ID2D1SolidColorBrush",
    "d2dgeom": "ID2D1PathGeometry",
    "d2dlayer": "ID2D1Layer",
    "d2dsb": "ID2D1DrawingStateBlock1",
    "tex2d": "ID3D11Texture2D",
    "d3d11ctx": "ID3D11DeviceContext",
    "d3d11dev": "ID3D11Device",
    "dxgidev": "IDXGIDevice1",
    "dxgiadp": "IDXGIAdapter1",
    "dxgifac": "IDXGIFactory2",
    "dxgisc": "IDXGISwapChain1",
    "IWICStream": "IWICStream",
    "IWICBitmapLock": "IWICBitmapLock",
    "IWICBitmapFrameDecode": "IWICBitmapFrameDecode",
    "IWICFormatConverter": "IWICFormatConverter",
    "IWICBitmap": "IWICBitmap",
    "IWICBitmapDecoder": "IWICBitmapDecoder",
    "IWICImagingFactory": "IWICImagingFactory",
    "IDWriteTextFormat": "IDWriteTextFormat",
    "IDWriteTextLayout": "IDWriteTextLayout",
    "IDWriteFontCollection": "IDWriteFontCollection",
    "IDWriteLocalizedStrings": "IDWriteLocalizedStrings",
    "IDWriteFontFamily": "IDWriteFontFamily",
    "IDWriteFont": "IDWriteFont",
    "IDWriteFontFace": "IDWriteFontFace",
    "IDWriteFontFile": "IDWriteFontFile",
    "IDWriteRenderingParams": "IDWriteRenderingParams",
    "IDWriteFactory": "IDWriteFactory",
    "ITypeInfo": "ITypeInfo",
    "ITypeLib": "ITypeLib",
    "activescript": "IActiveScript",
    "activescript_parse": "IActiveScriptParse32",
    "d3d9_obj": "IDirect3D9",
    "d3d9_dev": "IDirect3DDevice9",
    "d3d9_tex": "IDirect3DTexture9",
    "d3d9_surf": "IDirect3DSurface9",
    "d3d9_vb": "IDirect3DVertexBuffer9",
    "d3d9_ib": "IDirect3DIndexBuffer9",
    "d3d9_sc": "IDirect3DSwapChain9",
    "d3d9_sb": "IDirect3DStateBlock9",
    "d3d9_vs": "IDirect3DVertexShader9",
    "d3d9_ps": "IDirect3DPixelShader9",
    "d3d9_vd": "IDirect3DVertexDeclaration9",
    "d3d9_q": "IDirect3DQuery9",
    "ddraw7": "IDirectDraw7",
    "ddsurf7": "IDirectDrawSurface7",
    "ddclip": "IDirectDrawClipper",
}

REG32_RE = re.compile(
    r'\b(reg32_fwd|reg32_custom)\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*(\d+)\b'
)
REG_WITH32_RE = re.compile(
    r'\bregister_api_with_32\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*[^,]+\s*,\s*(\d+)\b'
)
REG_BOTH_RE = re.compile(
    r'\bregister_api_both\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*&?([A-Za-z0-9_:]+)\s*\)'
)
REG_BOTH_NTTP_RE = re.compile(
    r'\bregister_api_both\s*<\s*&?([A-Za-z0-9_:]+)\s*>\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\)'
)
URN_FN_DEF_RE = re.compile(
    r'\bURN_MS_ABI\s+[^()\n;]+?\b([A-Za-z0-9_]+)\s*\(([^)]*)\)'
)


def count_cpp_params(param_str: str) -> int:
    s = param_str.strip()
    if not s or s == "void":
        return 0
    # Split on top-level commas (outside <...> or (...))
    parts: List[str] = []
    depth = 0
    start = 0
    for idx, ch in enumerate(s):
        if ch in "(<":
            depth += 1
        elif ch in ")>":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(s[start:idx].strip())
            start = idx + 1
    parts.append(s[start:].strip())
    total = 0
    for p in parts:
        # `double` / 64-bit integers (non-pointer) occupy 2 DWORDs on x86-32 stdcall stack
        if re.search(r'\b(double|uint64_t|int64_t|ULONGLONG|LONGLONG)\b', p) and '*' not in p:
            total += 2
        else:
            total += 1
    return total

VTBL_START_RE = re.compile(
    r'\b(?:build_com_vtbl32|build_com_vtbl_dual|build_d3d9_vtbl32)\s*\(\s*(?:"([^"]+)"\s*,\s*)?"([^"]+)"\s*,\s*(\d+)\s*,\s*\{'
)
SLOT_ENTRY_RE = re.compile(r'\{\s*(\d+)\s*,\s*\{\s*(\d+)\s*,\s*([A-Za-z0-9_]+)\s*\}\s*\}')
SLOT_DUAL_RE = re.compile(r'\{\s*(\d+)\s*,\s*(?:[\w:]+::)?com_slot_dual\s*<\s*&?\s*([A-Za-z0-9_:]+)\s*>\s*\(\s*\)\s*\}')
SLOT_DUAL_CUSTOM_RE = re.compile(r'\{\s*(\d+)\s*,\s*(?:[\w:]+::)?com_slot_dual_custom\s*<\s*&?\s*[A-Za-z0-9_:]+\s*>\s*\(\s*(\d+)\s*,\s*([A-Za-z0-9_]+)\s*\)\s*\}')


def strip_comments(text: str) -> str:
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    return text


# Win32 exports that use `__cdecl` (WINAPIV) variadic calling convention (caller cleans stack -> nargs=0)
CDECL_VARIADIC_EXPORTS = {"wsprintfA", "wsprintfW", "MCIWndCreateA", "MCIWndCreateW"}


def verify_exports(md: WinMD, src_dir: Path) -> Tuple[int, int, List[str]]:
    checked = 0
    mismatches = []
    skipped = 0
    for cpp in sorted(src_dir.rglob("*.cpp")):
        raw = cpp.read_text(errors="replace")
        # Map C++ URN_MS_ABI function names in this TU to their parameter counts for register_api_both
        fn_params: Dict[str, int] = {}
        clean = strip_comments(raw)
        for fm in URN_FN_DEF_RE.finditer(clean):
            fn_params[fm.group(1)] = count_cpp_params(fm.group(2))
        for lineno, line in enumerate(raw.splitlines(), 1):
            # Ignore commented lines
            code = line.split("//", 1)[0]
            for m in REG32_RE.finditer(code):
                kind, dll, fn, nargs_s = m.groups()
                if fn.startswith("__") or fn in CDECL_VARIADIC_EXPORTS:
                    continue
                nargs = int(nargs_s)
                res = md.lookup_api(fn, dll)
                if res is None:
                    skipped += 1
                    continue
                exp_dw, sig, _, _ = res
                checked += 1
                if nargs != exp_dw:
                    rel = cpp.relative_to(REPO_ROOT)
                    mismatches.append(
                        f"  [EXPORT] {rel}:{lineno}  {dll}!{fn}  got={nargs} expected={exp_dw}  | {sig}"
                    )
            for m in REG_WITH32_RE.finditer(code):
                dll, fn, nargs_s = m.groups()
                if fn.startswith("__") or fn in CDECL_VARIADIC_EXPORTS:
                    continue
                nargs = int(nargs_s)
                res = md.lookup_api(fn, dll)
                if res is None:
                    skipped += 1
                    continue
                exp_dw, sig, _, _ = res
                checked += 1
                if nargs != exp_dw:
                    rel = cpp.relative_to(REPO_ROOT)
                    mismatches.append(
                        f"  [EXPORT] {rel}:{lineno}  {dll}!{fn}  got={nargs} expected={exp_dw}  | {sig}"
                    )
            for m in REG_BOTH_RE.finditer(code):
                dll, fn, cpp_fn = m.groups()
                if fn.startswith("__") or fn in CDECL_VARIADIC_EXPORTS:
                    continue
                base_fn = cpp_fn.rsplit("::", 1)[-1]
                if base_fn not in fn_params:
                    continue
                nargs = fn_params[base_fn]
                res = md.lookup_api(fn, dll)
                if res is None:
                    skipped += 1
                    continue
                exp_dw, sig, _, _ = res
                checked += 1
                if nargs != exp_dw:
                    rel = cpp.relative_to(REPO_ROOT)
                    mismatches.append(
                        f"  [EXPORT] {rel}:{lineno}  {dll}!{fn}  got={nargs} expected={exp_dw}  | {sig}"
                    )
            for m in REG_BOTH_NTTP_RE.finditer(code):
                cpp_fn, dll, fn = m.groups()
                if fn.startswith("__") or fn in CDECL_VARIADIC_EXPORTS:
                    continue
                base_fn = cpp_fn.rsplit("::", 1)[-1]
                if base_fn not in fn_params:
                    continue
                nargs = fn_params[base_fn]
                res = md.lookup_api(fn, dll)
                if res is None:
                    skipped += 1
                    continue
                exp_dw, sig, _, _ = res
                checked += 1
                if nargs != exp_dw:
                    rel = cpp.relative_to(REPO_ROOT)
                    mismatches.append(
                        f"  [BOTH]   {rel}:{lineno}  {dll}!{fn}  got={nargs} expected={exp_dw}  | {sig}"
                    )
    return checked, skipped, mismatches


def verify_vtables(md: WinMD, src_dir: Path) -> Tuple[int, int, List[str]]:
    checked = 0
    vtbl_count = 0
    mismatches = []
    for cpp in sorted(src_dir.rglob("*.cpp")):
        raw = cpp.read_text(errors="replace")
        clean = strip_comments(raw)
        fn_params: Dict[str, int] = {}
        for fm in URN_FN_DEF_RE.finditer(clean):
            fn_params[fm.group(1)] = count_cpp_params(fm.group(2))
        for m in VTBL_START_RE.finditer(clean):
            _, short_name, num_slots_s = m.groups()
            iface = VTBL_NAME_MAP.get(short_name, short_name)
            vtable = md.get_com_vtable(iface)
            if not vtable:
                continue
            vtbl_count += 1
            # Extract braced body until matching `});`
            start = m.end()
            depth = 1
            pos = start
            while pos < len(clean) and depth > 0:
                if clean[pos] == "{":
                    depth += 1
                elif clean[pos] == "}":
                    depth -= 1
                pos += 1
            body = clean[start:pos - 1]
            rel = cpp.relative_to(REPO_ROOT)
            entries = [(int(sm.group(1)), int(sm.group(2)), sm.group(3)) for sm in SLOT_ENTRY_RE.finditer(body)]
            for sm in SLOT_DUAL_RE.finditer(body):
                slot = int(sm.group(1))
                base_fn = sm.group(2).rsplit("::", 1)[-1]
                if base_fn in fn_params:
                    entries.append((slot, fn_params[base_fn], base_fn))
            for sm in SLOT_DUAL_CUSTOM_RE.finditer(body):
                entries.append((int(sm.group(1)), int(sm.group(2)), sm.group(3)))
            registered_slots = {s for s, _, _ in entries}
            for slot, nargs, handler in entries:
                if slot >= len(vtable):
                    mismatches.append(
                        f"  [VTBL]   {rel}  {iface}[{slot}] ({handler}): slot out of bounds (vtable has {len(vtable)} slots)"
                    )
                    continue
                mname, exp_dw, sig = vtable[slot]
                checked += 1
                if nargs != exp_dw:
                    mismatches.append(
                        f"  [VTBL]   {rel}  {iface}[{slot}] {mname} ({handler})  got={nargs} expected={exp_dw}  | {sig}"
                    )
                # Catch off-by-one slot bugs where handler name clearly names an unregistered slot in this vtable!
                if "_" in handler and not (iface == "ID3D11Texture2D" and handler.startswith("dxgi_surf_")):
                    hsuf = handler.rsplit("_", 1)[1]
                    hsuf_base = hsuf[:-1] if len(hsuf) > 4 and hsuf.endswith("1") else hsuf
                    if (
                        hsuf not in ("QI", "self", "NoFree", "Ok0", "Ret0", "NotImpl", "Noop", "Stub")
                        and hsuf.lower() != mname.lower()
                        and hsuf_base.lower() != mname.lower()
                    ):
                        real_slots = [i for i, (mn, _, _) in enumerate(vtable) if mn.lower() in (hsuf.lower(), hsuf_base.lower())]
                        if real_slots and not any(s in registered_slots for s in real_slots):
                            mismatches.append(
                                f"  [SLOT]   {rel}  {iface}[{slot}] is '{mname}', but handler '{handler}' matches slot(s) {real_slots}!"
                            )
    return vtbl_count, checked, mismatches


def inspect_symbol(md: WinMD, name: str) -> int:
    vt = md.get_com_vtable(name)
    if vt:
        print(f"=== COM Interface: {name} ({len(vt)} slots, 32-bit x86 stdcall DWORDs) ===")
        for i, (mname, dw, sig) in enumerate(vt):
            print(f"  [{i:3d}] ({dw:2d} DW) {mname}  ::  {sig}")
        return 0
    res = md.lookup_api(name)
    if res:
        dw, sig, ret64, dll = res
        print(f"=== Win32 API: {dll}!{name} ===")
        print(f"  32-bit stdcall DWORDs: {dw}  (ret64={ret64})")
        print(f"  Signature: {sig}")
        return 0
    print(f"Symbol '{name}' not found in Win32Metadata.", file=sys.stderr)
    return 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify Urn 32-bit Win32 & COM ABIs against MIT Win32Metadata (.winmd)")
    ap.add_argument("--winmd", type=Path, default=DEFAULT_WINMD, help="Path to Windows.Win32.winmd")
    ap.add_argument("--inspect", type=str, default=None, help="Inspect a Win32 function or COM interface")
    args = ap.parse_args()

    winmd_path = ensure_winmd(args.winmd)
    md = WinMD(winmd_path)

    if args.inspect:
        return inspect_symbol(md, args.inspect)

    src_dir = REPO_ROOT / "src"
    exp_ok, exp_skip, exp_bad = verify_exports(md, src_dir)
    vt_cnt, vt_ok, vt_bad = verify_vtables(md, src_dir)

    print(f"=== Urn 32-bit Win32/COM ABI Verification (Win32Metadata {PINNED_VERSION}, MIT) ===")
    print(f"  Win32 Exports checked : {exp_ok}  (non-Win32/CRT/custom skipped: {exp_skip})  | mismatches: {len(exp_bad)}")
    print(f"  COM Vtables checked   : {vt_cnt} interfaces, {vt_ok} slots  | mismatches: {len(vt_bad)}")

    all_bad = exp_bad + vt_bad
    if all_bad:
        print("\nMismatches found:")
        for line in all_bad:
            print(line)
        return 1

    print("\nALL CHECKED 32-BIT WIN32 EXPORTS & COM VTABLES MATCH WIN32METADATA EXACTLY!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
