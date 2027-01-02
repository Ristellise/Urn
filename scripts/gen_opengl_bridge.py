#!/usr/bin/env python3
"""
Generates src/ashes/generated/opengl_bridge_gen.cpp from Khronos OpenGL headers
(/usr/include/GL/gl.h, /usr/include/GL/glcorearb.h, /usr/include/GL/glext.h).

Produces portable, header-free C++20 dual-ABI (PE64 + PE32) wrappers forwarding to
SDL_GL_GetProcAddress() for both static opengl32.dll exports and wglGetProcAddress().
"""
import os
import re
import sys

HEADERS = [
    ("/usr/include/GL/gl.h", True),
    ("/usr/include/GL/glcorearb.h", False),
    ("/usr/include/GL/glext.h", False),
]

OUT_PATH = "src/ashes/generated/opengl_bridge_gen.cpp"

# Portable C++20 type normalization (no <GL/gl.h> needed at compile time!)
TYPE_MAP = {
    "void": "void",
    "GLvoid": "void",
    "GLboolean": "uint8_t",
    "GLbyte": "int8_t",
    "GLubyte": "uint8_t",
    "GLchar": "char",
    "GLcharARB": "char",
    "GLshort": "int16_t",
    "GLushort": "uint16_t",
    "GLhalf": "uint16_t",
    "GLhalfNV": "uint16_t",
    "GLint": "int32_t",
    "GLuint": "uint32_t",
    "GLenum": "uint32_t",
    "GLbitfield": "uint32_t",
    "GLsizei": "int32_t",
    "GLfixed": "int32_t",
    "GLclampx": "int32_t",
    "GLhandleARB": "uint32_t",
    "GLint64": "int64_t",
    "GLint64EXT": "int64_t",
    "GLuint64": "uint64_t",
    "GLuint64EXT": "uint64_t",
    # Pointer-sized offsets/sizes (8 bytes on Win64, 4 bytes / 1 dword on Win32):
    "GLintptr": "intptr_slot",
    "GLintptrARB": "intptr_slot",
    "GLsizeiptr": "intptr_slot",
    "GLsizeiptrARB": "intptr_slot",
    "GLvdpauSurfaceNV": "intptr_slot",
    "GLfloat": "float",
    "GLclampf": "float",
    "GLdouble": "double",
    "GLclampd": "double",
    "GLsync": "void*",
    "GLeglImageOES": "void*",
    "GLeglClientBufferEXT": "void*",
}

SKIP_TYPES = {
    "GLDEBUGPROC", "GLDEBUGPROCARB", "GLDEBUGPROCKHR", "GLDEBUGPROCAMD",
    "GLVULKANPROCNV", "struct _cl_context", "struct _cl_event",
}

# Functions where a `void**` parameter writes a single pointer back to caller memory
OUT_PTR_FUNCS = {
    "glGetPointerv",
    "glGetBufferPointerv",
    "glGetBufferPointervARB",
    "glGetVertexAttribPointerv",
    "glGetVertexAttribPointervARB",
    "glGetNamedBufferPointerv",
    "glGetNamedBufferPointervEXT",
    "glGetPointerIndexedvEXT",
    "glGetPointeri_vEXT",
    "glGetVertexArrayPointervEXT",
    "glGetVertexArrayPointeri_vEXT",
}

# Functions passing an array of guest pointers (32-bit dwords on PE32 -> 64-bit host pointers):
# Maps func_name -> (ptr_array_arg_index, count_arg_index)
PTR_ARRAY_FUNCS = {
    "glShaderSource": (2, 1),
    "glShaderSourceARB": (2, 1),
    "glTransformFeedbackVaryings": (2, 1),
    "glGetUniformIndices": (2, 1),
    "glCreateShaderProgramv": (2, 1),
    "glCompileShaderIncludeARB": (2, 1),
    "glMultiDrawElements": (3, 4),
    "glMultiDrawElementsEXT": (3, 4),
    "glMultiDrawElementsBaseVertex": (3, 4),
}

PROTO_RE = re.compile(
    r"(?:GLAPI|extern)\s+([^;()]+?)(?:\s+|(?<=\*))(?:APIENTRY|GLAPIENTRY)\s+(gl[A-Za-z0-9_]+)\s*\(([^;()]*)\)\s*;"
)


