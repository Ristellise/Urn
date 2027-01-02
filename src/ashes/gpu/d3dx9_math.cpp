#include "omg64/bridge.hpp"
#include "omg64/com.hpp"
#include "omg64/lowmem32.hpp"
#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "ashes/gpu/d3d9_internal.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace urn::win32 {

namespace {

struct Vec3 { float x, y, z; };
struct Mat4 { float m[4][4]; };
struct Viewport9 {
  uint32_t X, Y, Width, Height;
  float MinZ, MaxZ;
};

void mat_mul(Mat4* out, const Mat4* a, const Mat4* b) {
  Mat4 r{};
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      r.m[i][j] = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] +
                  a->m[i][2] * b->m[2][j] + a->m[i][3] * b->m[3][j];
    }
  }
  *out = r;
}

void mat_transpose(Mat4* out, const Mat4* in) {
  Mat4 r{};
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      r.m[i][j] = in->m[j][i];
  *out = r;
}

void mat_look_at_lh(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
  auto norm = [](Vec3 v) -> Vec3 {
    float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return (l > 1e-8f) ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 0, 1};
  };
  auto cross = [](Vec3 a, Vec3 b) -> Vec3 {
    return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  };
  auto dot = [](Vec3 a, Vec3 b) -> float { return a.x * b.x + a.y * b.y + a.z * b.z; };

  Vec3 z = norm(Vec3{at->x - eye->x, at->y - eye->y, at->z - eye->z});
  Vec3 x = norm(cross(*up, z));
  Vec3 y = cross(z, x);

  std::memset(out, 0, sizeof(*out));
  out->m[0][0] = x.x; out->m[0][1] = y.x; out->m[0][2] = z.x; out->m[0][3] = 0.0f;
  out->m[1][0] = x.y; out->m[1][1] = y.y; out->m[1][2] = z.y; out->m[1][3] = 0.0f;
  out->m[2][0] = x.z; out->m[2][1] = y.z; out->m[2][2] = z.z; out->m[2][3] = 0.0f;
  out->m[3][0] = -dot(x, *eye);
  out->m[3][1] = -dot(y, *eye);
  out->m[3][2] = -dot(z, *eye);
  out->m[3][3] = 1.0f;
}

void vec3_project(Vec3* out, const Vec3* v, const Viewport9* vp,
                  const Mat4* proj, const Mat4* view, const Mat4* world) {
  Mat4 m{};
  std::memset(&m, 0, sizeof(m));
  m.m[0][0] = m.m[1][1] = m.m[2][2] = m.m[3][3] = 1.0f;
  if (world) mat_mul(&m, &m, world);
  if (view)  mat_mul(&m, &m, view);
  if (proj)  mat_mul(&m, &m, proj);

  float x = v->x * m.m[0][0] + v->y * m.m[1][0] + v->z * m.m[2][0] + m.m[3][0];
  float y = v->x * m.m[0][1] + v->y * m.m[1][1] + v->z * m.m[2][1] + m.m[3][1];
  float z = v->x * m.m[0][2] + v->y * m.m[1][2] + v->z * m.m[2][2] + m.m[3][2];
  float w = v->x * m.m[0][3] + v->y * m.m[1][3] + v->z * m.m[2][3] + m.m[3][3];
  if (std::fabs(w) > 1e-8f) { x /= w; y /= w; z /= w; }

  if (vp) {
    out->x = vp->X + (1.0f + x) * (vp->Width * 0.5f);
    out->y = vp->Y + (1.0f - y) * (vp->Height * 0.5f);
    out->z = vp->MinZ + z * (vp->MaxZ - vp->MinZ);
  } else {
    *out = Vec3{x, y, z};
  }
}

URN_MS_ABI BOOL d3dx_CheckVersion(uint32_t, uint32_t) { return 1; }

URN_MS_ABI Mat4* d3dx_MatrixMultiply(Mat4* out, const Mat4* a, const Mat4* b) {
  if (out && a && b) mat_mul(out, a, b);
  return out;
}
URN_MS_ABI Mat4* d3dx_MatrixTranspose(Mat4* out, const Mat4* in) {
  if (out && in) mat_transpose(out, in);
  return out;
}
URN_MS_ABI Mat4* d3dx_MatrixLookAtLH(Mat4* out, const Vec3* eye, const Vec3* at, const Vec3* up) {
  if (out && eye && at && up) mat_look_at_lh(out, eye, at, up);
  return out;
}
URN_MS_ABI Vec3* d3dx_Vec3Project(Vec3* out, const Vec3* v, const Viewport9* vp,
                                  const Mat4* proj, const Mat4* view, const Mat4* world) {
  if (out && v) vec3_project(out, v, vp, proj, view, world);
  return out;
}

