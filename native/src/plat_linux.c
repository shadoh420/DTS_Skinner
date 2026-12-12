// Linux and the BSDs: one window on X11, spoken over its socket (no Xlib), or the whole screen on the Linux
// framebuffer (/dev/fb0, keys and mouse from /dev/input/event*). The software GL (softgl.c) draws every frame.
// SKINNER_VIDEO (or --video): x11, fb, or unset for X11 when $DISPLAY answers and the framebuffer when not.
#define PLAT_PREFIX lin
#include "plat_rename.h"
#include "plat.h"
#include "softgl.h"
#include "third_party/stb/stb_truetype.h"  // Cosmopolitan's own stb (build.sh compiles it from the Cosmopolitan tree)
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

enum { NONE, X11, FB };
static int backend, width_, height_, mouse_x, mouse_y, quiet, walking, walk_x, walk_y, focused = 1;
static int shift_, ctrl_, alt_, caps_;
static PlatEvent queue[256];
static int head, tail;

static void push(PlatEvent e) {
  int next = (tail + 1) % 256;
  if (next == head) return;  // ponytail: drops input when 255 events queue up unread; the app drains every frame
  queue[tail] = e;
  tail = next;
}
static int mods(void) { return (shift_ ? MOD_SHIFT : 0) | (ctrl_ ? MOD_CTRL : 0); }

// A key as Windows delivers it: WM_KEYDOWN (again while held), WM_KEYUP, and the WM_CHAR TranslateMessage makes,
// control characters included (Backspace 8, Enter 13, Esc 27, Ctrl+V 22), which the text boxes rely on.
static void key(int vk, int down, int ch) {
  PlatEvent e = {0};
  e.type = down ? EV_KEYDOWN : EV_KEYUP;
  e.key = vk;
  e.mods = mods();
  push(e);
  if (vk == KEY_SHIFT) shift_ = down;
  if (vk == 17) ctrl_ = down;
  if (vk == KEY_ALT) alt_ = down;
  if (!down || !ch) return;
  if (ctrl_ && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))) ch &= 0x1f;
  else if (ctrl_ || alt_) return;
  e.type = EV_CHAR;
  e.ch = ch;
  e.mods = mods();
  push(e);
}
static void mouse(int type, int button, int x, int y) {
  PlatEvent e = {0};
  e.type = type; e.button = button; e.x = mouse_x = x; e.y = mouse_y = y; e.mods = mods();
  push(e);
}
static void resized(int w, int h) {
  if (w == width_ && h == height_) return;
  width_ = w; height_ = h;
  softgl_resize(w, h);
  PlatEvent e = {0};
  e.type = EV_RESIZE; e.x = w; e.y = h;
  push(e);
}

// ---- X11 ----
static int xfd = -1;
static uint8_t rbuf[1 << 16];
static int rlen;
static uint32_t xid_base, xid_mask, xid_next, root, win, gc, blank_cursor;
static int max_request, image_msb, min_kc, kpk, nkeys;
static uint32_t *keysyms;
static int keymap_stale;
static uint32_t a_protocols, a_delete, a_net_name, a_utf8, a_state, a_fullscreen, a_active, a_user_time;
// Drag and drop (XDND, version 5): the dragging program's window while one is over ours, whether it offers
// text/uri-list, and the fetch of its drop (1: the data is in our XdndSelection property, -1: refused).
static uint32_t a_xdnd_aware, a_xdnd_enter, a_xdnd_position, a_xdnd_status, a_xdnd_leave, a_xdnd_drop, a_xdnd_finished,
    a_xdnd_selection, a_xdnd_copy, a_uri_list, dnd_source;
static int dnd_ok, dnd_fetch;
static uint32_t a_clipboard, a_incr;
static int paste_state;  // plat_clipboard: 1 waiting for the owner, 2 the text is in our property, -1 none
static char dropped[1024];

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }  // the server answers in our order
static uint16_t u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t xid(void) { return xid_base | (xid_next++ & xid_mask); }