def norm_type(raw: str, is_return: bool = False, allow_out_ptr2: bool = False):
    s = " ".join(raw.replace("\n", " ").split())
    for bad in SKIP_TYPES:
        if bad in s:
            return None
    is_array = "[" in s
    if is_array:
        s = re.sub(r"\[[^\]]*\]", "", s).strip()

    parts = [p.strip() for p in s.split("*")]
    ptr_depth = len(parts) - 1
    if is_array:
        ptr_depth += 1

    base_tokens = parts[0].split()
    if ptr_depth == 0:
        if len(base_tokens) >= 2 and base_tokens[-1] not in TYPE_MAP and base_tokens[-1] not in ("const", "unsigned", "signed", "struct"):
            base_tokens = base_tokens[:-1]

    is_const = "const" in base_tokens
    core = [t for t in base_tokens if t not in ("const", "struct", "unsigned", "signed")]
    if not core:
        return None
    tname = core[-1]
    if tname not in TYPE_MAP:
        return None
    mapped = TYPE_MAP[tname]
    if ptr_depth > 0:
        if is_return and ptr_depth == 1 and is_const and tname in ("GLubyte", "GLchar", "GLcharARB"):
            return "const char*"
        if allow_out_ptr2 and ptr_depth == 2 and not is_const and "const" not in parts[1]:
            return "void**"
        if mapped.endswith("*"):
            return "void*"
        return ("const void*" if (is_const and ptr_depth == 1) else "void*")
    if is_return and mapped == "intptr_slot":
        return "void*"
    return mapped


def parse_params(param_str: str, allow_out_ptr2: bool):
    s = " ".join(param_str.replace("\n", " ").split()).strip()
    if not s or s == "void":
        return []
    out = []
    for p in s.split(","):
        nt = norm_type(p, is_return=False, allow_out_ptr2=allow_out_ptr2)
        if nt is None or nt == "void":
            return None
        out.append(nt)
    return out


