#pragma once

#include <SDL3/SDL.h>
#include <cstdint>

#ifdef __ANDROID__
#include <GLES3/gl3.h>
#ifndef APIENTRY
#define APIENTRY GL_APIENTRY
#endif
#else
#define GL_GLEXT_PROTOTYPES 0
#include <SDL3/SDL_opengl.h>
#endif

namespace urn::win32::d3d9_gles3::gl {

#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_RENDERBUFFER 0x8D41
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER 0x8892
#define GL_STREAM_DRAW 0x88E0
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_TEXTURE0 0x84C0
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_MIRRORED_REPEAT 0x8370
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_MIN 0x8007
#define GL_MAX 0x8008
#endif

struct FnTable {
  void   (APIENTRY *ActiveTexture)(GLenum);
  void   (APIENTRY *AttachShader)(GLuint, GLuint);
  void   (APIENTRY *BindBuffer)(GLenum, GLuint);
  void   (APIENTRY *BindFramebuffer)(GLenum, GLuint);
  void   (APIENTRY *BindRenderbuffer)(GLenum, GLuint);
  void   (APIENTRY *BindTexture)(GLenum, GLuint);
  void   (APIENTRY *BindVertexArray)(GLuint);
  void   (APIENTRY *BlendEquationSeparate)(GLenum, GLenum);
  void   (APIENTRY *BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
  void   (APIENTRY *BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
  void   (APIENTRY *BufferData)(GLenum, GLsizeiptr, const void*, GLenum);
  void   (APIENTRY *BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void*);
  void   (APIENTRY *Clear)(GLbitfield);
  void   (APIENTRY *ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
  void   (APIENTRY *ClearDepthf)(GLfloat);
  void   (APIENTRY *CompileShader)(GLuint);
  GLuint (APIENTRY *CreateProgram)(void);
  GLuint (APIENTRY *CreateShader)(GLenum);
  void   (APIENTRY *CullFace)(GLenum);
  void   (APIENTRY *DeleteBuffers)(GLsizei, const GLuint*);
  void   (APIENTRY *DeleteFramebuffers)(GLsizei, const GLuint*);
  void   (APIENTRY *DeleteProgram)(GLuint);
  void   (APIENTRY *DeleteRenderbuffers)(GLsizei, const GLuint*);
  void   (APIENTRY *DeleteShader)(GLuint);
  void   (APIENTRY *DeleteTextures)(GLsizei, const GLuint*);
  void   (APIENTRY *DeleteVertexArrays)(GLsizei, const GLuint*);
  void   (APIENTRY *DepthFunc)(GLenum);
  void   (APIENTRY *DepthMask)(GLboolean);
  void   (APIENTRY *Disable)(GLenum);
  void   (APIENTRY *DrawArrays)(GLenum, GLint, GLsizei);
  void   (APIENTRY *Enable)(GLenum);
  void   (APIENTRY *EnableVertexAttribArray)(GLuint);
  void   (APIENTRY *FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
  void   (APIENTRY *FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
  void   (APIENTRY *FrontFace)(GLenum);
  void   (APIENTRY *GenBuffers)(GLsizei, GLuint*);
  void   (APIENTRY *GenFramebuffers)(GLsizei, GLuint*);
  void   (APIENTRY *GenRenderbuffers)(GLsizei, GLuint*);
  void   (APIENTRY *GenTextures)(GLsizei, GLuint*);
  void   (APIENTRY *GenVertexArrays)(GLsizei, GLuint*);
  void   (APIENTRY *GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
  void   (APIENTRY *GetProgramiv)(GLuint, GLenum, GLint*);
  void   (APIENTRY *GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
  void   (APIENTRY *GetShaderiv)(GLuint, GLenum, GLint*);
  const GLubyte* (APIENTRY *GetString)(GLenum);
  GLint  (APIENTRY *GetUniformLocation)(GLuint, const GLchar*);
  void   (APIENTRY *LinkProgram)(GLuint);
  void   (APIENTRY *PixelStorei)(GLenum, GLint);
  void   (APIENTRY *ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
  void   (APIENTRY *RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
  void   (APIENTRY *Scissor)(GLint, GLint, GLsizei, GLsizei);
  void   (APIENTRY *ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*);
  void   (APIENTRY *TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
  void   (APIENTRY *TexParameteri)(GLenum, GLenum, GLint);
  void   (APIENTRY *TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*);
  void   (APIENTRY *Uniform1f)(GLint, GLfloat);
  void   (APIENTRY *Uniform1i)(GLint, GLint);
  void   (APIENTRY *Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
  void   (APIENTRY *Uniform4fv)(GLint, GLsizei, const GLfloat*);
  void   (APIENTRY *UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*);
  void   (APIENTRY *UseProgram)(GLuint);
  void   (APIENTRY *VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
  void   (APIENTRY *Viewport)(GLint, GLint, GLsizei, GLsizei);
};

inline FnTable& fn() {
  static FnTable s{};
  return s;
}

inline bool load_procs() {
  auto& f = fn();
  if (f.CreateProgram) return true;
#define URN_GL_LOAD(name) f.name = reinterpret_cast<decltype(f.name)>(SDL_GL_GetProcAddress("gl" #name))
  URN_GL_LOAD(ActiveTexture);       URN_GL_LOAD(AttachShader);
  URN_GL_LOAD(BindBuffer);          URN_GL_LOAD(BindFramebuffer);
  URN_GL_LOAD(BindRenderbuffer);    URN_GL_LOAD(BindTexture);
  URN_GL_LOAD(BindVertexArray);     URN_GL_LOAD(BlendEquationSeparate);
  URN_GL_LOAD(BlendFuncSeparate);   URN_GL_LOAD(BlitFramebuffer);
  URN_GL_LOAD(BufferData);          URN_GL_LOAD(BufferSubData);
  URN_GL_LOAD(Clear);               URN_GL_LOAD(ClearColor);
  URN_GL_LOAD(ClearDepthf);         URN_GL_LOAD(CompileShader);
  URN_GL_LOAD(CreateProgram);       URN_GL_LOAD(CreateShader);
  URN_GL_LOAD(CullFace);            URN_GL_LOAD(DeleteBuffers);
  URN_GL_LOAD(DeleteFramebuffers);  URN_GL_LOAD(DeleteProgram);
  URN_GL_LOAD(DeleteRenderbuffers); URN_GL_LOAD(DeleteShader);
  URN_GL_LOAD(DeleteTextures);      URN_GL_LOAD(DeleteVertexArrays);
  URN_GL_LOAD(DepthFunc);           URN_GL_LOAD(DepthMask);
  URN_GL_LOAD(Disable);             URN_GL_LOAD(DrawArrays);
  URN_GL_LOAD(Enable);              URN_GL_LOAD(EnableVertexAttribArray);
  URN_GL_LOAD(FramebufferRenderbuffer); URN_GL_LOAD(FramebufferTexture2D);
  URN_GL_LOAD(FrontFace);           URN_GL_LOAD(GenBuffers);
  URN_GL_LOAD(GenFramebuffers);     URN_GL_LOAD(GenRenderbuffers);
  URN_GL_LOAD(GenTextures);         URN_GL_LOAD(GenVertexArrays);
  URN_GL_LOAD(GetProgramInfoLog);   URN_GL_LOAD(GetProgramiv);
  URN_GL_LOAD(GetShaderInfoLog);    URN_GL_LOAD(GetShaderiv);
  URN_GL_LOAD(GetString);           URN_GL_LOAD(GetUniformLocation);
  URN_GL_LOAD(LinkProgram);         URN_GL_LOAD(PixelStorei);
  URN_GL_LOAD(ReadPixels);          URN_GL_LOAD(RenderbufferStorage);
  URN_GL_LOAD(Scissor);             URN_GL_LOAD(ShaderSource);
  URN_GL_LOAD(TexImage2D);          URN_GL_LOAD(TexParameteri);
  URN_GL_LOAD(TexSubImage2D);       URN_GL_LOAD(Uniform1f);
  URN_GL_LOAD(Uniform1i);           URN_GL_LOAD(Uniform4f);
  URN_GL_LOAD(Uniform4fv);          URN_GL_LOAD(UniformMatrix4fv);
  URN_GL_LOAD(UseProgram);          URN_GL_LOAD(VertexAttribPointer);
  URN_GL_LOAD(Viewport);
#undef URN_GL_LOAD
  return f.CreateProgram != nullptr && f.GenFramebuffers != nullptr;
}

} // namespace urn::win32::d3d9_gles3::gl
