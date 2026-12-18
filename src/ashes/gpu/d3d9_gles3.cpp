#include "ashes/gpu/d3d9_gles3_internal.hpp"
#include "ashes/wm/wm_core.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace urn::win32::d3d9_gles3 {

namespace {

struct GlVert {
  float pos[4]; // x, y, z, rhw_or_w
  float col[4]; // r, g, b, a
  float uv0[2];
  float uv1[2];
};

static const char* kVertSrc =
#ifdef __ANDROID__
    "#version 300 es\n"
    "precision highp float;\n"
#else
    "#version 330 core\n"
#endif
    "layout(location=0) in vec4 aPos;\n"
    "layout(location=1) in vec4 aCol;\n"
    "layout(location=2) in vec2 aUv0;\n"
    "layout(location=3) in vec2 aUv1;\n"
    "uniform int uTransformed;\n"
    "uniform vec4 uVp; // x, y, w, h\n"
    "uniform mat4 uMvp;\n"
    "out vec4 vCol;\n"
    "out vec2 vUv0;\n"
    "out vec2 vUv1;\n"
    "void main() {\n"
    "  vCol = aCol;\n"
    "  vUv0 = aUv0;\n"
    "  vUv1 = aUv1;\n"
    "  if (uTransformed != 0) {\n"
    "    // D3D9 pre-transformed (XYZRHW) pixel centers are at integer coords (0,0), so games\n"
    "    // offset quads by (-0.5, -0.5). OpenGL pixel centers are at (0.5, 0.5) -> add +0.5!\n"
    "    // Top-down FBO: y=0 -> NDC -1.0, y=H -> NDC +1.0 (matches D3D9 textures 1:1)\n"
    "    float nx = ((aPos.x + 0.5 - uVp.x) / max(1.0, uVp.z)) * 2.0 - 1.0;\n"
    "    float ny = ((aPos.y + 0.5 - uVp.y) / max(1.0, uVp.w)) * 2.0 - 1.0;\n"
    "    float nz = clamp(aPos.z, 0.0, 1.0) * 2.0 - 1.0;\n"
    "    gl_Position = vec4(nx, ny, nz, 1.0);\n"
    "  } else {\n"
    "    vec4 p = uMvp * vec4(aPos.xyz, 1.0);\n"
    "    p.y = -p.y;\n"
    "    // D3D9 half-pixel center offset in clip space (+0.5 px = +1.0/W in NDC)\n"
    "    p.x += (1.0 / max(1.0, uVp.z)) * p.w;\n"
    "    p.y += (1.0 / max(1.0, uVp.w)) * p.w;\n"
    "    gl_Position = p;\n"
    "  }\n"
    "}\n";

static const char* kFragSrc =
#ifdef __ANDROID__
    "#version 300 es\n"
    "precision highp float;\n"
#else
    "#version 330 core\n"
#endif
    "in vec4 vCol;\n"
    "in vec2 vUv0;\n"
    "in vec2 vUv1;\n"
    "uniform sampler2D uTex0;\n"
    "uniform sampler2D uTex1;\n"
    "uniform int uHasTex0;\n"
    "uniform int uHasTex1;\n"
    "uniform vec4 uTFactor;\n"
    "uniform int uS0COp, uS0CA1, uS0CA2, uS0AOp, uS0AA1, uS0AA2;\n"
    "uniform int uS1COp, uS1CA1, uS1CA2, uS1AOp, uS1AA1, uS1AA2;\n"
    "uniform int uAlphaTest;\n"
    "uniform int uAlphaFunc;\n"
    "uniform float uAlphaRef;\n"
    "out vec4 oColor;\n"
    "vec4 pickArg(int arg, vec4 cur, vec4 dif, vec4 tex) {\n"
    "  int sel = arg & 15;\n"
    "  vec4 v = cur;\n"
    "  if (sel == 0) v = dif;\n"
    "  else if (sel == 1) v = cur;\n"
    "  else if (sel == 2) v = tex;\n"
    "  else if (sel == 3) v = uTFactor;\n"
    "  if ((arg & 16) != 0) v = vec4(1.0) - v;\n"
    "  if ((arg & 32) != 0) v = v.aaaa;\n"
    "  return v;\n"
    "}\n"
    "vec4 evalOp(int op, vec4 a1, vec4 a2, vec4 cur, vec4 dif, vec4 tex) {\n"
    "  if (op == 2) return a1;\n"
    "  if (op == 3) return a2;\n"
    "  if (op == 4) return clamp(a1 * a2, 0.0, 1.0);\n"
    "  if (op == 5) return clamp(a1 * a2 * 2.0, 0.0, 1.0);\n"
    "  if (op == 6) return clamp(a1 * a2 * 4.0, 0.0, 1.0);\n"
    "  if (op == 7) return clamp(a1 + a2, 0.0, 1.0);\n"
    "  if (op == 8) return clamp(a1 + a2 - 0.5, 0.0, 1.0);\n"
    "  if (op == 10) return clamp(a1 - a2, 0.0, 1.0);\n"
    "  if (op == 11) return clamp(a1 + a2 - a1 * a2, 0.0, 1.0);\n"
    "  if (op == 12) return mix(a2, a1, dif.a);\n"
    "  if (op == 13) return mix(a2, a1, tex.a);\n"
    "  if (op == 14) return mix(a2, a1, uTFactor.a);\n"
    "  if (op == 16) return mix(a2, a1, cur.a);\n"
    "  return a1;\n"
    "}\n"
    "void main() {\n"
    "  vec4 cur = vCol;\n"
    "  if (uS0COp != 1) {\n"
    "    vec4 t0 = (uHasTex0 != 0) ? texture(uTex0, vUv0) : vec4(1.0);\n"
    "    vec4 c1 = pickArg(uS0CA1, cur, vCol, t0);\n"
    "    vec4 c2 = pickArg(uS0CA2, cur, vCol, t0);\n"
    "    vec4 cr = evalOp(uS0COp, c1, c2, cur, vCol, t0);\n"
    "    float ar = cur.a;\n"
    "    if (uS0AOp != 1) {\n"
    "      vec4 a1 = pickArg(uS0AA1, cur, vCol, t0);\n"
    "      vec4 a2 = pickArg(uS0AA2, cur, vCol, t0);\n"
    "      ar = evalOp(uS0AOp, a1, a2, cur, vCol, t0).a;\n"
    "    }\n"
    "    cur = vec4(cr.rgb, ar);\n"
    "    if (uS1COp != 1) {\n"
    "      vec4 t1 = (uHasTex1 != 0) ? texture(uTex1, vUv1) : vec4(1.0);\n"
    "      vec4 d1 = pickArg(uS1CA1, cur, vCol, t1);\n"
    "      vec4 d2 = pickArg(uS1CA2, cur, vCol, t1);\n"
    "      vec4 dr = evalOp(uS1COp, d1, d2, cur, vCol, t1);\n"
    "      float dar = cur.a;\n"
    "      if (uS1AOp != 1) {\n"
    "        vec4 b1 = pickArg(uS1AA1, cur, vCol, t1);\n"
    "        vec4 b2 = pickArg(uS1AA2, cur, vCol, t1);\n"
    "        dar = evalOp(uS1AOp, b1, b2, cur, vCol, t1).a;\n"
    "      }\n"
    "      cur = vec4(dr.rgb, dar);\n"
    "    }\n"
    "  }\n"
    "  if (uAlphaTest != 0) {\n"
    "    bool pass = true;\n"
    "    if (uAlphaFunc == 1) pass = false;\n"
    "    else if (uAlphaFunc == 2) pass = (cur.a <  uAlphaRef);\n"
    "    else if (uAlphaFunc == 3) pass = (abs(cur.a - uAlphaRef) < (0.5 / 255.0));\n"
    "    else if (uAlphaFunc == 4) pass = (cur.a <= uAlphaRef + (0.25 / 255.0));\n"
    "    else if (uAlphaFunc == 5) pass = (cur.a >  uAlphaRef);\n"
    "    else if (uAlphaFunc == 6) pass = (abs(cur.a - uAlphaRef) >= (0.5 / 255.0));\n"
    "    else if (uAlphaFunc == 7) pass = (cur.a >= uAlphaRef - (0.25 / 255.0));\n"
    "    if (!pass) discard;\n"
    "  }\n"
    "  oColor = cur;\n"
    "}\n";

GLenum map_blend_factor(DWORD f) {
  switch (f) {
    case D3DBLEND_ZERO:          return GL_ZERO;
    case D3DBLEND_ONE:           return GL_ONE;
    case D3DBLEND_SRCCOLOR:      return GL_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR:   return GL_ONE_MINUS_SRC_COLOR;
    case D3DBLEND_SRCALPHA:      return GL_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA:   return GL_ONE_MINUS_SRC_ALPHA;
    case D3DBLEND_DESTALPHA:     return GL_DST_ALPHA;
    case D3DBLEND_INVDESTALPHA:  return GL_ONE_MINUS_DST_ALPHA;
    case D3DBLEND_DESTCOLOR:     return GL_DST_COLOR;
    case D3DBLEND_INVDESTCOLOR:  return GL_ONE_MINUS_DST_COLOR;
    case D3DBLEND_SRCALPHASAT:   return GL_SRC_ALPHA_SATURATE;
    default:                     return GL_ONE;
  }
}

GLenum map_blend_op(DWORD op) {
  switch (op) {
    case D3DBLENDOP_SUBTRACT:    return GL_FUNC_SUBTRACT;
    case D3DBLENDOP_REVSUBTRACT: return GL_FUNC_REVERSE_SUBTRACT;
    case D3DBLENDOP_MIN:         return GL_MIN;
    case D3DBLENDOP_MAX:         return GL_MAX;
    default:                     return GL_FUNC_ADD;
  }
}

GLenum map_cmp_func(DWORD f) {
  switch (f) {
    case D3DCMP_NEVER:        return GL_NEVER;
    case D3DCMP_LESS:         return GL_LESS;
    case D3DCMP_EQUAL:        return GL_EQUAL;
    case D3DCMP_LESSEQUAL:    return GL_LEQUAL;
    case D3DCMP_GREATER:      return GL_GREATER;
    case D3DCMP_NOTEQUAL:     return GL_NOTEQUAL;
    case D3DCMP_GREATEREQUAL: return GL_GEQUAL;
    default:                  return GL_ALWAYS;
  }
}

GLint map_tex_addr(DWORD a) {
  if (a == D3DTADDRESS_CLAMP || a == D3DTADDRESS_BORDER) return GL_CLAMP_TO_EDGE;
  if (a == D3DTADDRESS_MIRROR || a == D3DTADDRESS_MIRRORONCE) return GL_MIRRORED_REPEAT;
  return GL_REPEAT;
}

void mat4_identity(D3DMATRIX& m) {
  std::memset(&m, 0, sizeof(m));
  m._11 = m._22 = m._33 = m._44 = 1.0f;
}

D3DMATRIX mat4_mul(const D3DMATRIX& a, const D3DMATRIX& b) {
  D3DMATRIX r{};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      r.m[i][j] = a.m[i][0]*b.m[0][j] + a.m[i][1]*b.m[1][j] + a.m[i][2]*b.m[2][j] + a.m[i][3]*b.m[3][j];
  return r;
}

GLuint compile_shader(GLenum type, const char* src) {
  auto& g = gl::fn();
  GLuint s = g.CreateShader(type);
  g.ShaderSource(s, 1, &src, nullptr);
  g.CompileShader(s);
  GLint ok = 0;
  g.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512]{};
    g.GetShaderInfoLog(s, sizeof(log), nullptr, log);
    URN_WARN("d3d9_gl", "GLSL compile error (type=0x%x): %s", type, log);
  }
  return s;
}

} // namespace

