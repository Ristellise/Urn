#include "runtime/wow32_bridge.hpp"
#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"
#include "runtime/lowmem32.hpp"
#include "ashes/gpu/d3d9_internal.hpp"

#include <SDL3/SDL.h>
#include <atomic>
#include <cmath>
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
  // Left-handed Direct3D view matrix: zaxis = normal(At - Eye), xaxis = normal(cross(Up, zaxis)), yaxis = cross(zaxis, xaxis)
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

uint32_t w32_D3DXMatrixMultiply(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2]) mat_mul(static_cast<Mat4*>(p32(a[0])), static_cast<const Mat4*>(p32(a[1])), static_cast<const Mat4*>(p32(a[2])));
  return a[0];
}
uint32_t w32_D3DXMatrixTranspose(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1]) mat_transpose(static_cast<Mat4*>(p32(a[0])), static_cast<const Mat4*>(p32(a[1])));
  return a[0];
}
uint32_t w32_D3DXMatrixLookAtLH(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1] && a[2] && a[3]) {
    mat_look_at_lh(static_cast<Mat4*>(p32(a[0])), static_cast<const Vec3*>(p32(a[1])),
                   static_cast<const Vec3*>(p32(a[2])), static_cast<const Vec3*>(p32(a[3])));
  }
  return a[0];
}
uint32_t w32_D3DXVec3Project(const uint32_t* a, cpu::Guest32Regs*) {
  if (a[0] && a[1]) {
    vec3_project(static_cast<Vec3*>(p32(a[0])), static_cast<const Vec3*>(p32(a[1])),
                 static_cast<const Viewport9*>(p32(a[2])), static_cast<const Mat4*>(p32(a[3])),
                 static_cast<const Mat4*>(p32(a[4])), static_cast<const Mat4*>(p32(a[5])));
  }
  return a[0];
}

struct D3DXFontObj32 {
  uint32_t vtbl32 = 0;
  std::atomic<uint32_t> refs{1};
  int32_t height = 16;
};

uint32_t d3dxf_QI(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80004003u;
  static_cast<D3DXFontObj32*>(p32(a[0]))->refs.fetch_add(1);
  *static_cast<uint32_t*>(p32(a[2])) = a[0];
  return 0;
}
uint32_t d3dxf_AddRef(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<D3DXFontObj32*>(p32(a[0]))->refs.fetch_add(1) + 1;
}
uint32_t d3dxf_Release(const uint32_t* a, cpu::Guest32Regs*) {
  auto* f = static_cast<D3DXFontObj32*>(p32(a[0]));
  uint32_t r = f->refs.fetch_sub(1) - 1;
  if (r == 0) { f->~D3DXFontObj32(); low32_free(f); }
  return r;
}
uint32_t d3dxf_Ok(const uint32_t*, cpu::Guest32Regs*) { return 0; }
uint32_t d3dxf_DrawText(const uint32_t* a, cpu::Guest32Regs*) {
  return static_cast<uint32_t>(static_cast<D3DXFontObj32*>(p32(a[0]))->height);
}
uint32_t get_vtbl_d3dx_font32() {
  static uint32_t s_v = 0;
  if (!s_v) {
    s_v = d3d9_impl::build_d3d9_vtbl("d3dxfont", 18, {
      {0, {3, d3dxf_QI}}, {1, {1, d3dxf_AddRef}}, {2, {1, d3dxf_Release}},
      {3, {2, d3dxf_Ok}}, {4, {2, d3dxf_Ok}},     {5, {2, d3dxf_Ok}},
      {6, {2, d3dxf_Ok}}, {7, {2, d3dxf_Ok}},     {8, {1, d3dxf_Ok}},
      {9, {4, d3dxf_Ok}}, {10,{3, d3dxf_Ok}},     {11,{3, d3dxf_Ok}},
      {12,{3, d3dxf_Ok}}, {13,{3, d3dxf_Ok}},     {14,{7, d3dxf_DrawText}},
      {15,{7, d3dxf_DrawText}}, {16,{1, d3dxf_Ok}}, {17,{1, d3dxf_Ok}},
    });
  }
  return s_v;
}

