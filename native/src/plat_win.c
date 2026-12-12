// Win32 + WGL implementation of plat.h, built with Cosmopolitan's NT bindings.
// opengl32.dll and shell32's drag-and-drop are not in Cosmopolitan's import table, so they are
// loaded with LoadLibrary/GetProcAddress and called through ms_abi function pointers.
#include "plat.h"
#include "softgl.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <cosmo.h>
#include "libc/dce.h"
#include "libc/nexgen32e/nt2sysv.h"
#include "libc/nt/dll.h"
#include "libc/nt/events.h"
#include "libc/nt/files.h"
#include "libc/nt/struct/win32finddata.h"
#include "libc/nt/messagebox.h"
#include "libc/nt/paint.h"
#include "libc/nt/runtime.h"
#include "libc/nt/struct/msg.h"
#include "libc/nt/struct/openfilename.h"
#include "libc/nt/struct/rect.h"
#include "libc/nt/struct/wndclass.h"
#include "libc/nt/windows.h"
#include "libc/runtime/stack.h"

#ifdef __x86_64__
#define WINAPI __attribute__((__ms_abi__))
#else
#define WINAPI
#endif

// Imported by Cosmopolitan but not declared in its headers.
int32_t PeekMessage(struct NtMsg *, int64_t, uint32_t, uint32_t, uint32_t);
int64_t GetDC(int64_t);
int32_t ReleaseDC(int64_t, int64_t);
int32_t ChoosePixelFormat(int64_t, const void *);
int32_t SetPixelFormat(int64_t, int32_t, const void *);
int32_t SwapBuffers(int64_t);
int32_t GetOpenFileName(struct NtOpenFilename *);
int32_t GetSaveFileName(struct NtOpenFilename *);
int32_t AdjustWindowRect(struct NtRect *, uint32_t, int32_t);

struct Pfd {  // PIXELFORMATDESCRIPTOR
  uint16_t nSize, nVersion;
  uint32_t dwFlags;
  uint8_t iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift,
      cAlphaBits, cAlphaShift, cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits,
      cDepthBits, cStencilBits, cAuxBuffers, iLayerType, bReserved;
  uint32_t dwLayerMask, dwVisibleMask, dwDamageMask;
};

static int64_t (WINAPI *wglCreateContext_)(int64_t);
static int32_t (WINAPI *wglMakeCurrent_)(int64_t, int64_t);
static int32_t (WINAPI *wglDeleteContext_)(int64_t);
static void (WINAPI *DragAcceptFiles_)(int64_t, int32_t);
static uint32_t (WINAPI *DragQueryFileW_)(int64_t, uint32_t, char16_t *, uint32_t);
static void (WINAPI *DragFinish_)(int64_t);
static int32_t (WINAPI *PostMessage_)(int64_t, uint32_t, uint64_t, int64_t);  // not in cosmocc 3.9.2's imports

static int64_t hwnd, hdc, hglrc, opengl32;
static int soft;  // SKINNER_SOFTGL: the software GL instead of opengl32.dll
static void *(WINAPI *wglGetProcAddress_)(const char *);
static int msaa;  // samples of the window's pixel format, 0 without MSAA
int plat_msaa(void) { return msaa; }
static int width_, height_, mouse_x, mouse_y;
static PlatEvent queue[256];
static int head, tail;
static char dropped[1024];
static int quiet, walking, walk_x, walk_y;
#define TEST_INPUT 0x8000  // wParam bit on posted test mouse messages (MK_ flags stop at 0x0040)
void plat_quiet(int on) { quiet = on; }
struct Point32 { int32_t x, y; };
static int32_t (WINAPI *SetCursorPos_)(int32_t, int32_t);
static int32_t (WINAPI *ClientToScreen_)(int64_t, struct Point32 *);
static int32_t (WINAPI *ShowCursor_)(int32_t);
static int32_t (WINAPI *ClipCursor_)(const struct NtRect *);
static int64_t (WINAPI *GetWindowLongPtr_)(int64_t, int32_t);
static int64_t (WINAPI *SetWindowLongPtr_)(int64_t, int32_t, int64_t);
static int32_t (WINAPI *GetWindowRect_)(int64_t, struct NtRect *);
static int64_t (WINAPI *MonitorFromWindow_)(int64_t, uint32_t);
static int32_t (WINAPI *GetMonitorInfo_)(int64_t, void *);
static int32_t (WINAPI *SetWindowPos_)(int64_t, int64_t, int32_t, int32_t, int32_t, int32_t, uint32_t);

static void push(PlatEvent e) {
  int next = (tail + 1) % 256;
  if (next == head) return;  // ponytail: drops input when 255 events queue up unread; the app drains every frame
  queue[tail] = e;
  tail = next;
}

static int mods(void) {
  return ((GetKeyState(0x10) & 0x8000) ? MOD_SHIFT : 0) | ((GetKeyState(0x11) & 0x8000) ? MOD_CTRL : 0);
}

static void utf8to16(const char *s, char16_t *out, int n) {
  int i = 0;
  while (*s && i < n - 2) {
    unsigned c = (unsigned char)*s++;
    if (c >= 0xf0 && s[0] && s[1] && s[2]) {
      c = ((c & 7) << 18) | ((s[0] & 63) << 12) | ((s[1] & 63) << 6) | (s[2] & 63); s += 3;
      c -= 0x10000; out[i++] = 0xd800 + (c >> 10); out[i++] = 0xdc00 + (c & 1023); continue;
    } else if (c >= 0xe0 && s[0] && s[1]) {
      c = ((c & 15) << 12) | ((s[0] & 63) << 6) | (s[1] & 63); s += 2;
    } else if (c >= 0xc0 && s[0]) {
      c = ((c & 31) << 6) | (s[0] & 63); s += 1;
    }
    out[i++] = c;
  }
  out[i] = 0;
}