def main():
    funcs = {}       # name -> (ret, [params])
    static_11 = set()

    for path, is_gl11 in HEADERS:
        if not os.path.exists(path):
            print(f"Warning: {path} not found", file=sys.stderr)
            continue
        text = open(path, "r", errors="ignore").read()
        for m in PROTO_RE.finditer(text):
            ret_raw, name, params_raw = m.group(1), m.group(2), m.group(3)
            if name in funcs:
                if is_gl11:
                    static_11.add(name)
                continue
            ret = norm_type(ret_raw, is_return=True)
            if ret is None or ret in ("float", "double"):
                continue
            params = parse_params(params_raw, allow_out_ptr2=(name in OUT_PTR_FUNCS))
            if params is None or len(params) > 16:
                continue
            if path.endswith("glext.h"):
                if any(name.endswith(s) for s in (
                    "SUN", "SUNX", "HP", "IBM", "INGR", "PGI", "3DFX", "OML", "APPLE",
                    "GREMEDY", "QCOM", "VIV", "ARM", "IMG", "NVX", "SGIX", "SGIS", "SGI",
                    "MESAX", "WIN", "MTX", "FJ", "DMP"
                )):
                    continue
            funcs[name] = (ret, params)
            if is_gl11:
                static_11.add(name)

    sorted_names = sorted(funcs.keys())
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    with open(OUT_PATH, "w") as f:
        f.write("// AUTO-GENERATED by scripts/gen_opengl_bridge.py — DO NOT EDIT BY HAND.\n")
        f.write("#include \"runtime/runtime.hpp\"\n")
        f.write("#include \"runtime/win32_types.hpp\"\n")
        f.write("#include \"omg64/bridge.hpp\"\n")
        f.write("#include \"omg64/marshal.hpp\"\n")
        f.write("#include \"cpu/exec_backend.hpp\"\n")
        f.write("#include <SDL3/SDL.h>\n")
        f.write("#include <algorithm>\n")
        f.write("#include <cstdint>\n")
        f.write("#include <cstring>\n")
        f.write("#include <vector>\n\n")
        f.write("namespace urn::win32 {\nnamespace {\n\n")

        for name in sorted_names:
            ret, params = funcs[name]
            # Wrapper parameter types: `intptr_slot` becomes `const void*` so omg64 marshals 1 dword on PE32 and 8 bytes on PE64!
            wrap_params = [("const void*" if t == "intptr_slot" else t) for t in params]
            host_params = [("intptr_t" if t == "intptr_slot" else t) for t in params]
            host_ptypes = ", ".join(host_params)
            pdecl = ", ".join(f"{t} a{i}" for i, t in enumerate(wrap_params))
            call_args = []
            for i, t in enumerate(params):
                if t == "intptr_slot":
                    call_args.append(f"reinterpret_cast<intptr_t>(a{i})")
                else:
                    call_args.append(f"a{i}")

            fn_t = f"{ret} (*)({host_ptypes})"
            f.write(f"static {ret} (*p_{name})({host_ptypes}) = nullptr;\n")
            f.write(f"static URN_MS_ABI {ret} urn_{name}({pdecl}) {{\n")
            f.write(f"  if (!p_{name}) p_{name} = reinterpret_cast<{fn_t}>(SDL_GL_GetProcAddress(\"{name}\"));\n")

            if name in PTR_ARRAY_FUNCS:
                pa_idx, cnt_idx = PTR_ARRAY_FUNCS[name]
                f.write(f"  std::vector<const void*> ptrs64;\n")
                f.write(f"  if (a{pa_idx} && a{cnt_idx} > 0 && Runtime::instance().is_32bit_process()) {{\n")
                f.write(f"    const auto* s32 = static_cast<const uint32_t*>(a{pa_idx});\n")
                f.write(f"    ptrs64.resize(static_cast<size_t>(a{cnt_idx}));\n")
                f.write(f"    for (int32_t i = 0; i < static_cast<int32_t>(a{cnt_idx}); ++i)\n")
                f.write(f"      ptrs64[static_cast<size_t>(i)] = p32(s32[i]);\n")
                f.write(f"    a{pa_idx} = ptrs64.data();\n")
                f.write(f"  }}\n")

            pargs = ", ".join(call_args)
            if ret == "void":
                f.write(f"  if (p_{name}) p_{name}({pargs});\n")
            else:
                zero = "nullptr" if ret.endswith("*") else f"{ret}{{}}"
                f.write(f"  return p_{name} ? p_{name}({pargs}) : {zero};\n")
            f.write("}\n")

        f.write("\nstruct GlProcEntry {\n")
        f.write("  const char* name;\n")
        f.write("  void* (*get_guest64)();\n")
        f.write("  void* (*get_guest32)();\n")
        f.write("};\n")
        f.write("static const GlProcEntry kGlProcs[] = {\n")
        for name in sorted_names:
            f.write(
                f"  {{\"{name}\",\n"
                f"   []() -> void* {{ return ::urn::cpu::wrap_com64_slot(&urn_{name}); }},\n"
                f"   []() -> void* {{\n"
                f"     constexpr auto s = ::urn::omg64::com_slot32<&urn_{name}>();\n"
                f"     reg32_custom(\"__gl_ext__\", \"{name}\", s.nargs_dwords, s.fn32);\n"
                f"     return resolve_wow32_import(\"__gl_ext__\", \"{name}\", 0, false, true);\n"
                f"   }}}},\n"
            )
        f.write("};\n\n")
        f.write("} // namespace\n\n")

        f.write("void register_opengl32_static_exports(Runtime& rt) {\n")
        for name in sorted(static_11):
            if name in funcs:
                f.write(f"  rt.register_api_both<&urn_{name}>(\"opengl32.dll\", \"{name}\");\n")
        f.write("}\n\n")

        f.write("void* lookup_opengl_guest_proc(const char* name, bool is_32bit) {\n")
        f.write("  if (!name || !name[0]) return nullptr;\n")
        f.write("  constexpr size_t N = sizeof(kGlProcs) / sizeof(kGlProcs[0]);\n")
        f.write("  size_t lo = 0, hi = N;\n")
        f.write("  while (lo < hi) {\n")
        f.write("    size_t mid = lo + (hi - lo) / 2;\n")
        f.write("    int cmp = std::strcmp(kGlProcs[mid].name, name);\n")
        f.write("    if (cmp < 0) lo = mid + 1;\n")
        f.write("    else if (cmp > 0) hi = mid;\n")
        f.write("    else {\n")
        f.write("      if (!SDL_GL_GetProcAddress(name)) return nullptr;\n")
        f.write("      return is_32bit ? kGlProcs[mid].get_guest32() : kGlProcs[mid].get_guest64();\n")
        f.write("    }\n")
        f.write("  }\n")
        f.write("  return nullptr;\n")
        f.write("}\n\n")
        f.write("} // namespace urn::win32\n")

    print(f"Generated {OUT_PATH}: {len(sorted_names)} OpenGL wrappers ({len(static_11)} dual-ABI static GL 1.1 exports)")


if __name__ == "__main__":
    main()