uint32_t w32_D3DXCreateFontA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[11]) return 0x80070057u;
  auto* f = new (low32_calloc(1, sizeof(D3DXFontObj32))) D3DXFontObj32();
  f->vtbl32 = get_vtbl_d3dx_font32();
  f->height = std::max(8, std::abs(static_cast<int32_t>(a[1])));
  *static_cast<uint32_t*>(p32(a[11])) = to32(f);
  return 0;
}
uint32_t w32_D3DXCreateFontIndirectA(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[2]) return 0x80070057u;
  auto* f = new (low32_calloc(1, sizeof(D3DXFontObj32))) D3DXFontObj32();
  f->vtbl32 = get_vtbl_d3dx_font32();
  if (a[1]) f->height = std::max(8, std::abs(*static_cast<const int32_t*>(p32(a[1]))));
  *static_cast<uint32_t*>(p32(a[2])) = to32(f);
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

uint32_t w32_D3DXGetImageInfoFromFileInMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[1] || !a[2]) return 0x8876086Cu;
  SDL_Surface* s = decode_sdl_image_mem(p32(a[0]), a[1]);
  if (!s) return 0x8876086Cu;
  auto* inf = static_cast<uint32_t*>(p32(a[2]));
  inf[0] = static_cast<uint32_t>(s->w);
  inf[1] = static_cast<uint32_t>(s->h);
  inf[2] = 1; inf[3] = 1; inf[4] = 21 /*D3DFMT_A8R8G8B8*/; inf[5] = 3 /*D3DRTYPE_TEXTURE*/; inf[6] = 3;
  SDL_DestroySurface(s);
  return 0;
}

uint32_t w32_D3DXLoadSurfaceFromFileInMemory(const uint32_t* a, cpu::Guest32Regs*) {
  if (!a[0] || !a[3] || !a[4]) return 0x8876086Cu;
  SDL_Surface* raw = decode_sdl_image_mem(p32(a[3]), a[4]);
  if (!raw) return 0x8876086Cu;
  SDL_Surface* argb = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_ARGB8888);
  SDL_DestroySurface(raw);
  if (!argb) return 0x8876086Cu;
  if (a[8]) {
    auto* inf = static_cast<uint32_t*>(p32(a[8]));
    inf[0] = static_cast<uint32_t>(argb->w); inf[1] = static_cast<uint32_t>(argb->h);
    inf[2] = 1; inf[3] = 1; inf[4] = 21; inf[5] = 3; inf[6] = 3;
  }
  auto* surf = static_cast<IDirect3DSurface9*>(static_cast<d3d9_impl::ComProxy32*>(p32(a[0]))->real);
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
  SDL_DestroySurface(argb);
  return 0;
}

} // namespace

void register_wow32_d3dx9() {
  for (const char* dll : {"d3dx9_43.dll", "d3dx9_42.dll", "d3dx9_36.dll"}) {
    reg32_custom(dll, "D3DXCheckVersion",                 2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
    reg32_custom(dll, "D3DXMatrixMultiply",               3, w32_D3DXMatrixMultiply);
    reg32_custom(dll, "D3DXMatrixTranspose",              2, w32_D3DXMatrixTranspose);
    reg32_custom(dll, "D3DXMatrixLookAtLH",               4, w32_D3DXMatrixLookAtLH);
    reg32_custom(dll, "D3DXVec3Project",                  6, w32_D3DXVec3Project);
    reg32_custom(dll, "D3DXCreateFontA",                 12, w32_D3DXCreateFontA);
    reg32_custom(dll, "D3DXCreateFontW",                 12, w32_D3DXCreateFontA);
    reg32_custom(dll, "D3DXCreateFontIndirectA",          3, w32_D3DXCreateFontIndirectA);
    reg32_custom(dll, "D3DXCreateFontIndirectW",          3, w32_D3DXCreateFontIndirectA);
    reg32_custom(dll, "D3DXGetImageInfoFromFileInMemory", 3, w32_D3DXGetImageInfoFromFileInMemory);
    reg32_custom(dll, "D3DXLoadSurfaceFromFileInMemory",  9, w32_D3DXLoadSurfaceFromFileInMemory);
  }
}

} // namespace urn::win32
