// plat.h for the OS the binary runs on: Windows (plat_win.c) or Linux and the BSDs (plat_linux.c).
#include "plat.h"
#include <cosmo.h>
#include "libc/dce.h"

#define B(n) extern __typeof__(plat_##n) win_##n, lin_##n;
B(quiet) B(front) B(open) B(poll) B(size) B(swap) B(gl) B(msaa) B(title) B(time) B(close) B(open_file) B(save_file)
B(pick_folder) B(list_dir) B(message) B(confirm) B(pick_color) B(clipboard) B(glyph) B(lower) B(walk) B(fullscreen)
B(post_key) B(post_mouse) B(post_wheel) B(post_close) B(post_char) B(dropped) B(audio_start) B(audio_wake) B(audio_stats)
B(exit)
#undef B
#define P(n) (IsWindows() ? win_##n : lin_##n)

void plat_quiet(int on) { P(quiet)(on); }
int plat_front(int raise) { return P(front)(raise); }
int plat_open(const char *title, int width, int height, char *err, int errlen) { return P(open)(title, width, height, err, errlen); }
int plat_poll(PlatEvent *event, int wait) { return P(poll)(event, wait); }
void plat_size(int *width, int *height) { P(size)(width, height); }
void plat_swap(void) { P(swap)(); }
void *plat_gl(const char *name) { return P(gl)(name); }
int plat_msaa(void) { return P(msaa)(); }
void plat_title(const char *title) { P(title)(title); }
double plat_time(void) { return P(time)(); }
void plat_close(void) { P(close)(); }
int plat_open_file(char *path, int len, const char *title, const char *filter) { return P(open_file)(path, len, title, filter); }
int plat_save_file(char *path, int len, const char *title, const char *filter, const char *ext) { return P(save_file)(path, len, title, filter, ext); }
int plat_pick_folder(char *path, int len, const char *title) { return P(pick_folder)(path, len, title); }
int plat_list_dir(const char *dir, void (*each)(void *ctx, const char *name, int kind), void *ctx) { return P(list_dir)(dir, each, ctx); }
void plat_message(const char *title, const char *text) { P(message)(title, text); }
int plat_confirm(const char *title, const char *text) { return P(confirm)(title, text); }
int plat_pick_color(unsigned *rgb) { return P(pick_color)(rgb); }
int plat_clipboard(char *out, int len) { return P(clipboard)(out, len); }
int plat_glyph(unsigned cp, int size, unsigned char *alpha) { return P(glyph)(cp, size, alpha); }
void plat_lower(const char *in, char *out, int len) { P(lower)(in, out, len); }
void plat_walk(int on, int x, int y) { P(walk)(on, x, y); }
void plat_fullscreen(int on) { P(fullscreen)(on); }
void plat_post_key(int vk, int down) { P(post_key)(vk, down); }
void plat_post_mouse(int down_button, int x, int y, int held) { P(post_mouse)(down_button, x, y, held); }
void plat_post_wheel(float notches, int x, int y) { P(post_wheel)(notches, x, y); }
void plat_post_close(void) { P(post_close)(); }
void plat_post_char(int ch) { P(post_char)(ch); }
const char *plat_dropped(void) { return P(dropped)(); }
int plat_audio_start(int rate, int (*mix)(short *out, int frames)) { return P(audio_start)(rate, mix); }
void plat_audio_wake(void) { P(audio_wake)(); }
void plat_audio_stats(int *done, int *failed) { P(audio_stats)(done, failed); }
void plat_exit(int code) { P(exit)(code); __builtin_unreachable(); }
