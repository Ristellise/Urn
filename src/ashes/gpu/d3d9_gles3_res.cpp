#include "ashes/gpu/d3d9_gles3_internal.hpp"
#include "ashes/gpu/surface_upload.hpp"
#include "common/log.hpp"

#include <algorithm>
#include <cstring>

namespace urn::win32::d3d9_gles3 {

namespace {

inline bool is_dxt(D3DFORMAT fmt) {
  return fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT5;
}

inline void decode_rgb565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) {
  r = static_cast<uint8_t>(((c >> 11) & 0x1Fu) * 255u / 31u);
  g = static_cast<uint8_t>(((c >> 5)  & 0x3Fu) * 255u / 63u);
  b = static_cast<uint8_t>((c         & 0x1Fu) * 255u / 31u);
}

void decode_dxt_block(D3DFORMAT fmt, const uint8_t* blk, uint8_t* dst_rgba,
                      uint32_t dst_w, uint32_t dst_h, uint32_t bx, uint32_t by) {
  uint8_t a_vals[16];
  std::memset(a_vals, 255, sizeof(a_vals));
  const uint8_t* cblk = blk;
  if (fmt == D3DFMT_DXT3) {
    for (int i = 0; i < 8; ++i) {
      a_vals[i * 2 + 0] = static_cast<uint8_t>((blk[i] & 0x0Fu) * 17u);
      a_vals[i * 2 + 1] = static_cast<uint8_t>((blk[i] >> 4) * 17u);
    }
    cblk = blk + 8;
  } else if (fmt == D3DFMT_DXT5) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint8_t pal[8]{a0, a1};
    if (a0 > a1) {
      for (int i = 1; i <= 6; ++i) pal[i + 1] = static_cast<uint8_t>(((7 - i) * a0 + i * a1) / 7);
    } else {
      for (int i = 1; i <= 4; ++i) pal[i + 1] = static_cast<uint8_t>(((5 - i) * a0 + i * a1) / 5);
      pal[6] = 0; pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(blk[2 + i]) << (i * 8);
    for (int i = 0; i < 16; ++i) a_vals[i] = pal[(bits >> (i * 3)) & 7u];
    cblk = blk + 8;
  }

  uint16_t c0 = static_cast<uint16_t>(cblk[0] | (cblk[1] << 8));
  uint16_t c1 = static_cast<uint16_t>(cblk[2] | (cblk[3] << 8));
  uint8_t c[4][4]{};
  decode_rgb565(c0, c[0][0], c[0][1], c[0][2]); c[0][3] = 255;
  decode_rgb565(c1, c[1][0], c[1][1], c[1][2]); c[1][3] = 255;
  if (fmt != D3DFMT_DXT1 || c0 > c1) {
    for (int k = 0; k < 3; ++k) {
      c[2][k] = static_cast<uint8_t>((2 * c[0][k] + c[1][k]) / 3);
      c[3][k] = static_cast<uint8_t>((c[0][k] + 2 * c[1][k]) / 3);
    }
    c[2][3] = 255; c[3][3] = 255;
  } else {
    for (int k = 0; k < 3; ++k) c[2][k] = static_cast<uint8_t>((c[0][k] + c[1][k]) / 2);
    c[2][3] = 255;
    c[3][0] = c[3][1] = c[3][2] = c[3][3] = 0;
  }

  uint32_t idx = static_cast<uint32_t>(cblk[4]) | (static_cast<uint32_t>(cblk[5]) << 8) |
                 (static_cast<uint32_t>(cblk[6]) << 16) | (static_cast<uint32_t>(cblk[7]) << 24);
  for (uint32_t py = 0; py < 4; ++py) {
    if (by + py >= dst_h) break;
    for (uint32_t px = 0; px < 4; ++px) {
      if (bx + px >= dst_w) continue;
      uint32_t ci = (idx >> ((py * 4 + px) * 2)) & 3u;
      uint8_t* p = dst_rgba + ((by + py) * dst_w + (bx + px)) * 4u;
      p[0] = c[ci][0];
      p[1] = c[ci][1];
      p[2] = c[ci][2];
      p[3] = (fmt == D3DFMT_DXT1) ? c[ci][3] : a_vals[py * 4 + px];
    }
  }
}

} // namespace

