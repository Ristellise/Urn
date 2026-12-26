// ============================================================================
// d3d9_gles3_shader.cpp -- D3D9 DXSO bytecode -> GLSL ES 3.00 translator.
//
// Standalone implementation of the interface in d3d9_gles3_shader.hpp (the
// header comment documents the assumed DXSO bit layout and the emitted GLSL
// conventions -- read it before changing token decoding).
//
// Robustness contract: every token read is bounds-checked against the
// caller-supplied token count; truncated/garbage input yields ok=false with
// an `error` string and never crashes. Opcodes that are in the known DXSO
// operand-count table but not translated (mostly PS1.x TEX* family and the
// SM3 subroutine family) are skipped with a `// unsupported opcode` comment
// so the token walker stays in sync; a truly unknown opcode fails the
// translation because resynchronisation would be guesswork.
//
// Known deviations / limitations (fix during integration review):
//   * DCL consumes exactly ONE dest token (see header). If a given D3D9 SDK
//     build emits a two-token DCL (usage token + register token), VS/PS
//     declaration-heavy SM3 shaders will desync -- verify against a real
//     vs_3_0/ps_3_0 blob from DXVK's test corpus when wiring this up.
//   * CMP/DP2ADD/SINCOS opcode values are assumed extension slots.
//   * SM2 oD/oFog VS outputs and SM2 ATTROUT outputs share the v_outN
//     varying space by index (approximation, documented in the header).
//   * CALL/CALLNZ/LOOP/RET/LABEL (SM3 subroutines) are comment-only: the
//     body executes exactly once, straight-line. REP/ENDREP become real
//     GLSL for-loops.
//   * Matrix ops M3x* use the column-dot formulation documented inline.
// ============================================================================

#include "ashes/gpu/d3d9_gles3_shader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace urn::win32::d3d9_gles3 {

// ---------------------------------------------------------------------------
// FNV-1a-64 over token bytes (little-endian image, host-endianness safe).
// ---------------------------------------------------------------------------
uint64_t d3d9_bytecode_hash(const uint32_t* tokens, std::size_t count) {
  uint64_t hash = 14695981039346656037ull; // FNV offset basis
  constexpr uint64_t kPrime = 1099511628211ull;
  if (tokens == nullptr) {
    return hash;
  }
  for (std::size_t i = 0; i < count; ++i) {
    const uint32_t tok = tokens[i];
    for (int b = 0; b < 4; ++b) {
      hash ^= static_cast<uint8_t>((tok >> (8 * b)) & 0xFFu);
      hash *= kPrime;
    }
  }
  return hash;
}

namespace {

std::string hex32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%04x", v);
  return buf;
}

// Format a float as a GLSL literal that always looks like a float.
std::string float_literal(float f) {
  if (!std::isfinite(f)) {
    return (f > 0.0f) ? "1.0e30" : ((f < 0.0f) ? "-1.0e30" : "0.0");
  }
  if (f == 0.0f) {
    return "0.0"; // also normalises -0.0
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(f));
  std::string s(buf);
  if (s.find_first_of(".eE") == std::string::npos) {
    s += ".0";
  }
  if (s[0] == '-') {
    return s; // negative literals are fine inside vec4(...)
  }
  return s;
}