static int xsend(const void *p, size_t n) {
  for (const char *c = p; n;) {
    ssize_t k = write(xfd, c, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return -1;
    c += k; n -= k;
  }
  return 0;
}
// Requests are built in 32-bit words: word 0 is opcode, the byte after it, and the length in words.
static uint32_t head32(int op, int data, int words) { return op | data << 8 | (uint32_t)words << 16; }
static int xread(int timeout) {  // more bytes from the server; -1 when it hung up
  struct pollfd p = {xfd, POLLIN, 0};
  if (poll(&p, 1, timeout) <= 0) return 0;
  ssize_t k = read(xfd, rbuf + rlen, sizeof rbuf - rlen);
  if (k <= 0) return -1;
  rlen += k;
  return 1;
}
static int msg_size(const uint8_t *p) { return p[0] == 1 || (p[0] & 0x7f) == 35 ? 32 + 4 * (int)u32(p + 4) : 32; }

static uint32_t sym(int kc, int col) {
  int i = kc - min_kc;
  return keysyms && i >= 0 && i < nkeys && col < kpk ? keysyms[i * kpk + col] : 0;
}
static int vk_of(uint32_t s) {
  if (s >= 'a' && s <= 'z') return s - 32;
  if ((s >= 'A' && s <= 'Z') || (s >= '0' && s <= '9') || s == ' ') return s;
  if (s >= 0xffbe && s <= 0xffc9) return 0x70 + (s - 0xffbe);  // F1-F12
  if (s >= 0xffb0 && s <= 0xffb9) return 0x60 + (s - 0xffb0);  // keypad digits
  switch (s) {
    case 0xff0d: case 0xff8d: return KEY_ENTER;
    case 0xff1b: return KEY_ESCAPE;
    case 0xff08: return 8;
    case 0xff09: return 9;
    case 0xffff: return 0x2e;
    case 0xff63: return 0x2d;
    case 0xff50: return 0x24;
    case 0xff57: return 0x23;
    case 0xff55: return 0x21;
    case 0xff56: return 0x22;
    case 0xff51: return KEY_LEFT;
    case 0xff52: return KEY_UP;
    case 0xff53: return KEY_RIGHT;
    case 0xff54: return KEY_DOWN;
    case 0xffe1: case 0xffe2: return KEY_SHIFT;
    case 0xffe3: case 0xffe4: return 17;
    case 0xffe9: case 0xffea: case 0xffe7: case 0xffe8: return KEY_ALT;
    case '`': return KEY_BACKQUOTE;
    case '-': return 0xbd;
    case '=': return 0xbb;
    case '[': return 0xdb;
    case ']': return 0xdd;
    case '\\': return 0xdc;
    case ';': return 0xba;
    case '\'': return 0xde;
    case ',': return 0xbc;
    case '.': return 0xbe;
    case '/': return 0xbf;
  }
  return 0;
}
static int ucs_of(uint32_t s) {
  if ((s >= 0x20 && s <= 0x7e) || (s >= 0xa0 && s <= 0xff)) return s;
  if ((s & 0xff000000) == 0x01000000) return s & 0xffffff;
  switch (s) {
    case 0xff08: return 8;
    case 0xff09: return 9;
    case 0xff0d: case 0xff8d: return 13;
    case 0xff1b: return 27;
  }
  return 0;
}

static void walk_home(void) {  // the pointer back to the hold point, so the next move is a fresh delta
  uint32_t q[6] = {head32(41, 0, 6), 0, win, 0, 0, (uint32_t)(walk_x & 0xffff) | (uint32_t)walk_y << 16};
  xsend(q, sizeof q);
}

// XdndStatus (l1 accept, l4 action) or XdndFinished (l1 accepted, l2 action) to the window dragging over ours.
static void dnd_send(uint32_t type, uint32_t l1, uint32_t l2, uint32_t l4) {
  uint32_t q[11] = {head32(25, 0, 11), dnd_source, 0};  // SendEvent to the source window's owner, no event mask
  uint8_t *e = (uint8_t *)(q + 3);
  e[0] = 33; e[1] = 32;
  uint32_t body[7] = {dnd_source, type, win, l1, l2, 0, l4};
  memcpy(e + 4, body, 28);
  xsend(q, sizeof q);
}
static void x_event(const uint8_t *p, const uint8_t *next) {
  int code = p[0] & 0x7f, x = (int16_t)u16(p + 24), y = (int16_t)u16(p + 26), state = u16(p + 28);
  switch (code) {
    case 2: case 3: {  // KeyPress, KeyRelease
      if (quiet) return;
      // Held keys repeat as release + press with one timestamp: keep the press only, as Windows repeats WM_KEYDOWN.
      if (code == 3 && next && (next[0] & 0x7f) == 2 && next[1] == p[1] && u32(next + 4) == u32(p + 4)) return;
      shift_ = state & 1; ctrl_ = (state & 4) != 0; caps_ = (state & 2) != 0;
      uint32_t s0 = sym(p[1], 0), s1 = sym(p[1], 1), s = shift_ && s1 ? s1 : s0;
      if (caps_ && s < 0x100 && ((s >= 'a' && s <= 'z') || (s >= 'A' && s <= 'Z'))) s ^= 0x20;
      int vk = vk_of(s0);
      if (vk) key(vk, code == 2, ucs_of(s));
      return;
    }
    case 4: case 5: {  // ButtonPress, ButtonRelease
      if (quiet) return;
      shift_ = state & 1; ctrl_ = (state & 4) != 0;
      int b = p[1];
      if (b == 4 || b == 5) {
        if (code == 5) return;
        PlatEvent e = {0};
        e.type = EV_WHEEL; e.wheel = b == 4 ? 1 : -1; e.x = mouse_x = x; e.y = mouse_y = y; e.mods = mods();
        push(e);
      } else if (b <= 3) {
        mouse(code == 4 ? EV_MOUSEDOWN : EV_MOUSEUP, b == 1 ? 0 : b == 3 ? 1 : 2, x, y);
      }
      return;
    }
    case 6:  // MotionNotify
      if (quiet) return;
      shift_ = state & 1; ctrl_ = (state & 4) != 0;
      mouse(EV_MOUSEMOVE, 0, x, y);
      if (walking && (x != walk_x || y != walk_y)) walk_home();
      return;
    case 9: case 10:  // FocusIn, FocusOut (grabs coming and going are not focus changes)
      if (p[8] == 1 || p[8] == 2) return;
      focused = code == 9;
      if (!focused) {
        PlatEvent e = {0};
        e.type = EV_BLUR;
        push(e);
        shift_ = ctrl_ = alt_ = 0;
      }
      return;
    case 12:  // Expose: draw again
      if (!u16(p + 16)) { PlatEvent e = {0}; e.type = EV_RESIZE; e.x = width_; e.y = height_; push(e); }
      return;
    case 22:  // ConfigureNotify
      if (u32(p + 8) == win) resized(u16(p + 20), u16(p + 22));
      return;
    case 33: {  // ClientMessage: the window manager's close button, or a drag and drop
      uint32_t type = u32(p + 8), l0 = u32(p + 12), l1 = u32(p + 16);
      if (type == a_protocols && l0 == a_delete) { PlatEvent e = {0}; e.type = EV_QUIT; push(e); }
      else if (type == a_xdnd_enter) {  // l1 bit 0: more than the three types listed here (then take it on trust)
        dnd_source = l0;
        dnd_ok = (l1 & 1) || u32(p + 20) == a_uri_list || u32(p + 24) == a_uri_list || u32(p + 28) == a_uri_list;
      } else if (type == a_xdnd_position && l0 == dnd_source) {
        dnd_send(a_xdnd_status, dnd_ok, 0, dnd_ok ? a_xdnd_copy : 0);  // empty rectangle: keep sending positions
      } else if (type == a_xdnd_leave && l0 == dnd_source) {
        dnd_source = 0;
      } else if (type == a_xdnd_drop && l0 == dnd_source) {
        if (dnd_ok) {  // ConvertSelection: the data, as text/uri-list, into our window's XdndSelection property
          uint32_t q[6] = {head32(24, 0, 6), win, a_xdnd_selection, a_uri_list, a_xdnd_selection, u32(p + 20)};
          xsend(q, sizeof q);
        } else {
          dnd_send(a_xdnd_finished, 0, 0, 0);
          dnd_source = 0;
        }
      }
      return;
    }
    case 31:  // SelectionNotify: the drop's data has arrived (property None: the source refused)
      if (u32(p + 8) == win && u32(p + 12) == a_xdnd_selection) dnd_fetch = u32(p + 20) ? 1 : -1;
      else if (u32(p + 8) == win && u32(p + 12) == a_clipboard && paste_state == 1) paste_state = u32(p + 20) ? 2 : -1;
      return;
    case 34:  // MappingNotify: the keyboard layout changed
      if (p[4] == 1) keymap_stale = 1;
      return;
  }
}
// Handles every whole message received; with want_reply it stops at the first reply (or error) and returns it.
static uint8_t *x_pump(int want_reply) {
  int at = 0;
  uint8_t *reply = 0;
  while (rlen - at >= 32) {
    int n = msg_size(rbuf + at);
    if (n > (int)sizeof rbuf) { rlen = 0; return 0; }  // ponytail: a reply over 64 KB is dropped (none is asked for)
    if (rlen - at < n) break;
    uint8_t *p = rbuf + at;
    at += n;
    if (p[0] <= 1) {  // reply, or error (an error answers our request too: it is returned to whoever waits)
      if (want_reply && !reply) { reply = malloc(n); memcpy(reply, p, n); break; }
      if (p[0] == 0) fprintf(stderr, "x11: error %d from request %d\n", p[1], p[10]);
      continue;
    }
    x_event(p, rlen - at >= 32 ? rbuf + at : 0);
  }
  memmove(rbuf, rbuf + at, rlen - at);
  rlen -= at;
  return reply;
}
static uint8_t *x_reply(void) {  // the reply to the request just sent (0 on an error or a lost server)
  for (;;) {
    uint8_t *r = x_pump(1);
    if (r) { if (r[0] == 1) return r; free(r); return 0; }
    if (xread(-1) < 0) return 0;
  }
}
static uint32_t atom(const char *name) {
  uint32_t q[16] = {0};
  int n = strlen(name), words = 2 + (n + 3) / 4;
  q[0] = head32(16, 0, words);
  q[1] = n;
  memcpy(q + 2, name, n);
  xsend(q, words * 4);
  uint8_t *r = x_reply();
  uint32_t a = r ? u32(r + 8) : 0;
  free(r);
  return a;
}
static void load_keymap(void) {
  uint32_t q[2] = {head32(101, 0, 2), (uint32_t)min_kc | (uint32_t)nkeys << 8};
  xsend(q, sizeof q);
  uint8_t *r = x_reply();
  if (!r) return;
  free(keysyms);
  kpk = r[1];
  keysyms = malloc(4 * (size_t)nkeys * kpk);
  memcpy(keysyms, r + 32, 4 * (size_t)nkeys * kpk);
  free(r);
  keymap_stale = 0;
}
static void set_prop(uint32_t prop, uint32_t type, int format, const void *data, int count) {
  int bytes = count * format / 8, words = 6 + (bytes + 3) / 4;
  uint32_t *q = calloc(words, 4);
  q[0] = head32(18, 0, words);
  q[1] = win; q[2] = prop; q[3] = type; q[4] = format; q[5] = count;
  memcpy(q + 6, data, bytes);
  xsend(q, words * 4);
  free(q);
}
static void x_title(const char *title) {
  set_prop(39, 31, 8, title, strlen(title));  // WM_NAME, STRING
  if (a_net_name && a_utf8) set_prop(a_net_name, a_utf8, 8, title, strlen(title));
}
static void client_message(uint32_t type, uint32_t d0, uint32_t d1, uint32_t d2) {  // to the window manager
  uint32_t q[11] = {head32(25, 0, 11), root, 0x180000};  // SendEvent; SubstructureRedirect | SubstructureNotify
  uint8_t *e = (uint8_t *)(q + 3);
  e[0] = 33; e[1] = 32;
  uint32_t body[7] = {win, type, d0, d1, d2, 0, 0};
  memcpy(e + 4, body, 28);
  xsend(q, sizeof q);
}

// MIT-MAGIC-COOKIE-1 for this display number from $XAUTHORITY or ~/.Xauthority (big-endian lengths).
static int cookie(const char *number, uint8_t *data, int max) {
  char path[1024];
  const char *f = getenv("XAUTHORITY"), *home = getenv("HOME");
  if (!f || !*f) { if (!home) return 0; snprintf(path, sizeof path, "%s/.Xauthority", home); f = path; }
  FILE *in = fopen(f, "rb");
  if (!in) return 0;
  int found = 0;
  for (;;) {
    uint8_t h[2], s[4][256];
    int len[4];
    if (fread(h, 1, 2, in) != 2) break;  // family
    int ok = 1;
    for (int i = 0; i < 4 && ok; i++) {  // address, number, name, data
      ok = fread(h, 1, 2, in) == 2;
      len[i] = h[0] << 8 | h[1];
      ok = ok && len[i] < 256 && fread(s[i], 1, len[i], in) == (size_t)len[i];
    }
    if (!ok) break;
    if ((len[1] == 0 || (len[1] == (int)strlen(number) && !memcmp(s[1], number, len[1]))) &&
        len[2] == 18 && !memcmp(s[2], "MIT-MAGIC-COOKIE-1", 18) && len[3] <= max) {
      memcpy(data, s[3], len[3]);
      found = len[3];
      break;
    }
  }
  fclose(in);
  return found;
}

static int x11_open(const char *title, int w, int h, char *err, int errlen) {
  const char *d = getenv("DISPLAY");
  if (!d || !*d) { snprintf(err, errlen, "no DISPLAY"); return -1; }
  const char *colon = strrchr(d, ':');
  if (!colon) { snprintf(err, errlen, "DISPLAY=%s is not host:number", d); return -1; }
  char host[256], number[16];
  snprintf(host, sizeof host, "%.*s", (int)(colon - d), d);
  snprintf(number, sizeof number, "%d", atoi(colon + 1));
  if (!*host || !strcmp(host, "unix")) {
    // Linux servers also listen on an abstract socket of the same name (a leading NUL), which xcb tries first: it
    // is there when /tmp/.X11-unix is not this server's to write (another server's mount, a container).
    struct sockaddr_un a = {0};
    a.sun_family = AF_UNIX;
    int n = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "/tmp/.X11-unix/X%s", number);
    xfd = socket(AF_UNIX, SOCK_STREAM, 0);
    int ok = xfd >= 0 && !connect(xfd, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + 1 + n);
    if (!ok && xfd >= 0) {
      close(xfd);
      memmove(a.sun_path, a.sun_path + 1, n + 1);
      xfd = socket(AF_UNIX, SOCK_STREAM, 0);
      ok = xfd >= 0 && !connect(xfd, (struct sockaddr *)&a, sizeof a);
    }
    if (!ok) {
      snprintf(err, errlen, "can't connect to %s: %s", a.sun_path, strerror(errno));
      if (xfd >= 0) close(xfd);
      xfd = -1;
      return -1;
    }
  } else {  // host:N is TCP port 6000 + N (ssh -X sets localhost:10)
    char port[16];
    struct addrinfo hints = {0}, *ai;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof port, "%d", 6000 + atoi(number));
    if (getaddrinfo(host, port, &hints, &ai)) { snprintf(err, errlen, "can't resolve %.64s", host); return -1; }
    xfd = socket(ai->ai_family, SOCK_STREAM, 0);
    if (xfd < 0 || connect(xfd, ai->ai_addr, ai->ai_addrlen)) {
      snprintf(err, errlen, "can't connect to %.64s port %s: %s", host, port, strerror(errno));
      freeaddrinfo(ai);
      if (xfd >= 0) close(xfd);
      xfd = -1;
      return -1;
    }
    freeaddrinfo(ai);
  }

  uint8_t auth[64];
  int nauth = cookie(number, auth, sizeof auth);
  uint8_t setup[12 + 20 + 64] = {'l', 0, 11, 0, 0, 0};
  int n = 12;
  if (nauth) {
    setup[6] = 18; setup[8] = nauth;
    memcpy(setup + n, "MIT-MAGIC-COOKIE-1", 18); n += 20;
    memcpy(setup + n, auth, nauth); n += (nauth + 3) & ~3;
  }
  xsend(setup, n);
  while (rlen < 8) if (xread(5000) <= 0) { snprintf(err, errlen, "the X server at %s did not answer", d); return -1; }
  int total = 8 + 4 * u16(rbuf + 6);
  if (total > (int)sizeof rbuf) { snprintf(err, errlen, "X server setup too large"); return -1; }
  while (rlen < total) if (xread(5000) <= 0) { snprintf(err, errlen, "the X server at %s stopped answering", d); return -1; }
  const uint8_t *s = rbuf;
  if (s[0] != 1) { snprintf(err, errlen, "X server refused: %.*s", s[0] == 0 ? s[1] : total - 8, s + 8); return -1; }
  xid_base = u32(s + 12); xid_mask = u32(s + 16);
  max_request = u16(s + 26) * 4;
  int vendor = u16(s + 24), nformats = s[29];
  image_msb = s[30];
  min_kc = s[34]; nkeys = s[35] - s[34] + 1;
  const uint8_t *f = s + 40 + ((vendor + 3) & ~3), *scr = f + 8 * nformats;
  root = u32(scr);
  uint32_t visual = u32(scr + 32);
  int depth = scr[38], bpp = 0, truecolor = 0;
  for (int i = 0; i < nformats; i++) if (f[8 * i] == depth) bpp = f[8 * i + 1];
  const uint8_t *dp = scr + 40;
  for (int i = 0; i < scr[39]; i++) {
    int nv = u16(dp + 2);
    for (int v = 0; v < nv; v++) {
      const uint8_t *vt = dp + 8 + 24 * v;
      if (u32(vt) == visual) truecolor = vt[4] == 4 && u32(vt + 8) == 0xff0000 && u32(vt + 12) == 0xff00 && u32(vt + 16) == 0xff;
    }
    dp += 8 + 24 * nv;
  }
  rlen -= total;
  memmove(rbuf, rbuf + total, rlen);
  if (bpp != 32 || !truecolor) { snprintf(err, errlen, "the X screen is not 24-bit true colour (depth %d, %d bits a pixel)", depth, bpp); return -1; }

  a_protocols = atom("WM_PROTOCOLS"); a_delete = atom("WM_DELETE_WINDOW");
  a_net_name = atom("_NET_WM_NAME"); a_utf8 = atom("UTF8_STRING");
  a_state = atom("_NET_WM_STATE"); a_fullscreen = atom("_NET_WM_STATE_FULLSCREEN");
  a_active = atom("_NET_ACTIVE_WINDOW"); a_user_time = atom("_NET_WM_USER_TIME");
  a_xdnd_aware = atom("XdndAware"); a_xdnd_enter = atom("XdndEnter"); a_xdnd_position = atom("XdndPosition");
  a_xdnd_status = atom("XdndStatus"); a_xdnd_leave = atom("XdndLeave"); a_xdnd_drop = atom("XdndDrop");
  a_xdnd_finished = atom("XdndFinished"); a_xdnd_selection = atom("XdndSelection");
  a_xdnd_copy = atom("XdndActionCopy"); a_uri_list = atom("text/uri-list");
  a_clipboard = atom("CLIPBOARD"); a_incr = atom("INCR");
  load_keymap();

  win = xid();
  uint32_t events = 0x1 | 0x2 | 0x4 | 0x8 | 0x40 | 0x8000 | 0x20000 | 0x200000;  // keys, buttons, motion, expose, structure, focus
  uint32_t cw[10] = {head32(1, 0, 10), win, root, 0, (uint32_t)w | (uint32_t)h << 16, 1 << 16 /* InputOutput */, 0, 0x2 | 0x800, 0, events};
  xsend(cw, sizeof cw);
  uint32_t one = a_delete;
  set_prop(a_protocols, 4, 32, &one, 1);  // ATOM
  set_prop(67, 31, 8, "dts-skinner\0DTS Skinner", 24);  // WM_CLASS
  uint32_t xdnd_version = 5;
  set_prop(a_xdnd_aware, 4, 32, &xdnd_version, 1);  // ATOM: files may be dropped on the window
  x_title(title);
  if (quiet) { uint32_t zero = 0; set_prop(a_user_time, 6, 32, &zero, 1); }  // CARDINAL 0: map without taking focus
  gc = xid();
  uint32_t cg[4] = {head32(55, 0, 4), gc, win, 0};
  xsend(cg, sizeof cg);
  // An invisible cursor for walking: a 1x1 bitmap, cleared, as both shape and mask.
  uint32_t pm = xid(), pgc = xid();
  blank_cursor = xid();
  uint32_t r1[4] = {head32(53, 1, 4), pm, win, 1 | 1 << 16};
  uint32_t r2[5] = {head32(55, 0, 5), pgc, pm, 0x4, 0};  // foreground 0
  uint32_t r3[5] = {head32(70, 0, 5), pm, pgc, 0, 1 | 1 << 16};  // PolyFillRectangle 0,0 1x1
  uint32_t r4[8] = {head32(93, 0, 8), blank_cursor, pm, pm, 0, 0, 0, 0};
  uint32_t r5[2] = {head32(8, 0, 2), win};  // MapWindow
  xsend(r1, sizeof r1); xsend(r2, sizeof r2); xsend(r3, sizeof r3); xsend(r4, sizeof r4); xsend(r5, sizeof r5);
  width_ = w; height_ = h;
  softgl_resize(w, h);
  focused = 0;  // until FocusIn says otherwise
  return 0;
}

