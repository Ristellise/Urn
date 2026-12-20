#pragma once
// ============================================================================
// d3d9_gles3_shader.hpp -- standalone D3D9 (DXSO) bytecode -> GLSL ES 3.00
// translator for the Urn lightweight GLES3 D3D9 backend (Phase 3).
//
// This header is intentionally self-contained (no GlDevice9 / GL includes):
// the translator produces GLSL source plus usage metadata, and the device
// layer (main-agent wiring) owns compilation, program caching and uniform
// uploads. See the integration notes at the bottom of this comment.
//
// ----------------------------------------------------------------------------
// Assumed DXSO bit layout (d3d9shader.h / d3d9types.h, D3DSHADER token types)
// ----------------------------------------------------------------------------
// Token 0 (shader header):
//   bits 16-31 : 0xFFFE = vertex shader, 0xFFFF = pixel shader
//                (D3DVS_VERSION / D3DPS_VERSION macros)
//   bits  8-15 : major version        bits 0-7 : minor version
//   e.g. vs_2_0 = 0xFFFE0200, ps_3_0 = 0xFFFF0300. SM 1.x uses the same masks.
//
// Instruction token (D3DSHADERINSTRUCTION):
//   bits  0-15 : opcode (D3DSHADERINSTRUCTIONOP, low 16 bits)
//   bits 16-19 : instruction modifier (IFC compare op; TEXLD* sampler type)
//   bits 20-31 : reserved
//   Opcodes used here: NOP=0x00 MOV=0x01 ADD=0x02 SUB=0x03 MAD=0x04 MUL=0x05
//   RCP=0x06 RSQ=0x07 DP3=0x08 DP4=0x09 MIN=0x0A MAX=0x0B SLT=0x0C SGE=0x0D
//   EXP=0x0E LOG=0x0F LIT=0x10 DST=0x11 LRP=0x12 FRC=0x13 M4x4=0x14 M4x3=0x15
//   M3x4=0x16 M3x3=0x17 M3x2=0x18 CALL=0x19 CALLNZ=0x1A LOOP=0x1B RET=0x1C
//   ENDLOOP=0x1D LABEL=0x1E DCL=0x1F POW=0x20 CRS=0x21 SGN=0x22 ABS=0x23
//   NRM=0x24 SIN=0x25 COS=0x26 REP=0x27 ENDREP=0x28 IF=0x29 IFC=0x2A ELSE=0x2B
//   ENDIF=0x2C BREAK=0x2D BREAKC=0x2E MOVA=0x2F DEFB=0x30 DEFI=0x31
//   TEXKILL=0x32 TEX=0x33 (PS1.x TEX* family 0x33-0x45 handled as comment-skip
//   except TEX/TEXLD/TEXLDL/TEXLDB/TEXLDP) EXPP=0x3E LOGP=0x3F CND=0x40
//   DEF=0x41 TEXLDL=0x46 TEXLDP=0x47 TEXLDB=0x48 TEXLDLP=0x49 TEXLD=0x4A
//   PHASE=0x4C COMMENT=0xFFFE END=0xFFFF.
//   CMP / DP2ADD / SINCOS have no slot in the classic enum above; this
//   translator accepts them at the assumed extension values CMP=0x4D,
//   DP2ADD=0x4E, SINCOS=0x4F (DP2ADD is the SM2a/ATI extension). VERIFY these
//   three values against d3d9types.h before relying on real CMP/DP2ADD
//   shaders; everything else follows the standard enum.
//
// Destination register token (D3DDESTPARAMETER):
//   bits  0-7  : register number
//   bits  8-11 : write mask (.xyzw bits, bit8=x .. bit11=w)
//   bits 12-15 : dest shift (result *= 2^shift; SM1.x-ism, honoured here)
//   bits 16-19 : dest modifier (0=none, 1=_sat)
//   bits 20-23 : dest register type (D3DDESTREGTYPE):
//                TEMP=0 INPUT=1 OUTPUT=2 ADDR=3 TEXTURE=4 RAOUT=5
//                ATTROUT=6 CONST=7 CONSTINT=8 COLOROUT=9 DEPTHOUT=10
//                SAMPLER=11 CONSTBOOL=12 LOOP=13
//   bits 24-31 : reserved (DCL on INPUT also treats bits 24-31 / 16-23 as a
//                usage/usage-index hint; unused by this translator)
//
// Source register token (D3DSRCPARAMETER):
//   bits  0-10 : register number
//   bit     13 : relative addressing (register number is offset from aL.x
//                for CONST -- implemented for c[] reads)
//   bits 16-23 : swizzle, 2 bits/component: x=(tok>>16)&3, y=(tok>>18)&3,
//                z=(tok>>20)&3, w=(tok>>22)&3 (0xE4 = identity .xyzw)
//   bits 24-27 : src modifier (D3DSHADERREGMODIFIER):
//                NONE=0 NEG=1 BIAS=2 BIASNEG=3 SIGN=4 SIGNNEG=5 COMP=6
//                X2NEG=7 X2=8 DZ=9 DW=10 ABS=11 ABSNEG=12 NOT=13
//   bits 28-31 : src register type (D3DSRCREGTYPE):
//                TEMP=0 INPUT=1 CONST=2 ADDR=3 TEXTURE=4 RAOUT=5
//                ATTROUT=6 CONSTINT=7 COLOROUT=8 DEPTHOUT=9 SAMPLER=10
//                CONSTBOOL=11 LOOP=12 TEMPFLOAT16=13 DEFER=14 SAMPLER1D=15
//   NOTE the asymmetry at value 2: src 2 = CONST, dest 2 = OUTPUT.
//
// COMMENT token: opcode 0xFFFE, length = (tok>>16)&0x7FFF DWORDs follow.
// DEF: dest token + 4 float DWORDs. DEFI: dest + 4 int DWORDs.
// DEFB: dest + 1 DWORD.  DCL: ONE dest token follows the instruction token
//   (assumed format; see limitation note in the .cpp).
//
// ----------------------------------------------------------------------------
// GLSL ES 3.00 conventions emitted by the translator (for the device layer)
// ----------------------------------------------------------------------------
//   * "#version 300 es" + "precision highp float;"
//   * Float constants: uniform vec4 u_consts[N];  N = highest cN used + 1
//     (DEF-defined constants are inlined as literals instead). Upload the
//     guest c registers linearly into u_consts.
//   * Int/bool constants (only if referenced): uniform ivec4 u_consti[N],
//     uniform bool u_constb[N].
//   * Samplers: uniform sampler2D u_texN (samplerCube when a TEXLD on that
//     sampler carries cube type). Bind sampler N to texture unit N and set
//     u_texN = N for every bit set in used_samplers_mask.
//   * VS inputs:  layout(location = N) in  vec4 a_vN;   (N = vN index)
//   * VS outputs: layout(location = N) out vec4 v_outN;
//       OUTPUT reg 0 -> gl_Position (oPos). SM3 generic oK -> v_outK
//       (encoded as OUTPUT reg K+1). SM2 ATTROUT oTK -> v_outK.
//       SM2 OUTPUT regs 1.. (oD0/oD1/oFog...) also map to v_out<reg-1>;
//       SM2oD/oT linkage by index is therefore approximated (documented).
//   * PS inputs:  layout(location = N) in  vec4 v_outN;  (matches VS outs)
//   * PS outputs: layout(location = 0) out vec4 fragColor; for COLOROUT 0
//     (oC0); COLOROUT K>0 -> layout(location=K) out vec4 fragColorK (MRT).
//     DEPTHOUT -> gl_FragDepth.
//   * VS epilogue (if gl_Position written): the D3D [0,1] -> GL [-1,1] Z
//     fixup  gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;
//   * Temps rN/tN/raN etc. are zero-initialised locals declared in main().
//
// Heading towards integration (main agent): compile glsl_source with
// glCreateShader(GL_VERTEX/FRAGMENT_SHADER), size the constant upload from
// max_const_float_reg, bind vertex attrib locations by a_vN index / declared
// locations, bind samplers from used_samplers_mask, and key the program
// cache on bytecode_hash (FNV-1a-64 over the token stream).
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string>

