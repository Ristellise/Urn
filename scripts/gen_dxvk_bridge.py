#!/usr/bin/env python3
"""Generates URN_MS_ABI <-> DXVK-Native SysV COM vtable bridges directly from DXVK headers."""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DXVK_INC = ROOT / "out/dxvk-native/include/dxvk"
OUT_CPP = ROOT / "src/ashes/generated/dxvk_vtables_gen.cpp"

HEADERS = [
    "dxgi.h", "dxgi1_2.h", "dxgi1_3.h", "dxgi1_4.h", "dxgi1_5.h", "dxgi1_6.h",
    "d3d11.h", "d3d11_1.h", "d3d11_2.h", "d3d11_3.h", "d3d11_4.h",
]

TARGET_IFACES = [
    "IDXGIObject", "IDXGIDeviceSubObject", "IDXGIResource", "IDXGIResource1",
    "IDXGISurface", "IDXGISurface1", "IDXGISurface2",
    "IDXGIOutput", "IDXGIOutput1", "IDXGIOutput2", "IDXGIOutput3", "IDXGIOutput4", "IDXGIOutput5", "IDXGIOutput6",
    "IDXGIAdapter", "IDXGIAdapter1", "IDXGIAdapter2", "IDXGIAdapter3", "IDXGIAdapter4",
    "IDXGISwapChain", "IDXGISwapChain1", "IDXGISwapChain2", "IDXGISwapChain3", "IDXGISwapChain4",
    "IDXGIFactory", "IDXGIFactory1", "IDXGIFactory2", "IDXGIFactory3", "IDXGIFactory4", "IDXGIFactory5", "IDXGIFactory6", "IDXGIFactory7",
    "IDXGIDevice", "IDXGIDevice1", "IDXGIDevice2", "IDXGIDevice3", "IDXGIDevice4",
    "ID3D11DeviceChild", "ID3D11Resource", "ID3D11Buffer",
    "ID3D11Texture1D", "ID3D11Texture2D", "ID3D11Texture2D1", "ID3D11Texture3D", "ID3D11Texture3D1",
    "ID3D11View", "ID3D11ShaderResourceView", "ID3D11ShaderResourceView1",
    "ID3D11RenderTargetView", "ID3D11RenderTargetView1",
    "ID3D11DepthStencilView", "ID3D11UnorderedAccessView", "ID3D11UnorderedAccessView1",
    "ID3D11VertexShader", "ID3D11HullShader", "ID3D11DomainShader",
    "ID3D11GeometryShader", "ID3D11PixelShader", "ID3D11ComputeShader",
    "ID3D11InputLayout", "ID3D11SamplerState",
    "ID3D11BlendState", "ID3D11BlendState1", "ID3D11DepthStencilState",
    "ID3D11RasterizerState", "ID3D11RasterizerState1", "ID3D11RasterizerState2",
    "ID3D11Asynchronous", "ID3D11Query", "ID3D11Query1", "ID3D11Predicate", "ID3D11Counter",
    "ID3D11ClassInstance", "ID3D11ClassLinkage", "ID3D11CommandList",
    "ID3D11DeviceContext", "ID3D11DeviceContext1", "ID3D11DeviceContext2", "ID3D11DeviceContext3", "ID3D11DeviceContext4",
    "ID3D11Device", "ID3D11Device1", "ID3D11Device2", "ID3D11Device3", "ID3D11Device4", "ID3D11Device5",
    "ID3D11Fence", "ID3D11Multithread", "ID3DUserDefinedAnnotation",
]

WCHAR_DESC_STRUCTS = {
    "DXGI_ADAPTER_DESC":  ("Description", 128),
    "DXGI_ADAPTER_DESC1": ("Description", 128),
    "DXGI_ADAPTER_DESC2": ("Description", 128),
    "DXGI_ADAPTER_DESC3": ("Description", 128),
    "DXGI_OUTPUT_DESC":   ("DeviceName", 32),
    "DXGI_OUTPUT_DESC1":  ("DeviceName", 32),
}

