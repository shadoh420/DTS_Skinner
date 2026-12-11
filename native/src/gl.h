// OpenGL 1.1 entry points loaded at runtime from the OS's GL library (opengl32.dll on Windows).
#ifndef SKINNER_GL_H
#define SKINNER_GL_H
#include <stdint.h>

#if defined(__x86_64__)
#define GLAPI_ __attribute__((__ms_abi__))  // opengl32.dll uses the Windows x64 calling convention
#else
#define GLAPI_
#endif

typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef double GLdouble;
typedef unsigned char GLubyte, GLboolean;

#define GL_FUNCS(X) \
  X(void, Clear, (GLbitfield)) \
  X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
  X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
  X(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) \
  X(void, MatrixMode, (GLenum)) \
  X(void, LoadIdentity, (void)) \
  X(void, LoadMatrixf, (const GLfloat *)) \
  X(void, Ortho, (GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble)) \
  X(void, Enable, (GLenum)) \
  X(void, Disable, (GLenum)) \
  X(void, BlendFunc, (GLenum, GLenum)) \
  X(void, AlphaFunc, (GLenum, GLfloat)) \
  X(void, DepthMask, (GLboolean)) \
  X(void, DepthFunc, (GLenum)) \
  X(void, PolygonMode, (GLenum, GLenum)) \
  X(void, CullFace, (GLenum)) \
  X(void, GenTextures, (GLsizei, GLuint *)) \
  X(void, DeleteTextures, (GLsizei, const GLuint *)) \
  X(void, BindTexture, (GLenum, GLuint)) \
  X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
  X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
  X(void, GetTexImage, (GLenum, GLint, GLenum, GLenum, void *)) \
  X(void, Fogi, (GLenum, GLint)) \
  X(void, Fogf, (GLenum, GLfloat)) \
  X(void, Fogfv, (GLenum, const GLfloat *)) \
  X(void, PointSize, (GLfloat)) \
  X(void, TexParameteri, (GLenum, GLenum, GLint)) \
  X(void, TexEnvi, (GLenum, GLenum, GLint)) \
  X(void, PixelStorei, (GLenum, GLint)) \
  X(void, Begin, (GLenum)) \
  X(void, End, (void)) \
  X(void, Vertex2f, (GLfloat, GLfloat)) \
  X(void, Vertex3f, (GLfloat, GLfloat, GLfloat)) \
  X(void, TexCoord2f, (GLfloat, GLfloat)) \
  X(void, Color4f, (GLfloat, GLfloat, GLfloat, GLfloat)) \
  X(void, Color4ub, (GLubyte, GLubyte, GLubyte, GLubyte)) \
  X(void, EnableClientState, (GLenum)) \
  X(void, DisableClientState, (GLenum)) \
  X(void, VertexPointer, (GLint, GLenum, GLsizei, const void *)) \
  X(void, NormalPointer, (GLenum, GLsizei, const void *)) \
  X(void, TexCoordPointer, (GLint, GLenum, GLsizei, const void *)) \
  X(void, ColorPointer, (GLint, GLenum, GLsizei, const void *)) \
  X(GLuint, GenLists, (GLsizei)) \
  X(void, NewList, (GLuint, GLenum)) \
  X(void, EndList, (void)) \
  X(void, CallList, (GLuint)) \
  X(void, DeleteLists, (GLuint, GLsizei)) \
  X(void, DrawElements, (GLenum, GLsizei, GLenum, const void *)) \
  X(void, Lightfv, (GLenum, GLenum, const GLfloat *)) \
  X(void, LightModelfv, (GLenum, const GLfloat *)) \
  X(void, ColorMaterial, (GLenum, GLenum)) \
  X(void, ShadeModel, (GLenum)) \
  X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
  X(void, Finish, (void)) \
  X(GLenum, GetError, (void)) \
  X(const GLubyte *, GetString, (GLenum))

#define X(ret, name, args) extern ret(GLAPI_ *gl##name) args;
#ifdef __cplusplus
extern "C" {
#endif
GL_FUNCS(X)
int gl_load(char *missing, int len);  // 0 when every entry point resolved
#ifdef __cplusplus
}
#endif
#undef X