static void utf16to8(const char16_t *s, char *out, int n) {
  int i = 0;
  while (*s && i < n - 4) {
    unsigned c = *s++;
    if (c >= 0xd800 && c < 0xdc00 && *s >= 0xdc00 && *s < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (*s++ - 0xdc00);
    if (c < 0x80) out[i++] = c;
    else if (c < 0x800) { out[i++] = 0xc0 | c >> 6; out[i++] = 0x80 | (c & 63); }
    else if (c < 0x10000) { out[i++] = 0xe0 | c >> 12; out[i++] = 0x80 | ((c >> 6) & 63); out[i++] = 0x80 | (c & 63); }
    else { out[i++] = 0xf0 | c >> 18; out[i++] = 0x80 | ((c >> 12) & 63); out[i++] = 0x80 | ((c >> 6) & 63); out[i++] = 0x80 | (c & 63); }
  }
  out[i] = 0;
}

static int64_t WindowProc(int64_t h, uint32_t msg, uint64_t wp, int64_t lp) {
  PlatEvent e = {0};
  int x = (int16_t)(lp & 0xffff), y = (int16_t)((lp >> 16) & 0xffff);
  // A self-test window ignores the real mouse (someone using the PC): only moves, clicks and wheels it posted itself,
  // tagged with an unused MK_ bit, get through.
  if (quiet && msg >= 0x0200 && msg <= 0x020A && !(wp & TEST_INPUT)) return 0;
  switch (msg) {
    case 0x0010:  // WM_CLOSE: the app decides when to exit.
      e.type = EV_QUIT; push(e); return 0;
    case 0x0005:  // WM_SIZE
      width_ = x & 0xffff; height_ = y & 0xffff;
      if (soft) softgl_resize(width_, height_);
      e.type = EV_RESIZE; e.x = width_; e.y = height_; push(e); return 0;
    case 0x0014: return 1;  // WM_ERASEBKGND: GL paints everything.
    case 0x0200:  // WM_MOUSEMOVE
      mouse_x = x; mouse_y = y;
      e.type = EV_MOUSEMOVE; e.x = x; e.y = y; e.mods = mods(); push(e);
      if (walking && !quiet && (x != walk_x || y != walk_y)) {  // back to the hold point: the next move is a fresh delta
        struct Point32 p = {walk_x, walk_y};
        ClientToScreen_(h, &p);
        SetCursorPos_(p.x, p.y);
      }
      return 0;
    case 0x0008:  // WM_KILLFOCUS
      e.type = EV_BLUR; push(e); break;
    case 0x0101: case 0x0105:  // WM_KEYUP, WM_SYSKEYUP
      e.type = EV_KEYUP; e.key = (int)wp; push(e);
      if (msg == 0x0105 && !(walking && wp == 0x12)) break;  // a released Alt would open the system menu mid-walk
      return 0;
    case 0x0201: case 0x0204: case 0x0207:  // button down
    case 0x0202: case 0x0205: case 0x0208:  // button up
      e.type = (msg == 0x0201 || msg == 0x0204 || msg == 0x0207) ? EV_MOUSEDOWN : EV_MOUSEUP;
      e.button = (msg <= 0x0202) ? 0 : (msg <= 0x0205) ? 1 : 2;
      e.x = mouse_x = x; e.y = mouse_y = y; e.mods = mods();
      if (e.type == EV_MOUSEDOWN) SetCapture(h); else ReleaseCapture();
      push(e); return 0;
    case 0x020A:  // WM_MOUSEWHEEL (lParam is in screen coordinates; use the last client position)
      e.type = EV_WHEEL; e.wheel = (int16_t)((wp >> 16) & 0xffff) / 120.0f; e.x = mouse_x; e.y = mouse_y;
      e.mods = mods(); push(e); return 0;
    case 0x0100: case 0x0104:  // WM_KEYDOWN, WM_SYSKEYDOWN
      e.type = EV_KEYDOWN; e.key = (int)wp; e.mods = mods(); push(e);
      if (msg == 0x0104 && !(walking && wp == 0x12)) break;  // Alt+F4 and the like still reach Windows
      return 0;
    case 0x0102: {  // WM_CHAR: UTF-16 units; a surrogate pair becomes one code point
      static unsigned high;
      unsigned u = (unsigned)wp & 0xffff;
      if (u >= 0xd800 && u < 0xdc00) { high = u; return 0; }
      if (u >= 0xdc00 && u < 0xe000) { if (!high) return 0; u = 0x10000 + ((high - 0xd800) << 10) + (u - 0xdc00); }
      high = 0;
      e.type = EV_CHAR; e.ch = (int)u; e.mods = mods(); push(e); return 0;
    }
    case 0x0233:  // WM_DROPFILES
      if (DragQueryFileW_) {
        char16_t w[1024];
        if (DragQueryFileW_((int64_t)wp, 0, w, 1024)) { utf16to8(w, dropped, sizeof(dropped)); e.type = EV_DROP; push(e); }
        DragFinish_((int64_t)wp);
      }
      return 0;
  }
  return DefWindowProc(h, msg, wp, lp);
}

// Cosmopolitan runs main() on a stack it allocates itself and leaves the thread's TEB stack bounds pointing at
// the original 16 KB Windows stack. RtlDispatchException rejects SEH frames outside [StackLimit, StackBase),
// so a driver's own __try/__except on this thread would end the process. Point the TEB at the stack in use.
// (The other driver crash, worker threads overflowing a 64 KB default stack, is fixed in the PE header by
// scripts/pe-stack.sh.)
static void adopt_stack_bounds(void) {
#ifdef __x86_64__
  // Use gs-relative stores: Cosmopolitan rewrites %gs:0x30 loads at startup into its own TLS pointer,
  // so NtCurrentTeb()-style pointer arithmetic would land in Cosmopolitan's thread block instead.
  uintptr_t lo = GetStaticStackAddr(0), hi = lo + GetStaticStackSize(), sp = GetStackPointer();
  if (sp <= lo || sp >= hi) return;  // already on an OS-provided stack
  __asm__ volatile("mov\t%0,%%gs:0x8" : : "r"(hi) : "memory");      // NT_TIB.StackBase
  __asm__ volatile("mov\t%0,%%gs:0x10" : : "r"(lo) : "memory");     // NT_TIB.StackLimit
  __asm__ volatile("mov\t%0,%%gs:0x1478" : : "r"(lo) : "memory");   // TEB.DeallocationStack
#endif
}

// Cosmopolitan registers vectored exception handlers (winmain's OnEarlyWinCrash and sig.c's __sig_crash) that turn
// every first-chance exception, on any thread and of any code, into a fatal signal before the code that raised it
// can handle it with __try/__except. Windows components raise and handle exceptions routinely (the shell's file
// dialog, OutputDebugString, C++ shell extensions), so the Open dialog killed the process. Remove those handlers;
// a real crash then goes to Windows error reporting. Returns how many were removed (2 expected).
#ifdef __x86_64__
#include "libc/nt/memory.h"
#include "libc/nt/signals.h"
#include "libc/nt/struct/memorybasicinformation.h"
static int32_t WINAPI probe_handler(void *pointers) { (void)pointers; return 0; }  // EXCEPTION_CONTINUE_SEARCH
static int drop_cosmo_exception_handlers(void) {
  void *(WINAPI *decode)(void *) = GetProcAddress(LoadLibraryA("kernel32.dll"), "DecodePointer");
  if (!decode) return -1;
  // A handler's handle is its entry in ntdll's circular list: LIST_ENTRY first, then the encoded handler. Find
  // the handler's slot from an entry of our own, walk the list, and drop entries whose handler is in this image.
  void **mine = (void **)AddVectoredExceptionHandler(0, (NtVectoredExceptionHandler)probe_handler);
  if (!mine) return -1;
  int slot = 0, n = 0, removed = 0;
  for (int i = 2; i < 8 && !slot; i++) if (decode(mine[i]) == (void *)probe_handler) slot = i;
  void **found[16];
  struct NtMemoryBasicInformation self, mi;
  if (slot && VirtualQuery((void *)probe_handler, &self, sizeof(self))) {
    int steps = 0;
    for (void **e = (void **)mine[0]; e != mine && steps < 256 && n < 16; e = (void **)e[0], steps++) {
      void *h = decode(e[slot]);  // the list head lives in ntdll and decodes to garbage outside this image
      if (h != (void *)probe_handler && VirtualQuery(h, &mi, sizeof(mi)) && mi.AllocationBase == self.AllocationBase) found[n++] = e;
    }
  }
  for (int i = 0; i < n; i++) removed += RemoveVectoredExceptionHandler((int64_t)found[i]) != 0;
  RemoveVectoredExceptionHandler((int64_t)mine);
  return slot ? removed : -1;
}
#endif

int plat_open(const char *title, int width, int height, char *err, int errlen) {
  if (!IsWindows()) {
    snprintf(err, errlen, "native windowing is implemented for Windows only (Win32 + WGL); this OS needs an X11/Wayland or Cocoa backend");
    return -1;
  }
  // Sleeps round up to the timer period, 15.6 ms by default, so the 60 fps cap's ~16 ms sleep took ~31 ms (32 fps).
  // 1 ms while the app runs; Windows drops the request when the process ends.
  int64_t winmm = LoadLibraryA("winmm.dll");
  uint32_t (WINAPI *timeBeginPeriod_)(uint32_t) = winmm ? GetProcAddress(winmm, "timeBeginPeriod") : 0;
  if (timeBeginPeriod_) timeBeginPeriod_(1);
#ifdef __x86_64__
  int removed = drop_cosmo_exception_handlers();
  if (removed != 2) fprintf(stderr, "warning: removed %d of 2 Cosmopolitan exception handlers; system dialogs may crash\n", removed);
#endif
  adopt_stack_bounds();
  static const char16_t cls[] = u"DTSSkinnerNative";
  struct NtWndClass wc;
  memset(&wc, 0, sizeof(wc));
  wc.style = 0x0020 | 0x0002 | 0x0001;  // CS_OWNDC | CS_HREDRAW | CS_VREDRAW
  wc.lpfnWndProc = NT2SYSV(WindowProc);
  wc.hInstance = GetModuleHandle(NULL);
  wc.hCursor = LoadCursor(0, (const char16_t *)(intptr_t)32512);  // IDC_ARROW
  wc.lpszClassName = cls;
  if (!RegisterClass(&wc)) { snprintf(err, errlen, "RegisterClassW failed"); return -1; }
  struct NtRect r = {0, 0, width, height};
  uint32_t style = 0x00CF0000;  // WS_OVERLAPPEDWINDOW: resizable
  AdjustWindowRect(&r, style, 0);
  char16_t wtitle[256];
  utf8to16(title, wtitle, 256);
  const char *sw = getenv("SKINNER_SOFTGL");
  soft = sw && *sw && strcmp(sw, "0");
  if (!soft) {
    opengl32 = LoadLibraryA("opengl32.dll");
    if (!opengl32) { snprintf(err, errlen, "opengl32.dll not found"); return -1; }
    wglCreateContext_ = GetProcAddress(opengl32, "wglCreateContext");
    wglMakeCurrent_ = GetProcAddress(opengl32, "wglMakeCurrent");
    wglDeleteContext_ = GetProcAddress(opengl32, "wglDeleteContext");
    wglGetProcAddress_ = GetProcAddress(opengl32, "wglGetProcAddress");
    if (!wglCreateContext_ || !wglMakeCurrent_ || !wglDeleteContext_) { snprintf(err, errlen, "opengl32.dll lacks WGL entry points"); return -1; }
  }
  struct Pfd pfd;
  memset(&pfd, 0, sizeof(pfd));
  pfd.nSize = sizeof(pfd); pfd.nVersion = 1;
  pfd.dwFlags = 0x4 | 0x20 | 0x1;  // PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER
  pfd.cColorBits = 32; pfd.cAlphaBits = 8; pfd.cDepthBits = 24; pfd.cStencilBits = 8;
  // MSAA (the web viewer renders with antialias: true): a multisample format comes from wglChoosePixelFormatARB,
  // which needs a current context, and a window takes one pixel format for life. So a first window with the plain
  // format asks for 4x, then gives way to the real one. Without the extension, the first window is kept.
  int msaa_format = 0;
  for (int stage = 0;; stage++) {  // 0: plain window that asks for MSAA, 1: the MSAA window, 2: plain again if 1 failed
    hwnd = CreateWindowEx(0x00000010 /* WS_EX_ACCEPTFILES */, cls, wtitle, style, (int)0x80000000, (int)0x80000000,
                          r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
    if (!hwnd) { snprintf(err, errlen, "CreateWindowExW failed"); return -1; }
    hdc = GetDC(hwnd);
    if (soft) break;  // the software GL draws into memory; plat_swap copies its frame to the window
    int format = stage == 1 ? (getenv("SKINNER_TEST_MSAA_FAIL") ? 0 : msaa_format) : ChoosePixelFormat(hdc, &pfd);  // test: stage 2
    bool set = format && SetPixelFormat(hdc, format, &pfd);
    hglrc = set ? wglCreateContext_(hdc) : 0;
    if (!hglrc || !wglMakeCurrent_(hdc, hglrc)) {
      if (hglrc) wglDeleteContext_(hglrc);
      if (stage == 1) { ReleaseDC(hwnd, hdc); DestroyWindow(hwnd); continue; }
      snprintf(err, errlen, set ? "wglCreateContext/wglMakeCurrent failed" : "no OpenGL pixel format (ChoosePixelFormat/SetPixelFormat)");
      return -1;
    }
    if (stage == 1) { msaa = 4; break; }
    if (stage == 2) break;
    int32_t (WINAPI *choose)(int64_t, const int32_t *, const float *, uint32_t, int32_t *, uint32_t *) = plat_gl("wglChoosePixelFormatARB");
    const int32_t attribs[] = {0x2001, 1, 0x2010, 1, 0x2011, 1, 0x2003, 0x2027, 0x2013, 0x202B, 0x2014, 32, 0x201B, 8,
                               0x2022, 24, 0x2023, 8, 0x2041, 1, 0x2042, 4, 0};  // window, GL, double, accelerated, RGBA, 32/8/24/8, 4 samples
    uint32_t found = 0;
    if (!choose || !choose(hdc, attribs, 0, 1, &msaa_format, &found) || !found || getenv("SKINNER_NO_MSAA")) break;
    wglMakeCurrent_(0, 0);
    wglDeleteContext_(hglrc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
  }
  int64_t shell32 = LoadLibraryA("shell32.dll");
  if (shell32) {
    DragAcceptFiles_ = GetProcAddress(shell32, "DragAcceptFiles");
    DragQueryFileW_ = GetProcAddress(shell32, "DragQueryFileW");
    DragFinish_ = GetProcAddress(shell32, "DragFinish");
    if (DragAcceptFiles_ && DragQueryFileW_ && DragFinish_) DragAcceptFiles_(hwnd, 1);
    else DragQueryFileW_ = 0;
  }
  int64_t user32 = LoadLibraryA("user32.dll");
  PostMessage_ = GetProcAddress(user32, "PostMessageW");
  SetCursorPos_ = GetProcAddress(user32, "SetCursorPos");
  ClientToScreen_ = GetProcAddress(user32, "ClientToScreen");
  ShowCursor_ = GetProcAddress(user32, "ShowCursor");
  ClipCursor_ = GetProcAddress(user32, "ClipCursor");
  GetWindowLongPtr_ = GetProcAddress(user32, "GetWindowLongPtrW");
  SetWindowLongPtr_ = GetProcAddress(user32, "SetWindowLongPtrW");
  GetWindowRect_ = GetProcAddress(user32, "GetWindowRect");
  MonitorFromWindow_ = GetProcAddress(user32, "MonitorFromWindow");
  GetMonitorInfo_ = GetProcAddress(user32, "GetMonitorInfoW");
  SetWindowPos_ = GetProcAddress(user32, "SetWindowPos");
  ShowWindow(hwnd, quiet ? 4 : 1);  // SW_SHOWNOACTIVATE (self-test: never take focus) : SW_SHOWNORMAL
  struct NtRect c;
  GetClientRect(hwnd, &c);
  width_ = c.right - c.left; height_ = c.bottom - c.top;
  if (soft) softgl_resize(width_, height_);
  return 0;
}

int plat_poll(PlatEvent *event, int wait) {
  struct NtMsg msg;
  if (wait && head == tail) {  // GetMessage blocks; it also marks this a GUI-subsystem program (see ape.lds).
    if (GetMessage(&msg, 0, 0, 0) <= 0) { event->type = EV_QUIT; return 1; }
    TranslateMessage(&msg); DispatchMessage(&msg);
  }
  while (PeekMessage(&msg, 0, 0, 0, 1)) { TranslateMessage(&msg); DispatchMessage(&msg); }
  if (head == tail) return 0;
  *event = queue[head];
  head = (head + 1) % 256;
  return 1;
}

void plat_size(int *w, int *h) { *w = width_; *h = height_; }
static int32_t (WINAPI *wglSwapBuffers_)(int64_t);
void plat_swap(void) {
  if (soft) {  // the frame, top row first, as a 32-bit DIB (bytes B, G, R, x)
    static int32_t (WINAPI *blit)(int64_t, int32_t, int32_t, uint32_t, uint32_t, int32_t, int32_t, uint32_t, uint32_t, const void *, const void *, uint32_t);
    if (!blit) blit = GetProcAddress(LoadLibraryA("gdi32.dll"), "SetDIBitsToDevice");
    const uint32_t *px = softgl_frame();
    struct { uint32_t size; int32_t w, h; uint16_t planes, bits; uint32_t compression, image, xppm, yppm, used, important; } bi = {0};
    bi.size = sizeof bi; bi.w = width_; bi.h = -height_; bi.planes = 1; bi.bits = 32;
    if (blit && width_ > 0 && height_ > 0) blit(hdc, 0, 0, width_, height_, 0, 0, 0, height_, px, &bi, 0);
    return;
  }
  if (!wglSwapBuffers_) wglSwapBuffers_ = GetProcAddress(opengl32, "wglSwapBuffers");
  wglSwapBuffers_(hdc);
}

// GL 1.1 comes from opengl32.dll itself; anything newer (shaders, WGL extensions) from the driver, which may return
// 1, 2, 3 or -1 for a name it lacks.
void *plat_gl(const char *name) {
  if (soft) return softgl_proc(name);
  if (!opengl32) return 0;
  void *p = GetProcAddress(opengl32, name);
  if (!p && wglGetProcAddress_) {
    p = wglGetProcAddress_(name);
    if ((intptr_t)p >= -1 && (intptr_t)p <= 3) p = 0;
  }
  return p;
}

void plat_title(const char *title) {
  char16_t w[512];
  utf8to16(title, w, 512);
  SetWindowText(hwnd, w);
}

double plat_time(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

void plat_close(void) {
  if (hglrc) { wglMakeCurrent_(0, 0); wglDeleteContext_(hglrc); hglrc = 0; }
  if (hdc) { ReleaseDC(hwnd, hdc); hdc = 0; }
  if (hwnd) { DestroyWindow(hwnd); hwnd = 0; }
}

static int file_dialog(int save, char *path, int len, const char *title, const char *filter, const char *ext) {
  char16_t wfilter[512], wtitle[256], wfile[1024], wext[16];
  int n = 0;  // filter is a double-NUL list; convert each string
  for (const char *p = filter; *p && n < 500; p += strlen(p) + 1) {
    utf8to16(p, wfilter + n, 512 - n);
    while (wfilter[n]) n++;
    n++;
  }
  wfilter[n] = 0;
  utf8to16(title, wtitle, 256);
  utf8to16(path, wfile, 1024);
  if (ext) utf8to16(ext, wext, 16);
  struct NtOpenFilename o;
  memset(&o, 0, sizeof(o));
  o.lStructSize = sizeof(o); o.hwndOwner = hwnd; o.lpstrFilter = wfilter; o.nFilterIndex = 1;
  o.lpstrFile = wfile; o.nMaxFile = 1024; o.lpstrTitle = wtitle; o.lpstrDefExt = ext ? wext : 0;
  // OFN_EXPLORER | OFN_NOCHANGEDIR, plus FILEMUSTEXIST|PATHMUSTEXIST or OVERWRITEPROMPT
  o.Flags = 0x00080000 | 0x00000008 | (save ? 0x00000002 : 0x00001000 | 0x00000800);
  if (!(save ? GetSaveFileName(&o) : GetOpenFileName(&o))) return 0;
  utf16to8(wfile, path, len);
  return 1;
}

int plat_open_file(char *path, int len, const char *title, const char *filter) { return file_dialog(0, path, len, title, filter, 0); }
int plat_save_file(char *path, int len, const char *title, const char *filter, const char *ext) { return file_dialog(1, path, len, title, filter, ext); }

// SHBrowseForFolderW (shell32), opened on `path` when it names a folder. BIF_NEWDIALOGSTYLE needs OLE on this thread.
struct BrowseInfo {
  int64_t owner; void *root; char16_t *display; const char16_t *title; uint32_t flags;
  int32_t (WINAPI *callback)(int64_t, uint32_t, int64_t, int64_t); int64_t param; int32_t image;
};
static int64_t (WINAPI *SendMessage_)(int64_t, uint32_t, uint64_t, int64_t);
static int32_t WINAPI browse_init(int64_t dialog, uint32_t msg, int64_t lp, int64_t data) {
  (void)lp;
  if (msg == 1 && SendMessage_ && data) SendMessage_(dialog, 0x400 + 103, 1, data);  // BFFM_INITIALIZED -> BFFM_SETSELECTIONW
  return 0;
}
int plat_pick_folder(char *path, int len, const char *title) {
  static int32_t (WINAPI *OleInitialize_)(void *);
  static void *(WINAPI *Browse_)(struct BrowseInfo *);
  static int32_t (WINAPI *PathFromList_)(void *, char16_t *);
  static void (WINAPI *Free_)(void *);
  if (!Browse_) {
    int64_t shell32 = LoadLibraryA("shell32.dll"), ole32 = LoadLibraryA("ole32.dll");
    OleInitialize_ = GetProcAddress(ole32, "OleInitialize");
    Free_ = GetProcAddress(ole32, "CoTaskMemFree");
    PathFromList_ = GetProcAddress(shell32, "SHGetPathFromIDListW");
    Browse_ = GetProcAddress(shell32, "SHBrowseForFolderW");
    SendMessage_ = GetProcAddress(LoadLibraryA("user32.dll"), "SendMessageW");
    if (!OleInitialize_ || !Free_ || !PathFromList_ || !Browse_) { Browse_ = 0; return 0; }
    OleInitialize_(0);
  }
  char16_t wtitle[256], start[1024], name[1024], out[1024];
  utf8to16(title, wtitle, 256);
  utf8to16(path, start, 1024);
  struct BrowseInfo b;
  memset(&b, 0, sizeof(b));
  b.owner = hwnd; b.display = name; b.title = wtitle;
  b.flags = 0x1 | 0x40 | 0x200;  // BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_NONEWFOLDERBUTTON
  b.callback = browse_init; b.param = start[0] ? (int64_t)start : 0;
  void *list = Browse_(&b);
  if (!list) return 0;
  int ok = PathFromList_(list, out);
  Free_(list);
  if (ok) utf16to8(out, path, len);
  return ok != 0;
}

void plat_message(const char *title, const char *text) {
  char16_t t[256], m[2048];
  utf8to16(title, t, 256); utf8to16(text, m, 2048);
  MessageBox(hwnd, m, t, 0);
}

int plat_confirm(const char *title, const char *text) {
  char16_t t[256], m[2048];
  utf8to16(title, t, 256); utf8to16(text, m, 2048);
  return MessageBox(hwnd, m, t, 0x21) == 1;  // MB_OKCANCEL | MB_ICONQUESTION -> IDOK
}

// The Windows colour dialog (the web app's <input type=color>). rgb: 0xRRGGBB in and out; 1 when a colour was chosen.
int plat_pick_color(unsigned *rgb) {
  struct { uint32_t size; int64_t owner, instance; uint32_t result; uint32_t *custom; uint32_t flags; int64_t data; void *hook, *name; } cc;
  static uint32_t custom[16];
  static int32_t (WINAPI *choose)(void *);
  if (!choose) choose = GetProcAddress(LoadLibraryA("comdlg32.dll"), "ChooseColorW");
  if (!choose) return 0;
  memset(&cc, 0, sizeof cc);
  cc.size = sizeof cc;
  cc.owner = hwnd;
  cc.result = (*rgb >> 16 & 255) | (*rgb & 0xff00) | (*rgb & 255) << 16;  // COLORREF is 0x00BBGGRR
  cc.custom = custom;
  cc.flags = 0x1 | 0x2;  // CC_RGBINIT | CC_FULLOPEN
  if (!choose(&cc)) return 0;
  *rgb = (cc.result & 255) << 16 | (cc.result & 0xff00) | (cc.result >> 16 & 255);
  return 1;
}

// Clipboard text (CF_UNICODETEXT) as UTF-8; 0 when there is none.
int plat_clipboard(char *out, int len) {
  static int32_t (WINAPI *open_)(int64_t), (WINAPI *close_)(void), (WINAPI *unlock_)(int64_t);
  static int64_t (WINAPI *get_)(uint32_t);
  static const char16_t *(WINAPI *lock_)(int64_t);
  if (!open_) {
    int64_t user32 = LoadLibraryA("user32.dll"), kernel32 = LoadLibraryA("kernel32.dll");
    open_ = GetProcAddress(user32, "OpenClipboard"); close_ = GetProcAddress(user32, "CloseClipboard");
    get_ = GetProcAddress(user32, "GetClipboardData");
    lock_ = GetProcAddress(kernel32, "GlobalLock"); unlock_ = GetProcAddress(kernel32, "GlobalUnlock");
  }
  out[0] = 0;
  if (!open_ || !open_(hwnd)) return 0;
  int64_t data = get_(13);  // CF_UNICODETEXT
  const char16_t *w = data ? lock_(data) : 0;
  if (w) { utf16to8(w, out, len); unlock_(data); }
  close_();
  return out[0] != 0;
}

// One character the VGA font lacks, drawn by Windows (GDI font linking covers most scripts) into a size x size
// alpha mask, top row first. 0 when GDI is unavailable.
int plat_glyph(unsigned cp, int size, unsigned char *alpha) {
  static int64_t (WINAPI *mkdc)(int64_t), (WINAPI *dib)(int64_t, const void *, uint32_t, void **, int64_t, uint32_t),
      (WINAPI *font)(int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const char16_t *),
      (WINAPI *select)(int64_t, int64_t);
  static int32_t (WINAPI *out)(int64_t, int32_t, int32_t, const char16_t *, int32_t), (WINAPI *del)(int64_t), (WINAPI *deldc)(int64_t);
  static uint32_t (WINAPI *fg)(int64_t, uint32_t), (WINAPI *bg)(int64_t, uint32_t);
  if (!mkdc) {
    int64_t gdi = LoadLibraryA("gdi32.dll");
    mkdc = GetProcAddress(gdi, "CreateCompatibleDC"); dib = GetProcAddress(gdi, "CreateDIBSection");
    font = GetProcAddress(gdi, "CreateFontW"); select = GetProcAddress(gdi, "SelectObject");
    out = GetProcAddress(gdi, "TextOutW"); del = GetProcAddress(gdi, "DeleteObject"); deldc = GetProcAddress(gdi, "DeleteDC");
    fg = GetProcAddress(gdi, "SetTextColor"); bg = GetProcAddress(gdi, "SetBkColor");
  }
  if (!mkdc || !dib || !font || !out || size < 4 || size > 64) return 0;
  struct { uint32_t size; int32_t w, h; uint16_t planes, bits; uint32_t compression, image, xppm, yppm, used, important; } bi;
  memset(&bi, 0, sizeof bi);
  bi.size = sizeof bi; bi.w = size; bi.h = -size; bi.planes = 1; bi.bits = 32;  // top-down 32-bit
  void *px = 0;
  int64_t dc = mkdc(0), bmp = dib(dc, &bi, 0, &px, 0, 0);
  int64_t f = font(-size, 0, 0, 0, 400, 0, 0, 0, 1 /* DEFAULT_CHARSET */, 0, 0, 3 /* NONANTIALIASED_QUALITY */, 0x31 /* FIXED_PITCH|FF_MODERN */, u"Consolas");
  if (!dc || !bmp || !px) { if (bmp) del(bmp); if (f) del(f); if (dc) deldc(dc); return 0; }
  int64_t old_bmp = select(dc, bmp), old_font = f ? select(dc, f) : 0;
  memset(px, 0, (size_t)size * size * 4);
  fg(dc, 0xffffff); bg(dc, 0);
  char16_t s[3] = {0};
  int n = 1;
  if (cp >= 0x10000) { s[0] = 0xd800 + ((cp - 0x10000) >> 10); s[1] = 0xdc00 + ((cp - 0x10000) & 1023); n = 2; }
  else s[0] = (char16_t)cp;
  out(dc, 0, 0, s, n);
  for (int i = 0; i < size * size; i++) alpha[i] = ((uint8_t *)px)[i * 4 + 1] > 127 ? 255 : 0;
  select(dc, old_bmp);
  if (f) { select(dc, old_font); del(f); }
  del(bmp); deldc(dc);
  return 1;
}

// Unicode lowercase (CharLowerBuffW), close to Python's str.lower and JavaScript's toLowerCase for common scripts.
void plat_lower(const char *in, char *out, int len) {
  static uint32_t (WINAPI *lower)(char16_t *, uint32_t);
  if (!IsWindows()) { snprintf(out, len, "%s", in); return; }  // ponytail: other systems keep non-ASCII case
  if (!lower) lower = GetProcAddress(LoadLibraryA("user32.dll"), "CharLowerBuffW");
  char16_t w[2048];
  utf8to16(in, w, 2048);
  int n = 0;
  while (w[n]) n++;
  if (lower) lower(w, n);
  utf16to8(w, out, len);
}

void plat_walk(int on, int x, int y) {
  if (on == walking) { walk_x = x; walk_y = y; return; }
  walking = on; walk_x = x; walk_y = y;
  if (quiet || !SetCursorPos_ || !ClientToScreen_ || !ShowCursor_ || !ClipCursor_) return;
  if (on) {
    struct NtRect r;
    struct Point32 a = {0, 0}, b = {width_, height_}, p = {x, y};
    ClientToScreen_(hwnd, &a); ClientToScreen_(hwnd, &b); ClientToScreen_(hwnd, &p);
    r.left = a.x; r.top = a.y; r.right = b.x; r.bottom = b.y;
    SetCapture(hwnd);
    ClipCursor_(&r);
    SetCursorPos_(p.x, p.y);
    ShowCursor_(0);
  } else {
    ClipCursor_(0);
    ReleaseCapture();
    ShowCursor_(1);
  }
}

void plat_fullscreen(int on) {
  static int active;
  static int64_t style;
  static struct NtRect saved;
  if (on == active || quiet || !GetWindowLongPtr_ || !SetWindowLongPtr_ || !GetWindowRect_ || !MonitorFromWindow_ || !GetMonitorInfo_ || !SetWindowPos_) return;
  active = on;
  if (on) {
    struct { uint32_t size; struct NtRect monitor, work; uint32_t flags; } mi = {sizeof(mi)};  // MONITORINFO
    style = GetWindowLongPtr_(hwnd, -16);  // GWL_STYLE
    GetWindowRect_(hwnd, &saved);
    GetMonitorInfo_(MonitorFromWindow_(hwnd, 2 /* MONITOR_DEFAULTTONEAREST */), &mi);
    SetWindowLongPtr_(hwnd, -16, (style & ~0x00CF0000LL) | 0x80000000LL);  // WS_POPUP instead of WS_OVERLAPPEDWINDOW
    SetWindowPos_(hwnd, 0, mi.monitor.left, mi.monitor.top, mi.monitor.right - mi.monitor.left, mi.monitor.bottom - mi.monitor.top,
                  0x0020 | 0x0040 | 0x0004);  // SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOZORDER
  } else {
    SetWindowLongPtr_(hwnd, -16, style);
    SetWindowPos_(hwnd, 0, saved.left, saved.top, saved.right - saved.left, saved.bottom - saved.top, 0x0020 | 0x0040 | 0x0004);
  }
}

void plat_post_key(int vk, int down) { PostMessage_(hwnd, down ? 0x0100 : 0x0101, (uint64_t)vk, down ? 1 : 0xC0000001LL); }

void plat_post_mouse(int button, int x, int y, int held) {
  int64_t lp = (x & 0xffff) | ((int64_t)(y & 0xffff) << 16);
  static const uint32_t down[3] = {0x0201, 0x0204, 0x0207}, up[3] = {0x0202, 0x0205, 0x0208};
  static const uint64_t mk[3] = {0x0001, 0x0002, 0x0010};  // MK_LBUTTON, MK_RBUTTON, MK_MBUTTON
  if (button < 0) PostMessage_(hwnd, 0x0200, (held >= 0 ? mk[held] : 0) | TEST_INPUT, lp);
  else if (held) PostMessage_(hwnd, down[button], mk[button] | TEST_INPUT, lp);
  else PostMessage_(hwnd, up[button], TEST_INPUT, lp);
}

void plat_post_wheel(float notches, int x, int y) {
  PostMessage_(hwnd, 0x020A, ((uint64_t)(uint16_t)(int16_t)(notches * 120) << 16) | TEST_INPUT, (x & 0xffff) | ((int64_t)(y & 0xffff) << 16));
}

void plat_post_close(void) { PostMessage_(hwnd, 0x0010, 0, 0); }

int plat_front(int raise) {
  static int64_t (WINAPI *GetForegroundWindow_)(void);
  static int32_t (WINAPI *SetForegroundWindow_)(int64_t);
  if (!GetForegroundWindow_) {
    int64_t user32 = LoadLibraryA("user32.dll");
    GetForegroundWindow_ = GetProcAddress(user32, "GetForegroundWindow");
    SetForegroundWindow_ = GetProcAddress(user32, "SetForegroundWindow");
  }
  if (raise) SetForegroundWindow_(hwnd);
  return GetForegroundWindow_() == hwnd;
}

// Straight from FindFirstFileExW: Cosmopolitan's readdir opens every entry to read its inode (WinSxS's 89k files took
// 22 s), and skips System files. kind: 1 file, 2 directory, 3 reparse point (junction or link: the caller stats it).
// -1 when this can't list the folder (not Windows, a path Win32 refuses), so the caller falls back to readdir.
int plat_list_dir(const char *dir, void (*each)(void *ctx, const char *name, int kind), void *ctx) {
  if (!IsWindows()) return -1;
  char path[1100];
  if (dir[0] == '/' && dir[1] && (dir[2] == '/' || !dir[2])) snprintf(path, sizeof path, "%c:%s\\*", dir[1], dir + 2);  // /c/x
  else snprintf(path, sizeof path, "%s\\*", dir);
  char16_t wpath[1100];
  utf8to16(path, wpath, 1100);
  struct NtWin32FindData fd;
  int64_t h = FindFirstFileEx(wpath, 1 /* FindExInfoBasic */, &fd, 0, 0, 2 /* FIND_FIRST_EX_LARGE_FETCH */);
  if (h == -1) return -1;
  do {
    char name[1100];
    utf16to8(fd.cFileName, name, sizeof name);
    if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
    each(ctx, name, fd.dwFileAttributes & 0x400 ? 3 : fd.dwFileAttributes & 0x10 ? 2 : 1);
  } while (FindNextFile(h, &fd));
  FindClose(h);
  return 0;
}
void plat_post_char(int ch) {  // WM_CHAR, as UTF-16 units
  if (ch >= 0x10000) { PostMessage_(hwnd, 0x0102, 0xd800 + ((ch - 0x10000) >> 10), 1); ch = 0xdc00 + ((ch - 0x10000) & 1023); }
  PostMessage_(hwnd, 0x0102, (uint64_t)ch, 1);
}
const char *plat_dropped(void) { return dropped; }

// ---- sound out: winmm waveOut (a system DLL, loaded at run time), four 1024-frame buffers kept queued ----
struct WaveFormat { uint16_t tag, channels; uint32_t rate, bytes_per_sec; uint16_t align, bits, extra; } __attribute__((packed));
struct WaveHeader { char *data; uint32_t length, recorded; uint64_t user; uint32_t flags, loops; void *next; uint64_t reserved; };
enum { WAVE_BUFFERS = 4, WAVE_FRAMES = 1024, WHDR_DONE = 1 };
static int64_t wave_out;
static uint32_t (WINAPI *waveOutWrite_)(int64_t, struct WaveHeader *, uint32_t);
static int (*audio_mix)(short *, int);
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t audio_cond = PTHREAD_COND_INITIALIZER;
static int audio_woken;
static struct WaveHeader header[WAVE_BUFFERS];
static short pcm[WAVE_BUFFERS][WAVE_FRAMES * 2];
static int audio_done, audio_failed;  // buffers the device played back; writes it refused (a self-test reads them)
static void *audio_thread(void *unused) {
  int queued[WAVE_BUFFERS] = {0};
  for (;;) {
    int pending = 0;
    for (int i = 0; i < WAVE_BUFFERS; i++) {
      if (queued[i] && !(*(volatile uint32_t *)&header[i].flags & WHDR_DONE)) { pending++; continue; }
      if (queued[i]) __atomic_add_fetch(&audio_done, 1, __ATOMIC_RELAXED);
      queued[i] = 0;
      if (!audio_mix(pcm[i], WAVE_FRAMES)) continue;  // silence is not queued
      header[i].flags &= ~WHDR_DONE;
      if (!waveOutWrite_(wave_out, &header[i], sizeof header[i])) queued[i] = 1, pending++;
      else __atomic_add_fetch(&audio_failed, 1, __ATOMIC_RELAXED);
    }
    if (pending) { usleep(4000); continue; }  // a buffer is 23 ms at 44.1 kHz: refilled well before it runs out
    pthread_mutex_lock(&audio_lock);            // nothing playing: sleep until a sound starts
    while (!audio_woken) pthread_cond_wait(&audio_cond, &audio_lock);
    audio_woken = 0;
    pthread_mutex_unlock(&audio_lock);
  }
  return unused;
}
int plat_audio_start(int rate, int (*mix)(short *out, int frames)) {
  int64_t winmm = IsWindows() ? LoadLibraryA("winmm.dll") : 0;
  if (!winmm) return 0;
  uint32_t (WINAPI *open)(int64_t *, uint32_t, const struct WaveFormat *, uint64_t, uint64_t, uint32_t) = GetProcAddress(winmm, "waveOutOpen");
  uint32_t (WINAPI *prepare)(int64_t, struct WaveHeader *, uint32_t) = GetProcAddress(winmm, "waveOutPrepareHeader");
  waveOutWrite_ = GetProcAddress(winmm, "waveOutWrite");
  struct WaveFormat f = {1, 2, (uint32_t)rate, (uint32_t)rate * 4, 4, 16, 0};  // PCM, stereo, 16-bit
  if (!open || !prepare || !waveOutWrite_ || open(&wave_out, 0xffffffffu, &f, 0, 0, 0)) return 0;  // WAVE_MAPPER, no callback
  for (int i = 0; i < WAVE_BUFFERS; i++) {
    header[i].data = (char *)pcm[i];
    header[i].length = sizeof pcm[i];
    if (prepare(wave_out, &header[i], sizeof header[i])) return 0;
  }
  audio_mix = mix;
  pthread_t t;
  return !pthread_create(&t, 0, audio_thread, 0) && !pthread_detach(t);
}
void plat_audio_stats(int *done, int *failed) {
  *done = __atomic_load_n(&audio_done, __ATOMIC_RELAXED);
  *failed = __atomic_load_n(&audio_failed, __ATOMIC_RELAXED);
}
void plat_audio_wake(void) {
  pthread_mutex_lock(&audio_lock);
  audio_woken = 1;
  pthread_cond_signal(&audio_cond);
  pthread_mutex_unlock(&audio_lock);
}

// Cosmopolitan reports exit(n) to a Windows parent as n << 8 (cmd sees 256, Git Bash sees 0), so give Windows the
// code itself.
void plat_exit(int code) {
  fflush(NULL);
#ifdef __x86_64__
  if (IsWindows()) ExitProcess(code);
#endif
  exit(code);
}