static void x11_swap(void) {
  const uint32_t *px = softgl_frame();
  int rows = (max_request - 24) / (width_ * 4);
  if (rows < 1 || width_ <= 0) return;
  static uint32_t *flip;
  static int flip_cap;
  for (int y = 0; y < height_; y += rows) {  // PutImage in strips that fit one request
    int r = y + rows <= height_ ? rows : height_ - y;
    uint32_t q[6] = {head32(72, 2, 6 + width_ * r), win, gc, (uint32_t)width_ | (uint32_t)r << 16, (uint32_t)y << 16, 24 << 8};
    const uint32_t *data = px + (size_t)y * width_;
    if (image_msb) {  // ponytail: a big-endian server gets the strip byte-swapped (no such server here to try)
      if (flip_cap < width_ * r) { free(flip); flip_cap = width_ * r; flip = malloc(4 * (size_t)flip_cap); }
      for (int i = 0; i < width_ * r; i++) flip[i] = __builtin_bswap32(data[i]);
      data = flip;
    }
    struct iovec v[2] = {{q, sizeof q}, {(void *)data, 4 * (size_t)width_ * r}};
    for (size_t done = 0, want = v[0].iov_len + v[1].iov_len; done < want;) {
      ssize_t k = writev(xfd, v, 2);
      if (k < 0 && errno == EINTR) continue;
      if (k <= 0) return;
      done += k;
      for (int i = 0; i < 2; i++) {
        size_t take = (size_t)k < v[i].iov_len ? (size_t)k : v[i].iov_len;
        v[i].iov_base = (char *)v[i].iov_base + take; v[i].iov_len -= take; k -= take;
      }
    }
  }
}

