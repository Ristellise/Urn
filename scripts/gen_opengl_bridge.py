#!/usr/bin/env python3
"""
Generates src/ashes/generated/opengl_bridge_gen.cpp from Khronos OpenGL headers
(/usr/include/GL/gl.h, /usr/include/GL/glcorearb.h, /usr/include/GL/glext.h).

Produces portable, header-free C++20 Win64 URN_MS_ABI wrappers forwarding to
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
    "GLintptr": "intptr_t",
    "GLintptrARB": "intptr_t",
    "GLsizeiptr": "intptr_t",
    "GLsizeiptrARB": "intptr_t",
    "GLvdpauSurfaceNV": "intptr_t",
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

PROTO_RE = re.compile(
    r"(?:GLAPI|extern)\s+([^;()]+?)(?:\s+|(?<=\*))(?:APIENTRY|GLAPIENTRY)\s+(gl[A-Za-z0-9_]+)\s*\(([^;()]*)\)\s*;"
)


def norm_type(raw: str):
    s = " ".join(raw.replace("\n", " ").split())
    for bad in SKIP_TYPES:
        if bad in s:
            return None
    # Strip parameter name if present, preserve pointers/const
    # Handle array brackets like "const GLfloat v[4]" -> pointer
    is_array = "[" in s
    if is_array:
        s = re.sub(r"\[[^\]]*\]", "", s).strip()

    # Count trailing/embedded pointers
    # Tokenize around '*'
    parts = [p.strip() for p in s.split("*")]
    ptr_depth = len(parts) - 1
    if is_array:
        ptr_depth += 1

    # Last part after last '*' may contain "const" and/or parameter name
    base_tokens = parts[0].split()
    if ptr_depth == 0:
        # Check if last token is a parameter name (not a known type or qualifier)
        if len(base_tokens) >= 2 and base_tokens[-1] not in TYPE_MAP and base_tokens[-1] not in ("const", "unsigned", "signed", "struct"):
            base_tokens = base_tokens[:-1]
    else:
        # After last '*', strip parameter name
        pass

    is_const = "const" in base_tokens
    core = [t for t in base_tokens if t not in ("const", "struct", "unsigned", "signed")]
    if not core:
        return None
    tname = core[-1]
    if tname not in TYPE_MAP:
        return None
    mapped = TYPE_MAP[tname]
    if ptr_depth > 0:
        # Pointer-to-pointer or pointer: collapse cleanly to void* / const void*
        if mapped.endswith("*"):
            return "void*"
        return ("const void*" if (is_const and ptr_depth == 1) else "void*")
    return mapped


def parse_params(param_str: str):
    s = " ".join(param_str.replace("\n", " ").split()).strip()
    if not s or s == "void":
        return []
    out = []
    for p in s.split(","):
        nt = norm_type(p)
        if nt is None or nt == "void":
            return None
        out.append(nt)
    return out


def keep_ext_func(name: str, is_core: bool) -> bool:
    if is_core:
        return True
    # Keep Core/ARB/EXT/KHR + common NV/ATI/OVR/INTEL suffixes used by Unity & PC engines
    if any(name.endswith(sfx) for sfx in (
        "ARB", "EXT", "KHR", "OES", "NV", "ATI", "AMD", "INTEL", "SGI", "SGIS", "MESA"
    )):
        return True
    # Core OpenGL functions without suffix
    return True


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
            if not keep_ext_func(name, path.endswith("glcorearb.h") or is_gl11):
                continue
            ret = norm_type(ret_raw)
            if ret is None:
                continue
            params = parse_params(params_raw)
            if params is None:
                continue
            # Keep only reasonable arg counts (<= 16 args; covers 99.9% of GL)
            if len(params) > 16:
                continue
            # Skip obscure vendor extensions from glext.h to keep binary compact & fast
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
        f.write("#include \"cpu/exec_backend.hpp\"\n")
        f.write("#include <SDL3/SDL.h>\n")
        f.write("#include <algorithm>\n")
        f.write("#include <cstdint>\n")
        f.write("#include <cstring>\n\n")
        f.write("namespace urn::win32 {\nnamespace {\n\n")

        for name in sorted_names:
            ret, params = funcs[name]
            ptypes = ", ".join(params)
            pdecl = ", ".join(f"{t} a{i}" for i, t in enumerate(params))
            pargs = ", ".join(f"a{i}" for i in range(len(params)))
            fn_t = f"{ret} (*)({ptypes})"
            f.write(f"static {ret} (*p_{name})({ptypes}) = nullptr;\n")
            f.write(f"static URN_MS_ABI {ret} urn_{name}({pdecl}) {{\n")
            f.write(f"  if (!p_{name}) p_{name} = reinterpret_cast<{fn_t}>(SDL_GL_GetProcAddress(\"{name}\"));\n")
            if ret == "void":
                f.write(f"  if (p_{name}) p_{name}({pargs});\n")
            else:
                zero = "nullptr" if ret.endswith("*") else f"{ret}{{}}"
                f.write(f"  return p_{name} ? p_{name}({pargs}) : {zero};\n")
            f.write("}\n")

        f.write("\nstruct GlProcEntry { const char* name; void* (*get_guest)(); };\n")
        f.write("static const GlProcEntry kGlProcs[] = {\n")
        for name in sorted_names:
            f.write(f"  {{\"{name}\", []() -> void* {{ return ::urn::cpu::wrap_com64_slot(&urn_{name}); }}}},\n")
        f.write("};\n\n")
        f.write("} // namespace\n\n")

        f.write("void register_opengl32_static_exports(Runtime& rt) {\n")
        for name in sorted(static_11):
            if name in funcs:
                f.write(f"  rt.register_api(\"opengl32.dll\", \"{name}\", &urn_{name});\n")
        f.write("}\n\n")

        f.write("void* lookup_opengl_guest_proc(const char* name) {\n")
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
        f.write("      return kGlProcs[mid].get_guest();\n")
        f.write("    }\n")
        f.write("  }\n")
        f.write("  return nullptr;\n")
        f.write("}\n\n")
        f.write("} // namespace urn::win32\n")

    print(f"Generated {OUT_PATH}: {len(sorted_names)} OpenGL wrappers ({len(static_11)} static GL 1.1 exports)")


if __name__ == "__main__":
    main()