struct D3DXFontObj {
  omg64::ComHeader vt{};
  std::atomic<uint32_t> refs{1};
  int32_t height = 16;
};

URN_MS_ABI int32_t d3dxf_QI(D3DXFontObj* self, const void*, void** ppv) {
  if (!ppv) return static_cast<int32_t>(0x80004003u);
  self->refs.fetch_add(1);
  *ppv = self;
  return 0;
}
URN_MS_ABI uint32_t d3dxf_AddRef(D3DXFontObj* self) {
  return self->refs.fetch_add(1) + 1;
}
URN_MS_ABI uint32_t d3dxf_Release(D3DXFontObj* self) {
  uint32_t r = self->refs.fetch_sub(1) - 1;
  if (r == 0) { self->~D3DXFontObj(); low32_free(self); }
  return r;
}
URN_MS_ABI int32_t d3dxf_Ok1(D3DXFontObj*) { return 0; }
URN_MS_ABI int32_t d3dxf_Ok2(D3DXFontObj*, void*) { return 0; }
URN_MS_ABI int32_t d3dxf_Ok3(D3DXFontObj*, uint32_t, uint32_t) { return 0; }
URN_MS_ABI int32_t d3dxf_Ok4(D3DXFontObj*, uint32_t, uint32_t, void*) { return 0; }
URN_MS_ABI int32_t d3dxf_DrawText(D3DXFontObj* self, void*, const void*, int32_t, void*, uint32_t, uint32_t) {
  return self->height;
}

const omg64::ComVtblDual& get_vtbl_d3dx_font() {
  static omg64::ComVtblDual s_v = omg64::build_com_vtbl_dual("d3dx9_43.dll", "ID3DXFont", 18, {
    {0,  omg64::com_slot_dual<&d3dxf_QI>()},
    {1,  omg64::com_slot_dual<&d3dxf_AddRef>()},
    {2,  omg64::com_slot_dual<&d3dxf_Release>()},
    {3,  omg64::com_slot_dual<&d3dxf_Ok2>()},
    {4,  omg64::com_slot_dual<&d3dxf_Ok2>()},
    {5,  omg64::com_slot_dual<&d3dxf_Ok2>()},
    {6,  omg64::com_slot_dual<&d3dxf_Ok2>()},
    {7,  omg64::com_slot_dual<&d3dxf_Ok2>()},
    {8,  omg64::com_slot_dual<&d3dxf_Ok1>()},
    {9,  omg64::com_slot_dual<&d3dxf_Ok4>()},
    {10, omg64::com_slot_dual<&d3dxf_Ok3>()},
    {11, omg64::com_slot_dual<&d3dxf_Ok3>()},
    {12, omg64::com_slot_dual<&d3dxf_Ok3>()},
    {13, omg64::com_slot_dual<&d3dxf_Ok3>()},
    {14, omg64::com_slot_dual<&d3dxf_DrawText>()},
    {15, omg64::com_slot_dual<&d3dxf_DrawText>()},
    {16, omg64::com_slot_dual<&d3dxf_Ok1>()},
    {17, omg64::com_slot_dual<&d3dxf_Ok1>()},
  });
  return s_v;
}

URN_MS_ABI int32_t d3dx_CreateFont(void* /*dev*/, int32_t height, uint32_t /*width*/, uint32_t /*weight*/,
                                   uint32_t /*mips*/, BOOL /*italic*/, uint32_t /*charset*/, uint32_t /*outprec*/,
                                   uint32_t /*qual*/, uint32_t /*pitch*/, const void* /*face*/, D3DXFontObj** ppFont) {
  if (!ppFont) return static_cast<int32_t>(0x80070057u);
  auto* f = new (low32_calloc(1, sizeof(D3DXFontObj))) D3DXFontObj();
  get_vtbl_d3dx_font().bind(&f->vt, Runtime::instance().is_32bit_process());
  f->height = std::max(8, std::abs(height));
  *ppFont = f;
  return 0;
}

URN_MS_ABI int32_t d3dx_CreateFontIndirect(void* /*dev*/, const int32_t* desc, D3DXFontObj** ppFont) {
  if (!ppFont) return static_cast<int32_t>(0x80070057u);
  auto* f = new (low32_calloc(1, sizeof(D3DXFontObj))) D3DXFontObj();
  get_vtbl_d3dx_font().bind(&f->vt, Runtime::instance().is_32bit_process());
  if (desc) f->height = std::max(8, std::abs(desc[0]));
  *ppFont = f;
  return 0;
}