// The first local file of a text/uri-list ("file:///path" or "file://host/path", %XX escapes, CRLF between lines).
static int uri_path(const char *s, int n, char *out, int len) {
  for (const char *end = s + n, *eol; s < end; s = eol + 1) {
    if (!(eol = memchr(s, '\n', end - s))) eol = end;
    if (eol - s <= 7 || strncmp(s, "file://", 7)) continue;  // a comment, or not a file
    const char *c = s + 7;
    while (c < eol && *c != '/') c++;  // past a host name, if any
    int o = 0;
    for (unsigned h; c < eol && *c != '\r' && o < len - 1; c++)
      if (*c == '%' && eol - c > 2 && sscanf(c + 1, "%2x", &h) == 1) out[o++] = (char)h, c += 2;
      else out[o++] = *c;
    out[o] = 0;
    return o > 0;
  }
  return 0;
}
// Outside x_pump (it asks the server and waits): read the drop's data, queue EV_DROP, tell the source we are done.
static void dnd_finish(void) {
  int ok = 0;
  if (dnd_fetch > 0) {
    uint32_t q[6] = {head32(20, 1, 6), win, a_xdnd_selection, 0, 0, 4096};  // GetProperty, delete it; any type, 16 KB
    xsend(q, sizeof q);
    uint8_t *r = x_reply();
    if (r && r[1] == 8) ok = uri_path((const char *)r + 32, (int)u32(r + 16), dropped, sizeof dropped);
    free(r);
  }
  dnd_fetch = 0;
  if (ok) { PlatEvent e = {0}; e.type = EV_DROP; push(e); }
  if (dnd_source) dnd_send(a_xdnd_finished, ok, ok ? a_xdnd_copy : 0, 0);
  dnd_source = 0;
}
static int x_gone;  // the server hung up: one EV_QUIT (the app drains events until none are left), then no reading
static void hung_up(void) {
  if (x_gone) return;
  x_gone = 1;
  PlatEvent e = {0};
  e.type = EV_QUIT;
  push(e);
}
static int x11_poll(int wait) {
  for (;;) {
    if (x_gone) return 0;
    int r;
    while ((r = xread(0)) > 0) {}
    if (r < 0) { hung_up(); return 0; }  // also while drawing: with SIGPIPE ignored, no write ends the app
    x_pump(0);
    if (keymap_stale) load_keymap();
    if (dnd_fetch) dnd_finish();
    if (head != tail || !wait) return 0;
    if (xread(-1) < 0) { hung_up(); return 0; }
  }
}

// ---- framebuffer ----
struct FbBit { uint32_t offset, length, msb_right; };
struct FbVar {  // struct fb_var_screeninfo
  uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel, grayscale;
  struct FbBit red, green, blue, transp;
  uint32_t rest[20];  // nonstd through reserved: 160 bytes in all
};
struct FbFix {  // struct fb_fix_screeninfo
  char id[16];
  unsigned long smem_start;
  uint32_t smem_len, type, type_aux, visual;
  uint16_t xpanstep, ypanstep, ywrapstep;
  uint32_t line_length;
  unsigned long mmio_start;
  uint32_t mmio_len, accel;
  uint16_t capabilities, reserved[2];
};
struct InputEvent { struct timeval time; uint16_t type, code; int32_t value; };
static uint8_t *fb;
static size_t fb_len;
static int fb_stride, fb_bpp, tty = -1, tty_graphics, tty_raw, ev[64], nev, abs_lo[64][2], abs_hi[64][2], rel_x, rel_y, moved;
static struct FbVar var;
static struct termios tio;
static volatile sig_atomic_t interrupted;

static void fb_restore(void) {  // the console back as it was: text mode, echo, no keys left over for the shell
  if (tty < 0) return;
  if (tty_graphics) ioctl(tty, 0x4B3A, 0);  // KDSETMODE KD_TEXT
  if (tty_raw) { tcflush(tty, TCIFLUSH); tcsetattr(tty, TCSANOW, &tio); }
  tty_graphics = tty_raw = 0;
}
static void fb_signal(int sig) {
  if (sig == SIGINT && !interrupted) { interrupted = 1; return; }  // the first Ctrl+C asks the app to close
  fb_restore();
  signal(sig, SIG_DFL);
  raise(sig);
}

