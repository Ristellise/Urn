#pragma once

#include "ashes/gpu/d3d9_gles3.hpp"
#include "ashes/gpu/d3d9_gles3_gl.hpp"

#include <atomic>
#include <cstdint>
#include <vector>

namespace urn::win32::d3d9_gles3 {

class GlDevice9;
void invalidate_gl_tex_bindings(GlDevice9* dev);
void invalidate_gl_fbo_binding(GlDevice9* dev);
class GlTexture9;

uint32_t fmt_bpp(D3DFORMAT fmt);
uint32_t fmt_row_pitch(D3DFORMAT fmt, uint32_t w);
uint32_t fmt_surface_bytes(D3DFORMAT fmt, uint32_t w, uint32_t h);
void unpack_to_rgba8(D3DFORMAT fmt, const uint8_t* src, uint32_t src_pitch,
                     uint8_t* dst_rgba, uint32_t w, uint32_t h);
void pack_from_rgba8(D3DFORMAT fmt, const uint8_t* src_rgba,
                     uint8_t* dst, uint32_t dst_pitch, uint32_t w, uint32_t h);

class GlSurface9 final : public IDirect3DSurface9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  GlTexture9* owner_tex = nullptr;
  UINT width = 0, height = 0;
  D3DFORMAT format = D3DFMT_A8R8G8B8;
  D3DPOOL pool = D3DPOOL_DEFAULT;
  DWORD usage = 0;
  bool is_backbuffer = false;

  GLuint gl_tex = 0;
  GLuint gl_fbo = 0;
  GLuint gl_depth_rb = 0;
  bool owns_gl_tex = false;
  bool gpu_dirty = false; // GPU FBO has newer pixels than cpu_bytes
  bool cpu_dirty = false; // cpu_bytes has newer pixels than gl_tex
  RECT dirty_rc{0, 0, 0, 0};

  std::vector<uint8_t> cpu_bytes;
  uint32_t cpu_pitch = 0;

  GlSurface9(GlDevice9* d, UINT w, UINT h, D3DFORMAT fmt, DWORD u, D3DPOOL p,
             GlTexture9* owner = nullptr, GLuint shared_tex = 0, bool bb = false);
  ~GlSurface9();

  void ensure_gl_texture();
  void ensure_gl_fbo(bool with_depth = false);
  void upload_cpu_to_gl();
  void readback_gl_to_cpu();

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override;
  ULONG   STDMETHODCALLTYPE Release() override;
  // IDirect3DResource9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void*, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void*, DWORD*) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
  DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
  void    STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
  // IDirect3DSurface9
  HRESULT STDMETHODCALLTYPE GetContainer(REFIID, void** pp) override;
  HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* pDesc) override;
  HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect() override;
  HRESULT STDMETHODCALLTYPE GetDC(HDC*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override { return D3D_OK; }
};

class GlTexture9 final : public IDirect3DTexture9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  UINT width = 0, height = 0, levels = 1;
  DWORD usage = 0;
  D3DFORMAT format = D3DFMT_A8R8G8B8;
  D3DPOOL pool = D3DPOOL_MANAGED;
  GLuint gl_tex = 0;
  GLint  gl_mag = GL_LINEAR;
  GLint  gl_min = GL_LINEAR;
  GLint  gl_wrap_s = GL_CLAMP_TO_EDGE;
  GLint  gl_wrap_t = GL_CLAMP_TO_EDGE;
  GlSurface9* level0 = nullptr;

  GlTexture9(GlDevice9* d, UINT w, UINT h, UINT lvls, DWORD u, D3DFORMAT fmt, D3DPOOL p);
  ~GlTexture9();

  void ensure_ready();

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override;
  ULONG   STDMETHODCALLTYPE Release() override;
  // IDirect3DResource9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void*, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void*, DWORD*) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
  DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
  void    STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
  // IDirect3DBaseTexture9
  DWORD   STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
  DWORD   STDMETHODCALLTYPE GetLOD() override { return 0; }
  DWORD   STDMETHODCALLTYPE GetLevelCount() override { return levels; }
  HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return D3D_OK; }
  D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
  void    STDMETHODCALLTYPE GenerateMipSubLevels() override {}
  // IDirect3DTexture9
  HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT Level, D3DSURFACE_DESC* pDesc) override;
  HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT Level, IDirect3DSurface9** ppSurface) override;
  HRESULT STDMETHODCALLTYPE LockRect(UINT Level, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect(UINT Level) override;
  HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT*) override { return D3D_OK; }
};