uint32_t fmt_bpp(D3DFORMAT fmt) {
  switch (fmt) {
    case D3DFMT_A8:
    case D3DFMT_L8:
    case D3DFMT_P8:        return 1;
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
    case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4:
    case D3DFMT_A8L8:      return 2;
    case D3DFMT_R8G8B8:    return 3;
    default:               return 4;
  }
}

uint32_t fmt_row_pitch(D3DFORMAT fmt, uint32_t w) {
  if (fmt == D3DFMT_DXT1) return std::max(1u, (w + 3u) / 4u) * 8u;
  if (fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT5) return std::max(1u, (w + 3u) / 4u) * 16u;
  return ((w * fmt_bpp(fmt)) + 3u) & ~3u;
}

uint32_t fmt_surface_bytes(D3DFORMAT fmt, uint32_t w, uint32_t h) {
  if (is_dxt(fmt)) return fmt_row_pitch(fmt, w) * std::max(1u, (h + 3u) / 4u);
  return fmt_row_pitch(fmt, w) * std::max(1u, h);
}

void unpack_to_rgba8(D3DFORMAT fmt, const uint8_t* src, uint32_t src_pitch,
                     uint8_t* dst_rgba, uint32_t w, uint32_t h) {
  if (is_dxt(fmt)) {
    uint32_t bsz = (fmt == D3DFMT_DXT1) ? 8u : 16u;
    uint32_t bw = std::max(1u, (w + 3u) / 4u);
    uint32_t bh = std::max(1u, (h + 3u) / 4u);
    for (uint32_t by = 0; by < bh; ++by) {
      for (uint32_t bx = 0; bx < bw; ++bx) {
        decode_dxt_block(fmt, src + by * src_pitch + bx * bsz, dst_rgba, w, h, bx * 4, by * 4);
      }
    }
    return;
  }

  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t* s = src + y * src_pitch;
    uint8_t* d = dst_rgba + y * w * 4u;
    switch (fmt) {
      case D3DFMT_A8R8G8B8:
        urn::gpu::swizzle_bgra_to_rgba_row(s, d, static_cast<int32_t>(w));
        break;
      case D3DFMT_X8R8G8B8:
        urn::gpu::swizzle_bgrx_to_rgba_row(s, d, static_cast<int32_t>(w));
        break;
      case D3DFMT_A8B8G8R8:
        std::memcpy(d, s, w * 4u);
        break;
      case D3DFMT_X8B8G8R8:
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
          d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255u;
        }
        break;
      case D3DFMT_R8G8B8:
        for (uint32_t x = 0; x < w; ++x, s += 3, d += 4) {
          d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255u;
        }
        break;
      case D3DFMT_R5G6B5:
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
          uint16_t v = static_cast<uint16_t>(s[0] | (s[1] << 8));
          decode_rgb565(v, d[0], d[1], d[2]); d[3] = 255u;
        }
        break;
      case D3DFMT_A1R5G5B5:
      case D3DFMT_X1R5G5B5:
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
          uint16_t v = static_cast<uint16_t>(s[0] | (s[1] << 8));
          d[0] = static_cast<uint8_t>(((v >> 10) & 0x1Fu) * 255u / 31u);
          d[1] = static_cast<uint8_t>(((v >> 5)  & 0x1Fu) * 255u / 31u);
          d[2] = static_cast<uint8_t>((v         & 0x1Fu) * 255u / 31u);
          d[3] = (fmt == D3DFMT_X1R5G5B5 || (v & 0x8000u)) ? 255u : 0u;
        }
        break;
      case D3DFMT_A4R4G4B4:
      case D3DFMT_X4R4G4B4:
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
          uint16_t v = static_cast<uint16_t>(s[0] | (s[1] << 8));
          d[0] = static_cast<uint8_t>(((v >> 8) & 0xFu) * 17u);
          d[1] = static_cast<uint8_t>(((v >> 4) & 0xFu) * 17u);
          d[2] = static_cast<uint8_t>((v        & 0xFu) * 17u);
          d[3] = (fmt == D3DFMT_X4R4G4B4) ? 255u : static_cast<uint8_t>(((v >> 12) & 0xFu) * 17u);
        }
        break;
      case D3DFMT_A8:
        for (uint32_t x = 0; x < w; ++x, ++s, d += 4) {
          d[0] = 255u; d[1] = 255u; d[2] = 255u; d[3] = *s;
        }
        break;
      case D3DFMT_L8:
        for (uint32_t x = 0; x < w; ++x, ++s, d += 4) {
          d[0] = *s; d[1] = *s; d[2] = *s; d[3] = 255u;
        }
        break;
      case D3DFMT_A8L8:
        for (uint32_t x = 0; x < w; ++x, s += 2, d += 4) {
          d[0] = s[0]; d[1] = s[0]; d[2] = s[0]; d[3] = s[1];
        }
        break;
      default:
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
          d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
        }
        break;
    }
  }
}