static int fb_open(char *err, int errlen) {
  const char *path = getenv("SKINNER_FB");
  if (!path || !*path) path = "/dev/fb0";
  int fd = open(path, O_RDWR);
  if (fd < 0) { snprintf(err, errlen, "can't open %s: %s (needs the video group, or root)", path, strerror(errno)); return -1; }
  struct FbFix fix;
  if (ioctl(fd, 0x4600, &var) || ioctl(fd, 0x4602, &fix)) { snprintf(err, errlen, "%s is not a framebuffer", path); close(fd); return -1; }
  if (var.bits_per_pixel != 32 && var.bits_per_pixel != 16) { snprintf(err, errlen, "%s has %d bits a pixel (32 or 16 work)", path, var.bits_per_pixel); close(fd); return -1; }
  fb_len = fix.smem_len;
  fb = mmap(0, fb_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (fb == MAP_FAILED) { snprintf(err, errlen, "can't map %s: %s", path, strerror(errno)); fb = 0; return -1; }
  fb_stride = fix.line_length;
  fb_bpp = var.bits_per_pixel / 8;
  fb += (size_t)var.yoffset * fb_stride + (size_t)var.xoffset * fb_bpp;  // the visible page
  // The console stops drawing (KD_GRAPHICS) and stops echoing keys; both come back on exit, on a crash, on Ctrl+C.
  tty = open("/dev/tty", O_RDWR);
  if (tty >= 0) {
    if (!ioctl(tty, 0x4B3A, 1)) tty_graphics = 1;  // KDSETMODE KD_GRAPHICS
    if (!tcgetattr(tty, &tio)) {
      struct termios raw = tio;
      raw.c_lflag &= ~(ICANON | ECHO);
      tty_raw = !tcsetattr(tty, TCSANOW, &raw);
    }
  }
  atexit(fb_restore);
  struct sigaction sa = {0};
  sa.sa_handler = fb_signal;
  int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
  for (int i = 0; i < (int)(sizeof sigs / sizeof *sigs); i++) sigaction(sigs[i], &sa, 0);
  for (int i = 0; i < 64; i++) {  // every input device: keyboards, mice, touchpads and tablets alike
    char name[32];
    snprintf(name, sizeof name, "/dev/input/event%d", i);
    int e = open(name, O_RDONLY | O_NONBLOCK);
    if (e < 0) continue;
    for (int axis = 0; axis < 2; axis++) {  // EVIOCGABS: an absolute pointer's range
      int32_t info[6] = {0};
      if (!ioctl(e, 0x80184540 + axis, info) && info[2] > info[1]) { abs_lo[nev][axis] = info[1]; abs_hi[nev][axis] = info[2]; }
    }
    ev[nev++] = e;
  }
  if (!nev) fprintf(stderr, "framebuffer: no readable /dev/input/event* (needs the input group, or root): no keys or mouse\n");
  mouse_x = var.xres / 2; mouse_y = var.yres / 2;
  width_ = height_ = 0;
  resized(var.xres, var.yres);
  return 0;
}

static const char ARROW[16][12] = {
  "X          ", "XX         ", "X.X        ", "X..X       ", "X...X      ", "X....X     ", "X.....X    ", "X......X   ",
  "X.......X  ", "X........X ", "X.....XXXXX", "X..X..X    ", "X.X X..X   ", "XX  X..X   ", "X    X..X  ", "     XXXX  "};
static void fb_put(uint8_t *at, uint32_t c) {  // 0xAARRGGBB into the screen's pixel format
  if (fb_bpp == 4 && var.red.offset == 16 && var.green.offset == 8 && var.blue.offset == 0) { memcpy(at, &c, 4); return; }
  uint32_t r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
  uint32_t v = (r >> (8 - var.red.length)) << var.red.offset | (g >> (8 - var.green.length)) << var.green.offset |
               (b >> (8 - var.blue.length)) << var.blue.offset;
  memcpy(at, &v, fb_bpp);
}
static void fb_swap(void) {
  const uint32_t *px = softgl_frame();
  for (int y = 0; y < height_; y++) {
    uint8_t *row = fb + (size_t)y * fb_stride;
    const uint32_t *src = px + (size_t)y * width_;
    if (fb_bpp == 4 && var.red.offset == 16 && var.green.offset == 8 && var.blue.offset == 0) memcpy(row, src, 4 * (size_t)width_);
    else for (int x = 0; x < width_; x++) fb_put(row + x * fb_bpp, src[x]);
  }
  if (walking) return;
  for (int y = 0; y < 16; y++)  // the pointer, drawn over the frame
    for (int x = 0; x < 11; x++) {
      char c = ARROW[y][x];
      int sx = mouse_x + x, sy = mouse_y + y;
      if (c != ' ' && sx < width_ && sy < height_) fb_put(fb + (size_t)sy * fb_stride + sx * fb_bpp, c == 'X' ? 0xff000000 : 0xffffffff);
    }
}

// Linux key codes (input-event-codes.h) to Windows virtual keys, and a US layout's characters.
static int linux_vk(int code) {
  static const char row1[] = "1234567890", row2[] = "QWERTYUIOP", row3[] = "ASDFGHJKL", row4[] = "ZXCVBNM";
  if (code >= 2 && code <= 11) return row1[code - 2];
  if (code >= 16 && code <= 25) return row2[code - 16];
  if (code >= 30 && code <= 38) return row3[code - 30];
  if (code >= 44 && code <= 50) return row4[code - 44];
  if (code >= 59 && code <= 68) return 0x70 + code - 59;  // F1-F10
  switch (code) {
    case 1: return KEY_ESCAPE;
    case 12: return 0xbd;
    case 13: return 0xbb;
    case 14: return 8;
    case 15: return 9;
    case 26: return 0xdb;
    case 27: return 0xdd;
    case 28: case 96: return KEY_ENTER;
    case 29: case 97: return 17;
    case 39: return 0xba;
    case 40: return 0xde;
    case 41: return KEY_BACKQUOTE;
    case 42: case 54: return KEY_SHIFT;
    case 43: return 0xdc;
    case 51: return 0xbc;
    case 52: return 0xbe;
    case 53: return 0xbf;
    case 56: case 100: return KEY_ALT;
    case 57: return ' ';
    case 87: return 0x7a;
    case 88: return 0x7b;
    case 102: return 0x24;
    case 103: return KEY_UP;
    case 104: return 0x21;
    case 105: return KEY_LEFT;
    case 106: return KEY_RIGHT;
    case 107: return 0x23;
    case 108: return KEY_DOWN;
    case 109: return 0x22;
    case 110: return 0x2d;
    case 111: return 0x2e;
  }
  return 0;
}
static int linux_char(int code) {
  static const char plain[] = "\0\0331234567890-=\b\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./\0\0\0 ";
  static const char shifted[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0\0\0 ";
  if (code == 96) return 13;
  if (code < 0 || code >= (int)sizeof plain - 1) return 0;
  int c = (unsigned char)(shift_ ? shifted : plain)[code];
  if (caps_ && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c ^= 0x20;
  return c;
}

static void fb_input(int dev, const struct InputEvent *e) {
  if (e->type == 1 && e->code >= 0x110 && e->code <= 0x112) {  // BTN_LEFT, BTN_RIGHT, BTN_MIDDLE
    if (!quiet) mouse(e->value ? EV_MOUSEDOWN : EV_MOUSEUP, e->code - 0x110, mouse_x, mouse_y);
  } else if (e->type == 1 && e->code == 0x14a) {  // BTN_TOUCH: a tap is a left click
    if (!quiet) mouse(e->value ? EV_MOUSEDOWN : EV_MOUSEUP, 0, mouse_x, mouse_y);
  } else if (e->type == 1 && e->code < 0x100) {  // a key: 1 down, 2 held (repeats), 0 up
    if (quiet) return;
    if (e->code == 58 && e->value == 1) caps_ = !caps_;
    if (e->code == 62 && e->value && alt_) { PlatEvent q = {0}; q.type = EV_QUIT; push(q); return; }  // Alt+F4
    int vk = linux_vk(e->code);
    if (vk) key(vk, e->value != 0, linux_char(e->code));
  } else if (e->type == 2) {  // relative: REL_X, REL_Y, REL_WHEEL
    if (e->code == 0) rel_x += e->value, moved = 1;
    else if (e->code == 1) rel_y += e->value, moved = 1;
    else if (e->code == 8 && !quiet) {
      PlatEvent q = {0};
      q.type = EV_WHEEL; q.wheel = e->value; q.x = mouse_x; q.y = mouse_y; q.mods = mods();
      push(q);
    }
  } else if (e->type == 3 && e->code < 2 && abs_hi[dev][e->code] > abs_lo[dev][e->code]) {  // absolute: ABS_X, ABS_Y
    int size = e->code ? height_ : width_;
    int to = (int)((int64_t)(e->value - abs_lo[dev][e->code]) * (size - 1) / (abs_hi[dev][e->code] - abs_lo[dev][e->code]));
    if (e->code) rel_y += to - mouse_y; else rel_x += to - mouse_x;
    moved = 1;
  } else if (e->type == 0 && moved && !quiet) {  // SYN_REPORT: one move for all axes
    moved = 0;
    if (walking) {  // a delta from the hold point; the pointer stays there
      mouse(EV_MOUSEMOVE, 0, walk_x + rel_x, walk_y + rel_y);
      mouse_x = walk_x; mouse_y = walk_y;
    } else {
      int x = mouse_x + rel_x, y = mouse_y + rel_y;
      mouse(EV_MOUSEMOVE, 0, x < 0 ? 0 : x >= width_ ? width_ - 1 : x, y < 0 ? 0 : y >= height_ ? height_ - 1 : y);
    }
    rel_x = rel_y = 0;
  }
}
static void fb_poll(int wait) {
  struct pollfd p[64];
  for (;;) {
    for (int i = 0; i < nev; i++) {
      struct InputEvent e[64];
      ssize_t k;
      while ((k = read(ev[i], e, sizeof e)) > 0)
        for (int j = 0; j < k / (int)sizeof *e; j++) fb_input(i, &e[j]);
    }
    if (interrupted == 1) { interrupted = 2; PlatEvent q = {0}; q.type = EV_QUIT; push(q); }
    if (head != tail || !wait) return;
    for (int i = 0; i < nev; i++) p[i] = (struct pollfd){ev[i], POLLIN, 0};
    poll(p, nev, nev ? -1 : 100);
  }
}

// ---- the platform layer ----
void plat_quiet(int on) { quiet = on; }

int plat_open(const char *title, int width, int height, char *err, int errlen) {
  const char *want = getenv("SKINNER_VIDEO");
  char xerr[256] = "", fberr[256] = "";
  if (!want || !*want || !strcmp(want, "auto")) {
    if (!x11_open(title, width, height, xerr, sizeof xerr)) { backend = X11; return 0; }
    if (!fb_open(fberr, sizeof fberr)) { backend = FB; return 0; }
    snprintf(err, errlen, "no X11 (%s) and no framebuffer (%s)", xerr, fberr);
    return -1;
  }
  if (!strcmp(want, "x11")) {
    if (!x11_open(title, width, height, xerr, sizeof xerr)) { backend = X11; return 0; }
    snprintf(err, errlen, "X11: %s", xerr);
    return -1;
  }
  if (!strcmp(want, "fb")) {
    if (!fb_open(fberr, sizeof fberr)) { backend = FB; return 0; }
    snprintf(err, errlen, "framebuffer: %s", fberr);
    return -1;
  }
  snprintf(err, errlen, "--video %s: use x11, fb or auto", want);
  return -1;
}

int plat_poll(PlatEvent *event, int wait) {
  if (backend == X11) x11_poll(wait);
  else if (backend == FB) fb_poll(wait);
  if (head == tail) return 0;
  *event = queue[head];
  head = (head + 1) % 256;
  return 1;
}

void plat_size(int *w, int *h) { *w = width_; *h = height_; }
void plat_swap(void) {
  if (backend == X11) x11_swap();
  else if (backend == FB) fb_swap();
}
void *plat_gl(const char *name) { return softgl_proc(name); }
int plat_msaa(void) { return 0; }
void plat_title(const char *title) { if (backend == X11) x_title(title); }
double plat_time(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}
void plat_close(void) {
  if (backend == X11 && xfd >= 0) { close(xfd); xfd = -1; }
  if (backend == FB) fb_restore();
  backend = NONE;
}

// Dialogs: zenity (GNOME) or kdialog (KDE) when there is a desktop; none on the framebuffer.
// 1 when the program ran and said yes (exit 0), 0 for no, -1 when it isn't there (or there is no desktop).
static int run(const char *const *argv, char *out, int len) {
  if (backend != X11) return -1;
  int p[2];
  if (pipe(p)) return 0;
  pid_t pid = fork();
  if (pid == 0) {
    signal(SIGPIPE, SIG_DFL);  // plat_audio_start ignores it for the app
    dup2(p[1], 1);
    int null = open("/dev/null", O_WRONLY);
    if (null >= 0) dup2(null, 2);
    close(p[0]); close(p[1]);
    execvp(argv[0], (char *const *)argv);
    _exit(127);
  }
  close(p[1]);
  int n = 0;
  if (pid > 0)
    for (ssize_t k; out && n < len - 1 && (k = read(p[0], out + n, len - 1 - n)) > 0;) n += k;
  close(p[0]);
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) < 0) return 0;
  if (out) { while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) n--; out[n] = 0; }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : WIFEXITED(status) && WEXITSTATUS(status) == 127 ? -1 : 0;
}
// "Description\0*.a;*.b\0..." as zenity's "--file-filter=Description | *.a *.A *.b *.B" (Windows matches any case)
// and kdialog's "*.a *.A|Description\n...".
static void filters(const char *filter, char zen[8][512], int *nzen, char *kde, int kde_len) {
  *nzen = 0;
  kde[0] = 0;
  for (const char *f = filter; f && *f && *nzen < 8;) {
    const char *desc = f, *pat = f + strlen(f) + 1;
    char pats[400] = "";
    for (const char *s = pat; *s;) {
      int n = strcspn(s, ";");
      char one[64], up[64];
      snprintf(one, sizeof one, "%.*s", n, s);
      for (int i = 0; ; i++) { up[i] = one[i] >= 'a' && one[i] <= 'z' ? one[i] - 32 : one[i]; if (!one[i]) break; }
      size_t at = strlen(pats);
      snprintf(pats + at, sizeof pats - at, strcmp(one, up) ? "%s%s %s" : "%s%s", at ? " " : "", one, up);
      s += n + (s[n] == ';');
    }
    snprintf(zen[(*nzen)++], 512, "--file-filter=%s | %s", desc, pats);
    size_t at = strlen(kde);
    snprintf(kde + at, kde_len - at, "%s%s|%s", at ? "\n" : "", pats, desc);
    f = pat + strlen(pat) + 1;
  }
}
static int file_dialog(int save, char *path, int len, const char *title, const char *filter, const char *ext) {
  char zen[8][512], kde[2048], out[4096];
  int nzen, r;
  filters(filter, zen, &nzen, kde, sizeof kde);
  const char *z[20] = {"zenity", "--file-selection", "--title", title};
  int n = 4;
  if (save) { z[n++] = "--save"; z[n++] = "--confirm-overwrite"; }
  if (*path) { z[n++] = "--filename"; z[n++] = path; }
  for (int i = 0; i < nzen; i++) z[n++] = zen[i];
  z[n] = 0;
  r = run(z, out, sizeof out);
  if (r < 0) {
    const char *k[] = {"kdialog", "--title", title, save ? "--getsavefilename" : "--getopenfilename", *path ? path : ".", kde, 0};
    r = run(k, out, sizeof out);
  }
  if (r <= 0 || !*out) return 0;
  const char *base = strrchr(out, '/');
  if (save && ext && *ext && !strchr(base ? base : out, '.')) snprintf(path, len, "%s.%s", out, ext);
  else snprintf(path, len, "%s", out);
  return 1;
}
int plat_open_file(char *path, int len, const char *title, const char *filter) { path[0] = 0; return file_dialog(0, path, len, title, filter, 0); }
int plat_save_file(char *path, int len, const char *title, const char *filter, const char *ext) { return file_dialog(1, path, len, title, filter, ext); }
int plat_pick_folder(char *path, int len, const char *title) {
  char out[4096], start[4096];
  snprintf(start, sizeof start, "%s/", path);
  const char *z[] = {"zenity", "--file-selection", "--directory", "--title", title, "--filename", start, 0};
  int r = run(z, out, sizeof out);
  if (r < 0) { const char *k[] = {"kdialog", "--title", title, "--getexistingdirectory", *path ? path : ".", 0}; r = run(k, out, sizeof out); }
  if (r <= 0 || !*out) return 0;
  snprintf(path, len, "%s", out);
  return 1;
}
int plat_list_dir(const char *dir, void (*each)(void *ctx, const char *name, int kind), void *ctx) { return -1; }
void plat_message(const char *title, const char *text) {
  const char *z[] = {"zenity", "--info", "--no-markup", "--title", title, "--text", text, 0};
  const char *k[] = {"kdialog", "--title", title, "--msgbox", text, 0};
  if (run(z, 0, 0) < 0 && run(k, 0, 0) < 0) fprintf(stderr, "%s: %s\n", title, text);
}
int plat_confirm(const char *title, const char *text) {  // no dialog to ask with: no (nothing is changed unasked)
  const char *z[] = {"zenity", "--question", "--no-markup", "--title", title, "--text", text, 0};
  const char *k[] = {"kdialog", "--title", title, "--yesno", text, 0};
  int r = run(z, 0, 0);
  if (r < 0) r = run(k, 0, 0);
  if (r < 0) fprintf(stderr, "%s: %s (no dialog program: answered no)\n", title, text);
  return r == 1;
}
int plat_pick_color(unsigned *rgb) {
  char now[16], out[64];
  snprintf(now, sizeof now, "#%06x", *rgb & 0xffffff);
  const char *z[] = {"zenity", "--color-selection", "--color", now, 0};
  int r = run(z, out, sizeof out);
  if (r < 0) { const char *k[] = {"kdialog", "--getcolor", "--default", now, 0}; r = run(k, out, sizeof out); }
  if (r <= 0) return 0;
  unsigned cr, cg, cb;
  if (sscanf(out, "rgb(%u,%u,%u)", &cr, &cg, &cb) == 3 || sscanf(out, "rgba(%u,%u,%u", &cr, &cg, &cb) == 3) { *rgb = (cr & 255) << 16 | (cg & 255) << 8 | (cb & 255); return 1; }
  if (out[0] == '#' && strlen(out) == 7) { *rgb = strtoul(out + 1, 0, 16) & 0xffffff; return 1; }
  return 0;
}
// Paste: the CLIPBOARD selection as UTF8_STRING, converted by its owner into our window's CLIPBOARD property (an
// owner that does not answer within a second counts as empty). ponytail: no INCR transfers, so at most ~64 KB (the
// reply buffer), and none on the framebuffer.
int plat_clipboard(char *out, int len) {
  if (backend != X11 || len < 2) return 0;
  uint32_t q[6] = {head32(24, 0, 6), win, a_clipboard, a_utf8, a_clipboard, 0};  // ConvertSelection, CurrentTime
  xsend(q, sizeof q);
  paste_state = 1;
  for (double end = plat_time() + 1; paste_state == 1;) {
    x_pump(0);  // other events meanwhile are queued as usual
    int ms = (int)((end - plat_time()) * 1000);
    if (paste_state != 1 || ms <= 0 || xread(ms) < 0) break;
  }
  int n = 0;
  if (paste_state == 2) {
    uint32_t words = (len - 1 + 3) / 4 < 16000 ? (len - 1 + 3) / 4 : 16000;
    uint32_t g[6] = {head32(20, 1, 6), win, a_clipboard, 0, 0, words};  // GetProperty, deleting it; any type
    xsend(g, sizeof g);
    uint8_t *r = x_reply();
    if (r && r[1] == 8 && u32(r + 8) != a_incr) {
      n = (int)u32(r + 16) < len - 1 ? (int)u32(r + 16) : len - 1;
      memcpy(out, r + 32, n);
    }
    free(r);
  }
  paste_state = 0;
  out[n] = 0;
  return n > 0;
}
// System fonts for the characters the VGA font lacks: TrueType/OpenType files under the usual font folders (no
// fontconfig), plain monospaced faces first as Windows asks for Consolas, each opened on first need. The first face
// that has the character draws it at an em of `size` pixels, baseline at its ascent, without smoothing (as GDI's
// NONANTIALIASED_QUALITY). ponytail: the first face of a .ttc only; colour-bitmap emoji fonts draw nothing.
static struct font { char path[480]; int state; stbtt_fontinfo info; } *fonts;  // state 0 unopened, 1 open, -1 unusable
static int nfonts;
static void list_fonts(const char *dir, int depth) {
  DIR *d = opendir(dir);
  if (!d) return;  // also every file the walk tries as a folder
  for (struct dirent *e; (e = readdir(d));) {
    if (e->d_name[0] == '.') continue;
    char p[480];
    if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
    const char *x = strrchr(e->d_name, '.');
    if (x && (!strcasecmp(x, ".ttf") || !strcasecmp(x, ".otf") || !strcasecmp(x, ".ttc"))) {
      if (!(nfonts & 63) && !(fonts = realloc(fonts, (nfonts + 64) * sizeof *fonts))) { nfonts = 0; break; }
      memset(&fonts[nfonts], 0, sizeof *fonts);
      strcpy(fonts[nfonts++].path, p);
    } else if (depth < 6) list_fonts(p, depth + 1);
  }
  closedir(d);
}
static int font_rank(const char *path) {  // 0: plain monospaced, 1: monospaced, 2: plain, 3: the rest
  char n[480];
  int i = 0;
  for (const char *c = strrchr(path, '/') + 1; *c; c++) n[i++] = tolower((unsigned char)*c);
  n[i] = 0;
  return (strstr(n, "mono") ? 0 : 2) + (strstr(n, "bold") || strstr(n, "italic") || strstr(n, "oblique"));
}
static int font_order(const void *a, const void *b) {
  const char *x = ((const struct font *)a)->path, *y = ((const struct font *)b)->path;
  return font_rank(x) != font_rank(y) ? font_rank(x) - font_rank(y) : strcmp(x, y);
}
static int font_open(struct font *f) {
  if (f->state) return f->state > 0;
  f->state = -1;
  struct stat st;
  int fd = open(f->path, O_RDONLY);
  if (fd < 0) return 0;
  void *m = fstat(fd, &st) || st.st_size < 64 ? MAP_FAILED : mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (m == MAP_FAILED) return 0;
  int off = stbtt_GetFontOffsetForIndex(m, 0);
  if (off < 0 || !stbtt_InitFont(&f->info, m, off)) { munmap(m, st.st_size); return 0; }
  return f->state = 1;
}
int plat_glyph(unsigned cp, int size, unsigned char *alpha) {
  static int listed;
  if (!listed) {
    listed = 1;
    char p[480];
    const char *home = getenv("HOME");
    list_fonts("/usr/share/fonts", 0);
    list_fonts("/usr/local/share/fonts", 0);
    if (home && snprintf(p, sizeof p, "%s/.local/share/fonts", home) < (int)sizeof p) list_fonts(p, 0);
    if (home && snprintf(p, sizeof p, "%s/.fonts", home) < (int)sizeof p) list_fonts(p, 0);
    if (nfonts) qsort(fonts, nfonts, sizeof *fonts, font_order);
  }
  if (size < 4 || size > 64) return 0;
  static float ascent;  // in ems, of the first face that opens: every face shares its baseline, as GDI's font linking
  for (int i = 0; i < nfonts; i++) {  // does (Noto CJK's own ascent, 1.16 em, would push its glyphs out of the cell)
    stbtt_fontinfo *f = &fonts[i].info;
    int g, asc, x0, y0, x1, y1;
    if (!font_open(&fonts[i])) continue;
    if (!ascent) stbtt_GetFontVMetrics(f, &asc, 0, 0), ascent = asc * stbtt_ScaleForMappingEmToPixels(f, 1);
    if (!(g = stbtt_FindGlyphIndex(f, cp))) continue;
    float s = stbtt_ScaleForMappingEmToPixels(f, size);
    stbtt_GetGlyphBitmapBox(f, g, s, s, &x0, &y0, &x1, &y1);
    int w = x1 - x0, h = y1 - y0, base = (int)(ascent * size + .5f), lit = 0;
    if (w <= 0 || h <= 0 || w > 4 * size || h > 4 * size) continue;  // no outline here (an emoji bitmap): the next face
    unsigned char *px = calloc(w, h);
    if (!px) return 0;
    stbtt_MakeGlyphBitmap(f, px, w, h, w, s, s, g);
    memset(alpha, 0, size * size);
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
        int ax = x0 + x, ay = base + y0 + y;
        if (ax >= 0 && ax < size && ay >= 0 && ay < size && px[y * w + x] > 127) alpha[ay * size + ax] = 255, lit++;
      }
    free(px);
    if (lit) return 1;
  }
  return 0;
}
void plat_lower(const char *in, char *out, int len) {  // UTF-8 through towlower
  int o = 0;
  while (*in && o < len - 4) {
    unsigned c = (unsigned char)*in++;
    int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    if (extra) c &= 0x3f >> extra;
    for (int i = 0; i < extra && (*in & 0xc0) == 0x80; i++) c = c << 6 | (*in++ & 63);
    c = towlower(c);
    if (c < 0x80) out[o++] = c;
    else if (c < 0x800) { out[o++] = 0xc0 | c >> 6; out[o++] = 0x80 | (c & 63); }
    else if (c < 0x10000) { out[o++] = 0xe0 | c >> 12; out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
    else { out[o++] = 0xf0 | c >> 18; out[o++] = 0x80 | ((c >> 12) & 63); out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
  }
  out[o] = 0;
}
void plat_walk(int on, int x, int y) {
  walk_x = x; walk_y = y;
  if (on == walking) return;
  walking = on;
  if (backend != X11 || quiet) return;
  uint32_t q[4] = {head32(2, 0, 4), win, 0x4000, on ? blank_cursor : 0};  // ChangeWindowAttributes: cursor
  xsend(q, sizeof q);
  if (on) walk_home();
}
void plat_fullscreen(int on) {
  if (backend == X11 && !quiet) client_message(a_state, on ? 1 : 0, a_fullscreen, 0);
}
int plat_front(int raise) {
  if (backend != X11) return 1;
  if (raise) {
    client_message(a_active, 1, 0, 0);
    for (double until = plat_time() + 1; !focused && plat_time() < until;) { if (xread(50) < 0) break; x_pump(0); }
  }
  return focused;
}

// Self-test hooks: the events the window system would deliver.
void plat_post_key(int vk, int down) {
  int ch = vk >= 'A' && vk <= 'Z' ? (shift_ ? vk : vk + 32) : (vk >= '0' && vk <= '9') || vk == ' ' || vk == 8 || vk == 9 || vk == 13 || vk == 27 ? vk : 0;
  key(vk, down, ch);
}
void plat_post_mouse(int button, int x, int y, int held) {
  if (button < 0) mouse(EV_MOUSEMOVE, 0, x, y);
  else mouse(held ? EV_MOUSEDOWN : EV_MOUSEUP, button, x, y);
}
void plat_post_wheel(float notches, int x, int y) {
  PlatEvent e = {0};
  e.type = EV_WHEEL; e.wheel = notches; e.x = mouse_x = x; e.y = mouse_y = y; e.mods = mods();
  push(e);
}
void plat_post_close(void) { PlatEvent e = {0}; e.type = EV_QUIT; push(e); }
void plat_post_char(int ch) { PlatEvent e = {0}; e.type = EV_CHAR; e.ch = ch; e.mods = mods(); push(e); }
const char *plat_dropped(void) { return dropped; }  // X11 only: the framebuffer has nothing to drag from

// ---- sound out: piped to the desktop's sound server's player, else the kernel's ALSA PCM interface on /dev/snd ----
// With a sound server (PipeWire, PulseAudio) running, its own player (pacat, else pw-cat) reads the samples from a
// pipe, so the server shares and routes them. Without one (the console, a bare X), the ALSA hardware device itself,
// four periods of 1024 frames, no libasound. ponytail: no resampling there, so a device without 44.1 kHz 16-bit
// stereo stays silent. Either is closed whenever nothing plays, so other programs can have the device meanwhile.
struct SndInterval { uint32_t min, max, flags; };  // flags: openmin 1, openmax 2, integer 4, empty 8
struct SndHwParams {  // struct snd_pcm_hw_params (sound/asound.h)
  uint32_t flags, masks[3][8], mres[5][8];         // masks: access, format, subformat
  struct SndInterval intervals[12], ires[9];       // intervals: SNDRV_PCM_HW_PARAM_SAMPLE_BITS (8) on
  uint32_t rmask, cmask, info, msbits, rate_num, rate_den;
  unsigned long fifo_size;
  unsigned char reserved[64];
};
_Static_assert(sizeof(struct SndHwParams) == 608 && offsetof(struct SndHwParams, intervals) == 260 &&
               offsetof(struct SndHwParams, rmask) == 512 && offsetof(struct SndHwParams, fifo_size) == 536, "snd_pcm_hw_params");
#define SND_HW_PARAMS 0xc2604111ul
#define SND_PREPARE 0x4140ul
#define SND_DRAIN 0x4144ul
enum { AUDIO_PERIOD = 1024, SND_CHANNELS = 10 - 8, SND_RATE = 11 - 8, SND_PERIOD_SIZE = 13 - 8, SND_BUFFER_SIZE = 17 - 8 };
static char audio_dev[64];
static int audio_fd = -1, audio_rate, audio_done, audio_failed;  // buffers the device took; writes it refused
static int audio_server;  // the sound servers running (server_running): pipe to a player (audio_pid while one plays)
static pid_t audio_pid;
static const char *audio_player;
static int (*audio_mix)(short *, int);
static sem_t audio_sem;

// SKINNER_AUDIO names the device; else the first playback device in /proc/asound/pcm ("CC-DD: id : name : playback 1"),
// one that is not HDMI if there is one.
static void pick_pcm(void) {
  const char *env = getenv("SKINNER_AUDIO");
  if (env && *env) { snprintf(audio_dev, sizeof audio_dev, "%s", env); return; }
  snprintf(audio_dev, sizeof audio_dev, "/dev/snd/pcmC0D0p");
  FILE *f = fopen("/proc/asound/pcm", "r");
  char line[256];
  int found = 0;  // 1: a device that is not HDMI, 2: an HDMI one, kept until something better turns up
  while (f && found != 1 && fgets(line, sizeof line, f)) {
    int c, d;
    if (sscanf(line, "%d-%d:", &c, &d) != 2 || !strstr(line, "playback")) continue;
    int hdmi = strstr(line, "HDMI") != 0;
    if (found == 2 && hdmi) continue;
    snprintf(audio_dev, sizeof audio_dev, "/dev/snd/pcmC%dD%dp", c, d);
    found = hdmi ? 2 : 1;
  }
  if (f) fclose(f);
}
static int pcm_open(void) {  // the device as 16-bit stereo at audio_rate, 4 x 1024 frames; -1 if it can't be
  int fd = open(audio_dev, O_WRONLY | O_NONBLOCK | O_CLOEXEC);  // a busy device fails at once instead of waiting
  if (fd < 0) return -1;
  fcntl(fd, F_SETFL, 0);  // writes block, which paces the thread
  struct SndHwParams p;
  memset(&p, 0, sizeof p);
  memset(p.masks, 0xff, sizeof p.masks);
  memset(p.mres, 0xff, sizeof p.mres);
  for (int i = 0; i < 12; i++) p.intervals[i].max = ~0u;
  for (int i = 0; i < 9; i++) p.ires[i].max = ~0u;
  p.rmask = ~0u;
  memset(p.masks[0], 0, 32); p.masks[0][0] = 1u << 3;  // SNDRV_PCM_ACCESS_RW_INTERLEAVED
  memset(p.masks[1], 0, 32); p.masks[1][0] = 1u << 2;  // SNDRV_PCM_FORMAT_S16_LE
  struct { int i; uint32_t v; } pin[] = {{SND_CHANNELS, 2}, {SND_RATE, (uint32_t)audio_rate}, {SND_PERIOD_SIZE, AUDIO_PERIOD},
                                         {SND_BUFFER_SIZE, 4 * AUDIO_PERIOD}};
  for (size_t k = 0; k < sizeof pin / sizeof *pin; k++) p.intervals[pin[k].i].min = p.intervals[pin[k].i].max = pin[k].v;
  // The kernel fills in the rest and starts the stream at the first write (start threshold 1).
  if (ioctl(fd, SND_HW_PARAMS, &p) < 0 || p.intervals[SND_RATE].min != (uint32_t)audio_rate ||
      p.intervals[SND_CHANNELS].min != 2 || ioctl(fd, SND_PREPARE) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}
static int answers(const char *path) {  // a server listens on this Unix socket (not just a file left behind)
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), ok = fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a);
  if (fd >= 0) close(fd);
  return ok;
}
static int server_running(void) {  // 1: PulseAudio's socket (pipewire-pulse serves one too), 2: PipeWire's own
  const char *run = getenv("XDG_RUNTIME_DIR"), *pulse = getenv("PULSE_SERVER");
  char path[512];
  int found = 0;
  if (pulse) found |= strncmp(pulse, "unix:", 5) || answers(pulse + 5);  // what pacat will use; another form: trust it
  else if (run && snprintf(path, sizeof path, "%s/pulse/native", run) && answers(path)) found |= 1;
  if (run && snprintf(path, sizeof path, "%s/pipewire-0", run) && answers(path)) found |= 2;
  return found;
}
static int player_open(void) {  // a pipe into the server's player, about 40 ms of latency; -1 if none runs
  char rate[32];
  snprintf(rate, sizeof rate, "--rate=%d", audio_rate);
  const char *pa[] = {"pacat", "--playback", "--format=s16le", rate, "--channels=2", "--latency-msec=40",
                      "--client-name=DTS Skinner", 0};
  const char *pw[] = {"pw-cat", "--playback", "--raw", "--format=s16", rate, "--channels=2", "--latency=40ms", "-", 0};
  const char **players[] = {pa, pw};
  for (int i = 0; i < 2; i++) {
    if (!(audio_server & (1 << i))) continue;  // each player speaks only its own server's protocol
    int p[2], e[2];  // the samples; and a pipe that exec closes, or that says why it failed
    if (pipe2(p, O_CLOEXEC)) return -1;  // close-on-exec: no dialog run() starts inherits the write end
    if (pipe2(e, O_CLOEXEC)) { close(p[0]); close(p[1]); return -1; }
    pid_t pid = fork();
    if (pid == 0) {
      signal(SIGPIPE, SIG_DFL);
      dup2(p[0], 0);
      int null = open("/dev/null", O_WRONLY | O_CLOEXEC);  // its copies on 1 and 2 stay open
      if (null >= 0) { dup2(null, 1); dup2(null, 2); }
      execvp(players[i][0], (char *const *)players[i]);
      int err = errno;
      write(e[1], &err, sizeof err);
      _exit(127);
    }
    close(p[0]);
    close(e[1]);
    int err;
    ssize_t k = -1;
    while (pid > 0 && (k = read(e[0], &err, sizeof err)) < 0 && errno == EINTR) {}
    close(e[0]);
    if (k == 0) {  // exec'd: keep the pipe to one period, so a sound starts and stops within the player's latency
      fcntl(p[1], F_SETPIPE_SZ, AUDIO_PERIOD * 4);
      audio_pid = pid;
      audio_player = players[i][0];
      return p[1];
    }
    close(p[1]);
    if (pid > 0) waitpid(pid, 0, 0);
  }
  return -1;
}
// ponytail: a new player for each sound after a pause: 40-60 ms from start to one period played and drained (pacat
// and pw-cat on PipeWire); keep the player between sounds if that delay shows.
static int audio_open(void) { return audio_server ? player_open() : pcm_open(); }
static void audio_close(void) {  // what is queued plays out first
  if (audio_pid) {
    close(audio_fd);  // the player plays what it holds, then exits
    waitpid(audio_pid, 0, 0);
    audio_pid = 0;
  } else {
    ioctl(audio_fd, SND_DRAIN);
    close(audio_fd);
  }
  audio_fd = -1;
}
static int pcm_write(const short *pcm) {  // one period, blocking while the device's buffer is full; 0 if refused
  const char *at = (const char *)pcm;
  size_t left = AUDIO_PERIOD * 4;
  while (left) {
    ssize_t k = write(audio_fd, at, left);
    if (k > 0) { at += k; left -= k; continue; }
    if (k < 0 && errno == EINTR) continue;
    if (k < 0 && errno == EPIPE && ioctl(audio_fd, SND_PREPARE) == 0) continue;  // it ran dry (an underrun): restart
    return 0;
  }
  return 1;
}
static void *audio_thread(void *unused) {
  static short pcm[AUDIO_PERIOD * 2];
  for (;;) {
    while (audio_mix(pcm, AUDIO_PERIOD)) {
      if (audio_fd < 0 && (audio_fd = audio_open()) < 0) { __atomic_add_fetch(&audio_failed, 1, __ATOMIC_RELAXED); break; }
      if (pcm_write(pcm)) { __atomic_add_fetch(&audio_done, 1, __ATOMIC_RELAXED); continue; }
      __atomic_add_fetch(&audio_failed, 1, __ATOMIC_RELAXED);  // the device or the player went away
      audio_close();
      break;
    }
    if (audio_fd >= 0) audio_close();  // nothing plays: free the device for other programs
    sem_wait(&audio_sem);  // until a sound starts (a semaphore: see softgl.c on cosmocc's condition variables)
  }
  return unused;
}
int plat_audio_start(int rate, int (*mix)(short *out, int frames)) {
  pick_pcm();
  audio_rate = rate;
  signal(SIGPIPE, SIG_IGN);  // a player that quits fails the write (EPIPE) instead of ending the app
  const char *dev = getenv("SKINNER_AUDIO");
  audio_server = dev && *dev ? 0 : server_running();
  if (audio_server && (audio_fd = player_open()) < 0) audio_server = 0;  // no player: the device itself
  if (audio_fd < 0 && (audio_fd = pcm_open()) < 0) { fprintf(stderr, "sound: off (no sound server player; %s refused)\n", audio_dev); return 0; }
  fprintf(stderr, "sound: %s\n", audio_server ? audio_player : audio_dev);
  audio_mix = mix;
  sem_init(&audio_sem, 0, 0);
  pthread_t t;
  return !pthread_create(&t, 0, audio_thread, 0) && !pthread_detach(t);
}
void plat_audio_wake(void) { sem_post(&audio_sem); }
void plat_audio_stats(int *done, int *failed) {
  *done = __atomic_load_n(&audio_done, __ATOMIC_RELAXED);
  *failed = __atomic_load_n(&audio_failed, __ATOMIC_RELAXED);
}
void plat_exit(int code) {
  fflush(NULL);
  exit(code);
}