SDL_Surface* decode_sdl_image_mem(const void* data, size_t sz) {
  if (!data || sz < 8) return nullptr;
  SDL_IOStream* io = SDL_IOFromConstMem(data, sz);
  if (!io) return nullptr;
  const auto* b = static_cast<const uint8_t*>(data);
  if (b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return SDL_LoadPNG_IO(io, true);
  return SDL_LoadBMP_IO(io, true);
}

URN_MS_ABI int32_t d3dx_GetImageInfoFromFileInMemory(const void* data, uint32_t data_sz, uint32_t* inf) {
  if (!data || !data_sz || !inf) return static_cast<int32_t>(0x8876086Cu);
  SDL_Surface* s = decode_sdl_image_mem(data, data_sz);
  if (!s) return static_cast<int32_t>(0x8876086Cu);
  inf[0] = static_cast<uint32_t>(s->w);
  inf[1] = static_cast<uint32_t>(s->h);
  inf[2] = 1; inf[3] = 1; inf[4] = 21 /*D3DFMT_A8R8G8B8*/; inf[5] = 3 /*D3DRTYPE_TEXTURE*/; inf[6] = 3;
  SDL_DestroySurface(s);
  return 0;
}

URN_MS_ABI int32_t d3dx_LoadSurfaceFromFileInMemory(void* dst_surface, const void* /*dst_pal*/, const void* /*dst_rect*/,
                                                    const void* src_data, uint32_t src_sz, const void* /*src_rect*/,
                                                    uint32_t /*filter*/, uint32_t /*colorkey*/, uint32_t* src_info) {
  if (!dst_surface || !src_data || !src_sz) return static_cast<int32_t>(0x8876086Cu);
  SDL_Surface* raw = decode_sdl_image_mem(src_data, src_sz);
  if (!raw) return static_cast<int32_t>(0x8876086Cu);
  SDL_Surface* argb = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_ARGB8888);
  SDL_DestroySurface(raw);
  if (!argb) return static_cast<int32_t>(0x8876086Cu);
  if (src_info) {
    src_info[0] = static_cast<uint32_t>(argb->w); src_info[1] = static_cast<uint32_t>(argb->h);
    src_info[2] = 1; src_info[3] = 1; src_info[4] = 21; src_info[5] = 3; src_info[6] = 3;
  }
  auto* surf = Runtime::instance().is_32bit_process()
      ? static_cast<IDirect3DSurface9*>(static_cast<d3d9_impl::ComProxy32*>(dst_surface)->real)
      : static_cast<IDirect3DSurface9*>(dst_surface);
  if (surf) {
    D3DSURFACE_DESC desc{};
    surf->GetDesc(&desc);
    D3DLOCKED_RECT lr{};
    if (surf->LockRect(&lr, nullptr, 0) >= 0 && lr.pBits) {
      int cw = std::min<int>(argb->w, static_cast<int>(desc.Width));
      int ch = std::min<int>(argb->h, static_cast<int>(desc.Height));
      for (int y = 0; y < ch; ++y) {
        std::memcpy(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch,
                    static_cast<const uint8_t*>(argb->pixels) + y * argb->pitch,
                    static_cast<size_t>(cw) * 4);
      }
      surf->UnlockRect();
    }
  }
  SDL_DestroySurface(argb);
  return 0;
}

} // namespace

void register_d3dx9_apis(Runtime& rt) {
  for (const char* dll : {"d3dx9_43.dll", "d3dx9_42.dll", "d3dx9_41.dll", "d3dx9_40.dll",
                          "d3dx9_39.dll", "d3dx9_38.dll", "d3dx9_36.dll", "d3dx9_30.dll"}) {
    rt.register_api_both<&d3dx_CheckVersion>(dll,                 "D3DXCheckVersion");
    rt.register_api_both<&d3dx_MatrixMultiply>(dll,               "D3DXMatrixMultiply");
    rt.register_api_both<&d3dx_MatrixTranspose>(dll,              "D3DXMatrixTranspose");
    rt.register_api_both<&d3dx_MatrixLookAtLH>(dll,               "D3DXMatrixLookAtLH");
    rt.register_api_both<&d3dx_Vec3Project>(dll,                  "D3DXVec3Project");
    rt.register_api_both<&d3dx_CreateFont>(dll,                   "D3DXCreateFontA");
    rt.register_api_both<&d3dx_CreateFont>(dll,                   "D3DXCreateFontW");
    rt.register_api_both<&d3dx_CreateFontIndirect>(dll,           "D3DXCreateFontIndirectA");
    rt.register_api_both<&d3dx_CreateFontIndirect>(dll,           "D3DXCreateFontIndirectW");
    rt.register_api_both<&d3dx_GetImageInfoFromFileInMemory>(dll, "D3DXGetImageInfoFromFileInMemory");
    rt.register_api_both<&d3dx_LoadSurfaceFromFileInMemory>(dll,  "D3DXLoadSurfaceFromFileInMemory");
  }
}

void register_wow32_d3dx9() {
  // All d3dx9_*.dll exports are registered dual-ABI via register_d3dx9_apis(rt).
}

} // namespace urn::win32