// ---------------------------------------------------------------------------
// GlDevice9
// ---------------------------------------------------------------------------
class GlDevice9 final : public IDirect3DDevice9 {
public:
  std::atomic<ULONG> refs{1};
  IDirect3D9* parent_d3d = nullptr;
  SDL_Window* sdl_win = nullptr;
  SDL_GLContext gl_ctx = nullptr;
  D3DPRESENT_PARAMETERS pp{};

  GlSurface9* backbuffer = nullptr;
  GlSurface9* cur_rt = nullptr;
  GlSwapChain9* primary_sc = nullptr;

  GLuint prog = 0, vao = 0, vbo = 0;
  size_t vbo_cap = 0;
  size_t vbo_off = 0;
  GLint u_transformed = -1, u_vp = -1, u_mvp = -1;
  GLint u_tex0 = -1, u_tex1 = -1, u_has_tex0 = -1, u_has_tex1 = -1, u_tfactor = -1;
  GLint u_s0cop = -1, u_s0ca1 = -1, u_s0ca2 = -1, u_s0aop = -1, u_s0aa1 = -1, u_s0aa2 = -1;
  GLint u_s1cop = -1, u_s1ca1 = -1, u_s1ca2 = -1, u_s1aop = -1, u_s1aa1 = -1, u_s1aa2 = -1;
  GLint u_atest = -1, u_afunc = -1, u_aref = -1;

  enum DirtyBits : uint32_t {
    kDirtyProgram   = 1u << 0,
    kDirtyFbo       = 1u << 1,
    kDirtyViewport  = 1u << 2,
    kDirtyScissor   = 1u << 3,
    kDirtyBlend     = 1u << 4,
    kDirtyDepth     = 1u << 5,
    kDirtyCull      = 1u << 6,
    kDirtyTransform = 1u << 7,
    kDirtyTex0      = 1u << 8,
    kDirtyTex1      = 1u << 9,
    kDirtyTFactor   = 1u << 10,
    kDirtyTss0      = 1u << 11,
    kDirtyTss1      = 1u << 12,
    kDirtyAlphaTest = 1u << 13,
    kDirtyAll       = 0xFFFFFFFFu,
  };
  uint32_t dirty = kDirtyAll;
  int8_t   gl_transformed = -1;
  GLuint   gl_bound_fbo = 0xFFFFFFFFu;
  GLuint   gl_bound_tex[2]{0xFFFFFFFFu, 0xFFFFFFFFu};
  int8_t   gl_has_tex[2]{-1, -1};

  DWORD rs[256]{};
  DWORD tss[8][33]{};
  DWORD samp[16][14]{};
  D3DVIEWPORT9 vp{};
  RECT scissor{};
  D3DMATRIX mat_world{}, mat_view{}, mat_proj{};

  GlTexture9* bound_tex[8]{};
  GlVertexBuffer9* stream_vb[4]{};
  UINT stream_off[4]{};
  UINT stream_stride[4]{};
  GlIndexBuffer9* bound_ib = nullptr;
  DWORD cur_fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
  GlVertexDecl9* cur_decl = nullptr;

  std::vector<GlVert> vert_scratch;

  GlDevice9(IDirect3D9* d3d, SDL_Window* win, const D3DPRESENT_PARAMETERS& p)
      : parent_d3d(d3d), sdl_win(win), pp(p) {
    if (parent_d3d) parent_d3d->AddRef();
    if (pp.BackBufferWidth < 16) pp.BackBufferWidth = 1280;
    if (pp.BackBufferHeight < 16) pp.BackBufferHeight = 720;
    init_default_state();
  }

  ~GlDevice9() {
    for (int i = 0; i < 8; ++i) if (bound_tex[i]) bound_tex[i]->Release();
    for (int i = 0; i < 4; ++i) if (stream_vb[i]) stream_vb[i]->Release();
    if (bound_ib) bound_ib->Release();
    if (cur_decl) cur_decl->Release();
    if (cur_rt && cur_rt != backbuffer) cur_rt->Release();
    if (backbuffer) backbuffer->Release();
    if (primary_sc) primary_sc->Release();
    auto& g = gl::fn();
    if (vbo && g.DeleteBuffers) g.DeleteBuffers(1, &vbo);
    if (vao && g.DeleteVertexArrays) g.DeleteVertexArrays(1, &vao);
    if (prog && g.DeleteProgram) g.DeleteProgram(prog);
    if (gl_ctx) SDL_GL_DestroyContext(gl_ctx);
    if (parent_d3d) parent_d3d->Release();
  }