namespace urn::win32::d3d9_gles3 {

// ---- Caps advertising (mirror into D3DCAPS9 ShaderVersion fields) ----------
inline constexpr uint32_t kD3DVS_VERSION_1_1 = 0xFFFE0101u;
inline constexpr uint32_t kD3DVS_VERSION_2_0 = 0xFFFE0200u;
inline constexpr uint32_t kD3DVS_VERSION_2_A = 0xFFFE02FFu; // minor 0xFF = 2.x swizzle ae
inline constexpr uint32_t kD3DVS_VERSION_3_0 = 0xFFFE0300u;
inline constexpr uint32_t kD3DPS_VERSION_1_4 = 0xFFFF0104u;
inline constexpr uint32_t kD3DPS_VERSION_2_0 = 0xFFFF0200u;
inline constexpr uint32_t kD3DPS_VERSION_2_A = 0xFFFF02FFu;
inline constexpr uint32_t kD3DPS_VERSION_3_0 = 0xFFFF0300u;

inline constexpr uint32_t kMaxVsConstFloats = 256;  // SM3.0 vs_3_0 limit
inline constexpr uint32_t kMaxPsConstFloats = 224;  // SM3.0 ps_3_0 limit
inline constexpr uint32_t kMaxSamplers = 16;        // s0..s15 tracked in mask
inline constexpr uint32_t kMaxTemps = 32;           // r0..r31 (SM2.x)
inline constexpr uint32_t kMaxShaderTokensScan = 8192; // cap for unsized scan

inline constexpr uint32_t d3d9_vs_version(uint32_t major, uint32_t minor) {
  return 0xFFFE0000u | ((major & 0xFFu) << 8) | (minor & 0xFFu);
}
inline constexpr uint32_t d3d9_ps_version(uint32_t major, uint32_t minor) {
  return 0xFFFF0000u | ((major & 0xFFu) << 8) | (minor & 0xFFu);
}

// ---- Token construction helpers (for tests / self-tests) ---------------------
inline constexpr uint32_t d3d9_instr_token(uint32_t opcode, uint32_t instr_modifier = 0) {
  return (opcode & 0xFFFFu) | ((instr_modifier & 0xFu) << 16);
}
inline constexpr uint32_t d3d9_dest_token(uint32_t reg_type, uint32_t reg_num,
                                         uint32_t write_mask = 0xFu,
                                         uint32_t dest_modifier = 0,
                                         uint32_t dest_shift = 0) {
  return (reg_num & 0xFFu) | ((write_mask & 0xFu) << 8) | ((dest_shift & 0xFu) << 12) |
         ((dest_modifier & 0xFu) << 16) | ((reg_type & 0xFu) << 20);
}
inline constexpr uint32_t d3d9_src_token(uint32_t reg_type, uint32_t reg_num,
                                        uint32_t swizzle = 0xE4u, // .xyzw identity
                                        uint32_t src_modifier = 0) {
  return (reg_num & 0x7FFu) | ((swizzle & 0xFFu) << 16) | ((src_modifier & 0xFu) << 24) |
         ((reg_type & 0xFu) << 28);
}

// ---- Opcodes (classic D3DSHADERINSTRUCTIONOP + assumed SM2a extensions) -----
inline constexpr uint32_t kOpNop = 0x0000u;
inline constexpr uint32_t kOpMov = 0x0001u;
inline constexpr uint32_t kOpAdd = 0x0002u;
inline constexpr uint32_t kOpSub = 0x0003u;
inline constexpr uint32_t kOpMad = 0x0004u;
inline constexpr uint32_t kOpMul = 0x0005u;
inline constexpr uint32_t kOpRcp = 0x0006u;
inline constexpr uint32_t kOpRsq = 0x0007u;
inline constexpr uint32_t kOpDp3 = 0x0008u;
inline constexpr uint32_t kOpDp4 = 0x0009u;
inline constexpr uint32_t kOpMin = 0x000Au;
inline constexpr uint32_t kOpMax = 0x000Bu;
inline constexpr uint32_t kOpSlt = 0x000Cu;
inline constexpr uint32_t kOpSge = 0x000Du;
inline constexpr uint32_t kOpExp = 0x000Eu;
inline constexpr uint32_t kOpLog = 0x000Fu;
inline constexpr uint32_t kOpLit = 0x0010u;
inline constexpr uint32_t kOpDst = 0x0011u;
inline constexpr uint32_t kOpLrp = 0x0012u;
inline constexpr uint32_t kOpFrc = 0x0013u;
inline constexpr uint32_t kOpM4x4 = 0x0014u;
inline constexpr uint32_t kOpM4x3 = 0x0015u;
inline constexpr uint32_t kOpM3x4 = 0x0016u;
inline constexpr uint32_t kOpM3x3 = 0x0017u;
inline constexpr uint32_t kOpM3x2 = 0x0018u;
inline constexpr uint32_t kOpCall = 0x0019u;
inline constexpr uint32_t kOpCallNz = 0x001Au;
inline constexpr uint32_t kOpLoop = 0x001Bu;
inline constexpr uint32_t kOpRet = 0x001Cu;
inline constexpr uint32_t kOpEndLoop = 0x001Du;
inline constexpr uint32_t kOpLabel = 0x001Eu;
inline constexpr uint32_t kOpDcl = 0x001Fu;
inline constexpr uint32_t kOpPow = 0x0020u;
inline constexpr uint32_t kOpCrs = 0x0021u;
inline constexpr uint32_t kOpSgn = 0x0022u;
inline constexpr uint32_t kOpAbs = 0x0023u;
inline constexpr uint32_t kOpNrm = 0x0024u;
inline constexpr uint32_t kOpSin = 0x0025u;
inline constexpr uint32_t kOpCos = 0x0026u;
inline constexpr uint32_t kOpRep = 0x0027u;
inline constexpr uint32_t kOpEndRep = 0x0028u;
inline constexpr uint32_t kOpIf = 0x0029u;
inline constexpr uint32_t kOpIfC = 0x002Au;
inline constexpr uint32_t kOpElse = 0x002Bu;
inline constexpr uint32_t kOpEndIf = 0x002Cu;
inline constexpr uint32_t kOpBreak = 0x002Du;
inline constexpr uint32_t kOpBreakC = 0x002Eu;
inline constexpr uint32_t kOpMova = 0x002Fu;
inline constexpr uint32_t kOpDefB = 0x0030u;
inline constexpr uint32_t kOpDefI = 0x0031u;
inline constexpr uint32_t kOpTexKill = 0x0032u;
inline constexpr uint32_t kOpTex = 0x0033u;
inline constexpr uint32_t kOpExpP = 0x003Eu;
inline constexpr uint32_t kOpLogP = 0x003Fu;
inline constexpr uint32_t kOpCnd = 0x0040u;
inline constexpr uint32_t kOpDef = 0x0041u;
inline constexpr uint32_t kOpTexLdL = 0x0046u;
inline constexpr uint32_t kOpTexLdP = 0x0047u;
inline constexpr uint32_t kOpTexLdB = 0x0048u;
inline constexpr uint32_t kOpTexLd = 0x004Au;
inline constexpr uint32_t kOpPhase = 0x004Cu;
inline constexpr uint32_t kOpCmp = 0x004Du;    // assumed extension slot (verify!)
inline constexpr uint32_t kOpDp2Add = 0x004Eu; // assumed SM2a extension (verify!)
inline constexpr uint32_t kOpSinCos = 0x004Fu; // assumed extension slot (verify!)
inline constexpr uint32_t kOpComment = 0xFFFEu;
inline constexpr uint32_t kOpEnd = 0xFFFFu;

// ---- Register types ----------------------------------------------------------
inline constexpr uint32_t kSrcRegTemp = 0;
inline constexpr uint32_t kSrcRegInput = 1;
inline constexpr uint32_t kSrcRegConst = 2;
inline constexpr uint32_t kSrcRegAddr = 3;
inline constexpr uint32_t kSrcRegTexture = 4;
inline constexpr uint32_t kSrcRegRaOut = 5;
inline constexpr uint32_t kSrcRegAttrOut = 6;
inline constexpr uint32_t kSrcRegConstInt = 7;
inline constexpr uint32_t kSrcRegColorOut = 8;
inline constexpr uint32_t kSrcRegDepthOut = 9;
inline constexpr uint32_t kSrcRegSampler = 10;
inline constexpr uint32_t kSrcRegConstBool = 11;
inline constexpr uint32_t kSrcRegLoop = 12;

inline constexpr uint32_t kDstRegTemp = 0;
inline constexpr uint32_t kDstRegInput = 1;
inline constexpr uint32_t kDstRegOutput = 2;
inline constexpr uint32_t kDstRegAddr = 3;
inline constexpr uint32_t kDstRegTexture = 4;
inline constexpr uint32_t kDstRegRaOut = 5;
inline constexpr uint32_t kDstRegAttrOut = 6;
inline constexpr uint32_t kDstRegConst = 7;
inline constexpr uint32_t kDstRegConstInt = 8;
inline constexpr uint32_t kDstRegColorOut = 9;
inline constexpr uint32_t kDstRegDepthOut = 10;
inline constexpr uint32_t kDstRegSampler = 11;
inline constexpr uint32_t kDstRegConstBool = 12;
inline constexpr uint32_t kDstRegLoop = 13;

// ---- Src modifiers -----------------------------------------------------------
inline constexpr uint32_t kSrcModNone = 0;
inline constexpr uint32_t kSrcModNeg = 1;
inline constexpr uint32_t kSrcModBias = 2;
inline constexpr uint32_t kSrcModBiasNeg = 3;
inline constexpr uint32_t kSrcModSign = 4;
inline constexpr uint32_t kSrcModSignNeg = 5;
inline constexpr uint32_t kSrcModComp = 6;
inline constexpr uint32_t kSrcModX2Neg = 7;
inline constexpr uint32_t kSrcModX2 = 8;
inline constexpr uint32_t kSrcModDz = 9;
inline constexpr uint32_t kSrcModDw = 10;
inline constexpr uint32_t kSrcModAbs = 11;
inline constexpr uint32_t kSrcModAbsNeg = 12;
inline constexpr uint32_t kSrcModNot = 13;

inline constexpr uint32_t kDstModSat = 1;
inline constexpr uint32_t kSwizzleIdentity = 0xE4u; // x,y,z,w
inline constexpr uint32_t kSrcRelativeBit = 0x2000u; // bit 13 of src token

// ---- Result ------------------------------------------------------------------
struct TranslatedShader {
  bool ok = false;
  bool is_pixel = false;
  uint8_t major_ver = 0;
  uint8_t minor_ver = 0;
  std::string glsl_source;
  uint32_t used_samplers_mask = 0;   // bitmask s0..s15 (TEXLD/DCL samplers)
  uint32_t max_const_float_reg = 0;  // highest cN referenced (incl. DEF)
  uint32_t used_input_mask = 0;      // v0..v31 referenced (VS attr / PS in)
  uint64_t bytecode_hash = 0;        // FNV-1a-64 over all input tokens
  std::string error;                 // empty on success; reason when !ok
};

// Sized overload: token_count is authoritative (preferred).
TranslatedShader translate_d3d9_bytecode_to_gles3(const uint32_t* bytecode,
                                                  std::size_t token_count);
// Unsized overload: scans for the END token (capped at kMaxShaderTokensScan).
TranslatedShader translate_d3d9_bytecode_to_gles3(const uint32_t* bytecode);

// FNV-1a-64 over the little-endian byte image of `count` DWORD tokens.
uint64_t d3d9_bytecode_hash(const uint32_t* tokens, std::size_t count);

} // namespace urn::win32::d3d9_gles3