enum {
  GL_DEPTH_BUFFER_BIT = 0x100, GL_COLOR_BUFFER_BIT = 0x4000,
  GL_TRIANGLES = 4, GL_QUADS = 7, GL_LINES = 1, GL_LINE_LOOP = 2,
  GL_MODELVIEW = 0x1700, GL_PROJECTION = 0x1701,
  GL_DEPTH_TEST = 0x0B71, GL_BLEND = 0x0BE2, GL_ALPHA_TEST = 0x0BC0, GL_TEXTURE_2D = 0x0DE1,
  GL_CULL_FACE = 0x0B44, GL_SCISSOR_TEST = 0x0C11, GL_LIGHTING = 0x0B50, GL_LIGHT0 = 0x4000,
  GL_COLOR_MATERIAL = 0x0B57, GL_NORMALIZE = 0x0BA1, GL_LIGHT_MODEL_TWO_SIDE = 0x0B52,
  GL_SRC_ALPHA = 0x0302, GL_ONE_MINUS_SRC_ALPHA = 0x0303, GL_ONE = 1, GL_GREATER = 0x0204, GL_LEQUAL = 0x0203, GL_GEQUAL = 0x0206,
  GL_LESS = 0x0201, GL_FRONT_AND_BACK = 0x0408, GL_FRONT = 0x0404, GL_BACK = 0x0405, GL_LINE = 0x1B01, GL_FILL = 0x1B02,
  GL_RGBA = 0x1908, GL_RGB = 0x1907, GL_UNSIGNED_BYTE = 0x1401, GL_UNSIGNED_INT = 0x1405, GL_FLOAT = 0x1406,
  GL_TEXTURE_MAG_FILTER = 0x2800, GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_WRAP_S = 0x2802,
  GL_TEXTURE_WRAP_T = 0x2803, GL_NEAREST = 0x2600, GL_LINEAR = 0x2601, GL_REPEAT = 0x2901, GL_CLAMP = 0x2900,
  GL_TEXTURE_ENV = 0x2300, GL_TEXTURE_ENV_MODE = 0x2200, GL_MODULATE = 0x2100,
  GL_COMBINE = 0x8570, GL_COMBINE_RGB = 0x8571, GL_COMBINE_ALPHA = 0x8572, GL_RGB_SCALE = 0x8573,  // GL 1.3 texture combine
  GL_UNPACK_ALIGNMENT = 0x0CF5, GL_PACK_ALIGNMENT = 0x0D05, GL_UNPACK_ROW_LENGTH = 0x0CF2,
  GL_VERTEX_ARRAY = 0x8074, GL_NORMAL_ARRAY = 0x8075, GL_COLOR_ARRAY = 0x8076, GL_TEXTURE_COORD_ARRAY = 0x8078,
  GL_COMPILE = 0x1300,
  GL_POSITION = 0x1203, GL_DIFFUSE = 0x1201, GL_AMBIENT = 0x1200, GL_LIGHT_MODEL_AMBIENT = 0x0B53,
  GL_AMBIENT_AND_DIFFUSE = 0x1602, GL_SMOOTH = 0x1D01,
  GL_VENDOR = 0x1F00, GL_RENDERER = 0x1F01, GL_VERSION = 0x1F02,
  GL_FRAGMENT_SHADER = 0x8B30, GL_VERTEX_SHADER = 0x8B31, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
  GL_TEXTURE0 = 0x84C0, GL_TEXTURE1 = 0x84C1, GL_CLAMP_TO_EDGE = 0x812F,
  GL_FOG = 0x0B60, GL_FOG_MODE = 0x0B65, GL_FOG_START = 0x0B63, GL_FOG_END = 0x0B64, GL_FOG_COLOR = 0x0B66,
  GL_POINTS = 0, GL_TRIANGLE_FAN = 6,
};

// GL 1.3 multitexture, optional (building lightmaps): from the driver, each null when absent.
#define GL13_FUNCS(X) \
  X(void, ActiveTexture, (GLenum)) \
  X(void, ClientActiveTexture, (GLenum))

// GL 2.0 shaders, optional (per-pixel lighting): from the driver, each null when absent.
typedef char GLchar;
#define GL2_FUNCS(X) \
  X(GLuint, CreateShader, (GLenum)) \
  X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
  X(void, CompileShader, (GLuint)) \
  X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
  X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
  X(GLuint, CreateProgram, (void)) \
  X(void, AttachShader, (GLuint, GLuint)) \
  X(void, LinkProgram, (GLuint)) \
  X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
  X(void, UseProgram, (GLuint)) \
  X(GLint, GetUniformLocation, (GLuint, const GLchar *)) \
  X(void, Uniform1i, (GLint, GLint)) \
  X(void, Uniform3f, (GLint, GLfloat, GLfloat, GLfloat)) \
  X(void, Uniform1f, (GLint, GLfloat)) \
  X(void, Uniform2f, (GLint, GLfloat, GLfloat)) \
  X(void, Uniform4fv, (GLint, GLsizei, const GLfloat *)) \
  X(void, DeleteShader, (GLuint)) \
  X(void, DeleteProgram, (GLuint))
#endif