  void init_default_state() {
    std::memset(rs, 0, sizeof(rs));
    std::memset(tss, 0, sizeof(tss));
    std::memset(samp, 0, sizeof(samp));
    rs[D3DRS_ZENABLE]          = D3DZB_FALSE;
    rs[D3DRS_ZWRITEENABLE]     = TRUE;
    rs[D3DRS_ZFUNC]            = D3DCMP_LESSEQUAL;
    rs[D3DRS_FILLMODE]         = D3DFILL_SOLID;
    rs[D3DRS_SHADEMODE]        = D3DSHADE_GOURAUD;
    rs[D3DRS_ALPHATESTENABLE]  = FALSE;
    rs[D3DRS_ALPHAFUNC]        = D3DCMP_ALWAYS;
    rs[D3DRS_ALPHAREF]         = 0;
    rs[D3DRS_ALPHABLENDENABLE] = FALSE;
    rs[D3DRS_SRCBLEND]         = D3DBLEND_ONE;
    rs[D3DRS_DESTBLEND]        = D3DBLEND_ZERO;
    rs[D3DRS_BLENDOP]          = D3DBLENDOP_ADD;
    rs[D3DRS_SRCBLENDALPHA]    = D3DBLEND_ONE;
    rs[D3DRS_DESTBLENDALPHA]   = D3DBLEND_ZERO;
    rs[D3DRS_BLENDOPALPHA]     = D3DBLENDOP_ADD;
    rs[D3DRS_CULLMODE]         = D3DCULL_CCW;
    rs[D3DRS_TEXTUREFACTOR]    = 0xFFFFFFFFu;
    rs[D3DRS_SCISSORTESTENABLE] = FALSE;

    tss[0][D3DTSS_COLOROP]   = D3DTOP_MODULATE;
    tss[0][D3DTSS_COLORARG1] = D3DTA_TEXTURE;
    tss[0][D3DTSS_COLORARG2] = D3DTA_CURRENT;
    tss[0][D3DTSS_ALPHAOP]   = D3DTOP_SELECTARG1;
    tss[0][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
    tss[0][D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
    for (int s = 1; s < 8; ++s) {
      tss[s][D3DTSS_COLOROP]   = D3DTOP_DISABLE;
      tss[s][D3DTSS_COLORARG1] = D3DTA_TEXTURE;
      tss[s][D3DTSS_COLORARG2] = D3DTA_CURRENT;
      tss[s][D3DTSS_ALPHAOP]   = D3DTOP_DISABLE;
      tss[s][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
      tss[s][D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
    }
    for (int s = 0; s < 16; ++s) {
      samp[s][D3DSAMP_ADDRESSU]  = D3DTADDRESS_WRAP;
      samp[s][D3DSAMP_ADDRESSV]  = D3DTADDRESS_WRAP;
      samp[s][D3DSAMP_MAGFILTER] = D3DTEXF_POINT;
      samp[s][D3DSAMP_MINFILTER] = D3DTEXF_POINT;
    }
    vp = {0, 0, pp.BackBufferWidth, pp.BackBufferHeight, 0.0f, 1.0f};
    scissor = {0, 0, static_cast<LONG>(pp.BackBufferWidth), static_cast<LONG>(pp.BackBufferHeight)};
    mat4_identity(mat_world); mat4_identity(mat_view); mat4_identity(mat_proj);
    dirty = kDirtyAll;
    gl_transformed = -1;
    gl_bound_fbo = 0xFFFFFFFFu;
    gl_bound_tex[0] = gl_bound_tex[1] = 0xFFFFFFFFu;
    gl_has_tex[0] = gl_has_tex[1] = -1;
  }

  bool init_gl() {
    if (!sdl_win) return false;
    gl_ctx = SDL_GL_CreateContext(sdl_win);
    if (!gl_ctx) {
      URN_WARN("d3d9_gl", "SDL_GL_CreateContext failed: %s", SDL_GetError());
      return false;
    }
    SDL_GL_MakeCurrent(sdl_win, gl_ctx);
    // Honor the game's D3DPRESENT_PARAMETERS::PresentationInterval natively via hardware VSync!
    int swap_interval = 1;
    if (pp.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE) swap_interval = 0;
    else if (pp.PresentationInterval == D3DPRESENT_INTERVAL_TWO)  swap_interval = 2;
    else if (pp.PresentationInterval == D3DPRESENT_INTERVAL_THREE) swap_interval = 3;
    else if (pp.PresentationInterval == D3DPRESENT_INTERVAL_FOUR)  swap_interval = 4;
    SDL_GL_SetSwapInterval(swap_interval);
    if (!gl::load_procs()) {
      URN_WARN("d3d9_gl", "Failed to resolve OpenGL 3.3 / GLES 3.0 entry points");
      return false;
    }
    auto& g = gl::fn();
    const char* ren = g.GetString ? reinterpret_cast<const char*>(g.GetString(GL_RENDERER)) : "?";
    const char* ver = g.GetString ? reinterpret_cast<const char*>(g.GetString(GL_VERSION))  : "?";
    URN_INFO("d3d9_gl", "Initialized native GL/GLES3 D3D9 backend (%s | %s)", ren ? ren : "?", ver ? ver : "?");

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
    prog = g.CreateProgram();
    g.AttachShader(prog, vs);
    g.AttachShader(prog, fs);
    g.LinkProgram(prog);
    g.DeleteShader(vs);
    g.DeleteShader(fs);

    u_transformed = g.GetUniformLocation(prog, "uTransformed");
    u_vp          = g.GetUniformLocation(prog, "uVp");
    u_mvp         = g.GetUniformLocation(prog, "uMvp");
    u_tex0        = g.GetUniformLocation(prog, "uTex0");
    u_tex1        = g.GetUniformLocation(prog, "uTex1");
    u_has_tex0    = g.GetUniformLocation(prog, "uHasTex0");
    u_has_tex1    = g.GetUniformLocation(prog, "uHasTex1");
    u_tfactor     = g.GetUniformLocation(prog, "uTFactor");
    u_s0cop       = g.GetUniformLocation(prog, "uS0COp");
    u_s0ca1       = g.GetUniformLocation(prog, "uS0CA1");
    u_s0ca2       = g.GetUniformLocation(prog, "uS0CA2");
    u_s0aop       = g.GetUniformLocation(prog, "uS0AOp");
    u_s0aa1       = g.GetUniformLocation(prog, "uS0AA1");
    u_s0aa2       = g.GetUniformLocation(prog, "uS0AA2");
    u_s1cop       = g.GetUniformLocation(prog, "uS1COp");
    u_s1ca1       = g.GetUniformLocation(prog, "uS1CA1");
    u_s1ca2       = g.GetUniformLocation(prog, "uS1CA2");
    u_s1aop       = g.GetUniformLocation(prog, "uS1AOp");
    u_s1aa1       = g.GetUniformLocation(prog, "uS1AA1");
    u_s1aa2       = g.GetUniformLocation(prog, "uS1AA2");
    u_atest       = g.GetUniformLocation(prog, "uAlphaTest");
    u_afunc       = g.GetUniformLocation(prog, "uAlphaFunc");
    u_aref        = g.GetUniformLocation(prog, "uAlphaRef");

    g.GenVertexArrays(1, &vao);
    g.BindVertexArray(vao);
    g.GenBuffers(1, &vbo);
    g.BindBuffer(GL_ARRAY_BUFFER, vbo);
    vbo_cap = 256u * 1024u;
    vbo_off = 0;
    g.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vbo_cap), nullptr, GL_STREAM_DRAW);
    g.EnableVertexAttribArray(0);
    g.VertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GlVert), reinterpret_cast<const void*>(offsetof(GlVert, pos)));
    g.EnableVertexAttribArray(1);
    g.VertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(GlVert), reinterpret_cast<const void*>(offsetof(GlVert, col)));
    g.EnableVertexAttribArray(2);
    g.VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GlVert), reinterpret_cast<const void*>(offsetof(GlVert, uv0)));
    g.EnableVertexAttribArray(3);
    g.VertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(GlVert), reinterpret_cast<const void*>(offsetof(GlVert, uv1)));

    g.UseProgram(prog);
    if (u_tex0 >= 0) g.Uniform1i(u_tex0, 0);
    if (u_tex1 >= 0) g.Uniform1i(u_tex1, 1);

    backbuffer = new GlSurface9(this, pp.BackBufferWidth, pp.BackBufferHeight,
                                pp.BackBufferFormat ? pp.BackBufferFormat : D3DFMT_A8R8G8B8,
                                D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, nullptr, 0, true);
    cur_rt = backbuffer;
    primary_sc = new GlSwapChain9(this);
    g.BindFramebuffer(GL_FRAMEBUFFER, backbuffer->gl_fbo);
    gl_bound_fbo = backbuffer->gl_fbo;
    g.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    g.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    dirty = kDirtyAll & ~kDirtyProgram;
    return true;
  }

  void bind_cur_rt() {
    auto& g = gl::fn();
    if (!cur_rt) cur_rt = backbuffer;
    cur_rt->ensure_gl_fbo(cur_rt->is_backbuffer);
    if (cur_rt->cpu_dirty) cur_rt->upload_cpu_to_gl();
    if ((dirty & kDirtyFbo) || gl_bound_fbo != cur_rt->gl_fbo) {
      g.BindFramebuffer(GL_FRAMEBUFFER, cur_rt->gl_fbo);
      gl_bound_fbo = cur_rt->gl_fbo;
      dirty &= ~kDirtyFbo;
    }
    cur_rt->gpu_dirty = true;
  }

  void unpack_fvf_vertex(const uint8_t* src, DWORD fvf, GlVert& out) const {
    size_t off = 0;
    DWORD pos_type = fvf & D3DFVF_POSITION_MASK;
    if (pos_type == D3DFVF_XYZRHW) {
      std::memcpy(out.pos, src + off, 16); off += 16;
    } else if (pos_type == D3DFVF_XYZ) {
      std::memcpy(out.pos, src + off, 12); out.pos[3] = 1.0f; off += 12;
    } else if (pos_type >= D3DFVF_XYZB1 && pos_type <= D3DFVF_XYZB5) {
      std::memcpy(out.pos, src + off, 12); out.pos[3] = 1.0f;
      off += 12 + (((pos_type - D3DFVF_XYZB1) >> 1) + 1) * 4;
    } else {
      std::memcpy(out.pos, src + off, 12); out.pos[3] = 1.0f; off += 12;
    }
    if (fvf & D3DFVF_NORMAL) off += 12;
    if (fvf & D3DFVF_PSIZE)  off += 4;
    if (fvf & D3DFVF_DIFFUSE) {
      uint32_t c = 0; std::memcpy(&c, src + off, 4); off += 4;
      out.col[0] = ((c >> 16) & 0xFFu) / 255.0f;
      out.col[1] = ((c >>  8) & 0xFFu) / 255.0f;
      out.col[2] = (c         & 0xFFu) / 255.0f;
      out.col[3] = ((c >> 24) & 0xFFu) / 255.0f;
    } else {
      out.col[0] = out.col[1] = out.col[2] = out.col[3] = 1.0f;
    }
    if (fvf & D3DFVF_SPECULAR) off += 4;

    uint32_t tex_cnt = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    out.uv0[0] = out.uv0[1] = 0.0f;
    out.uv1[0] = out.uv1[1] = 0.0f;
    for (uint32_t t = 0; t < tex_cnt && t < 8; ++t) {
      uint32_t fmt_bits = (fvf >> (16 + t * 2)) & 3u;
      uint32_t floats = (fmt_bits == 0) ? 2u : (fmt_bits == 1) ? 3u : (fmt_bits == 2) ? 4u : 1u;
      if (t == 0 && floats >= 2) std::memcpy(out.uv0, src + off, 8);
      if (t == 1 && floats >= 2) std::memcpy(out.uv1, src + off, 8);
      off += floats * 4u;
    }
  }

  void apply_draw_state(bool transformed) {
    auto& g = gl::fn();
    if (bound_tex[0]) bound_tex[0]->ensure_ready();
    if (bound_tex[1]) bound_tex[1]->ensure_ready();
    bind_cur_rt();
    uint32_t d = dirty;
    if (d & kDirtyProgram) {
      g.UseProgram(prog);
      if (u_tex0 >= 0) g.Uniform1i(u_tex0, 0);
      if (u_tex1 >= 0) g.Uniform1i(u_tex1, 1);
    }
    if (d & kDirtyViewport) {
      g.Viewport(static_cast<GLint>(vp.X), static_cast<GLint>(vp.Y),
                 static_cast<GLsizei>(vp.Width), static_cast<GLsizei>(vp.Height));
      g.Uniform4f(u_vp, static_cast<float>(vp.X), static_cast<float>(vp.Y),
                  static_cast<float>(vp.Width), static_cast<float>(vp.Height));
    }
    if (d & kDirtyScissor) {
      if (rs[D3DRS_SCISSORTESTENABLE]) {
        g.Enable(GL_SCISSOR_TEST);
        g.Scissor(scissor.left, scissor.top,
                  std::max<GLsizei>(0, scissor.right - scissor.left),
                  std::max<GLsizei>(0, scissor.bottom - scissor.top));
      } else {
        g.Disable(GL_SCISSOR_TEST);
      }
    }

    if (d & kDirtyBlend) {
      if (rs[D3DRS_ALPHABLENDENABLE]) {
        g.Enable(GL_BLEND);
        GLenum sb = map_blend_factor(rs[D3DRS_SRCBLEND]);
        GLenum db = map_blend_factor(rs[D3DRS_DESTBLEND]);
        GLenum op = map_blend_op(rs[D3DRS_BLENDOP]);
        if (rs[D3DRS_SEPARATEALPHABLENDENABLE]) {
          g.BlendFuncSeparate(sb, db, map_blend_factor(rs[D3DRS_SRCBLENDALPHA]), map_blend_factor(rs[D3DRS_DESTBLENDALPHA]));
          g.BlendEquationSeparate(op, map_blend_op(rs[D3DRS_BLENDOPALPHA]));
        } else {
          g.BlendFuncSeparate(sb, db, sb, db);
          g.BlendEquationSeparate(op, op);
        }
      } else {
        g.Disable(GL_BLEND);
      }
    }

    if (d & kDirtyDepth) {
      if (rs[D3DRS_ZENABLE]) {
        g.Enable(GL_DEPTH_TEST);
        g.DepthFunc(map_cmp_func(rs[D3DRS_ZFUNC]));
        g.DepthMask(rs[D3DRS_ZWRITEENABLE] ? GL_TRUE : GL_FALSE);
      } else {
        g.Disable(GL_DEPTH_TEST);
      }
    }

    if (d & kDirtyCull) {
      if (rs[D3DRS_CULLMODE] == D3DCULL_NONE) {
        g.Disable(GL_CULL_FACE);
      } else {
        g.Enable(GL_CULL_FACE);
        g.CullFace(GL_BACK);
        // Top-down FBO flips NDC Y, swapping CW <-> CCW
        g.FrontFace(rs[D3DRS_CULLMODE] == D3DCULL_CCW ? GL_CCW : GL_CW);
      }
    }

    int8_t tr_i = transformed ? 1 : 0;
    if (gl_transformed != tr_i) {
      g.Uniform1i(u_transformed, tr_i);
      gl_transformed = tr_i;
    }
    if (!transformed && (d & kDirtyTransform)) {
      D3DMATRIX mvp = mat4_mul(mat4_mul(mat_world, mat_view), mat_proj);
      g.UniformMatrix4fv(u_mvp, 1, GL_TRUE, &mvp._11);
      d &= ~kDirtyTransform;
    }

    auto bind_stage = [&](int idx, GLint u_has) {
      GlTexture9* tex = bound_tex[idx];
      if (tex) {
        GLuint tid = tex->gl_tex;
        GLint mag = (samp[idx][D3DSAMP_MAGFILTER] <= D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
        GLint min = (samp[idx][D3DSAMP_MINFILTER] <= D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR;
        GLint ws  = map_tex_addr(samp[idx][D3DSAMP_ADDRESSU]);
        GLint wt  = map_tex_addr(samp[idx][D3DSAMP_ADDRESSV]);
        bool need_params = (tex->gl_mag != mag || tex->gl_min != min ||
                            tex->gl_wrap_s != ws || tex->gl_wrap_t != wt);
        if (gl_bound_tex[idx] != tid || need_params) {
          g.ActiveTexture(GL_TEXTURE0 + idx);
          g.BindTexture(GL_TEXTURE_2D, tid);
          gl_bound_tex[idx] = tid;
          if (need_params) {
            if (tex->gl_mag != mag)    { g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag); tex->gl_mag = mag; }
            if (tex->gl_min != min)    { g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min); tex->gl_min = min; }
            if (tex->gl_wrap_s != ws)  { g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);      tex->gl_wrap_s = ws; }
            if (tex->gl_wrap_t != wt)  { g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);      tex->gl_wrap_t = wt; }
          }
        }
        if (gl_has_tex[idx] != 1) { g.Uniform1i(u_has, 1); gl_has_tex[idx] = 1; }
      } else {
        if (gl_bound_tex[idx] != 0) {
          g.ActiveTexture(GL_TEXTURE0 + idx);
          g.BindTexture(GL_TEXTURE_2D, 0);
          gl_bound_tex[idx] = 0;
        }
        if (gl_has_tex[idx] != 0) { g.Uniform1i(u_has, 0); gl_has_tex[idx] = 0; }
      }
    };
    if (d & kDirtyTex0) bind_stage(0, u_has_tex0);
    if (d & kDirtyTex1) bind_stage(1, u_has_tex1);

    if (d & kDirtyTFactor) {
      DWORD tf = rs[D3DRS_TEXTUREFACTOR];
      g.Uniform4f(u_tfactor, ((tf >> 16) & 0xFFu) / 255.0f, ((tf >> 8) & 0xFFu) / 255.0f,
                  (tf & 0xFFu) / 255.0f, ((tf >> 24) & 0xFFu) / 255.0f);
    }
    if (d & kDirtyTss0) {
      g.Uniform1i(u_s0cop, static_cast<GLint>(tss[0][D3DTSS_COLOROP]));
      g.Uniform1i(u_s0ca1, static_cast<GLint>(tss[0][D3DTSS_COLORARG1]));
      g.Uniform1i(u_s0ca2, static_cast<GLint>(tss[0][D3DTSS_COLORARG2]));
      g.Uniform1i(u_s0aop, static_cast<GLint>(tss[0][D3DTSS_ALPHAOP]));
      g.Uniform1i(u_s0aa1, static_cast<GLint>(tss[0][D3DTSS_ALPHAARG1]));
      g.Uniform1i(u_s0aa2, static_cast<GLint>(tss[0][D3DTSS_ALPHAARG2]));
    }
    if (d & kDirtyTss1) {
      g.Uniform1i(u_s1cop, static_cast<GLint>(tss[1][D3DTSS_COLOROP]));
      g.Uniform1i(u_s1ca1, static_cast<GLint>(tss[1][D3DTSS_COLORARG1]));
      g.Uniform1i(u_s1ca2, static_cast<GLint>(tss[1][D3DTSS_COLORARG2]));
      g.Uniform1i(u_s1aop, static_cast<GLint>(tss[1][D3DTSS_ALPHAOP]));
      g.Uniform1i(u_s1aa1, static_cast<GLint>(tss[1][D3DTSS_ALPHAARG1]));
      g.Uniform1i(u_s1aa2, static_cast<GLint>(tss[1][D3DTSS_ALPHAARG2]));
    }
    if (d & kDirtyAlphaTest) {
      g.Uniform1i(u_atest, rs[D3DRS_ALPHATESTENABLE] ? 1 : 0);
      g.Uniform1i(u_afunc, static_cast<GLint>(rs[D3DRS_ALPHAFUNC]));
      g.Uniform1f(u_aref, static_cast<float>(rs[D3DRS_ALPHAREF] & 0xFFu) / 255.0f);
    }

    // Preserve kDirtyTransform if we skipped uploading MVP during a transformed draw
    dirty = (transformed ? (d & kDirtyTransform) : 0u);
  }

  void submit_verts(D3DPRIMITIVETYPE pt, size_t count) {
    if (count == 0) return;
    auto& g = gl::fn();
    bool transformed = ((cur_fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW);
    apply_draw_state(transformed);

    GLenum mode = GL_TRIANGLES;
    if (pt == D3DPT_TRIANGLESTRIP) mode = GL_TRIANGLE_STRIP;
    else if (pt == D3DPT_TRIANGLEFAN) mode = GL_TRIANGLE_FAN;
    else if (pt == D3DPT_LINELIST) mode = GL_LINES;
    else if (pt == D3DPT_LINESTRIP) mode = GL_LINE_STRIP;
    else if (pt == D3DPT_POINTLIST) mode = GL_POINTS;

    // Ring-buffer streaming VBO: append vertices without orphaning until wrap-around!
    size_t bytes = count * sizeof(GlVert);
    if (bytes > vbo_cap) {
      vbo_cap = std::max<size_t>(bytes, 256u * 1024u);
      vbo_off = 0;
      g.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vbo_cap), nullptr, GL_STREAM_DRAW);
    } else if (vbo_off + bytes > vbo_cap) {
      vbo_off = 0;
      g.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vbo_cap), nullptr, GL_STREAM_DRAW);
    }
    GLint first_vert = static_cast<GLint>(vbo_off / sizeof(GlVert));
    g.BufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(vbo_off), static_cast<GLsizeiptr>(bytes), vert_scratch.data());
    vbo_off += bytes;
    g.DrawArrays(mode, first_vert, static_cast<GLsizei>(count));
  }

  static size_t prim_to_verts(D3DPRIMITIVETYPE pt, UINT prim_count) {
    switch (pt) {
      case D3DPT_POINTLIST:     return prim_count;
      case D3DPT_LINELIST:      return prim_count * 2u;
      case D3DPT_LINESTRIP:     return prim_count + 1u;
      case D3DPT_TRIANGLELIST:  return prim_count * 3u;
      case D3DPT_TRIANGLESTRIP:
      case D3DPT_TRIANGLEFAN:   return prim_count + 2u;
      default:                  return 0;
    }
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }

  // Core IDirect3DDevice9 methods
  HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return D3D_OK; }
  UINT    STDMETHODCALLTYPE GetAvailableTextureMem() override { return 512u * 1024u * 1024u; }
  HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** out) override { if (!out || !parent_d3d) return E_POINTER; parent_d3d->AddRef(); *out = parent_d3d; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* c) override { return parent_d3d ? parent_d3d->GetDeviceCaps(0, D3DDEVTYPE_HAL, c) : D3DERR_INVALIDCALL; }
  HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT, D3DDISPLAYMODE* dm) override {
    if (!dm) return D3DERR_INVALIDCALL;
    dm->Width = pp.BackBufferWidth; dm->Height = pp.BackBufferHeight;
    dm->RefreshRate = 60; dm->Format = D3DFMT_X8R8G8B8;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) override {
    if (!p) return D3DERR_INVALIDCALL;
    p->AdapterOrdinal = 0; p->DeviceType = D3DDEVTYPE_HAL;
    p->hFocusWindow = pp.hDeviceWindow; p->BehaviorFlags = D3DCREATE_HARDWARE_VERTEXPROCESSING;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT, UINT, IDirect3DSurface9*) override { return D3D_OK; }
  void    STDMETHODCALLTYPE SetCursorPosition(int, int, DWORD) override {}
  WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL) override { return TRUE; }
  HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS*, IDirect3DSwapChain9** out) override {
    if (!out) return E_POINTER;
    primary_sc->AddRef(); *out = primary_sc; return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetSwapChain(UINT, IDirect3DSwapChain9** out) override {
    if (!out || !primary_sc) return E_POINTER;
    primary_sc->AddRef(); *out = primary_sc; return D3D_OK;
  }
  UINT    STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
  HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* p) override {
    if (p) {
      pp = *p;
      if (pp.BackBufferWidth < 16) pp.BackBufferWidth = 1280;
      if (pp.BackBufferHeight < 16) pp.BackBufferHeight = 720;
    }
    if (cur_rt == backbuffer) cur_rt = nullptr;
    if (backbuffer) { backbuffer->Release(); backbuffer = nullptr; }
    backbuffer = new GlSurface9(this, pp.BackBufferWidth, pp.BackBufferHeight,
                                pp.BackBufferFormat ? pp.BackBufferFormat : D3DFMT_A8R8G8B8,
                                D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, nullptr, 0, true);
    cur_rt = backbuffer;
    init_default_state();
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE Present(const RECT* src_rc, const RECT* dst_rc, HWND, const RGNDATA*) override {
    auto& g = gl::fn();
    if (!backbuffer || !sdl_win) return D3D_OK;
    if (backbuffer->cpu_dirty) backbuffer->upload_cpu_to_gl();
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(sdl_win, &pw, &ph);
    if (pw <= 0 || ph <= 0) { pw = static_cast<int>(pp.BackBufferWidth); ph = static_cast<int>(pp.BackBufferHeight); }

    int32_t cli_w = 0, cli_h = 0;
    uint32_t prim_hw = wm::primary_hwnd();
    if (prim_hw) wm::get_client_rect(prim_hw, &cli_w, &cli_h);
    if (cli_w <= 0 || cli_h <= 0) { cli_w = pw; cli_h = ph; }

    GLint sx0 = src_rc ? src_rc->left   : 0;
    GLint sy0 = src_rc ? src_rc->top    : 0;
    GLint sx1 = src_rc ? src_rc->right  : static_cast<GLint>(backbuffer->width);
    GLint sy1 = src_rc ? src_rc->bottom : static_cast<GLint>(backbuffer->height);

    // Map top-down Win32 client dst_rc into bottom-up physical GL default framebuffer (FBO 0).
    // Scaling by (pw/cli_w, ph/cli_h) handles HiDPI, resized desktop windows, and Android fullscreen.
    GLint dx0 = 0, dx1 = pw, dy0 = 0, dy1 = ph;
    if (dst_rc && dst_rc->right > dst_rc->left && dst_rc->bottom > dst_rc->top) {
      double sx = static_cast<double>(pw) / static_cast<double>(cli_w);
      double sy = static_cast<double>(ph) / static_cast<double>(cli_h);
      dx0 = static_cast<GLint>(std::lround(dst_rc->left   * sx));
      dx1 = static_cast<GLint>(std::lround(dst_rc->right  * sx));
      dy0 = static_cast<GLint>(std::lround(dst_rc->top    * sy));
      dy1 = static_cast<GLint>(std::lround(dst_rc->bottom * sy));
    }
    GLint gl_dy_top = ph - dy0;
    GLint gl_dy_bot = ph - dy1;

    static int s_present_log = 0;
    if (++s_present_log <= 3) {
      URN_INFO("d3d9_gl", "Present #%d: bb=%ux%u src=(%d,%d)-(%d,%d) dst_win=(%d,%d)-(%d,%d) cli=%dx%d px=%dx%d",
               s_present_log, backbuffer->width, backbuffer->height,
               sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, cli_w, cli_h, pw, ph);
    }

    g.Disable(GL_SCISSOR_TEST);
    g.BindFramebuffer(GL_READ_FRAMEBUFFER, backbuffer->gl_fbo);
    g.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    if (dx0 > 0 || dy0 > 0 || dx1 < pw || dy1 < ph) {
      g.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
      g.Clear(GL_COLOR_BUFFER_BIT);
    }
    // Flip Y once on presentation: FBO top (sy0) -> GL top (ph - dy0), FBO bottom (sy1) -> GL bottom (ph - dy1).
    GLenum blit_filter = ((sx1 - sx0) == (dx1 - dx0) && (sy1 - sy0) == (dy1 - dy0)) ? GL_NEAREST : GL_LINEAR;
    g.BlitFramebuffer(sx0, sy0, sx1, sy1, dx0, gl_dy_top, dx1, gl_dy_bot, GL_COLOR_BUFFER_BIT, blit_filter);
    SDL_GL_SwapWindow(sdl_win);
    GLuint rt_fbo = cur_rt ? cur_rt->gl_fbo : backbuffer->gl_fbo;
    g.BindFramebuffer(GL_FRAMEBUFFER, rt_fbo);
    gl_bound_fbo = rt_fbo;
    dirty |= kDirtyScissor;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9** out) override {
    if (!out || !backbuffer) return E_POINTER;
    backbuffer->AddRef(); *out = backbuffer; return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT, D3DRASTER_STATUS* rs_out) override {
    if (rs_out) { rs_out->InVBlank = TRUE; rs_out->ScanLine = 0; }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL) override { return D3D_OK; }
  void    STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP*) override {}
  void    STDMETHODCALLTYPE GetGammaRamp(UINT, D3DGAMMARAMP*) override {}
  HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT lvls, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlTexture9(this, w, h, lvls, usage, fmt, pool);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9**, HANDLE*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9**, HANDLE*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlVertexBuffer9(this, len, usage, fvf, pool);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlIndexBuffer9(this, len, usage, fmt, pool);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE, DWORD, WINBOOL, IDirect3DSurface9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlSurface9(this, w, h, fmt, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE, DWORD, WINBOOL, IDirect3DSurface9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlSurface9(this, w, h, fmt, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* src_i, const RECT* src_rc, IDirect3DSurface9* dst_i, const POINT* dst_pt) override {
    auto* s = static_cast<GlSurface9*>(src_i);
    auto* d = static_cast<GlSurface9*>(dst_i);
    if (!s || !d) return D3DERR_INVALIDCALL;
    if (s->gpu_dirty) s->readback_gl_to_cpu();
    if (s->cpu_bytes.empty()) return D3D_OK;
    if (d->cpu_bytes.empty()) d->cpu_bytes.resize(fmt_surface_bytes(d->format, d->width, d->height), 0);
    LONG sx = src_rc ? src_rc->left : 0, sy = src_rc ? src_rc->top : 0;
    LONG sw = src_rc ? (src_rc->right - src_rc->left) : static_cast<LONG>(s->width);
    LONG sh = src_rc ? (src_rc->bottom - src_rc->top) : static_cast<LONG>(s->height);
    LONG dx = dst_pt ? dst_pt->x : 0, dy = dst_pt ? dst_pt->y : 0;
    uint32_t cw = static_cast<uint32_t>(std::max<LONG>(0, std::min<LONG>(sw, static_cast<LONG>(d->width) - dx)));
    uint32_t ch = static_cast<uint32_t>(std::max<LONG>(0, std::min<LONG>(sh, static_cast<LONG>(d->height) - dy)));
    if (cw == 0 || ch == 0) return D3D_OK;
    if (s->format == d->format) {
      uint32_t bpp = fmt_bpp(s->format);
      for (uint32_t y = 0; y < ch; ++y) {
        std::memcpy(d->cpu_bytes.data() + (dy + y) * d->cpu_pitch + dx * bpp,
                    s->cpu_bytes.data() + (sy + y) * s->cpu_pitch + sx * bpp, cw * bpp);
      }
    } else {
      std::vector<uint8_t> tmp(static_cast<size_t>(cw) * ch * 4u);
      unpack_to_rgba8(s->format, s->cpu_bytes.data() + sy * s->cpu_pitch + sx * fmt_bpp(s->format), s->cpu_pitch, tmp.data(), cw, ch);
      pack_from_rgba8(d->format, tmp.data(), d->cpu_bytes.data() + dy * d->cpu_pitch + dx * fmt_bpp(d->format), d->cpu_pitch, cw, ch);
    }
    d->cpu_dirty = true;
    d->dirty_rc = {dx, dy, dx + static_cast<LONG>(cw), dy + static_cast<LONG>(ch)};
    d->upload_cpu_to_gl();
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* s_i, IDirect3DBaseTexture9* d_i) override {
    auto* s = static_cast<GlTexture9*>(s_i);
    auto* d = static_cast<GlTexture9*>(d_i);
    if (!s || !d || !s->level0 || !d->level0) return D3DERR_INVALIDCALL;
    return UpdateSurface(s->level0, nullptr, d->level0, nullptr);
  }
  HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt_i, IDirect3DSurface9* dst_i) override {
    auto* rt = static_cast<GlSurface9*>(rt_i);
    auto* d = static_cast<GlSurface9*>(dst_i);
    if (!rt || !d) return D3DERR_INVALIDCALL;
    rt->gpu_dirty = true;
    rt->readback_gl_to_cpu();
    return UpdateSurface(rt, nullptr, d, nullptr);
  }
  HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT, IDirect3DSurface9* dst_i) override {
    return GetRenderTargetData(backbuffer, dst_i);
  }
  HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* src_i, const RECT* src_rc, IDirect3DSurface9* dst_i, const RECT* dst_rc, D3DTEXTUREFILTERTYPE filter) override {
    auto* s = static_cast<GlSurface9*>(src_i);
    auto* d = static_cast<GlSurface9*>(dst_i);
    if (!s || !d) return D3DERR_INVALIDCALL;
    if (s->cpu_dirty) s->upload_cpu_to_gl();
    s->ensure_gl_fbo(false);
    d->ensure_gl_fbo(d->is_backbuffer);
    if (d->cpu_dirty) d->upload_cpu_to_gl();
    GLint sx0 = src_rc ? src_rc->left : 0, sy0 = src_rc ? src_rc->top : 0;
    GLint sx1 = src_rc ? src_rc->right : static_cast<GLint>(s->width), sy1 = src_rc ? src_rc->bottom : static_cast<GLint>(s->height);
    GLint dx0 = dst_rc ? dst_rc->left : 0, dy0 = dst_rc ? dst_rc->top : 0;
    GLint dx1 = dst_rc ? dst_rc->right : static_cast<GLint>(d->width), dy1 = dst_rc ? dst_rc->bottom : static_cast<GLint>(d->height);
    auto& g = gl::fn();
    g.Disable(GL_SCISSOR_TEST);
    g.BindFramebuffer(GL_READ_FRAMEBUFFER, s->gl_fbo);
    g.BindFramebuffer(GL_DRAW_FRAMEBUFFER, d->gl_fbo);
    g.BlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, GL_COLOR_BUFFER_BIT,
                      (filter == D3DTEXF_POINT) ? GL_NEAREST : GL_LINEAR);
    d->gpu_dirty = true;
    GLuint rt_fbo = cur_rt ? cur_rt->gl_fbo : backbuffer->gl_fbo;
    g.BindFramebuffer(GL_FRAMEBUFFER, rt_fbo);
    gl_bound_fbo = rt_fbo;
    dirty |= kDirtyScissor;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* surf_i, const RECT* rc, D3DCOLOR col) override {
    auto* d = static_cast<GlSurface9*>(surf_i);
    if (!d) return D3DERR_INVALIDCALL;
    d->ensure_gl_fbo(d->is_backbuffer);
    auto& g = gl::fn();
    g.BindFramebuffer(GL_FRAMEBUFFER, d->gl_fbo);
    if (rc) {
      g.Enable(GL_SCISSOR_TEST);
      g.Scissor(rc->left, rc->top, std::max<GLsizei>(0, rc->right - rc->left), std::max<GLsizei>(0, rc->bottom - rc->top));
    } else {
      g.Disable(GL_SCISSOR_TEST);
    }
    g.ClearColor(((col >> 16) & 0xFFu) / 255.0f, ((col >> 8) & 0xFFu) / 255.0f,
                 (col & 0xFFu) / 255.0f, ((col >> 24) & 0xFFu) / 255.0f);
    g.Clear(GL_COLOR_BUFFER_BIT);
    g.Disable(GL_SCISSOR_TEST);
    d->gpu_dirty = true;
    d->cpu_dirty = false;
    GLuint rt_fbo = cur_rt ? cur_rt->gl_fbo : backbuffer->gl_fbo;
    g.BindFramebuffer(GL_FRAMEBUFFER, rt_fbo);
    gl_bound_fbo = rt_fbo;
    dirty |= kDirtyScissor;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9** out, HANDLE*) override {
    if (!out) return E_POINTER;
    *out = new GlSurface9(this, w, h, fmt, 0, pool);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD idx, IDirect3DSurface9* rt_i) override {
    if (idx != 0) return D3D_OK;
    auto* s = rt_i ? static_cast<GlSurface9*>(rt_i) : backbuffer;
    if (s == cur_rt) return D3D_OK;
    if (s && s != backbuffer) s->AddRef();
    if (cur_rt && cur_rt != backbuffer) cur_rt->Release();
    cur_rt = s;
    if (cur_rt) vp = {0, 0, cur_rt->width, cur_rt->height, 0.0f, 1.0f};
    dirty |= (kDirtyFbo | kDirtyViewport);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD idx, IDirect3DSurface9** out) override {
    if (!out || idx != 0 || !cur_rt) return D3DERR_NOTFOUND;
    cur_rt->AddRef(); *out = cur_rt; return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** out) override { if (out) *out = nullptr; return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE BeginScene() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE EndScene() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE Clear(DWORD cnt, const D3DRECT* rects, DWORD flags, D3DCOLOR col, float z, DWORD) override {
    bind_cur_rt();
    auto& g = gl::fn();
    GLbitfield mask = 0;
    if (flags & D3DCLEAR_TARGET)  {
      g.ClearColor(((col >> 16) & 0xFFu) / 255.0f, ((col >> 8) & 0xFFu) / 255.0f,
                   (col & 0xFFu) / 255.0f, ((col >> 24) & 0xFFu) / 255.0f);
      mask |= GL_COLOR_BUFFER_BIT;
    }
    if (flags & D3DCLEAR_ZBUFFER) { g.DepthMask(GL_TRUE); g.ClearDepthf(z); mask |= GL_DEPTH_BUFFER_BIT; dirty |= kDirtyDepth; }
    if (!mask) return D3D_OK;
    if (cnt > 0 && rects) {
      g.Enable(GL_SCISSOR_TEST);
      for (DWORD i = 0; i < cnt; ++i) {
        g.Scissor(rects[i].x1, rects[i].y1, std::max<GLsizei>(0, rects[i].x2 - rects[i].x1),
                  std::max<GLsizei>(0, rects[i].y2 - rects[i].y1));
        g.Clear(mask);
      }
      g.Disable(GL_SCISSOR_TEST);
    } else {
      g.Disable(GL_SCISSOR_TEST);
      g.Clear(mask);
    }
    dirty |= kDirtyScissor;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m) override {
    if (!m) return D3DERR_INVALIDCALL;
    if (st == D3DTS_WORLD)           { mat_world = *m; dirty |= kDirtyTransform; }
    else if (st == D3DTS_VIEW)       { mat_view  = *m; dirty |= kDirtyTransform; }
    else if (st == D3DTS_PROJECTION) { mat_proj  = *m; dirty |= kDirtyTransform; }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE st, D3DMATRIX* m) override {
    if (!m) return D3DERR_INVALIDCALL;
    if (st == D3DTS_WORLD) *m = mat_world;
    else if (st == D3DTS_VIEW) *m = mat_view;
    else if (st == D3DTS_PROJECTION) *m = mat_proj;
    else mat4_identity(*m);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m) override {
    if (!m) return D3DERR_INVALIDCALL;
    if (st == D3DTS_WORLD)           { mat_world = mat4_mul(mat_world, *m); dirty |= kDirtyTransform; }
    else if (st == D3DTS_VIEW)       { mat_view  = mat4_mul(mat_view,  *m); dirty |= kDirtyTransform; }
    else if (st == D3DTS_PROJECTION) { mat_proj  = mat4_mul(mat_proj,  *m); dirty |= kDirtyTransform; }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* v) override {
    if (v && (vp.X != v->X || vp.Y != v->Y || vp.Width != v->Width || vp.Height != v->Height ||
              vp.MinZ != v->MinZ || vp.MaxZ != v->MaxZ)) {
      vp = *v;
      dirty |= kDirtyViewport;
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* v) override { if (v) *v = vp; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* m) override { if (m) std::memset(m, 0, sizeof(*m)); return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetLight(DWORD, const D3DLIGHT9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetLight(DWORD, D3DLIGHT9* l) override { if (l) std::memset(l, 0, sizeof(*l)); return D3D_OK; }
  HRESULT STDMETHODCALLTYPE LightEnable(DWORD, WINBOOL) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD, WINBOOL* e) override { if (e) *e = FALSE; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD, const float*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD, float*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override {
    if (s < 256 && rs[s] != v) {
      rs[s] = v;
      switch (s) {
        case D3DRS_SCISSORTESTENABLE: dirty |= kDirtyScissor; break;
        case D3DRS_ALPHABLENDENABLE:
        case D3DRS_SRCBLEND:
        case D3DRS_DESTBLEND:
        case D3DRS_BLENDOP:
        case D3DRS_SEPARATEALPHABLENDENABLE:
        case D3DRS_SRCBLENDALPHA:
        case D3DRS_DESTBLENDALPHA:
        case D3DRS_BLENDOPALPHA:      dirty |= kDirtyBlend; break;
        case D3DRS_ZENABLE:
        case D3DRS_ZWRITEENABLE:
        case D3DRS_ZFUNC:             dirty |= kDirtyDepth; break;
        case D3DRS_CULLMODE:          dirty |= kDirtyCull; break;
        case D3DRS_TEXTUREFACTOR:     dirty |= kDirtyTFactor; break;
        case D3DRS_ALPHATESTENABLE:
        case D3DRS_ALPHAFUNC:
        case D3DRS_ALPHAREF:          dirty |= kDirtyAlphaTest; break;
        default: break;
      }
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) override { if (v && s < 256) *v = rs[s]; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** out) override {
    if (!out) return E_POINTER;
    *out = new GlStateBlock9(this, t);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE BeginStateBlock() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** out) override { return CreateStateBlock(D3DSBT_ALL, out); }
  HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetTexture(DWORD s, IDirect3DBaseTexture9** out) override {
    if (!out) return E_POINTER;
    *out = (s < 8 && bound_tex[s]) ? bound_tex[s] : nullptr;
    if (*out) (*out)->AddRef();
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetTexture(DWORD s, IDirect3DBaseTexture9* t) override {
    if (s >= 8) return D3D_OK;
    auto* nt = static_cast<GlTexture9*>(t);
    if (nt == bound_tex[s]) return D3D_OK;
    if (nt) nt->AddRef();
    if (bound_tex[s]) bound_tex[s]->Release();
    bound_tex[s] = nt;
    if (s == 0) dirty |= kDirtyTex0;
    else if (s == 1) dirty |= kDirtyTex1;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD* v) override {
    if (v && s < 8 && t < 33) *v = tss[s][t];
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v) override {
    if (s < 8 && t < 33 && tss[s][t] != v) {
      tss[s][t] = v;
      if (s == 0) dirty |= kDirtyTss0;
      else if (s == 1) dirty |= kDirtyTss1;
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) override {
    if (v && s < 16 && t < 14) *v = samp[s][t];
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override {
    if (s < 16 && t < 14 && samp[s][t] != v) {
      samp[s][t] = v;
      if (s == 0) dirty |= kDirtyTex0;
      else if (s == 1) dirty |= kDirtyTex1;
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* n) override { if (n) *n = 1; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT, const PALETTEENTRY*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT, PALETTEENTRY*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* p) override { if (p) *p = 0; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override {
    if (r && (scissor.left != r->left || scissor.top != r->top ||
              scissor.right != r->right || scissor.bottom != r->bottom)) {
      scissor = *r;
      dirty |= kDirtyScissor;
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override { if (r) *r = scissor; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL) override { return D3D_OK; }
  WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
  HRESULT STDMETHODCALLTYPE SetNPatchMode(float) override { return D3D_OK; }
  float   STDMETHODCALLTYPE GetNPatchMode() override { return 0.0f; }

  HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE pt, UINT prim_count, const void* data, UINT stride) override {
    size_t n = prim_to_verts(pt, prim_count);
    if (!data || n == 0 || stride == 0) return D3D_OK;
    vert_scratch.resize(n);
    const auto* base = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) unpack_fvf_vertex(base + i * stride, cur_fvf, vert_scratch[i]);
    submit_verts(pt, n);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE pt, UINT start, UINT prim_count) override {
    if (!stream_vb[0] || stream_stride[0] == 0) return D3D_OK;
    size_t off = stream_off[0] + static_cast<size_t>(start) * stream_stride[0];
    if (off >= stream_vb[0]->data.size()) return D3D_OK;
    return DrawPrimitiveUP(pt, prim_count, stream_vb[0]->data.data() + off, stream_stride[0]);
  }
  HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE pt, UINT, UINT, UINT prim_count,
                                                   const void* idx_data, D3DFORMAT idx_fmt, const void* v_data, UINT stride) override {
    size_t n = prim_to_verts(pt, prim_count);
    if (!idx_data || !v_data || n == 0 || stride == 0) return D3D_OK;
    vert_scratch.resize(n);
    const auto* vb = static_cast<const uint8_t*>(v_data);
    bool i32 = (idx_fmt == D3DFMT_INDEX32);
    for (size_t i = 0; i < n; ++i) {
      uint32_t idx = i32 ? static_cast<const uint32_t*>(idx_data)[i] : static_cast<const uint16_t*>(idx_data)[i];
      unpack_fvf_vertex(vb + static_cast<size_t>(idx) * stride, cur_fvf, vert_scratch[i]);
    }
    submit_verts(pt, n);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE pt, INT base_v, UINT min_v, UINT num_v, UINT start_i, UINT prim_count) override {
    if (!stream_vb[0] || !bound_ib || stream_stride[0] == 0) return D3D_OK;
    size_t isz = (bound_ib->format == D3DFMT_INDEX32) ? 4u : 2u;
    size_t ioff = static_cast<size_t>(start_i) * isz;
    size_t voff = stream_off[0] + static_cast<size_t>(std::max(0, base_v)) * stream_stride[0];
    if (ioff >= bound_ib->data.size() || voff >= stream_vb[0]->data.size()) return D3D_OK;
    return DrawIndexedPrimitiveUP(pt, min_v, num_v, prim_count, bound_ib->data.data() + ioff,
                                  bound_ib->format, stream_vb[0]->data.data() + voff, stream_stride[0]);
  }
  HRESULT STDMETHODCALLTYPE ProcessVertices(UINT, UINT, UINT, IDirect3DVertexBuffer9*, IDirect3DVertexDeclaration9*, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** out) override {
    if (!out) return E_POINTER;
    *out = new GlVertexDecl9(this, e);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* d) override {
    auto* nd = static_cast<GlVertexDecl9*>(d);
    if (nd == cur_decl) return D3D_OK;
    if (nd) nd->AddRef();
    if (cur_decl) cur_decl->Release();
    cur_decl = nd;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** out) override {
    if (!out) return E_POINTER;
    *out = cur_decl; if (cur_decl) cur_decl->AddRef(); return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override { cur_fvf = fvf; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetFVF(DWORD* fvf) override { if (fvf) *fvf = cur_fvf; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD*, IDirect3DVertexShader9** out) override {
    URN_WARN("d3d9_gl", "CreateVertexShader called on GLES3 FFP backend (switch to DXVK for custom shaders)");
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** out) override { if (out) *out = nullptr; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT, const float*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT, float*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT, const int*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT, int*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT, const WINBOOL*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT, WINBOOL*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetStreamSource(UINT s, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) override {
    if (s >= 4) return D3D_OK;
    auto* nvb = static_cast<GlVertexBuffer9*>(vb);
    if (nvb != stream_vb[s]) {
      if (nvb) nvb->AddRef();
      if (stream_vb[s]) stream_vb[s]->Release();
      stream_vb[s] = nvb;
    }
    stream_off[s] = off; stream_stride[s] = stride;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetStreamSource(UINT s, IDirect3DVertexBuffer9** out, UINT* off, UINT* stride) override {
    if (s >= 4) return D3DERR_INVALIDCALL;
    if (out) { *out = stream_vb[s]; if (stream_vb[s]) stream_vb[s]->AddRef(); }
    if (off) *off = stream_off[s];
    if (stride) *stride = stream_stride[s];
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT, UINT* d) override { if (d) *d = 1; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* ib) override {
    auto* nib = static_cast<GlIndexBuffer9*>(ib);
    if (nib == bound_ib) return D3D_OK;
    if (nib) nib->AddRef();
    if (bound_ib) bound_ib->Release();
    bound_ib = nib;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** out) override {
    if (!out) return E_POINTER;
    *out = bound_ib; if (bound_ib) bound_ib->AddRef(); return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD*, IDirect3DPixelShader9** out) override {
    URN_WARN("d3d9_gl", "CreatePixelShader called on GLES3 FFP backend (switch to DXVK for custom shaders)");
    if (out) *out = nullptr;
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** out) override { if (out) *out = nullptr; return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT, const float*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT, float*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT, const int*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT, int*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT, const WINBOOL*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT, WINBOOL*, UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT, const float*, const D3DRECTPATCH_INFO*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT, const float*, const D3DTRIPATCH_INFO*) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE DeletePatch(UINT) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** out) override {
    if (!out) return D3D_OK;
    *out = new GlQuery9(this, t);
    return D3D_OK;
  }
};

// ---------------------------------------------------------------------------
// GlSwapChain9 & GlStateBlock9 method definitions (need full GlDevice9)
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE GlSwapChain9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlSwapChain9::Present(const RECT* s, const RECT* d, HWND h, const RGNDATA* r, DWORD) { return dev->Present(s, d, h, r); }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetFrontBufferData(IDirect3DSurface9* s) { return dev->GetFrontBufferData(0, s); }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetBackBuffer(UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** out) { return dev->GetBackBuffer(0, i, t, out); }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetRasterStatus(D3DRASTER_STATUS* rs) { return dev->GetRasterStatus(0, rs); }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetDisplayMode(D3DDISPLAYMODE* dm) { return dev->GetDisplayMode(0, dm); }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetDevice(IDirect3DDevice9** out) { if (!out || !dev) return E_POINTER; dev->AddRef(); *out = dev; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlSwapChain9::GetPresentParameters(D3DPRESENT_PARAMETERS* pp) { if (!pp || !dev) return D3DERR_INVALIDCALL; *pp = dev->pp; return D3D_OK; }

GlStateBlock9::GlStateBlock9(GlDevice9* d, D3DSTATEBLOCKTYPE t) : dev(d), type(t) { Capture(); }
HRESULT STDMETHODCALLTYPE GlStateBlock9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlStateBlock9::GetDevice(IDirect3DDevice9** out) { if (!out || !dev) return E_POINTER; dev->AddRef(); *out = dev; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlStateBlock9::Capture() {
  if (!dev) return D3DERR_INVALIDCALL;
  std::memcpy(rs, dev->rs, sizeof(rs));
  std::memcpy(tss, dev->tss, sizeof(tss));
  std::memcpy(samp, dev->samp, sizeof(samp));
  fvf = dev->cur_fvf;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlStateBlock9::Apply() {
  if (!dev) return D3DERR_INVALIDCALL;
  std::memcpy(dev->rs, rs, sizeof(rs));
  std::memcpy(dev->tss, tss, sizeof(tss));
  std::memcpy(dev->samp, samp, sizeof(samp));
  dev->cur_fvf = fvf;
  dev->dirty |= GlDevice9::kDirtyAll;
  return D3D_OK;
}

void invalidate_gl_tex_bindings(GlDevice9* dev) {
  if (!dev) return;
  dev->gl_bound_tex[0] = dev->gl_bound_tex[1] = 0xFFFFFFFFu;
  dev->dirty |= (GlDevice9::kDirtyTex0 | GlDevice9::kDirtyTex1);
}

void invalidate_gl_fbo_binding(GlDevice9* dev) {
  if (!dev) return;
  dev->gl_bound_fbo = 0xFFFFFFFFu;
  dev->dirty |= GlDevice9::kDirtyFbo;
}

// ---------------------------------------------------------------------------
// GlD3D9 (IDirect3D9)
// ---------------------------------------------------------------------------
class GlD3D9 final : public IDirect3D9 {
public:
  std::atomic<ULONG> refs{1};
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void*) override { return D3D_OK; }
  UINT    STDMETHODCALLTYPE GetAdapterCount() override { return 1; }
  HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT a, DWORD, D3DADAPTER_IDENTIFIER9* id) override {
    if (a != 0 || !id) return D3DERR_INVALIDCALL;
    std::memset(id, 0, sizeof(*id));
    std::strcpy(id->Driver, "urn_d3d9_gles3.dll");
    std::strcpy(id->Description, "Urn Native OpenGL ES 3.0 / GL 3.3 D3D9");
    std::strcpy(id->DeviceName, "\\\\.\\DISPLAY1");
    id->VendorId = 0x10DE; id->DeviceId = 0x1B80;
    return D3D_OK;
  }
  UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT a, D3DFORMAT fmt) override {
    if (a != 0 || (fmt != D3DFMT_X8R8G8B8 && fmt != D3DFMT_A8R8G8B8 && fmt != D3DFMT_R5G6B5)) return 0;
    return 4;
  }
  HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT a, D3DFORMAT fmt, UINT mode, D3DDISPLAYMODE* dm) override {
    if (a != 0 || !dm || mode >= 4) return D3DERR_INVALIDCALL;
    static const uint32_t kModes[4][2] = {{1920, 1080}, {1280, 720}, {1024, 768}, {800, 600}};
    dm->Width = kModes[mode][0]; dm->Height = kModes[mode][1];
    dm->RefreshRate = 60; dm->Format = fmt;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT a, D3DDISPLAYMODE* dm) override {
    if (a != 0 || !dm) return D3DERR_INVALIDCALL;
    auto m = wm::query_display_metrics();
    dm->Width = static_cast<UINT>(m.mon_w > 0 ? m.mon_w : 1280);
    dm->Height = static_cast<UINT>(m.mon_h > 0 ? m.mon_h : 720);
    dm->RefreshRate = 60;
    dm->Format = D3DFMT_X8R8G8B8;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT a, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, WINBOOL) override {
    return (a == 0) ? D3D_OK : D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT a, D3DDEVTYPE, D3DFORMAT, DWORD, D3DRESOURCETYPE, D3DFORMAT) override {
    return (a == 0) ? D3D_OK : D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT a, D3DDEVTYPE, D3DFORMAT, WINBOOL, D3DMULTISAMPLE_TYPE ms, DWORD* q) override {
    if (a != 0) return D3DERR_INVALIDCALL;
    if (q) *q = 1;
    return (ms == D3DMULTISAMPLE_NONE) ? D3D_OK : D3DERR_NOTAVAILABLE;
  }
  HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT a, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT) override {
    return (a == 0) ? D3D_OK : D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT a, D3DDEVTYPE, D3DFORMAT, D3DFORMAT) override {
    return (a == 0) ? D3D_OK : D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT a, D3DDEVTYPE, D3DCAPS9* c) override {
    if (a != 0 || !c) return D3DERR_INVALIDCALL;
    std::memset(c, 0, sizeof(*c));
    c->DeviceType = D3DDEVTYPE_HAL;
    c->AdapterOrdinal = 0;
    c->Caps2 = D3DCAPS2_DYNAMICTEXTURES;
    c->DevCaps = D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION |
                 D3DDEVCAPS_PUREDEVICE | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                           D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_SEPARATEALPHABLEND;
    c->RasterCaps = D3DPRASTERCAPS_SCISSORTEST;
    c->ZCmpCaps = c->AlphaCmpCaps = 0xFF;
    c->SrcBlendCaps = c->DestBlendCaps = 0x1FFF;
    c->TextureCaps = D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_NONPOW2CONDITIONAL;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR |
                           D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR |
                            D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->MaxTextureWidth = 4096; c->MaxTextureHeight = 4096;
    c->MaxTextureBlendStages = 8; c->MaxSimultaneousTextures = 8;
    c->MaxStreams = 4; c->MaxStreamStride = 256;
    c->MaxPrimitiveCount = 0xFFFFF; c->MaxVertexIndex = 0xFFFFF;
    c->VertexShaderVersion = D3DVS_VERSION(0, 0); // Fixed-function
    c->PixelShaderVersion  = D3DPS_VERSION(0, 0);
    c->NumSimultaneousRTs  = 1;
    return D3D_OK;
  }
  HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return reinterpret_cast<HMONITOR>(0x00010001ULL); }
  HRESULT STDMETHODCALLTYPE CreateDevice(UINT, D3DDEVTYPE, HWND hFocus, DWORD, D3DPRESENT_PARAMETERS* p, IDirect3DDevice9** out) override {
    if (!p || !out) return D3DERR_INVALIDCALL;
    auto* win = reinterpret_cast<SDL_Window*>(p->hDeviceWindow ? p->hDeviceWindow : hFocus);
    auto* dev = new GlDevice9(this, win, *p);
    if (!dev->init_gl()) {
      dev->Release();
      *out = nullptr;
      return D3DERR_NOTAVAILABLE;
    }
    *p = dev->pp;
    *out = dev;
    return D3D_OK;
  }
};

bool should_use_gles3() {
  const char* env = std::getenv("URN_D3D9_BACKEND");
  if (env && *env) {
    if (std::strcmp(env, "gles3") == 0 || std::strcmp(env, "gl") == 0) return true;
    if (std::strcmp(env, "dxvk") == 0) return false;
  }
#ifdef __ANDROID__
  // In "auto" mode on Android, prefer native GLES 3.0 on ARM Mali GPUs (avoids Mali Vulkan shader quirks)
  if (::access("/dev/mali0", F_OK) == 0 || ::access("/sys/class/misc/mali0", F_OK) == 0) {
    return true;
  }
#endif
  return false;
}

IDirect3D9* create_d3d9(UINT /*sdk_version*/) {
  return new GlD3D9();
}

} // namespace urn::win32::d3d9_gles3