VTBL_RE = re.compile(r"typedef struct (\w+)Vtbl\s*\{(.*?)\}\s*\1Vtbl;", re.S)
FN_RE = re.compile(r"([A-Za-z0-9_\s\*]+?)\s*\(STDMETHODCALLTYPE\s*\*(\w+)\)\s*\((.*?)\);", re.S)


def parse_headers():
    ifaces = {}
    for h in HEADERS:
        txt = (DXVK_INC / h).read_text()
        for m in VTBL_RE.finditer(txt):
            name, body = m.group(1), m.group(2)
            methods = []
            for fm in FN_RE.finditer(body):
                ret = " ".join(fm.group(1).split())
                mname = fm.group(2)
                raw_params = " ".join(fm.group(3).split())
                methods.append((ret, mname, raw_params))
            ifaces[name] = methods
    return ifaces


def split_params(raw_params):
    parts = [p.strip() for p in raw_params.split(",") if p.strip()]
    parsed = []
    for i, p in enumerate(parts):
        # Match array suffix like `FLOAT BlendFactor[4]`
        arr = ""
        am = re.search(r"(\[\d+\])$", p)
        if am:
            arr = am.group(1)
            p = p[:am.start()].strip()
        m = re.match(r"^(.*?[\s\*])(\w+)$", p)
        if m:
            ptype = m.group(1).strip()
            pname = m.group(2).strip()
        else:
            ptype = p
            pname = f"arg{i}"
        if ptype == "REFIID":
            ptype = "const IID *"
        elif ptype == "REFGUID":
            ptype = "const GUID *"
        parsed.append((ptype, pname, arr))
    return parsed


def base_iface_of(ptype, all_ifaces):
    # Check if ptype is `IFoo *`, `const IFoo *`, `IFoo **`, `IFoo *const *`
    clean = ptype.replace("const", "").replace("*", "").strip()
    if clean in all_ifaces or clean == "IUnknown":
        return clean
    return None


def find_count_param(params, idx):
    # Look at adjacent UINT or UINT* parameter for COM arrays
    for cand in (idx - 1, idx + 1, idx - 2):
        if 1 <= cand < len(params):
            t, n, _ = params[cand]
            if t in ("UINT", "UINT *") and any(k in n.lower() for k in ("num", "count", "views", "buffers", "samplers", "targets", "instances")):
                return (t, n)
    return None


