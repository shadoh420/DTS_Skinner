// Platform layer: one native window with an OpenGL 1.1 context, an input event queue, file dialogs.
#ifndef SKINNER_PLAT_H
#define SKINNER_PLAT_H
#ifdef __cplusplus
extern "C" {
#endif

enum { EV_NONE, EV_QUIT, EV_RESIZE, EV_MOUSEMOVE, EV_MOUSEDOWN, EV_MOUSEUP, EV_WHEEL, EV_KEYDOWN, EV_CHAR, EV_DROP, EV_KEYUP, EV_BLUR };
enum { MOD_SHIFT = 1, MOD_CTRL = 2 };
enum { KEY_ENTER = 13, KEY_SHIFT = 16, KEY_ALT = 18, KEY_ESCAPE = 27, KEY_LEFT = 37, KEY_UP = 38, KEY_RIGHT = 39, KEY_DOWN = 40,
       KEY_F5 = 116, KEY_F11 = 122, KEY_BACKQUOTE = 0xC0 };

typedef struct PlatEvent {
  int type;
  int x, y;      // client pixels, origin top-left
  int button;    // 0 left, 1 right, 2 middle
  int key;       // virtual key (letters and digits are their uppercase ASCII)
  int ch;        // EV_CHAR: UTF-16 unit
  float wheel;   // notches, positive away from the user
  int mods;
} PlatEvent;

void plat_quiet(int on);  // before plat_open: show the window without activating it
int plat_front(int raise);  // 1 when the window has the foreground; raise asks for it first
// Returns 0 on success, else writes a reason (the missing API) into err.
int plat_open(const char *title, int width, int height, char *err, int errlen);
int plat_poll(PlatEvent *event, int wait);  // 1 when an event was returned
void plat_size(int *width, int *height);
void plat_swap(void);
void *plat_gl(const char *name);            // GL entry point (1.1, or newer from the driver), the platform's GL ABI
int plat_msaa(void);                        // MSAA samples of the window, 0 without
void plat_title(const char *title);
double plat_time(void);
void plat_close(void);
// Dialogs: filter is "Description\0*.ext;*.ext2\0" pairs, double-NUL terminated. Return 1 when chosen.
int plat_open_file(char *path, int len, const char *title, const char *filter);
int plat_save_file(char *path, int len, const char *title, const char *filter, const char *ext);
int plat_pick_folder(char *path, int len, const char *title);  // path: start folder in, chosen folder out
int plat_list_dir(const char *dir, void (*each)(void *ctx, const char *name, int kind), void *ctx);  // -1: use readdir
void plat_message(const char *title, const char *text);
int plat_confirm(const char *title, const char *text);  // OK/Cancel; 1 for OK
int plat_pick_color(unsigned *rgb);                    // the system colour dialog; rgb 0xRRGGBB in/out, 1 if chosen
int plat_clipboard(char *out, int len);                // clipboard text as UTF-8; 0 if none
int plat_glyph(unsigned cp, int size, unsigned char *alpha);  // a character the VGA font lacks, as a size^2 mask
void plat_lower(const char *in, char *out, int len);   // Unicode lowercase of UTF-8 text
// Walk/fly: hide and hold the cursor at client (x, y) so every move is a delta from there; 0 releases it.
// In quiet (self-test) mode it touches neither the real cursor nor the screen.
void plat_walk(int on, int x, int y);
void plat_fullscreen(int on);  // borderless over the window's monitor; 0 restores the window
void plat_post_key(int vk, int down);  // WM_KEYDOWN / WM_KEYUP
// Self-test hooks: queue synthetic native input exactly as the OS would deliver it.
void plat_post_mouse(int down_button, int x, int y, int held);  // down_button -1: plain move
void plat_post_wheel(float notches, int x, int y);
void plat_post_close(void);
void plat_post_char(int ch);                // WM_CHAR, as typed text arrives
const char *plat_dropped(void);             // path of the last EV_DROP
// Sound out: stereo 16-bit at rate Hz on the default device, fed from a thread of its own by mix, which fills frames
// and returns 0 when nothing plays; the thread then sleeps until plat_audio_wake. 0: no device.
int plat_audio_start(int rate, int (*mix)(short *out, int frames));
void plat_audio_wake(void);
void plat_audio_stats(int *done, int *failed);  // buffers played back, writes refused
void plat_exit(int code) __attribute__((__noreturn__));  // exit with this exact process exit code

#ifdef __cplusplus
}
#endif
#endif