float bits_to_float(uint32_t bits) {
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

struct SrcReg {
  uint32_t reg_type = 0;
  uint32_t reg_num = 0;
  uint32_t swizzle = kSwizzleIdentity;
  uint32_t modifier = 0;
  bool relative = false;
  uint32_t raw = 0;
};

struct DstReg {
  uint32_t reg_type = 0;
  uint32_t reg_num = 0;
  uint32_t write_mask = 0xF;
  uint32_t modifier = 0; // kDstModSat etc.
  uint32_t shift = 0;
  uint32_t raw = 0;
};

class Translator {
 public:
  Translator(const uint32_t* bytecode, std::size_t token_count)
      : bc_(bytecode), count_(token_count) {}

  TranslatedShader run() {
    TranslatedShader& out = out_;
    out.bytecode_hash = d3d9_bytecode_hash(bc_, count_);

    if (bc_ == nullptr || count_ == 0) {
      out.error = "empty bytecode";
      return out;
    }

    const uint32_t header = bc_[0];
    const uint32_t kind = header & 0xFFFF0000u;
    if (kind == 0xFFFE0000u) {
      out.is_pixel = false;
    } else if (kind == 0xFFFF0000u) {
      out.is_pixel = true;
    } else {
      out.error = "bad shader header token " + hex32(header) +
                  " (expected 0xFFFE#### vs / 0xFFFF#### ps)";
      return out;
    }
    out.major_ver = static_cast<uint8_t>((header >> 8) & 0xFFu);
    out.minor_ver = static_cast<uint8_t>(header & 0xFFu);
    if (out.major_ver == 0 || out.major_ver > 3) {
      out.error = "unsupported shader model version " +
                  std::to_string(out.major_ver) + "." +
                  std::to_string(out.minor_ver);
      return out;
    }

    ip_ = 1;
    bool saw_end = false;
    while (ip_ < count_) {
      const std::size_t instr_index = ip_;
      const uint32_t instr = bc_[ip_++];
      const uint32_t opcode = instr & 0xFFFFu;
      const uint32_t instr_mod = (instr >> 16) & 0xFu;

      if (opcode == kOpEnd) {
        saw_end = true;
        break;
      }
      if (opcode == kOpComment) {
        const std::size_t len = (instr >> 16) & 0x7FFFu;
        if (!skip_tokens(len, "comment block")) {
          break;
        }
        continue;
      }
      if (!dispatch(opcode, instr_mod, instr_index)) {
        break; // failure recorded in failed_/out_.error
      }
    }

    if (!failed_ && !saw_end) {
      fail("truncated bytecode: END token not found");
    }

    assemble();
    if (!failed_) {
      out.ok = true;
      out.error.clear();
    }
    return out;
  }

 private:
  // ---- token stream helpers -------------------------------------------------
  void fail(const std::string& msg) {
    if (!failed_) {
      failed_ = true;
      out_.error = msg;
    }
  }

  bool need(std::size_t n, const char* what) {
    if (ip_ + n > count_) {
      fail(std::string("truncated bytecode while reading ") + what +
           " at token " + std::to_string(ip_));
      return false;
    }
    return true;
  }

  bool skip_tokens(std::size_t n, const char* what) {
    if (!need(n, what)) {
      return false;
    }
    ip_ += n;
    return true;
  }

  uint32_t next_token(const char* what) {
    if (ip_ >= count_) {
      fail(std::string("truncated bytecode while reading ") + what);
      return 0;
    }
    return bc_[ip_++];
  }

  SrcReg read_src() {
    SrcReg s;
    s.raw = next_token("source register");
    s.reg_num = s.raw & 0x7FFu;
    s.relative = (s.raw & kSrcRelativeBit) != 0;
    s.swizzle = (s.raw >> 16) & 0xFFu;
    s.modifier = (s.raw >> 24) & 0xFu;
    s.reg_type = (s.raw >> 28) & 0xFu;
    return s;
  }

  DstReg read_dst() {
    DstReg d;
    d.raw = next_token("destination register");
    d.reg_num = d.raw & 0xFFu;
    d.write_mask = (d.raw >> 8) & 0xFu;
    d.shift = (d.raw >> 12) & 0xFu;
    d.modifier = (d.raw >> 16) & 0xFu;
    d.reg_type = (d.raw >> 20) & 0xFu;
    return d;
  }

  // ---- name helpers ---------------------------------------------------------
  static std::string reg_name(const char* prefix, uint32_t n) {
    return std::string(prefix) + std::to_string(n);
  }

  void note_input(uint32_t n) {
    if (n < 32) {
      out_.used_input_mask |= (1u << n);
    }
  }

  void note_const(uint32_t n) {
    any_const_ = true;
    if (n > out_.max_const_float_reg) {
      out_.max_const_float_reg = n;
    }
    // Keep declaration size sane even for garbage-ish operands.
    if (out_.max_const_float_reg > 1023) {
      out_.max_const_float_reg = 1023;
    }
  }

  // ---- source resolution ------------------------------------------------------
  // Returns a parenthesised, swizzle/modifier-applied vec4 expression.
  std::string resolve_src(const SrcReg& s) {
    std::string base;
    switch (s.reg_type) {
      case kSrcRegTemp:
      case 13: // TEMPFLOAT16
        temps_.insert(s.reg_num);
        base = reg_name("r", s.reg_num);
        break;
      case kSrcRegInput:
        note_input(s.reg_num);
        if (out_.is_pixel) {
          ps_inputs_.insert(s.reg_num);
          base = reg_name("v_out", s.reg_num);
        } else {
          vs_inputs_.insert(s.reg_num);
          base = reg_name("a_v", s.reg_num);
        }
        break;
      case kSrcRegConst: {
        note_const(s.reg_num);
        const auto def = defs_.find(s.reg_num);
        const auto shadow = const_shadows_.find(s.reg_num);
        if (def != defs_.end() && !s.relative) {
          base = def->second;
        } else if (shadow != const_shadows_.end() && !s.relative) {
          base = shadow->second;
        } else if (s.relative) {
          addr_used_ = true;
          base = "u_consts[" + std::to_string(s.reg_num) + " + int(a_addr.x)]";
        } else {
          base = "u_consts[" + std::to_string(s.reg_num) + "]";
        }
        break;
      }
      case kSrcRegAddr:
        addr_used_ = true;
        base = "a_addr";
        break;
      case kSrcRegTexture:
        tex_regs_.insert(s.reg_num);
        base = reg_name("t", s.reg_num);
        break;
      case kSrcRegRaOut:
        ra_outs_.insert(s.reg_num);
        base = reg_name("ra", s.reg_num);
        break;
      case kSrcRegAttrOut:
        if (out_.is_pixel) {
          note_input(s.reg_num);
          ps_inputs_.insert(s.reg_num);
        } else {
          vs_outputs_.insert(s.reg_num);
        }
        base = reg_name("v_out", s.reg_num);
        break;
      case kSrcRegConstInt: {
        const auto def = def_ints_.find(s.reg_num);
        if (def != def_ints_.end()) {
          base = def->second;
        } else {
          const_ints_used_.insert(s.reg_num);
          base = "vec4(u_consti[" + std::to_string(s.reg_num) + "])";
        }
        break;
      }
      case kSrcRegColorOut:
        if (out_.is_pixel) {
          frag_color_used_ = true;
          base = (s.reg_num == 0) ? "fragColor" : reg_name("fragColor", s.reg_num);
        } else {
          vs_outputs_.insert(s.reg_num);
          base = reg_name("v_out", s.reg_num);
        }
        break;
      case kSrcRegDepthOut:
        base = "vec4(gl_FragDepth)";
        break;
      case kSrcRegSampler:
      case 15: // SAMPLER1D (SM3 sampler-typed slot)
        if (s.reg_num < 16) {
          out_.used_samplers_mask |= (1u << s.reg_num);
          samplers_used_.insert(s.reg_num);
        }
        base = "vec4(0.0)"; // sampler used as a value operand: not meaningful
        break;
      case kSrcRegConstBool: {
        const auto def = def_bools_.find(s.reg_num);
        if (def != def_bools_.end()) {
          base = def->second;
        } else {
          const_bools_used_.insert(s.reg_num);
          base = "vec4(u_constb[" + std::to_string(s.reg_num) + "] ? 1.0 : 0.0)";
        }
        break;
      }
      case kSrcRegLoop:
        loop_used_ = true;
        base = "a_loop";
        break;
      default:
        base = "vec4(0.0)";
        break;
    }
    return apply_swizzle_modifier("(" + base + ")", s);
  }

  static SrcReg src_with_offset(const SrcReg& s, uint32_t offset) {
    SrcReg r = s;
    r.reg_num = s.reg_num + offset;
    return r;
  }

  std::string apply_swizzle_modifier(const std::string& base, const SrcReg& s) {
    std::string e = base;
    if (s.swizzle != kSwizzleIdentity) {
      static const char kComp[4] = {'x', 'y', 'z', 'w'};
      char picked[5] = {0, 0, 0, 0, 0};
      for (int i = 0; i < 4; ++i) {
        picked[i] = kComp[(s.swizzle >> (2 * i)) & 3u];
      }
      if (picked[0] == picked[1] && picked[1] == picked[2] && picked[2] == picked[3]) {
        e = "vec4(" + e + "." + picked[0] + ")";
      } else {
        e = "vec4(" + e + "." + picked + ")";
      }
    }
    switch (s.modifier) {
      case kSrcModNeg:     e = "(-" + e + ")"; break;
      case kSrcModBias:    e = "(" + e + " - vec4(0.5))"; break;
      case kSrcModBiasNeg: e = "(vec4(0.5) - " + e + ")"; break;
      case kSrcModSign:    e = "(" + e + " * vec4(2.0) - vec4(1.0))"; break;
      case kSrcModSignNeg: e = "(vec4(1.0) - " + e + " * vec4(2.0))"; break;
      case kSrcModComp:    e = "(vec4(1.0) - " + e + ")"; break;
      case kSrcModX2Neg:   e = "(-" + e + " * vec4(2.0))"; break;
      case kSrcModX2:      e = "(" + e + " * vec4(2.0))"; break;
      case kSrcModDz:      e = "(" + e + " / vec4((" + e + ").z))"; break;
      case kSrcModDw:      e = "(" + e + " / vec4((" + e + ").w))"; break;
      case kSrcModAbs:     e = "abs(" + e + ")"; break;
      case kSrcModAbsNeg:  e = "(-abs(" + e + "))"; break;
      case kSrcModNot:     e = "(vec4(1.0) - " + e + ")"; break;
      default: break; // NONE and unknown modifiers pass through unchanged
    }
    return e;
  }

  // ---- destination resolution ---------------------------------------------------
  enum class DstKind { kNormal, kDepth, kIgnored };

  // Resolves the LHS base name for a dest token ("" when ignored/depth).
  std::pair<std::string, DstKind> resolve_dst_base(const DstReg& d) {
    switch (d.reg_type) {
      case kDstRegTemp:
        temps_.insert(d.reg_num);
        return {reg_name("r", d.reg_num), DstKind::kNormal};
      case kDstRegInput: // writing an input reg: keep it in a private local
        vin_locals_.insert(d.reg_num);
        return {reg_name("vin", d.reg_num), DstKind::kNormal};
      case kDstRegOutput:
        if (out_.is_pixel) {
          // PS rarely writes OUTPUT; treat reg 0 as oC0, others as MRT outs.
          frag_color_used_ = true;
          if (d.reg_num == 0) {
            return {"fragColor", DstKind::kNormal};
          }
          mrt_outs_.insert(d.reg_num);
          return {reg_name("fragColor", d.reg_num), DstKind::kNormal};
        }
        if (d.reg_num == 0) { // oPos
          return {"gl_Position", DstKind::kNormal};
        }
        vs_outputs_.insert(d.reg_num - 1); // SM3 generic oK = OUTPUT K+1
        return {reg_name("v_out", d.reg_num - 1), DstKind::kNormal};
      case kDstRegAddr:
        addr_used_ = true;
        return {"a_addr", DstKind::kNormal};
      case kDstRegTexture:
        tex_regs_.insert(d.reg_num);
        return {reg_name("t", d.reg_num), DstKind::kNormal};
      case kDstRegRaOut:
        ra_outs_.insert(d.reg_num);
        return {reg_name("ra", d.reg_num), DstKind::kNormal};
      case kDstRegAttrOut:
        if (!out_.is_pixel) {
          vs_outputs_.insert(d.reg_num); // SM2 oT<reg> <-> PS v<reg>
        } else {
          attr_out_locals_.insert(d.reg_num);
        }
        return {reg_name("v_out", d.reg_num), DstKind::kNormal};
      case kDstRegConst: { // SM3 writes to c<> : shadow in a local
        std::string name = reg_name("cw", d.reg_num);
        const_shadows_[d.reg_num] = name;
        note_const(d.reg_num);
        return {name, DstKind::kNormal};
      }
      case kDstRegConstInt:
        const_int_locals_.insert(d.reg_num);
        return {reg_name("ci", d.reg_num), DstKind::kNormal};
      case kDstRegColorOut:
        if (out_.is_pixel) {
          frag_color_used_ = true;
          if (d.reg_num == 0) {
            return {"fragColor", DstKind::kNormal};
          }
          mrt_outs_.insert(d.reg_num);
          return {reg_name("fragColor", d.reg_num), DstKind::kNormal};
        }
        vs_outputs_.insert(d.reg_num);
        return {reg_name("v_out", d.reg_num), DstKind::kNormal};
      case kDstRegDepthOut:
        return {"", DstKind::kDepth};
      case kDstRegSampler:
        return {"", DstKind::kIgnored};
      case kDstRegConstBool:
        const_bool_locals_.insert(d.reg_num);
        return {reg_name("cb", d.reg_num), DstKind::kNormal};
      case kDstRegLoop:
        loop_used_ = true;
        return {"a_loop", DstKind::kNormal};
      default:
        return {"", DstKind::kIgnored};
    }
  }

  // Emits `base[.mask] = [clamp/shift](expr);` for dest token `d`.
  void emit_assign(const DstReg& d, const std::string& expr) {
    std::string e = expr;
    if (d.modifier == kDstModSat) {
      e = "clamp(" + e + ", 0.0, 1.0)";
    }
    if (d.shift != 0) {
      e = "(" + e + " * " + float_literal(std::ldexp(1.0f, static_cast<int>(d.shift))) + ")";
    }

    const auto [base, kind] = resolve_dst_base(d);
    if (kind == DstKind::kIgnored) {
      body_.push_back("// write to unsupported dest regtype " +
                      std::to_string(d.reg_type) + " dropped: " + e);
      return;
    }
    if (kind == DstKind::kDepth) {
      body_.push_back("gl_FragDepth = (" + e + ").x;");
      return;
    }
    if (base == "gl_Position") {
      gl_position_written_ = true;
    }
    if (base.rfind("fragColor", 0) == 0) {
      frag_color_written_ = true;
    }
    if (d.write_mask == 0) {
      body_.push_back("// zero write mask: " + base + " untouched");
      return;
    }
    if (d.write_mask == 0xF) {
      body_.push_back(base + " = " + e + ";");
      return;
    }
    static const char kComp[4] = {'x', 'y', 'z', 'w'};
    std::string comps;
    for (int i = 0; i < 4; ++i) {
      if (d.write_mask & (1u << i)) {
        comps += kComp[i];
      }
    }
    body_.push_back(base + "." + comps + " = (" + e + ")." + comps + ";");
  }

  void emit_line(const std::string& s) { body_.push_back(s); }

  // ---- operand-count table for comment-skip opcode families -------------------
  // Returns false when the opcode is not in the known table at all.
  static bool known_operand_counts(uint32_t opcode, int& dst_count, int& src_count) {
    dst_count = 1;
    src_count = 1;
    switch (opcode) {
      case kOpCall: src_count = 1; dst_count = 0; return true;
      case kOpCallNz: src_count = 2; dst_count = 0; return true;
      case kOpLoop: dst_count = 1; src_count = 1; return true;
      case kOpLabel: dst_count = 0; src_count = 1; return true;
      case 0x0034: case 0x0035: case 0x0036: case 0x0037: // TEXBEM(L)/REG2AR/REG2GB
      case 0x0038: case 0x0039: case 0x003A: case 0x003B: // TEXM3x2PAD/TEX, M3x3PAD/TEX
      case 0x003D: // TEXM3x3VSPEC
      case 0x0042: case 0x0043: case 0x0044: case 0x0045: // REG2RGB/DP3/DP3TEX/M3x2DEPTH
        dst_count = 1; src_count = 2; return true;
      case 0x003C: // TEXM3x3SPEC
        dst_count = 1; src_count = 3; return true;
      case 0x0049: // TEXLDLP
        dst_count = 1; src_count = 3; return true;
      default: return false;
    }
  }

  // Skips a known-but-untranslated instruction, leaving a GLSL comment.
  bool skip_unsupported(uint32_t opcode) {
    int dst_count = 0;
    int src_count = 0;
    if (!known_operand_counts(opcode, dst_count, src_count)) {
      return false;
    }
    if (!need(static_cast<std::size_t>(dst_count + src_count), "unsupported operands")) {
      return false;
    }
    ip_ += static_cast<std::size_t>(dst_count + src_count);
    emit_line("// unsupported opcode " + hex32(opcode) + " skipped (" +
              std::to_string(dst_count) + " dest, " + std::to_string(src_count) +
              " src token(s))");
    return true;
  }

  // ---- TEXLD family -------------------------------------------------------------
  // Reads coord + sampler src tokens; returns the texture() expression and
  // records sampler usage. sampler src reg_type SAMPLER(10)/SAMPLER1D(15);
  // a TEXTURE-type operand is taken as sampler index = reg number (PS1.x).
  std::string emit_texld(uint32_t opcode, uint32_t instr_mod, const DstReg& dst) {
    (void)dst;
    const SrcReg coord = read_src();
    const SrcReg samp = read_src();
    const std::string coord_expr = resolve_src(coord);

    uint32_t sampler_idx = samp.reg_num;
    if (samp.reg_type == kSrcRegTexture) {
      sampler_idx = samp.reg_num; // PS1.x: texture register doubles as sampler
    }
    if (sampler_idx < 16) {
      out_.used_samplers_mask |= (1u << sampler_idx);
      samplers_used_.insert(sampler_idx);
    }
    // SM3 sampler-type in instruction modifier; only cube (3) changes the
    // emitted GLSL type, everything else is treated as 2D (documented).
    const bool cube = (instr_mod == 3);
    if (cube) {
      sampler_cube_[sampler_idx] = true;
    }
    const std::string samp_name = reg_name("u_tex", sampler_idx);
    const std::string coord_arg = "(" + coord_expr + (cube ? ").xyz)" : ").xy)");

    std::string lod_expr;
    if (opcode == kOpTexLdL || opcode == 0x0049u) { // TEXLDL / TEXLDLP
      const SrcReg lod = read_src();
      lod_expr = resolve_src(lod);
    }
    if (opcode == kOpTexLdB) { // bias operand
      const SrcReg bias = read_src();
      lod_expr = resolve_src(bias);
    }

    std::string call;
    if (opcode == kOpTexLdL || opcode == 0x0049u) {
      call = "textureLod(" + samp_name + ", " + coord_arg + ", (" + lod_expr + ").x)";
    } else if (opcode == kOpTexLdB) {
      call = "texture(" + samp_name + ", " + coord_arg + ", (" + lod_expr + ").x)";
    } else if (opcode == kOpTexLdP) { // projective divide
      call = "texture(" + samp_name + ", (" + coord_expr + ").xy / (" + coord_expr + ").w)";
    } else {
      call = "texture(" + samp_name + ", " + coord_arg + ")";
    }
    return call;
  }

  // ---- main dispatch --------------------------------------------------------------
  bool dispatch(uint32_t opcode, uint32_t instr_mod, std::size_t instr_index) {
    auto dst_src = [this](DstReg& d, SrcReg& a) {
      d = read_dst();
      a = read_src();
    };
    auto dst_two = [this](DstReg& d, SrcReg& a, SrcReg& b) {
      d = read_dst();
      a = read_src();
      b = read_src();
    };
    auto dst_three = [this](DstReg& d, SrcReg& a, SrcReg& b, SrcReg& c) {
      d = read_dst();
      a = read_src();
      b = read_src();
      c = read_src();
    };

    switch (opcode) {
      case kOpNop:
        return true;
      case kOpPhase:
        emit_line("// PHASE");
        return true;
      case kOpEndLoop:
        emit_line("// ENDLOOP (subroutine loops are not emulated)");
        return true;
      case kOpRet:
        emit_line("// RET (subroutines are not emulated)");
        return true;
      case kOpBreak:
        emit_line("break;");
        return true;
      case kOpElse:
        emit_line("} else {");
        return true;
      case kOpEndIf:
      case kOpEndRep:
        emit_line("}");
        return true;

      case kOpMov: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, resolve_src(a));
        return true;
      }
      case kOpAdd: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "(" + resolve_src(a) + " + " + resolve_src(b) + ")");
        return true;
      }
      case kOpSub: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "(" + resolve_src(a) + " - " + resolve_src(b) + ")");
        return true;
      }
      case kOpMul: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "(" + resolve_src(a) + " * " + resolve_src(b) + ")");
        return true;
      }
      case kOpMad: {
        DstReg d; SrcReg a, b, c; dst_three(d, a, b, c);
        emit_assign(d, "(" + resolve_src(a) + " * " + resolve_src(b) + " + " +
                           resolve_src(c) + ")");
        return true;
      }
      case kOpLrp: {
        DstReg d; SrcReg t, a, b; dst_three(d, t, a, b);
        emit_assign(d, "mix(" + resolve_src(a) + ", " + resolve_src(b) + ", " +
                           resolve_src(t) + ")");
        return true;
      }
      case kOpCmp: { // assumed encoding: dst = src0 >= 0 ? src1 : src2 per-component
        DstReg d; SrcReg a, b, c; dst_three(d, a, b, c);
        emit_assign(d, "mix(" + resolve_src(c) + ", " + resolve_src(b) +
                           ", vec4(greaterThanEqual(" + resolve_src(a) +
                           ", vec4(0.0))))");
        return true;
      }
      case kOpCnd: { // PS1.x: dst = src0 == 0 ? src2 : src1 per-component
        DstReg d; SrcReg a, b, c; dst_three(d, a, b, c);
        emit_assign(d, "mix(" + resolve_src(c) + ", " + resolve_src(b) +
                           ", vec4(notEqual(" + resolve_src(a) + ", vec4(0.0))))");
        return true;
      }
      case kOpDp2Add: { // assumed SM2a: dst = dot(src0.xy,src1.xy) + src2
        DstReg d; SrcReg a, b, c; dst_three(d, a, b, c);
        emit_assign(d, "(vec4(dot(" + resolve_src(a) + ".xy, " + resolve_src(b) +
                           ".xy)) + " + resolve_src(c) + ")");
        return true;
      }
      case kOpDp3: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(dot(" + resolve_src(a) + ".xyz, " + resolve_src(b) + ".xyz))");
        return true;
      }
      case kOpDp4: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(dot(" + resolve_src(a) + ", " + resolve_src(b) + "))");
        return true;
      }
      case kOpMin: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "min(" + resolve_src(a) + ", " + resolve_src(b) + ")");
        return true;
      }
      case kOpMax: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "max(" + resolve_src(a) + ", " + resolve_src(b) + ")");
        return true;
      }
      case kOpSlt: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(lessThan(" + resolve_src(a) + ", " + resolve_src(b) + "))");
        return true;
      }
      case kOpSge: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(greaterThanEqual(" + resolve_src(a) + ", " +
                           resolve_src(b) + "))");
        return true;
      }
      case kOpRcp: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "vec4(1.0 / (" + resolve_src(a) + ").x)");
        return true;
      }
      case kOpRsq: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "vec4(inversesqrt((" + resolve_src(a) + ").x))");
        return true;
      }
      case kOpExp:
      case kOpExpP: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "vec4(exp2((" + resolve_src(a) + ").x))");
        return true;
      }
      case kOpLog:
      case kOpLogP: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "vec4(log2((" + resolve_src(a) + ").x))");
        return true;
      }
      case kOpPow: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(pow(max((" + resolve_src(a) + ").x, 0.0), (" +
                           resolve_src(b) + ").x))");
        return true;
      }
      case kOpFrc: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "fract(" + resolve_src(a) + ")");
        return true;
      }
      case kOpAbs: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "abs(" + resolve_src(a) + ")");
        return true;
      }
      case kOpSgn: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, "sign(" + resolve_src(a) + ")");
        return true;
      }
      case kOpNrm: { // xyz = normalized vector, w = original length
        DstReg d; SrcReg a; dst_src(d, a);
        const std::string s = resolve_src(a);
        emit_assign(d, "vec4(normalize(" + s + ".xyz), length(" + s + ".xyz))");
        return true;
      }
      case kOpSin:
      case kOpSinCos: { // D3D9 SIN: x=sin, y=cos (z/w repeat for mask friendliness)
        DstReg d; SrcReg a; dst_src(d, a);
        const std::string s = resolve_src(a);
        emit_assign(d, "vec4(sin(" + s + ".x), cos(" + s + ".x), sin(" + s +
                           ".x), cos(" + s + ".x))");
        return true;
      }
      case kOpCos: { // D3D9 COS: x=cos, y=-sin
        DstReg d; SrcReg a; dst_src(d, a);
        const std::string s = resolve_src(a);
        emit_assign(d, "vec4(cos(" + s + ".x), -sin(" + s + ".x), cos(" + s +
                           ".x), -sin(" + s + ".x))");
        return true;
      }
      case kOpCrs: {
        DstReg d; SrcReg a, b; dst_two(d, a, b);
        emit_assign(d, "vec4(cross(" + resolve_src(a) + ".xyz, " + resolve_src(b) +
                           ".xyz), 0.0)");
        return true;
      }
      case kOpDst: { // dst = (1, src.y*src.z, src.y, src.z)
        DstReg d; SrcReg a; dst_src(d, a);
        const std::string s = resolve_src(a);
        emit_assign(d, "vec4(1.0, " + s + ".y * " + s + ".z, " + s + ".y, " + s + ".z)");
        return true;
      }
      case kOpLit: { // D3D9 lighting polynomial (see d3d9 docs `lit`)
        DstReg d; SrcReg a; dst_src(d, a);
        const std::string s = resolve_src(a);
        emit_assign(d, "vec4(1.0, max(" + s + ".x, 0.0), (" + s + ".x > 0.0 ? pow(max(" +
                           s + ".y, 0.0), " + s + ".z) : 0.0), 1.0)");
        return true;
      }
      case kOpM4x4:
      case kOpM4x3:
      case kOpM3x4:
      case kOpM3x3:
      case kOpM3x2: {
        DstReg d; SrcReg a, m; dst_two(d, a, m);
        const std::string v = resolve_src(a);
        std::string row[4];
        for (int i = 0; i < 4; ++i) {
          row[i] = resolve_src(src_with_offset(m, static_cast<uint32_t>(i)));
        }
        std::string e;
        if (opcode == kOpM4x4) {
          e = "vec4(dot(" + v + ", " + row[0] + "), dot(" + v + ", " + row[1] +
              "), dot(" + v + ", " + row[2] + "), dot(" + v + ", " + row[3] + "))";
        } else if (opcode == kOpM4x3) {
          e = "vec4(dot(" + v + ", " + row[0] + "), dot(" + v + ", " + row[1] +
              "), dot(" + v + ", " + row[2] + "), " + v + ".w)";
        } else if (opcode == kOpM3x4) {
          // dst.<comp> = dot(src.xyz, vec3(row0.<comp>, row1.<comp>, row2.<comp>))
          e = "vec4(";
          static const char kComp[4] = {'x', 'y', 'z', 'w'};
          for (int c = 0; c < 4; ++c) {
            if (c) e += ", ";
            e += "dot(" + v + ".xyz, vec3(" + row[0] + "." + kComp[c] + ", " + row[1] +
                 "." + kComp[c] + ", " + row[2] + "." + kComp[c] + "))";
          }
          e += ")";
        } else if (opcode == kOpM3x3) {
          e = "vec4(";
          static const char kComp[3] = {'x', 'y', 'z'};
          for (int c = 0; c < 3; ++c) {
            if (c) e += ", ";
            e += "dot(" + v + ".xyz, vec3(" + row[0] + "." + kComp[c] + ", " + row[1] +
                 "." + kComp[c] + ", " + row[2] + "." + kComp[c] + "))";
          }
          e += ", " + v + ".w)";
        } else { // M3x2
          e = "vec4(dot(" + v + ".xyz, vec3(" + row[0] + ".x, " + row[1] + ".x, " +
              row[2] + ".x)), dot(" + v + ".xyz, vec3(" + row[0] + ".y, " + row[1] +
              ".y, " + row[2] + ".y)), " + v + ".z, " + v + ".w)";
        }
        emit_assign(d, e);
        return true;
      }
      case kOpTexLd:
      case kOpTexLdL:
      case kOpTexLdB:
      case kOpTexLdP:
      case 0x0049: // TEXLDLP (projective + lod)
      case kOpTex: {
        DstReg d = read_dst();
        emit_assign(d, emit_texld(opcode == kOpTex ? kOpTexLd : opcode, instr_mod, d));
        return true;
      }
      case kOpTexKill: {
        const SrcReg a = read_src();
        emit_line("if (!any(notEqual(" + resolve_src(a) + ".xyz, vec3(0.0)))) discard;");
        return true;
      }
      case kOpMova: {
        DstReg d; SrcReg a; dst_src(d, a);
        emit_assign(d, resolve_src(a));
        return true;
      }
      case kOpIf: {
        const SrcReg a = read_src();
        emit_line("if ((" + resolve_src(a) + ").x != 0.0) {");
        return true;
      }
      case kOpIfC: {
        const SrcReg a = read_src();
        const SrcReg b = read_src();
        // Instruction modifier: 0=GT 1=GE 2=EQ 3=NE (LT/LE are compiler-negated)
        const char* cmp = ">";
        if (instr_mod == 1) cmp = ">=";
        else if (instr_mod == 2) cmp = "==";
        else if (instr_mod == 3) cmp = "!=";
        emit_line("if ((" + resolve_src(a) + ").x " + cmp + " (" + resolve_src(b) + ").x) {");
        return true;
      }
      case kOpBreakC: {
        const SrcReg a = read_src();
        emit_line("if ((" + resolve_src(a) + ").x != 0.0) break;");
        return true;
      }
      case kOpRep: {
        const SrcReg a = read_src();
        const std::string var = "_rep" + std::to_string(rep_counter_++);
        emit_line("for (int " + var + " = 0; " + var + " < int((" + resolve_src(a) +
                  ").x); ++" + var + ") {");
        return true;
      }
      case kOpDcl: {
        const DstReg d = read_dst();
        // Single-token DCL assumption (see header): record declarations so
        // the assembler emits matching attributes/varyings/samplers.
        switch (d.reg_type) {
          case kDstRegSampler:
            if (d.reg_num < 16) {
              out_.used_samplers_mask |= (1u << d.reg_num);
              samplers_used_.insert(d.reg_num);
            }
            emit_line("// DCL sampler s" + std::to_string(d.reg_num));
            break;
          case kDstRegInput:
            note_input(d.reg_num);
            if (out_.is_pixel) ps_inputs_.insert(d.reg_num);
            else vs_inputs_.insert(d.reg_num);
            emit_line("// DCL input " + std::to_string(d.reg_num));
            break;
          case kDstRegOutput:
            if (!out_.is_pixel && d.reg_num >= 1) vs_outputs_.insert(d.reg_num - 1);
            emit_line("// DCL output " + std::to_string(d.reg_num));
            break;
          case kDstRegAttrOut:
            if (!out_.is_pixel) vs_outputs_.insert(d.reg_num);
            emit_line("// DCL attrout " + std::to_string(d.reg_num));
            break;
          case kDstRegColorOut:
            if (out_.is_pixel) {
              frag_color_used_ = true;
              if (d.reg_num > 0) mrt_outs_.insert(d.reg_num);
            }
            emit_line("// DCL colorout " + std::to_string(d.reg_num));
            break;
          default:
            emit_line("// DCL regtype " + std::to_string(d.reg_type) + " reg " +
                      std::to_string(d.reg_num));
            break;
        }
        return true;
      }
      case kOpDef: {
        const DstReg d = read_dst();
        if (!need(4, "DEF constants")) return false;
        float vals[4];
        for (int i = 0; i < 4; ++i) {
          vals[i] = bits_to_float(next_token("DEF constant"));
        }
        const std::string lit = "vec4(" + float_literal(vals[0]) + ", " +
                                float_literal(vals[1]) + ", " + float_literal(vals[2]) +
                                ", " + float_literal(vals[3]) + ")";
        if (d.reg_type == kDstRegConst || d.reg_type == kDstRegOutput ||
            d.reg_type == kSrcRegConst) {
          // NB: dest CONST is 7 in the dest enum; accept 2 defensively too.
          defs_[d.reg_num] = lit;
          note_const(d.reg_num);
        }
        emit_line("// DEF c" + std::to_string(d.reg_num) + " = " + lit);
        return true;
      }
      case kOpDefB: {
        const DstReg d = read_dst();
        const uint32_t v = next_token("DEFB constant");
        def_bools_[d.reg_num] = (v != 0) ? "vec4(1.0)" : "vec4(0.0)";
        emit_line("// DEFB b" + std::to_string(d.reg_num) + " = " +
                  std::string(v != 0 ? "true" : "false"));
        return true;
      }
      case kOpDefI: {
        const DstReg d = read_dst();
        if (!need(4, "DEFI constants")) return false;
        std::string lit = "vec4(";
        for (int i = 0; i < 4; ++i) {
          const int32_t iv = static_cast<int32_t>(next_token("DEFI constant"));
          if (i) lit += ", ";
          lit += float_literal(static_cast<float>(iv));
        }
        lit += ")";
        def_ints_[d.reg_num] = lit;
        emit_line("// DEFI i" + std::to_string(d.reg_num) + " = " + lit);
        return true;
      }
      default: {
        if (skip_unsupported(opcode)) {
          return true;
        }
        fail("unsupported opcode " + hex32(opcode) + " at token " +
             std::to_string(instr_index) + "; cannot resynchronise");
        return false;
      }
    }
  }

  // ---- assembly ---------------------------------------------------------------
  static void append_locals(std::ostringstream& ss, const std::set<uint32_t>& regs,
                            const char* prefix) {
    for (uint32_t n : regs) {
      ss << "  vec4 " << prefix << n << " = vec4(0.0);\n";
    }
  }

  void assemble() {
    std::ostringstream ss;
    ss << "#version 300 es\n";
    ss << "precision highp float;\n";

    if (!out_.is_pixel) {
      for (uint32_t n : vs_inputs_) {
        ss << "layout(location = " << n << ") in vec4 a_v" << n << ";\n";
      }
      for (uint32_t n : vs_outputs_) {
        ss << "layout(location = " << n << ") out vec4 v_out" << n << ";\n";
      }
    } else {
      for (uint32_t n : ps_inputs_) {
        ss << "layout(location = " << n << ") in vec4 v_out" << n << ";\n";
      }
      if (frag_color_used_) {
        ss << "layout(location = 0) out vec4 fragColor;\n";
      }
      for (uint32_t n : mrt_outs_) {
        ss << "layout(location = " << n << ") out vec4 fragColor" << n << ";\n";
      }
    }

    if (any_const_) {
      uint32_t size = out_.max_const_float_reg + 1;
      if (size == 0) size = 1;
      if (size > 1024) size = 1024;
      ss << "uniform vec4 u_consts[" << size << "];\n";
    }
    for (uint32_t n : samplers_used_) {
      const bool cube = sampler_cube_.count(n) != 0 && sampler_cube_.at(n);
      ss << "uniform " << (cube ? "samplerCube " : "sampler2D ") << "u_tex" << n << ";\n";
    }
    if (!const_ints_used_.empty()) {
      const uint32_t size = *const_ints_used_.rbegin() + 1;
      ss << "uniform ivec4 u_consti[" << size << "];\n";
    }
    if (!const_bools_used_.empty()) {
      const uint32_t size = *const_bools_used_.rbegin() + 1;
      ss << "uniform bool u_constb[" << size << "];\n";
    }

    ss << "\nvoid main() {\n";
    append_locals(ss, temps_, "r");
    append_locals(ss, tex_regs_, "t");
    append_locals(ss, ra_outs_, "ra");
    append_locals(ss, vin_locals_, "vin");
    append_locals(ss, attr_out_locals_, "ao");
    append_locals(ss, const_int_locals_, "ci");
    append_locals(ss, const_bool_locals_, "cb");
    for (const auto& kv : const_shadows_) {
      ss << "  vec4 " << kv.second << " = vec4(0.0);\n";
    }
    if (addr_used_) {
      ss << "  vec4 a_addr = vec4(0.0);\n";
    }
    if (loop_used_) {
      ss << "  vec4 a_loop = vec4(0.0);\n";
    }

    for (const std::string& line : body_) {
      ss << "  " << line << "\n";
    }

    if (!out_.is_pixel && gl_position_written_) {
      // D3D9 clip Z is [0,w]; GLES clip Z is [-w,w].
      ss << "  gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;\n";
    }
    if (out_.is_pixel && frag_color_used_ && !frag_color_written_) {
      ss << "  fragColor = vec4(0.0, 0.0, 0.0, 1.0);\n";
    }
    ss << "}\n";
    out_.glsl_source = ss.str();
  }

  const uint32_t* bc_ = nullptr;
  std::size_t count_ = 0;
  std::size_t ip_ = 0;
  bool failed_ = false;

  TranslatedShader out_{};
  std::vector<std::string> body_;

  std::set<uint32_t> temps_, tex_regs_, ra_outs_, vin_locals_, attr_out_locals_;
  std::set<uint32_t> const_int_locals_, const_bool_locals_;
  std::set<uint32_t> vs_inputs_, vs_outputs_, ps_inputs_, mrt_outs_;
  std::set<uint32_t> samplers_used_, const_ints_used_, const_bools_used_;
  std::map<uint32_t, bool> sampler_cube_;
  std::unordered_map<uint32_t, std::string> defs_, def_ints_, def_bools_;
  std::map<uint32_t, std::string> const_shadows_;

  bool any_const_ = false;
  bool addr_used_ = false;
  bool loop_used_ = false;
  bool frag_color_used_ = false;
  bool frag_color_written_ = false;
  bool gl_position_written_ = false;
  int rep_counter_ = 0;
};

} // namespace

TranslatedShader translate_d3d9_bytecode_to_gles3(const uint32_t* bytecode,
                                                  std::size_t token_count) {
  Translator translator(bytecode, token_count);
  return translator.run();
}

TranslatedShader translate_d3d9_bytecode_to_gles3(const uint32_t* bytecode) {
  if (bytecode == nullptr) {
    TranslatedShader out;
    out.error = "null bytecode pointer";
    return out;
  }
  std::size_t count = kMaxShaderTokensScan;
  for (std::size_t i = 1; i < kMaxShaderTokensScan; ++i) {
    const uint32_t tok = bytecode[i];
    if ((tok & 0xFFFFu) == kOpEnd && (tok >> 16) == 0) {
      count = i + 1; // include the END token itself
      break;
    }
  }
  return translate_d3d9_bytecode_to_gles3(bytecode, count);
}

} // namespace urn::win32::d3d9_gles3
