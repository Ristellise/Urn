#include "runtime/wow32_bridge.hpp"
#include "runtime/win32_types.hpp"
#include "runtime/runtime.hpp"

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

} // namespace

void register_wow32_d3dx9() {
  for (const char* dll : {"d3dx9_43.dll", "d3dx9_42.dll", "d3dx9_36.dll"}) {
    reg32_custom(dll, "D3DXCheckVersion",    2, [](const uint32_t*, cpu::Guest32Regs*) -> uint32_t { return 1u; });
    reg32_custom(dll, "D3DXMatrixMultiply",  3, w32_D3DXMatrixMultiply);
    reg32_custom(dll, "D3DXMatrixTranspose", 2, w32_D3DXMatrixTranspose);
    reg32_custom(dll, "D3DXMatrixLookAtLH",  4, w32_D3DXMatrixLookAtLH);
    reg32_custom(dll, "D3DXVec3Project",     6, w32_D3DXVec3Project);
  }
}

} // namespace urn::win32
