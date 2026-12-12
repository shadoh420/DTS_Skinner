// A software OpenGL 1.1: the subset the app uses (gl.h's GL_FUNCS), drawn on the CPU into a BGRA frame, plus GL 1.3's
// second texture unit and the GL 2.0 calls for the app's map shader, which it draws in C (softgl.c).
// For systems the app reaches without a GL library (the Linux X11 and framebuffer backends), and on Windows with
// SKINNER_SOFTGL=1, to compare against the driver.
#ifndef SKINNER_SOFTGL_H
#define SKINNER_SOFTGL_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void *softgl_proc(const char *name);  // an entry point by its gl name, or 0
void softgl_resize(int width, int height);
// Draws everything queued and returns the frame: width x height pixels, top row first, 0xAARRGGBB (bytes B, G, R, A).
const uint32_t *softgl_frame(void);
#ifdef __cplusplus
}
#endif
#endif