def emit():
    all_parsed = parse_headers()
    iface_list = [n for n in TARGET_IFACES if n in all_parsed]
    iface_id_map = {name: i + 1 for i, name in enumerate(iface_list)}
    all_iface_set = set(iface_list) | {"IUnknown"}

    out = []
    out.append("// AUTO-GENERATED by scripts/gen_dxvk_bridge.py — DO NOT EDIT BY HAND.")
    out.append("#include \"cpu/exec_backend.hpp\"")
    out.append("#include \"ashes/gpu/dxvk_bridge.hpp\"")
    out.append("#include \"ashes/gpu/dxvk_capture.hpp\"")
    out.append("#include \"tools/tas_driver.hpp\"")
    out.append("#include \"ashes/wm/user32_win.hpp\"")
    out.append("#include \"common/log.hpp\"")
    out.append("#include \"common/perf_stats.hpp\"")
    out.append("#include <atomic>")
    out.append("#include <cstddef>")
    out.append("#include <cstdint>")
    out.append("#include <cstring>")
    out.append("#include <vector>")
    out.append("#define WIN32_LEAN_AND_MEAN")
    out.append("#include <d3d11_4.h>")
    out.append("#include <dxgi1_6.h>")
    out.append("")
    out.append("namespace urn::gpu {")
    out.append("")

    # Enum of iface IDs
    out.append("enum IfaceId : uint32_t {")
    out.append("  kIface_Unknown = 0,")
    for name in iface_list:
        out.append(f"  kIface_{name} = {iface_id_map[name]},")
    out.append("};")
    out.append("")

    # Helper to copy WCHAR (4-byte host wchar_t) -> Guest char16_t DXGI desc structs
    out.append("namespace {")
    out.append("std::atomic<uint64_t> g_stat_draws{0}, g_stat_clears{0}, g_stat_vs{0}, g_stat_ps{0}, g_stat_rtv{0};")
    out.append("")
    out.append("template <typename HostDesc, size_t WCount>")
    out.append("void copy_dxgi_wchar_desc_to_guest(const HostDesc& host, void* guest_out, size_t wfield_offset) {")
    out.append("  if (!guest_out) return;")
    out.append("  auto* dst = static_cast<uint8_t*>(guest_out);")
    out.append("  const auto* src = reinterpret_cast<const uint8_t*>(&host);")
    out.append("  if (wfield_offset > 0) std::memcpy(dst, src, wfield_offset);")
    out.append("  const wchar_t* wsrc = reinterpret_cast<const wchar_t*>(src + wfield_offset);")
    out.append("  char16_t* wdst = reinterpret_cast<char16_t*>(dst + wfield_offset);")
    out.append("  for (size_t i = 0; i < WCount; ++i) wdst[i] = static_cast<char16_t>(wsrc[i]);")
    out.append("  size_t host_tail_off = wfield_offset + WCount * sizeof(wchar_t);")
    out.append("  size_t guest_tail_off = wfield_offset + WCount * sizeof(char16_t);")
    out.append("  size_t tail_sz = sizeof(HostDesc) - host_tail_off;")
    out.append("  if (tail_sz > 0) std::memcpy(dst + guest_tail_off, src + host_tail_off, tail_sz);")
    out.append("}")
    out.append("")

    for iface in iface_list:
        methods = all_parsed[iface]
        vtable_entries = []
        for midx, (ret, mname, raw_params) in enumerate(methods):
            params = split_params(raw_params)
            fn_sym = f"thunk_{iface}_{mname}_{midx}"
            vtable_entries.append(f"reinterpret_cast<const void*>(&{fn_sym})")

            # Build guest signature
            sig_params = ["GuestComProxy* self"]
            for ptype, pname, arr in params[1:]:
                if ptype == "HWND":
                    sig_params.append(f"void* {pname}")
                elif ptype == "HWND *":
                    sig_params.append(f"void** {pname}")
                elif any(s in ptype for s in WCHAR_DESC_STRUCTS):
                    sig_params.append(f"void* {pname}")
                elif ptype == "const WCHAR *":
                    sig_params.append(f"const char16_t* {pname}")
                else:
                    sig_params.append(f"{ptype} {pname}{arr}")

            out.append(f"URN_MS_ABI {ret} {fn_sym}({', '.join(sig_params)}) {{")
            out.append(f"  auto* real = static_cast<{iface}*>(self->real);")

            # Special cases: QueryInterface, AddRef, Release
            if mname == "QueryInterface":
                out.append("  void* raw_out = nullptr;")
                out.append("  HRESULT hr = real->QueryInterface(*riid, &raw_out);")
                out.append("  if (ppvObject) *ppvObject = (hr >= 0 && raw_out) ? wrap_com_by_iid(riid, raw_out) : nullptr;")
                out.append("  return hr;")
                out.append("}")
                continue
            if mname == "AddRef":
                out.append("  return real->AddRef();")
                out.append("}")
                continue
            if mname == "Release":
                out.append("  ULONG rc = real->Release();")
                out.append("  notify_com_released(self, rc);")
                out.append("  return rc;")
                out.append("}")
                continue

            # Special cases: GetBuffer / GetParent / QueryInterface-like (REFIID, void**)
            if mname in ("GetParent", "GetBuffer") and len(params) >= 3 and params[-1][0] == "void **":
                riid_name = params[-2][1]
                ppv_name = params[-1][1]
                call_args = [p[1] for p in params[1:-2]] + [f"*{riid_name}", "&raw_out"]
                out.append("  void* raw_out = nullptr;")
                out.append(f"  HRESULT hr = real->{mname}({', '.join(call_args)});")
                out.append(f"  if ({ppv_name}) *{ppv_name} = (hr >= 0 && raw_out) ? wrap_com_by_iid({riid_name}, raw_out) : nullptr;")
                out.append("  return hr;")
                out.append("}")
                continue

            if mname == "GetFrameLatencyWaitableObject":
                out.append("  HANDLE h = real->GetFrameLatencyWaitableObject();")
                out.append("  return h ? h : get_frame_latency_waitable_event();")
                out.append("}")
                continue

            # Generic marshaling
            pre_lines = []
            post_lines = []
            call_args = []

            for i, (ptype, pname, arr) in enumerate(params[1:], start=1):
                com_base = base_iface_of(ptype, all_iface_set)
                star_count = ptype.count("*")

                # 1. DXGI WCHAR descriptor out-structs
                matched_wdesc = None
                for wstruct, (wfield, wcnt) in WCHAR_DESC_STRUCTS.items():
                    if ptype == f"{wstruct} *":
                        matched_wdesc = (wstruct, wfield, wcnt)
                        break

                if matched_wdesc:
                    wstruct, wfield, wcnt = matched_wdesc
                    pre_lines.append(f"  {wstruct} host_{pname}{{}};")
                    call_args.append(f"{pname} ? &host_{pname} : nullptr")
                    post_lines.append(f"  if ({pname}) copy_dxgi_wchar_desc_to_guest<{wstruct}, {wcnt}>(host_{pname}, {pname}, offsetof({wstruct}, {wfield}));")
                elif ptype == "DXGI_SWAP_CHAIN_DESC *" and mname == "CreateSwapChain":
                    pre_lines.append(f"  DXGI_SWAP_CHAIN_DESC scd_copy{{}};")
                    pre_lines.append(f"  if ({pname}) {{ scd_copy = *{pname}; scd_copy.Flags &= ~2u; void* dxvk_win = win_hwnd_to_dxvk_hwnd(scd_copy.OutputWindow); scd_copy.OutputWindow = reinterpret_cast<HWND>(dxvk_win); if (!scd_copy.Windowed && apply_wayland_borderless_fullscreen(dxvk_win, true)) {{ scd_copy.Windowed = TRUE; }} if (scd_copy.BufferDesc.Width && scd_copy.BufferDesc.Height) ::urn::win32::notify_swapchain_size(static_cast<int32_t>(scd_copy.BufferDesc.Width), static_cast<int32_t>(scd_copy.BufferDesc.Height)); }}")
                    call_args.append(f"{pname} ? &scd_copy : nullptr")
                elif ptype == "DXGI_SWAP_CHAIN_DESC *" and mname == "GetDesc":
                    pre_lines.append(f"  DXGI_SWAP_CHAIN_DESC scd_out{{}};")
                    call_args.append(f"{pname} ? &scd_out : nullptr")
                    post_lines.append(f"  if ({pname}) {{ scd_out.OutputWindow = reinterpret_cast<HWND>(dxvk_hwnd_to_win_hwnd(scd_out.OutputWindow)); *{pname} = scd_out; }}")
                elif ptype == "HWND":
                    call_args.append(f"reinterpret_cast<HWND>(win_hwnd_to_dxvk_hwnd({pname}))")
                elif ptype == "HWND *":
                    pre_lines.append(f"  HWND host_{pname} = nullptr;")
                    call_args.append(f"{pname} ? &host_{pname} : nullptr")
                    post_lines.append(f"  if ({pname}) *{pname} = dxvk_hwnd_to_win_hwnd(host_{pname});")
                elif ptype == "const WCHAR *":
                    pre_lines.append(f"  std::wstring ws_{pname}; if ({pname}) {{ for (const char16_t* q = {pname}; *q; ++q) ws_{pname}.push_back(static_cast<wchar_t>(*q)); }}")
                    call_args.append(f"{pname} ? ws_{pname}.c_str() : nullptr")
                elif ptype in ("const IID *", "const GUID *"):
                    call_args.append(f"*{pname}")
                elif com_base and star_count == 1:
                    call_args.append(f"static_cast<{ptype}>(unwrap_com_ptr(const_cast<void*>(reinterpret_cast<const void*>({pname}))))")
                elif com_base and star_count == 2 and "*const *" in ptype:
                    # Input array of COM pointers (pure stack buffer up to 128 elements — D3D11 max slots is 128!)
                    cnt_info = find_count_param(params, i)
                    cnt_expr = cnt_info[1] if cnt_info else "0"
                    pre_lines.append(f"  {com_base}* stack_{pname}[128];")
                    pre_lines.append(f"  {com_base}** ptr_{pname} = nullptr;")
                    pre_lines.append(f"  if ({pname} && {cnt_expr} > 0) {{ UINT n_ = ({cnt_expr} <= 128u) ? {cnt_expr} : 128u; for (UINT k = 0; k < n_; ++k) stack_{pname}[k] = static_cast<{com_base}*>(unwrap_com_ptr({pname}[k])); ptr_{pname} = stack_{pname}; }}")
                    call_args.append(f"ptr_{pname}")
                elif com_base and star_count == 2:
                    # Out-array vs single out-ptr
                    cnt_info = find_count_param(params, i)
                    target_id = f"kIface_{com_base}" if com_base in iface_id_map else "kIface_Unknown"
                    if cnt_info and ("Get" in mname):
                        ct, cn = cnt_info
                        cnt_val = f"({cn} ? *{cn} : 0)" if "*" in ct else cn
                        pre_lines.append(f"  UINT cap_{pname} = ({pname} && {cnt_val} < 256) ? {cnt_val} : 0;")
                        pre_lines.append(f"  std::vector<{com_base}*> out_{pname}(cap_{pname}, nullptr);")
                        call_args.append(f"cap_{pname} ? out_{pname}.data() : nullptr")
                        post_lines.append(f"  if ({pname}) {{ UINT n = cap_{pname}; for (UINT k = 0; k < n; ++k) {pname}[k] = static_cast<{com_base}*>(wrap_com_ptr(out_{pname}[k], {target_id})); }}")
                    else:
                        pre_lines.append(f"  {com_base}* raw_{pname} = nullptr;")
                        call_args.append(f"{pname} ? &raw_{pname} : nullptr")
                        post_lines.append(f"  if ({pname}) *{pname} = static_cast<{com_base}*>(wrap_com_ptr(raw_{pname}, {target_id}));")
                else:
                    call_args.append(pname)

            for l in pre_lines:
                out.append(l)

            call_expr = f"real->{mname}({', '.join(call_args)})"
            if mname in ("Draw", "DrawIndexed", "DrawInstanced", "DrawIndexedInstanced"):
                out.append("  g_stat_draws.fetch_add(1, std::memory_order_relaxed);")
            elif mname == "ClearRenderTargetView":
                out.append("  g_stat_clears.fetch_add(1, std::memory_order_relaxed);")
            elif mname == "CreateVertexShader":
                out.append("  g_stat_vs.fetch_add(1, std::memory_order_relaxed);")
            elif mname == "CreatePixelShader":
                out.append("  g_stat_ps.fetch_add(1, std::memory_order_relaxed);")
            elif mname == "CreateRenderTargetView":
                out.append("  g_stat_rtv.fetch_add(1, std::memory_order_relaxed);")
            elif iface.startswith("ID3D11Device") and mname == "CreateTexture2D":
                out.append("  if (pDesc) log_d3d11_tex2d_diag(pDesc->Width, pDesc->Height, static_cast<uint32_t>(pDesc->Format), pDesc->BindFlags, pDesc->SampleDesc.Count, pDesc->MiscFlags);")
            if iface.startswith("IDXGIFactory") and mname == "CreateSwapChainForHwnd":
                out.append("  if (pDesc && pDesc->Width && pDesc->Height) ::urn::win32::notify_swapchain_size(static_cast<int32_t>(pDesc->Width), static_cast<int32_t>(pDesc->Height));")
            elif iface.startswith("IDXGISwapChain") and mname == "SetFullscreenState":
                out.append("  if (apply_wayland_borderless_fullscreen(nullptr, fullscreen != 0)) return S_OK;")
            elif iface.startswith("IDXGISwapChain") and mname == "GetFullscreenState":
                out.append("  { bool wfs = false; if (query_wayland_fullscreen_state(&wfs)) { if (fullscreen) *fullscreen = wfs ? 1 : 0; if (target) *target = nullptr; return S_OK; } }")
            elif iface.startswith("IDXGISwapChain") and mname == "ResizeBuffers":
                out.append("  if (width && height) ::urn::win32::notify_swapchain_size(static_cast<int32_t>(width), static_cast<int32_t>(height));")
            is_present = iface.startswith("IDXGISwapChain") and mname in ("Present", "Present1")
            if is_present:
                out.append("  static uint64_t s_frame = 0; uint64_t f = ++s_frame;")
                out.append("  uint64_t t_p0 = ::urn::perf::on_present_begin();")
                out.append("  if (f <= 5 || (f % 60) == 0) URN_INFO(\"dxvk\", \"SwapChain::Present frame #%llu (draws=%llu clears=%llu vs=%llu ps=%llu rtv=%llu)\", "
                           "static_cast<unsigned long long>(f), "
                           "static_cast<unsigned long long>(g_stat_draws.load()), "
                           "static_cast<unsigned long long>(g_stat_clears.load()), "
                           "static_cast<unsigned long long>(g_stat_vs.load()), "
                           "static_cast<unsigned long long>(g_stat_ps.load()), "
                           "static_cast<unsigned long long>(g_stat_rtv.load()));")
                out.append("  ::urn::tas::on_frame_presented(real, f);")
                out.append("  if (::urn::gpu::is_recording()) ::urn::gpu::record_swapchain_frame(real);")
            if ret == "void":
                out.append(f"  {call_expr};")
                if iface.startswith("ID3D11DeviceContext"):
                    arr_shadow = {
                        "PSSetShaderResources": ("ps_srv", 16),
                        "VSSetShaderResources": ("vs_srv", 16),
                        "PSSetSamplers":        ("ps_smp", 16),
                        "VSSetSamplers":        ("vs_smp", 16),
                        "PSSetConstantBuffers": ("ps_cb",  14),
                        "VSSetConstantBuffers": ("vs_cb",  14),
                    }
                    if mname in arr_shadow and len(params) >= 4:
                        field, lim = arr_shadow[mname]
                        p_slot, p_cnt, p_arr = params[1][1], params[2][1], params[3][1]
                        out.append(f"  if (auto* sh_ = self->ctx_shadow) {{ for (UINT k_ = 0; k_ < {p_cnt} && ({p_slot} + k_) < {lim}u; ++k_) sh_->{field}[{p_slot} + k_] = {p_arr} ? reinterpret_cast<uint64_t>({p_arr}[k_]) : 0ULL; }}")
                    elif mname in ("PSSetShader", "VSSetShader") and len(params) >= 4:
                        field = "ps_shader" if mname == "PSSetShader" else "vs_shader"
                        out.append(f"  if (auto* sh_ = self->ctx_shadow) {{ sh_->{field} = ({params[3][1]} == 0) ? reinterpret_cast<uint64_t>({params[1][1]}) : D3D11CtxShadow::kUnknown; }}")
                    elif mname == "IASetInputLayout" and len(params) >= 2:
                        out.append(f"  if (auto* sh_ = self->ctx_shadow) sh_->ia_layout = reinterpret_cast<uint64_t>({params[1][1]});")
                    elif mname == "IASetPrimitiveTopology" and len(params) >= 2:
                        out.append(f"  if (auto* sh_ = self->ctx_shadow) sh_->ia_topo = static_cast<uint64_t>({params[1][1]});")
                    elif mname in ("OMSetRenderTargets", "OMSetRenderTargetsAndUnorderedAccessViews", "CSSetUnorderedAccessViews"):
                        out.append("  if (auto* sh_ = self->ctx_shadow) sh_->invalidate_srvs();")
                    elif mname in ("PSSetConstantBuffers1", "VSSetConstantBuffers1"):
                        out.append("  if (auto* sh_ = self->ctx_shadow) sh_->invalidate_cbs();")
                    elif mname in ("ClearState", "ExecuteCommandList"):
                        out.append("  if (auto* sh_ = self->ctx_shadow) sh_->invalidate_all();")
                for l in post_lines:
                    out.append(l)
            else:
                out.append(f"  {ret} res = {call_expr};")
                if iface.startswith("ID3D11Device") and mname.startswith("Create"):
                    out.append(f"  if (res < 0) URN_WARN(\"dxvk\", \"{iface}::{mname} FAILED hr=0x%x\", static_cast<unsigned>(res));")
                if is_present:
                    out.append("  uint64_t t_p1 = ::urn::perf::on_present_begin();")
                    out.append("  ::urn::perf::on_present_end(t_p0, t_p1, t_p1, "
                               "g_stat_draws.load(std::memory_order_relaxed), "
                               "g_stat_vs.load(std::memory_order_relaxed) + g_stat_ps.load(std::memory_order_relaxed));")
                for l in post_lines:
                    out.append(l)
                out.append("  return res;")
            out.append("}")
            out.append("")

        out.append(f"static const void* get_vtbl_{iface}() {{")
        out.append("#if defined(URN_HOST_X86_64)")
        out.append(f"  static const void* const kVtbl[] = {{")
        for ve in vtable_entries:
            out.append(f"    {ve},")
        out.append("  };")
        out.append("  return kVtbl;")
        out.append("#else")
        out.append("  static void* s_vtbl[] = {")
        dll_tag = "dxgi" if iface.startswith("IDXGI") else "d3d11"
        short_iface = iface.replace("ID3D11DeviceContext", "Ctx").replace("ID3D11Device", "Dev").replace("IDXGISwapChain", "SC").replace("ID3D11", "")
        for midx, (_, mname, _) in enumerate(methods):
            fn_sym = f"thunk_{iface}_{mname}_{midx}"
            out.append(f'    ::urn::cpu::wrap_com64_slot(&{fn_sym}, "{dll_tag}", "{short_iface}::{mname}"),')
        out.append("  };")
        out.append("  return s_vtbl;")
        out.append("#endif")
        out.append("}")
        out.append("")

    out.append("} // namespace")
    out.append("")

    # Vtable lookup by iface_id
    out.append("const void* get_vtable_for_iface(uint32_t iface_id) {")
    out.append("  switch (iface_id) {")
    for name in iface_list:
        out.append(f"    case kIface_{name}: return get_vtbl_{name}();")
    out.append("    default: return get_vtbl_IDXGIObject();")
    out.append("  }")
    out.append("}")
    out.append("")

    # IID lookup table using DXVK's __uuidof<T>()
    out.append("uint32_t lookup_iface_id_by_guid(const void* guid_ptr) {")
    out.append("  if (!guid_ptr) return kIface_Unknown;")
    out.append("  GUID g{};")
    out.append("  std::memcpy(&g, guid_ptr, sizeof(GUID));")
    for name in iface_list:
        out.append(f"  if (g == __uuidof({name})) return kIface_{name};")
    out.append("  return kIface_Unknown;")
    out.append("}")
    out.append("")
    out.append("} // namespace urn::gpu")

    OUT_CPP.parent.mkdir(parents=True, exist_ok=True)
    OUT_CPP.write_text("\n".join(out) + "\n")
    print(f"Generated {OUT_CPP} with {len(iface_list)} COM interfaces.")


if __name__ == "__main__":
    emit()