void pack_from_rgba8(D3DFORMAT fmt, const uint8_t* src_rgba,
                     uint8_t* dst, uint32_t dst_pitch, uint32_t w, uint32_t h) {
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t* s = src_rgba + y * w * 4u;
    uint8_t* d = dst + y * dst_pitch;
    if (fmt == D3DFMT_A8B8G8R8 || fmt == D3DFMT_X8B8G8R8) {
      std::memcpy(d, s, w * 4u);
    } else if (fmt == D3DFMT_R5G6B5) {
      for (uint32_t x = 0; x < w; ++x, s += 4, d += 2) {
        uint16_t v = static_cast<uint16_t>(((s[0] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[2] >> 3));
        d[0] = static_cast<uint8_t>(v & 0xFFu); d[1] = static_cast<uint8_t>(v >> 8);
      }
    } else {
      for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
        d[3] = (fmt == D3DFMT_X8R8G8B8) ? 255u : s[3];
      }
    }
  }
}

// ---------------------------------------------------------------------------
// GlSurface9
// ---------------------------------------------------------------------------
GlSurface9::GlSurface9(GlDevice9* d, UINT w, UINT h, D3DFORMAT fmt, DWORD u, D3DPOOL p,
                       GlTexture9* owner, GLuint shared_tex, bool bb)
    : dev(d), owner_tex(owner), width(std::max(1u, w)), height(std::max(1u, h)),
      format(fmt), pool(p), usage(u), is_backbuffer(bb), gl_tex(shared_tex) {
  cpu_pitch = fmt_row_pitch(fmt, width);
  if (shared_tex == 0 && (bb || (u & D3DUSAGE_RENDERTARGET) != 0)) {
    ensure_gl_texture();
    ensure_gl_fbo(bb);
  }
}

GlSurface9::~GlSurface9() {
  auto& g = gl::fn();
  if (gl_fbo && g.DeleteFramebuffers) g.DeleteFramebuffers(1, &gl_fbo);
  if (gl_depth_rb && g.DeleteRenderbuffers) g.DeleteRenderbuffers(1, &gl_depth_rb);
  if (owns_gl_tex && gl_tex && g.DeleteTextures) g.DeleteTextures(1, &gl_tex);
}

void GlSurface9::ensure_gl_texture() {
  if (gl_tex) return;
  auto& g = gl::fn();
  if (!g.GenTextures) return;
  g.GenTextures(1, &gl_tex);
  owns_gl_tex = true;
  g.BindTexture(GL_TEXTURE_2D, gl_tex);
  g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
               0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  invalidate_gl_tex_bindings(dev);
}

void GlSurface9::ensure_gl_fbo(bool with_depth) {
  ensure_gl_texture();
  auto& g = gl::fn();
  if (!gl_fbo && g.GenFramebuffers) {
    g.GenFramebuffers(1, &gl_fbo);
    g.BindFramebuffer(GL_FRAMEBUFFER, gl_fbo);
    g.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl_tex, 0);
    invalidate_gl_fbo_binding(dev);
  }
  if (with_depth && !gl_depth_rb && g.GenRenderbuffers) {
    g.GenRenderbuffers(1, &gl_depth_rb);
    g.BindRenderbuffer(GL_RENDERBUFFER, gl_depth_rb);
    g.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
                          static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    g.BindFramebuffer(GL_FRAMEBUFFER, gl_fbo);
    g.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, gl_depth_rb);
    invalidate_gl_fbo_binding(dev);
  }
}