class GlVertexBuffer9 final : public IDirect3DVertexBuffer9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  UINT length = 0;
  DWORD usage = 0, fvf = 0;
  D3DPOOL pool = D3DPOOL_DEFAULT;
  std::vector<uint8_t> data;

  GlVertexBuffer9(GlDevice9* d, UINT len, DWORD u, DWORD f, D3DPOOL p);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void*, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void*, DWORD*) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
  DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
  void    STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VERTEXBUFFER; }
  HRESULT STDMETHODCALLTYPE Lock(UINT off, UINT sz, void** ppb, DWORD) override;
  HRESULT STDMETHODCALLTYPE Unlock() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC* pDesc) override;
};

class GlIndexBuffer9 final : public IDirect3DIndexBuffer9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  UINT length = 0;
  DWORD usage = 0;
  D3DFORMAT format = D3DFMT_INDEX16;
  D3DPOOL pool = D3DPOOL_DEFAULT;
  std::vector<uint8_t> data;

  GlIndexBuffer9(GlDevice9* d, UINT len, DWORD u, D3DFORMAT fmt, D3DPOOL p);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void*, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void*, DWORD*) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
  DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
  void    STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_INDEXBUFFER; }
  HRESULT STDMETHODCALLTYPE Lock(UINT off, UINT sz, void** ppb, DWORD) override;
  HRESULT STDMETHODCALLTYPE Unlock() override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC* pDesc) override;
};

class GlSwapChain9 final : public IDirect3DSwapChain9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  explicit GlSwapChain9(GlDevice9* d) : dev(d) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE Present(const RECT*, const RECT*, HWND, const RGNDATA*, DWORD) override;
  HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9*) override;
  HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9**) override;
  HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* rs) override;
  HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* dm) override;
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* pp) override;
};

class GlStateBlock9 final : public IDirect3DStateBlock9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  D3DSTATEBLOCKTYPE type = D3DSBT_ALL;
  DWORD rs[256]{};
  DWORD tss[8][33]{};
  DWORD samp[16][14]{};
  DWORD fvf = 0;

  GlStateBlock9(GlDevice9* d, D3DSTATEBLOCKTYPE t);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE Capture() override;
  HRESULT STDMETHODCALLTYPE Apply() override;
};

class GlQuery9 final : public IDirect3DQuery9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  D3DQUERYTYPE type = D3DQUERYTYPE_EVENT;
  GlQuery9(GlDevice9* d, D3DQUERYTYPE t) : dev(d), type(t) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type; }
  DWORD   STDMETHODCALLTYPE GetDataSize() override { return 4; }
  HRESULT STDMETHODCALLTYPE Issue(DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetData(void* p, DWORD sz, DWORD) override;
};

class GlVertexDecl9 final : public IDirect3DVertexDeclaration9 {
public:
  std::atomic<ULONG> refs{1};
  GlDevice9* dev = nullptr;
  std::vector<D3DVERTEXELEMENT9> elems;
  GlVertexDecl9(GlDevice9* d, const D3DVERTEXELEMENT9* e);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override;
  ULONG   STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG   STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (r == 0) delete this; return r; }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** ppDevice) override;
  HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9* out, UINT* cnt) override;
};

} // namespace urn::win32::d3d9_gles3