void GlSurface9::upload_cpu_to_gl() {
  if (!cpu_dirty || cpu_bytes.empty()) return;
  ensure_gl_texture();
  auto& g = gl::fn();
  if (!gl_tex || !g.TexSubImage2D) return;
  bool full = is_dxt(format) || dirty_rc.right <= dirty_rc.left || dirty_rc.bottom <= dirty_rc.top;
  uint32_t x0 = full ? 0u : static_cast<uint32_t>(std::clamp<LONG>(dirty_rc.left, 0, width));
  uint32_t y0 = full ? 0u : static_cast<uint32_t>(std::clamp<LONG>(dirty_rc.top, 0, height));
  uint32_t x1 = full ? width : static_cast<uint32_t>(std::clamp<LONG>(dirty_rc.right, 0, width));
  uint32_t y1 = full ? height : static_cast<uint32_t>(std::clamp<LONG>(dirty_rc.bottom, 0, height));
  uint32_t rw = (x1 > x0) ? (x1 - x0) : width;
  uint32_t rh = (y1 > y0) ? (y1 - y0) : height;
  if (rw == width && rh == height) { x0 = 0; y0 = 0; }

  static thread_local std::vector<uint8_t> s_rgba;
  s_rgba.resize(static_cast<size_t>(rw) * rh * 4u);
  const uint8_t* src = cpu_bytes.data() + static_cast<size_t>(y0) * cpu_pitch + static_cast<size_t>(x0) * fmt_bpp(format);
  if (is_dxt(format)) src = cpu_bytes.data();
  unpack_to_rgba8(format, src, cpu_pitch, s_rgba.data(), rw, rh);
  g.BindTexture(GL_TEXTURE_2D, gl_tex);
  g.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
  g.TexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0),
                  static_cast<GLsizei>(rw), static_cast<GLsizei>(rh),
                  GL_RGBA, GL_UNSIGNED_BYTE, s_rgba.data());
  invalidate_gl_tex_bindings(dev);
  cpu_dirty = false;
  gpu_dirty = false;
  dirty_rc = {0, 0, 0, 0};
}

void GlSurface9::readback_gl_to_cpu() {
  if (!gpu_dirty || !gl_fbo) return;
  if (cpu_bytes.empty()) cpu_bytes.resize(fmt_surface_bytes(format, width, height), 0);
  auto& g = gl::fn();
  if (!g.ReadPixels) return;
  std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4u);
  g.BindFramebuffer(GL_READ_FRAMEBUFFER, gl_fbo);
  g.PixelStorei(GL_PACK_ALIGNMENT, 4);
  g.ReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
               GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  pack_from_rgba8(format, rgba.data(), cpu_bytes.data(), cpu_pitch, width, height);
  gpu_dirty = false;
}

HRESULT STDMETHODCALLTYPE GlSurface9::QueryInterface(REFIID, void** ppv) {
  if (!ppv) return E_POINTER;
  AddRef();
  *ppv = this;
  return D3D_OK;
}
ULONG STDMETHODCALLTYPE GlSurface9::AddRef() {
  if (owner_tex) owner_tex->AddRef();
  return ++refs;
}
ULONG STDMETHODCALLTYPE GlSurface9::Release() {
  GlTexture9* owner = owner_tex;
  ULONG r = --refs;
  if (owner) owner->Release();
  if (r == 0 && !owner) delete this;
  return r;
}
HRESULT STDMETHODCALLTYPE GlSurface9::GetDevice(IDirect3DDevice9** ppDevice) {
  if (!ppDevice || !dev) return E_POINTER;
  auto* d = reinterpret_cast<IDirect3DDevice9*>(dev);
  d->AddRef();
  *ppDevice = d;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlSurface9::GetContainer(REFIID, void** pp) {
  if (!pp || !owner_tex) return E_NOINTERFACE;
  owner_tex->AddRef();
  *pp = owner_tex;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlSurface9::GetDesc(D3DSURFACE_DESC* pDesc) {
  if (!pDesc) return D3DERR_INVALIDCALL;
  std::memset(pDesc, 0, sizeof(*pDesc));
  pDesc->Format = format;
  pDesc->Type   = D3DRTYPE_SURFACE;
  pDesc->Usage  = usage;
  pDesc->Pool   = pool;
  pDesc->Width  = width;
  pDesc->Height = height;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlSurface9::LockRect(D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  if (!lr) return D3DERR_INVALIDCALL;
  if (gpu_dirty) readback_gl_to_cpu();
  if (cpu_bytes.empty()) cpu_bytes.resize(fmt_surface_bytes(format, width, height), 0);
  uint32_t x0 = (rect && !is_dxt(format)) ? static_cast<uint32_t>(std::clamp<LONG>(rect->left, 0, width)) : 0u;
  uint32_t y0 = (rect && !is_dxt(format)) ? static_cast<uint32_t>(std::clamp<LONG>(rect->top, 0, height)) : 0u;
  lr->Pitch = static_cast<INT>(cpu_pitch);
  lr->pBits = cpu_bytes.data() + static_cast<size_t>(y0) * cpu_pitch + static_cast<size_t>(x0) * fmt_bpp(format);
  if (!(flags & D3DLOCK_READONLY)) {
    cpu_dirty = true;
    if (rect && !is_dxt(format)) {
      if (dirty_rc.right <= dirty_rc.left) dirty_rc = *rect;
      else {
        dirty_rc.left   = std::min(dirty_rc.left,   rect->left);
        dirty_rc.top    = std::min(dirty_rc.top,    rect->top);
        dirty_rc.right  = std::max(dirty_rc.right,  rect->right);
        dirty_rc.bottom = std::max(dirty_rc.bottom, rect->bottom);
      }
    } else {
      dirty_rc = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    }
  }
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlSurface9::UnlockRect() {
  if (cpu_dirty && pool != D3DPOOL_SYSTEMMEM) upload_cpu_to_gl();
  return D3D_OK;
}

// ---------------------------------------------------------------------------
// GlTexture9
// ---------------------------------------------------------------------------
GlTexture9::GlTexture9(GlDevice9* d, UINT w, UINT h, UINT lvls, DWORD u, D3DFORMAT fmt, D3DPOOL p)
    : dev(d), width(std::max(1u, w)), height(std::max(1u, h)), levels(lvls ? lvls : 1u),
      usage(u), format(fmt), pool(p) {
  auto& g = gl::fn();
  if (g.GenTextures) {
    g.GenTextures(1, &gl_tex);
    g.BindTexture(GL_TEXTURE_2D, gl_tex);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  }
  level0 = new GlSurface9(d, width, height, fmt, u, p, this, gl_tex, false);
  if (u & D3DUSAGE_RENDERTARGET) level0->ensure_gl_fbo(false);
}

GlTexture9::~GlTexture9() {
  if (level0) {
    level0->owner_tex = nullptr;
    delete level0;
  }
  auto& g = gl::fn();
  if (gl_tex && g.DeleteTextures) g.DeleteTextures(1, &gl_tex);
}

void GlTexture9::ensure_ready() {
  if (level0 && level0->cpu_dirty) level0->upload_cpu_to_gl();
}

HRESULT STDMETHODCALLTYPE GlTexture9::QueryInterface(REFIID, void** ppv) {
  if (!ppv) return E_POINTER;
  AddRef();
  *ppv = this;
  return D3D_OK;
}
ULONG STDMETHODCALLTYPE GlTexture9::AddRef() { return ++refs; }
ULONG STDMETHODCALLTYPE GlTexture9::Release() {
  ULONG r = --refs;
  if (r == 0) delete this;
  return r;
}
HRESULT STDMETHODCALLTYPE GlTexture9::GetDevice(IDirect3DDevice9** ppDevice) {
  if (!ppDevice || !dev) return E_POINTER;
  auto* d = reinterpret_cast<IDirect3DDevice9*>(dev);
  d->AddRef();
  *ppDevice = d;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlTexture9::GetLevelDesc(UINT Level, D3DSURFACE_DESC* pDesc) {
  if (!pDesc) return D3DERR_INVALIDCALL;
  if (Level == 0 && level0) return level0->GetDesc(pDesc);
  std::memset(pDesc, 0, sizeof(*pDesc));
  pDesc->Format = format; pDesc->Type = D3DRTYPE_SURFACE; pDesc->Usage = usage; pDesc->Pool = pool;
  pDesc->Width  = std::max(1u, width >> Level);
  pDesc->Height = std::max(1u, height >> Level);
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlTexture9::GetSurfaceLevel(UINT Level, IDirect3DSurface9** ppSurface) {
  if (!ppSurface || Level != 0 || !level0) return D3DERR_INVALIDCALL;
  level0->AddRef();
  *ppSurface = level0;
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlTexture9::LockRect(UINT Level, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) {
  if (Level == 0 && level0) return level0->LockRect(lr, rect, flags);
  static thread_local std::vector<uint8_t> s_mip_scratch;
  UINT mw = std::max(1u, width >> Level), mh = std::max(1u, height >> Level);
  s_mip_scratch.resize(fmt_surface_bytes(format, mw, mh));
  if (lr) { lr->Pitch = static_cast<INT>(fmt_row_pitch(format, mw)); lr->pBits = s_mip_scratch.data(); }
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlTexture9::UnlockRect(UINT Level) {
  if (Level == 0 && level0) return level0->UnlockRect();
  return D3D_OK;
}

// ---------------------------------------------------------------------------
// VertexBuffer / IndexBuffer / Query / VertexDecl
// ---------------------------------------------------------------------------
GlVertexBuffer9::GlVertexBuffer9(GlDevice9* d, UINT len, DWORD u, DWORD f, D3DPOOL p)
    : dev(d), length(len), usage(u), fvf(f), pool(p), data(std::max(16u, len), 0) {}
HRESULT STDMETHODCALLTYPE GlVertexBuffer9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlVertexBuffer9::GetDevice(IDirect3DDevice9** pp) { if (!pp || !dev) return E_POINTER; auto* d = reinterpret_cast<IDirect3DDevice9*>(dev); d->AddRef(); *pp = d; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlVertexBuffer9::Lock(UINT off, UINT, void** ppb, DWORD) {
  if (!ppb) return D3DERR_INVALIDCALL;
  *ppb = data.data() + std::min<size_t>(off, data.size());
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlVertexBuffer9::GetDesc(D3DVERTEXBUFFER_DESC* p) {
  if (!p) return D3DERR_INVALIDCALL;
  p->Format = D3DFMT_VERTEXDATA; p->Type = D3DRTYPE_VERTEXBUFFER;
  p->Usage = usage; p->Pool = pool; p->Size = length; p->FVF = fvf;
  return D3D_OK;
}

GlIndexBuffer9::GlIndexBuffer9(GlDevice9* d, UINT len, DWORD u, D3DFORMAT fmt, D3DPOOL p)
    : dev(d), length(len), usage(u), format(fmt), pool(p), data(std::max(16u, len), 0) {}
HRESULT STDMETHODCALLTYPE GlIndexBuffer9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlIndexBuffer9::GetDevice(IDirect3DDevice9** pp) { if (!pp || !dev) return E_POINTER; auto* d = reinterpret_cast<IDirect3DDevice9*>(dev); d->AddRef(); *pp = d; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlIndexBuffer9::Lock(UINT off, UINT, void** ppb, DWORD) {
  if (!ppb) return D3DERR_INVALIDCALL;
  *ppb = data.data() + std::min<size_t>(off, data.size());
  return D3D_OK;
}
HRESULT STDMETHODCALLTYPE GlIndexBuffer9::GetDesc(D3DINDEXBUFFER_DESC* p) {
  if (!p) return D3DERR_INVALIDCALL;
  p->Format = format; p->Type = D3DRTYPE_INDEXBUFFER;
  p->Usage = usage; p->Pool = pool; p->Size = length;
  return D3D_OK;
}

HRESULT STDMETHODCALLTYPE GlQuery9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlQuery9::GetDevice(IDirect3DDevice9** pp) { if (!pp || !dev) return E_POINTER; auto* d = reinterpret_cast<IDirect3DDevice9*>(dev); d->AddRef(); *pp = d; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlQuery9::GetData(void* p, DWORD sz, DWORD) {
  if (p && sz >= 4) { uint32_t one = 1; std::memcpy(p, &one, 4); }
  return S_OK;
}

GlVertexDecl9::GlVertexDecl9(GlDevice9* d, const D3DVERTEXELEMENT9* e) : dev(d) {
  if (e) {
    for (size_t i = 0; i < 64; ++i) {
      elems.push_back(e[i]);
      if (e[i].Stream == 0xFF) break;
    }
  }
}
HRESULT STDMETHODCALLTYPE GlVertexDecl9::QueryInterface(REFIID, void** ppv) { if (!ppv) return E_POINTER; AddRef(); *ppv = this; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlVertexDecl9::GetDevice(IDirect3DDevice9** pp) { if (!pp || !dev) return E_POINTER; auto* d = reinterpret_cast<IDirect3DDevice9*>(dev); d->AddRef(); *pp = d; return D3D_OK; }
HRESULT STDMETHODCALLTYPE GlVertexDecl9::GetDeclaration(D3DVERTEXELEMENT9* out, UINT* cnt) {
  if (cnt) *cnt = static_cast<UINT>(elems.size());
  if (out && !elems.empty()) std::memcpy(out, elems.data(), elems.size() * sizeof(D3DVERTEXELEMENT9));
  return D3D_OK;
}

} // namespace urn::win32::d3d9_gles3
