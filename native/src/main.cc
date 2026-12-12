// DTS Skinner native: a Tribes 1 DTS viewer/skinner in one executable.
//   skinner [model.dts] [--library DIR] [--textures DIR] [--slot N=image]... [--view WxH] [--settings FILE]   open the window
//   skinner --export-glb OUT.glb model.dts [--textures DIR] [--slot N=image]... [--xform N=90xy]...         no window
//   skinner --export-obj OUT.zip model.dts [--textures DIR] [--slot N=image]... [--xform N=90xy]...         no window
//   skinner --list DIR [--meta]               print the library scan (models, families, textures [size, hue])
//   skinner --selftest OUTDIR (model.dts [--slot N=image]... | [--library DIR]) [--settings FILE]  drive the window
// A library is a folder (searched recursively) of .dts and texture files, and of .zip volumes holding them, as a
// Tribes install keeps them. Zip entries are named "archive.zip|entry". A slot's texture is looked up beside the
// model, then anywhere in the library.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <vector>
#include <unistd.h>
#include "dts.h"
#include "gl.h"
#include "glb.h"
#include "plat.h"
#include "third_party/stb/stb_image.h"  // Cosmopolitan's own stb (build.sh compiles it from the Cosmopolitan tree)
#include "third_party/stb/stb_image_write.h"
#include "third_party/stb/stb_vorbis.h"  // .ogg sounds (1.40 installs)
#include "third_party/zlib/zlib.h"  // in cosmocc's libcosmo (stb's PNG writer uses it too)
// Cosmopolitan's VGA console font (libc/vga/vga-font-default.c, in libcosmo): ASCII 32-126, 8x13, MSB = left.
extern "C" const uint8_t _vga_font_default_direct[95][13];

// The shipped T1 families (static/t1-families.json, the web app's default families), embedded at build time.
__asm__(".section .rodata\nskinner_t1_families:\n.incbin \"../static/t1-families.json\"\n.byte 0\n.previous");
extern "C" const char skinner_t1_families[];
__asm__(".section .rodata\nskinner_t1_buildings:\n.incbin \"o/t1-buildings.txt\"\n.byte 0\n.previous");  // build.sh makes it
extern "C" const char skinner_t1_buildings[];
__asm__(".section .rodata\nskinner_shared_palettes:\n.incbin \"../tools/t1_shared_palettes.bin\"\nskinner_shared_palettes_end:\n.previous");
extern "C" const char skinner_shared_palettes[], skinner_shared_palettes_end[];
#define skinner_shared_palettes_size ((size_t)(skinner_shared_palettes_end - skinner_shared_palettes))

#define X(ret, name, args) ret(GLAPI_ *gl##name) args;
GL_FUNCS(X)
GL2_FUNCS(X)
GL13_FUNCS(X)
#undef X
static bool gl13_load() {  // multitexture; false if either entry point is missing (checked once)
  static int ok = -1;
  if (ok < 0 && getenv("SKINNER_NO_MULTITEXTURE")) ok = 0;  // tests the sun-lit fallback for buildings
  if (ok < 0) {
    ok = 1;
#define X(ret, name, args) ok = (*(void **)&gl##name = plat_gl("gl" #name)) && ok;
    GL13_FUNCS(X)
#undef X
  }
  return ok;
}
static bool gl2_load() {  // the optional shader entry points; false if any is missing
  bool ok = true;
#define X(ret, name, args) ok = (*(void **)&gl##name = plat_gl("gl" #name)) && ok;
  GL2_FUNCS(X)
#undef X
  return ok;
}

extern "C" int gl_load(char *missing, int len) {
#define X(ret, name, args) \
  if (!(*(void **)&gl##name = plat_gl("gl" #name))) { snprintf(missing, len, "gl" #name); return -1; }
  GL_FUNCS(X)
#undef X
  return 0;
}

// ---- files, zip volumes, paths ----
static std::string lower(std::string s) { for (auto &c : s) c = (char)tolower((unsigned char)c); return s; }
// Unicode lowercase for what the web app lowercases as text (searches: toLocaleLowerCase; tags: casefold; family
// keys); file lookups stay ASCII, as Windows file names compare. ponytail: casefold's few expansions (ß -> ss) differ.
static std::string ulower(const std::string &s) {
  if (std::all_of(s.begin(), s.end(), [](char c) { return (unsigned char)c < 128; })) return lower(s);
  std::vector<char> out(s.size() * 3 + 8);
  plat_lower(s.c_str(), out.data(), (int)out.size());
  return out.data();
}
static size_t u8len(const std::string &s) { size_t n = 0; for (unsigned char c : s) n += (c & 0xc0) != 0x80; return n; }
static std::string utf8(unsigned cp) {
  std::string s;
  if (cp < 0x80) s += (char)cp;
  else if (cp < 0x800) { s += (char)(0xc0 | cp >> 6); s += (char)(0x80 | (cp & 63)); }
  else if (cp < 0x10000) { s += (char)(0xe0 | cp >> 12); s += (char)(0x80 | (cp >> 6 & 63)); s += (char)(0x80 | (cp & 63)); }
  else { s += (char)(0xf0 | cp >> 18); s += (char)(0x80 | (cp >> 12 & 63)); s += (char)(0x80 | (cp >> 6 & 63)); s += (char)(0x80 | (cp & 63)); }
  return s;
}
static std::vector<unsigned> codepoints(const std::string &s) {  // UTF-8 decode; a broken byte reads as itself
  std::vector<unsigned> out;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    int n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    unsigned cp = n ? c & (0x3f >> n) : c;
    bool ok = i + n < s.size() || !n;
    for (int k = 1; ok && k <= n; k++) ok = ((unsigned char)s[i + k] & 0xc0) == 0x80, cp = cp << 6 | (s[i + k] & 63);
    out.push_back(ok ? cp : c);
    i += ok ? n + 1 : 1;
  }
  return out;
}
static void paste_text(std::string &s) {  // a browser's single-line input drops line breaks from pasted text
  char buf[4096];
  if (!plat_clipboard(buf, sizeof buf)) return;
  for (char *p = buf; *p; p++) if (*p != '\r' && *p != '\n') s += *p;
}
static bool read_plain(const std::string &path, std::vector<uint8_t> &out) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  out.resize(n > 0 ? n : 0);
  bool ok = n >= 0 && fread(out.data(), 1, out.size(), f) == out.size();
  fclose(f);
  return ok;
}
static bool write_file(const std::string &path, const std::vector<uint8_t> &data) {
  FILE *f = fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  return fclose(f) == 0 && ok;
}
static size_t last_sep(const std::string &p) { size_t i = p.find_last_of("/\\|"); return i; }
static std::string base_of(const std::string &p) { size_t i = last_sep(p); return i == std::string::npos ? p : p.substr(i + 1); }
static std::string prefix_of(const std::string &p) { size_t i = last_sep(p); return i == std::string::npos ? "" : p.substr(0, i + 1); }
static std::string stem_of(const std::string &p) { std::string b = base_of(p); return b.substr(0, b.rfind('.')); }
static bool ends_with_ci(const std::string &s, const char *ext) {
  size_t n = strlen(ext);
  return s.size() >= n && !strcasecmp(s.c_str() + s.size() - n, ext);
}
static bool is_model(const std::string &n) { return ends_with_ci(n, ".dts") || ends_with_ci(n, ".dis"); }  // shapes, interiors
static bool is_texture(const std::string &n) {  // texture_workshop.TEXTURE_SUFFIXES
  return ends_with_ci(n, ".png") || ends_with_ci(n, ".jpg") || ends_with_ci(n, ".jpeg") || ends_with_ci(n, ".dds");
}

// DDS as Pillow reads it (DdsImagePlugin + bcn.c): DXT1/DXT3/DXT5 blocks, texture_storage's RXGB swizzle, and
// uncompressed RGB(A) by channel masks. Only the top mip. ponytail: BC4/BC5/BC7 and DX10 headers return null (shown
// as missing); T1 libraries hold PNGs, add them when a library needs them.
static unsigned char *decode_dds(const std::vector<uint8_t> &b, int *w, int *h) {
  auto u32 = [&](size_t o) { return (uint32_t)b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (uint32_t)b[o + 3] << 24; };
  if (b.size() < 128 || memcmp(b.data(), "DDS ", 4) || u32(4) != 124) return nullptr;
  uint32_t H = u32(12), W = u32(16), flags = u32(80), fourcc = u32(84), bits = u32(88);
  if (!W || !H || W > 16384 || H > 16384) return nullptr;
  size_t n = (size_t)W * H;
  const uint8_t *src = b.data() + 128;
  size_t left = b.size() - 128;
  auto fcc = [](const char *s) { return (uint32_t)s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)s[3] << 24; };
  unsigned char *out = (unsigned char *)malloc(n * 4);  // freed with stbi_image_free (free)
  if (!out) return nullptr;
  if (flags & 4) {  // DDPF_FOURCC
    int kind = fourcc == fcc("DXT1") ? 1 : fourcc == fcc("DXT3") ? 3 : fourcc == fcc("DXT5") ? 5 : fourcc == fcc("RXGB") ? 6 : 0;
    size_t bw = (W + 3) / 4, bh = (H + 3) / 4, bs = kind == 1 ? 8 : 16;
    if (!kind || left < bw * bh * bs) { free(out); return nullptr; }
    for (size_t by = 0; by < bh; by++)
      for (size_t bx = 0; bx < bw; bx++) {
        const uint8_t *blk = src + (by * bw + bx) * bs, *col = kind == 1 ? blk : blk + 8;
        uint8_t px[16][4];
        unsigned c0 = col[0] | col[1] << 8, c1 = col[2] | col[3] << 8;
        int p[4][4];
        auto c565 = [](unsigned v, int *c) {  // bcn.c decode_565
          int r = (v & 0xf800) >> 8, g = (v & 0x07e0) >> 3, bl = (v & 0x1f) << 3;
          c[0] = r | r >> 5; c[1] = g | g >> 6; c[2] = bl | bl >> 5; c[3] = 255;
        };
        c565(c0, p[0]);
        c565(c1, p[1]);
        if (c0 > c1 || kind != 1) {
          for (int k = 0; k < 3; k++) { p[2][k] = (2 * p[0][k] + p[1][k]) / 3; p[3][k] = (p[0][k] + 2 * p[1][k]) / 3; }
          p[2][3] = p[3][3] = 255;
        } else {
          for (int k = 0; k < 3; k++) { p[2][k] = (p[0][k] + p[1][k]) / 2; p[3][k] = 0; }
          p[2][3] = 255; p[3][3] = 0;
        }
        uint32_t idx = col[4] | col[5] << 8 | col[6] << 16 | (uint32_t)col[7] << 24;
        for (int i = 0; i < 16; i++)
          for (int k = 0; k < 4; k++) px[i][k] = (uint8_t)p[idx >> (2 * i) & 3][k];
        if (kind == 3)
          for (int i = 0; i < 16; i++) { int a = blk[i / 2] >> (4 * (i & 1)) & 15; px[i][3] = (uint8_t)(a | a << 4); }
        if (kind >= 5) {  // bcn.c decode_bc3_alpha
          int a[8] = {blk[0], blk[1]};
          if (a[0] > a[1]) for (int k = 2; k < 8; k++) a[k] = ((8 - k) * a[0] + (k - 1) * a[1]) / 7;
          else { for (int k = 2; k < 6; k++) a[k] = ((6 - k) * a[0] + (k - 1) * a[1]) / 5; a[6] = 0; a[7] = 255; }
          uint64_t bitsA = 0;
          for (int k = 0; k < 6; k++) bitsA |= (uint64_t)blk[2 + k] << (8 * k);
          for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)a[bitsA >> (3 * i) & 7];
        }
        if (kind == 6)  // RXGB: red is stored in alpha, alpha is opaque
          for (int i = 0; i < 16; i++) { px[i][0] = px[i][3]; px[i][3] = 255; }
        for (int i = 0; i < 16; i++) {
          size_t x = bx * 4 + (i & 3), y = by * 4 + i / 4;
          if (x < W && y < H) memcpy(out + (y * W + x) * 4, px[i], 4);
        }
      }
  } else if ((flags & 0x40) && (bits == 24 || bits == 32)) {  // DDPF_RGB, alpha if DDPF_ALPHAPIXELS
    uint32_t m[4] = {u32(92), u32(96), u32(100), flags & 1 ? u32(104) : 0};
    size_t step = bits / 8;
    if (left < n * step) { free(out); return nullptr; }
    for (size_t i = 0; i < n; i++) {
      uint32_t v = src[i * step] | src[i * step + 1] << 8 | src[i * step + 2] << 16 | (step == 4 ? (uint32_t)src[i * step + 3] << 24 : 0);
      for (int k = 0; k < 4; k++) {
        if (!m[k]) { out[i * 4 + k] = 255; continue; }
        int shift = __builtin_ctz(m[k]);
        uint32_t c = (v & m[k]) >> shift, top = m[k] >> shift;
        out[i * 4 + k] = (uint8_t)(top == 255 ? c : c * 255 / top);
      }
    }
  } else { free(out); return nullptr; }
  *w = (int)W; *h = (int)H;
  return out;
}
// ---- classic bitmaps: palettes from the library's PL98 sets (import_t1_map.read_palettes) ----
// Built by scan_library before any decoding thread starts; read only afterwards.
struct Pal { uint8_t rgb[768], a[256]; };
static std::vector<std::pair<std::string, std::map<uint32_t, Pal>>> pal_sets;  // lowercase .ppl name, its palettes; by name
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static const std::map<uint32_t, Pal> &shared_palettes() {  // tools/t1_shared_palettes.bin: ids all 1.11 world sets share
  static const std::map<uint32_t, Pal> m = [] {  // built once, thread-safe
    std::map<uint32_t, Pal> r;
    for (size_t at = 0; at + 772 <= skinner_shared_palettes_size; at += 772) {
      Pal p;
      memcpy(p.rgb, skinner_shared_palettes + at + 4, 768);
      memset(p.a, 255, 256);
      r[le32((const uint8_t *)skinner_shared_palettes + at)] = p;
    }
    return r;
  }();
  return m;
}
static bool read_pl98(const std::vector<uint8_t> &d, std::map<uint32_t, Pal> &out) {
  if (d.size() < 20 || memcmp(d.data(), "PL98", 4)) return false;
  int32_t count = (int32_t)le32(&d[4]);
  for (int32_t i = 0; i < count; i++) {
    size_t rec = 52 + (size_t)i * 1032;
    if (rec + 1028 > d.size()) return false;
    Pal p;
    for (int k = 0; k < 256; k++) {
      memcpy(&p.rgb[k * 3], &d[rec + k * 4], 3);
      p.a[k] = d[rec + k * 4 + 3];
    }
    out[le32(&d[rec + 1024])] = p;  // a later record of the same id wins, as in the dict
  }
  return true;
}
// A bitmap's palette id: from the set of its own world first (lushWorld.vol, lushDML.vol: lush.*.ppl; id 1071
// differs per world), then the first set that has it, then the shared ids. ponytail: a mission names its palette,
// which only the map importer knows; day sorts before night.
static const Pal *find_palette(uint32_t id, const std::string &path) {
  size_t bar = path.find('|');
  std::string where = lower(base_of(bar == std::string::npos ? prefix_of(path).substr(0, prefix_of(path).size() ? prefix_of(path).size() - 1 : 0) : path.substr(0, bar)));
  for (int pass = 0; pass < 2; pass++)
    for (auto &[name, set] : pal_sets) {
      std::string world = name.substr(0, name.find('.'));
      if (pass == 0 && (world.empty() || where.compare(0, world.size(), world) != 0)) continue;
      auto it = set.find(id);
      if (it != set.end()) return &it->second;
    }
  auto it = shared_palettes().find(id);
  return it == shared_palettes().end() ? nullptr : &it->second;
}
// A map's textures take its mission's palette set instead (import_t1_map.bitmap_png): a PBMP's PiDX, else the set's
// first palette in file order; an 8-bit bitmap's bfReserved2 in the set, else the shared ids. Set only on the thread
// that loads a map, so the texture list's metadata threads keep the library rule.
struct MisPal {
  std::map<uint32_t, Pal> by_id;
  uint32_t first = 0;  // the first record's id (a later record of that id holds its colours, as the dict keeps)
  const Pal *find(uint32_t id) const { auto it = by_id.find(id); return it == by_id.end() ? nullptr : &it->second; }
};
static thread_local const MisPal *mission_pal = nullptr;
// import_t1_map.bitmap_png for a DarkStar PBMP (8-bit, PiDX names the palette) and an 8-bit Windows bitmap (its
// bfReserved2 names a game palette, else its own palette stands). keep_alpha: a PBMP flagged colour-keyed (1) has
// index 0 clear, flagged translucent (4) takes the palette's alpha, as import_mission keeps for shapes; interiors
// stay opaque.
static unsigned char *decode_pbmp(const std::vector<uint8_t> &d, int *w, int *h, const std::string &path, bool keep_alpha) {
  std::map<std::string, std::pair<size_t, size_t>> chunks;  // tag: offset, length (clamped like a slice)
  for (size_t o = 8; o + 8 <= d.size();) {
    size_t n = le32(&d[o + 4]);
    chunks[std::string((const char *)&d[o], 4)] = {o + 8, std::min(n, d.size() - (o + 8))};
    if (n > d.size()) break;
    o += 8 + n;
  }
  auto head = chunks.find("head"), data = chunks.find("data"), pidx = chunks.find("PiDX");
  if (head == chunks.end() || head->second.second < 16 || data == chunks.end()) return nullptr;
  const uint8_t *hp = &d[head->second.first];
  int32_t W = (int32_t)le32(hp + 4), H = (int32_t)le32(hp + 8), depth = (int32_t)le32(hp + 12);
  uint32_t flags = head->second.second >= 20 ? le32(hp + 16) : 0;
  if (pidx != chunks.end() && pidx->second.second != 4) return nullptr;
  const Pal *pal;
  if (mission_pal) {
    pal = pidx != chunks.end() ? mission_pal->find(le32(&d[pidx->second.first])) : nullptr;
    if (!pal) pal = mission_pal->find(mission_pal->first);  // none in an install without palettes: no texture
  } else {
    pal = pidx != chunks.end() ? find_palette(le32(&d[pidx->second.first]), path) : nullptr;
    if (!pal) pal = find_palette(1136, path);  // bitmap_png: an unknown or absent PiDX takes the first palette; here the shape one
  }
  size_t stride = ((size_t)W + 3) & ~(size_t)3;
  if (depth != 8 || !pal || W <= 0 || H <= 0 || W > 16384 || H > 16384 || data->second.second < stride * H) return nullptr;
  unsigned char *out = (unsigned char *)malloc((size_t)W * H * 4);
  if (!out) return nullptr;
  const uint8_t *px = &d[data->second.first];
  bool keyed = keep_alpha && (flags & 5);
  for (int32_t y = 0; y < H; y++)
    for (int32_t x = 0; x < W; x++) {
      uint8_t i = px[y * stride + x];
      unsigned char *o = out + ((size_t)y * W + x) * 4;
      memcpy(o, &pal->rgb[i * 3], 3);
      o[3] = !keyed ? 255 : flags & 4 ? pal->a[i] : i == 0 ? 0 : 255;
    }
  *w = W; *h = H;
  return out;
}
static unsigned char *decode_bmp8(const std::vector<uint8_t> &d, int *w, int *h, const std::string &path) {
  if (d.size() < 54) return nullptr;
  uint32_t off = le32(&d[10]);
  int32_t W = (int32_t)le32(&d[18]), H = (int32_t)le32(&d[22]);
  uint16_t bpp = d[28] | d[29] << 8;
  if (bpp != 8 || le32(&d[30]) != 0 || W <= 0 || W > 16384 || H == 0 || abs(H) > 16384) return nullptr;
  uint32_t id = d[8] | d[9] << 8;
  const Pal *pal = !mission_pal ? find_palette(id, path) : mission_pal->find(id);
  if (mission_pal && !pal) { auto it = shared_palettes().find(id); pal = it == shared_palettes().end() ? nullptr : &it->second; }
  size_t stride = ((size_t)W + 3) & ~(size_t)3, rows = (size_t)abs(H);
  if (!pal || off + stride * rows > d.size()) return nullptr;  // no game palette: stb_image reads its own
  unsigned char *out = (unsigned char *)malloc((size_t)W * rows * 4);
  if (!out) return nullptr;
  for (size_t y = 0; y < rows; y++) {
    const uint8_t *row = &d[off + (H > 0 ? rows - 1 - y : y) * stride];  // bottom-up unless the height is negative
    for (int32_t x = 0; x < W; x++) { memcpy(out + (y * W + x) * 4, &pal->rgb[row[x] * 3], 3); out[(y * W + x) * 4 + 3] = 255; }
  }
  *w = W; *h = (int)rows;
  return out;
}
unsigned char *decode_image(const std::vector<uint8_t> &bytes, int *w, int *h, const std::string &path, bool keep_alpha) {
  if (bytes.size() >= 4 && !memcmp(bytes.data(), "DDS ", 4)) return decode_dds(bytes, w, h);
  if (bytes.size() >= 4 && !memcmp(bytes.data(), "PBMP", 4)) return decode_pbmp(bytes, w, h, path, keep_alpha);
  if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M')
    if (unsigned char *px = decode_bmp8(bytes, w, h, path)) return px;
  int c;
  // Cosmopolitan's stb allocates with xmalloc, which ends the program when memory runs out: a corrupt header claiming
  // a huge image is refused here, as the PBMP and DDS readers refuse sides over 16384.
  if (!stbi_info_from_memory(bytes.data(), (int)bytes.size(), w, h, &c) || *w <= 0 || *h <= 0 || *w > 16384 || *h > 16384) return nullptr;
  return stbi_load_from_memory(bytes.data(), (int)bytes.size(), w, h, &c, 4);
}

struct ZipEntry { std::string name; uint32_t method, csize, usize, offset; };
// fd stays open: opening the archive per entry cost 0.1 ms, most of a texture read. Cosmopolitan opens with
// FILE_SHARE_DELETE, so the zip can still be replaced or deleted while it is open; pread keeps threads apart.
// A volume inside a zip ("pack.zip|missions/X.ted", a pack's own terrain or volume) is read whole into mem;
// free_map drops them when the map closes.
struct Zip { bool ok = false; int fd = -1; std::vector<ZipEntry> entries; std::map<std::string, int> by_lower; std::vector<uint8_t> mem; };
static std::map<std::string, Zip> zips;
static uint32_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// A Tribes volume (import_t1_map.open_volume, PVOL): "vols" names, then a "voli" index of 17-byte records whose
// offset points at a "VBLK" header. A member is stored (0), run-length (1) or LZH (3) packed, as read_block reads
// them (RenegadesMod's scripts.vol packs all 77 with LZH); any other kind is indexed but not read (PVOL_PACKED).
enum { PVOL_STORED = 1000, PVOL_PACKED = 1001, PVOL_RLE = 1002, PVOL_LZH = 1003 };
static bool pvol_index(FILE *f, long size, Zip &z) {
  uint8_t h[8];
  if (fseek(f, 0, SEEK_SET) || fread(h, 1, 8, f) != 8 || memcmp(h, "PVOL", 4)) return false;
  uint32_t names_at = u32(h + 4);
  uint8_t n[8];
  if ((long)names_at + 8 > size || fseek(f, names_at, SEEK_SET) || fread(n, 1, 8, f) != 8 || memcmp(n, "vols", 4)) return false;
  uint32_t names_size = u32(n + 4);
  if ((long)names_at + 8 + names_size + 8 > size) return false;
  std::string names(names_size, '\0');
  if (fread(names.data(), 1, names_size, f) != names_size) return false;
  long index_at = (long)names_at + 8 + names_size + (names_size & 1);
  std::vector<std::string> list;  // split(b'\0')[:-1]
  for (size_t s = 0, e; (e = names.find('\0', s)) != std::string::npos; s = e + 1) list.push_back(names.substr(s, e - s));
  uint8_t ih[8];
  if (fseek(f, index_at, SEEK_SET) || fread(ih, 1, 8, f) != 8 || memcmp(ih, "voli", 4) || u32(ih + 4) != list.size() * 17) return false;
  if (index_at + 8 + (long)list.size() * 17 > size) return false;
  std::vector<uint8_t> index(list.size() * 17);
  if (fread(index.data(), 1, index.size(), f) != index.size()) return false;
  for (size_t i = 0; i < list.size(); i++) {
    const uint8_t *r = &index[i * 17 + 8];
    uint32_t offset = u32(r), length = u32(r + 4);
    int method = r[8] == 0 ? PVOL_STORED : r[8] == 1 ? PVOL_RLE : r[8] == 3 ? PVOL_LZH : PVOL_PACKED;
    // never trust what the file cannot hold (a packed member's length is its unpacked size)
    if ((long)offset + 8 + (method == PVOL_STORED ? (long)length : 0) > size || list[i].empty()) continue;
    z.by_lower.emplace(lower(list[i]), (int)z.entries.size());
    z.entries.push_back({list[i], (uint32_t)method, length, length, offset});
  }
  // The index holds no packed size: a packed member runs to the next member's VBLK, else the end of the file.
  std::vector<uint32_t> starts;
  for (auto &e : z.entries) starts.push_back(e.offset);
  std::sort(starts.begin(), starts.end());
  for (auto &e : z.entries)
    if (e.method != PVOL_STORED) {
      auto next = std::upper_bound(starts.begin(), starts.end(), e.offset);
      e.csize = (uint32_t)((next == starts.end() ? size : (long)*next) - (long)e.offset - 8);
    }
  return true;
}

static const Zip &zip_index(const std::string &path) {  // central directory only; entries are read on demand
  auto it = zips.find(path);
  if (it != zips.end()) return it->second;
  Zip &z = zips[path];  // std::map: the reference survives the nested read's own insert
  bool nested = path.find('|') != std::string::npos;
  if (nested && !read_any(path, z.mem)) return z;
  FILE *f = nested ? (z.mem.empty() ? nullptr : fmemopen(z.mem.data(), z.mem.size(), "rb")) : fopen(path.c_str(), "rb");
  if (!f) return z;
  fseek(f, 0, SEEK_END);
  long size = ftell(f), tail = std::min(size, 65557L);
  if (pvol_index(f, size, z)) {
    fclose(f);
    z.ok = true;
    if (!nested) z.fd = open(path.c_str(), O_RDONLY);
    return z;
  }
  std::vector<uint8_t> t(tail > 0 ? tail : 0);
  fseek(f, size - tail, SEEK_SET);
  if (tail >= 22 && fread(t.data(), 1, tail, f) == (size_t)tail) {
    for (long i = tail - 22; i >= 0; i--) {
      if (u32(&t[i]) != 0x06054b50) continue;
      uint32_t cd_size = u32(&t[i + 12]), cd_off = u32(&t[i + 16]);
      if ((long)cd_off + (long)cd_size > size) break;  // corrupt: never allocate what the file cannot hold
      std::vector<uint8_t> cd(cd_size);
      fseek(f, cd_off, SEEK_SET);
      if (fread(cd.data(), 1, cd_size, f) != cd_size) break;
      for (size_t p = 0; p + 46 <= cd.size() && u32(&cd[p]) == 0x02014b50;) {
        uint32_t nlen = u16(&cd[p + 28]), total = 46 + nlen + u16(&cd[p + 30]) + u16(&cd[p + 32]);
        if (p + total > cd.size()) break;
        ZipEntry e{std::string((const char *)&cd[p + 46], nlen), u16(&cd[p + 10]), u32(&cd[p + 20]), u32(&cd[p + 24]), u32(&cd[p + 42])};
        bool encrypted = u16(&cd[p + 8]) & 1;
        if (!encrypted && (e.method == 0 || e.method == 8) && !e.name.empty() && e.name.back() != '/') {
          z.by_lower.emplace(lower(e.name), (int)z.entries.size());
          z.entries.push_back(e);
        }
        p += total;
      }
      z.ok = true;
      break;
    }
  }
  fclose(f);
  if (z.ok && !nested) z.fd = open(path.c_str(), O_RDONLY);
  return z;
}
// n bytes at off of an indexed archive: its open fd, its memory (a volume inside a zip), else a fresh open.
static bool zip_read(const Zip &z, const std::string &archive, uint64_t off, void *buf, size_t n) {
  if (z.fd >= 0) return pread(z.fd, buf, n, off) == (ssize_t)n;
  if (archive.find('|') != std::string::npos) {
    if (off > z.mem.size() || n > z.mem.size() - off) return false;
    memcpy(buf, z.mem.data() + off, n);
    return true;
  }
  FILE *f = fopen(archive.c_str(), "rb");
  bool ok = f && fseek(f, (long)off, SEEK_SET) == 0 && fread(buf, 1, n, f) == n;
  if (f) fclose(f);
  return ok;
}

static bool read_zip_at(const std::string &archive, int index, std::vector<uint8_t> &out);
static std::vector<uint8_t> lzh_expand(const std::vector<uint8_t> &data, size_t offset, size_t length, size_t *consumed);
static bool read_zip_entry(const std::string &archive, const std::string &name, std::vector<uint8_t> &out) {
  const Zip &z = zip_index(archive);
  auto it = z.by_lower.find(lower(name));
  return it != z.by_lower.end() && read_zip_at(archive, it->second, out);
}
static bool read_zip_at(const std::string &archive, int index, std::vector<uint8_t> &out) {  // entry `index` of zip_index
  const Zip &z = zip_index(archive);
  if (index < 0 || index >= (int)z.entries.size()) return false;
  const ZipEntry &e = z.entries[index];
  if (e.method >= PVOL_STORED) {  // VBLK: an 8-byte header, then the member (import_t1_map.read_block)
    if (e.method == PVOL_PACKED) return false;
    std::vector<uint8_t> in(8 + (size_t)e.csize);
    if (!zip_read(z, archive, e.offset, in.data(), in.size()) || memcmp(in.data(), "VBLK", 4)) return false;
    if (e.method == PVOL_STORED) { out.assign(in.begin() + 8, in.end()); return true; }
    if (e.method == PVOL_LZH) {
      in.resize(in.size() + 2);  // the bit reader reads up to two bytes ahead: in the file, the next VBLK's
      try { size_t used; out = lzh_expand(in, 8, e.usize, &used); return true; } catch (const std::exception &) { return false; }
    }
    out.clear();  // run-length: a byte with the top bit set repeats the next byte (low 7 bits) times, else copies that many
    for (size_t at = 8; out.size() < e.usize;) {
      if (at >= in.size()) return false;
      size_t count = in[at] & 0x7f;
      if (in[at] & 0x80) {
        if (at + 1 >= in.size()) return false;
        out.insert(out.end(), count, in[at + 1]);
        at += 2;
      } else {
        if (at + 1 + count > in.size()) return false;
        out.insert(out.end(), in.begin() + at + 1, in.begin() + at + 1 + count);
        at += 1 + count;
      }
    }
    return true;
  }
  uint8_t h[30];
  std::vector<uint8_t> in(e.csize);
  if (!zip_read(z, archive, e.offset, h, 30) || u32(h) != 0x04034b50 ||
      !zip_read(z, archive, (uint64_t)e.offset + 30 + u16(h + 26) + u16(h + 28), in.data(), in.size()))
    return false;
  if (e.method == 0) { out = std::move(in); return true; }
  out.resize(e.usize);
  return stbi_zlib_decode_noheader_buffer((char *)out.data(), (int)out.size(), (const char *)in.data(), (int)in.size()) == (int)e.usize;
}

bool read_any(const std::string &path, std::vector<uint8_t> &out) {
  size_t bar = path.find('|');
  return bar == std::string::npos ? read_plain(path, out) : read_zip_entry(path.substr(0, bar), path.substr(bar + 1), out);
}
static bool exists_any(const std::string &path) {
  size_t bar = path.find('|');
  if (bar == std::string::npos) { struct stat st; return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
  const Zip &z = zip_index(path.substr(0, bar));
  return z.by_lower.count(lower(path.substr(bar + 1))) > 0;
}

// ---- JSON (the families and tags files: objects, arrays and strings; other values are skipped) ----
struct J {
  char t = 0;  // 's' string, 'a' array, 'o' object, 'x' other
  std::string s;
  std::vector<J> a;
  std::vector<std::pair<std::string, J>> o;
  const J *get(const std::string &k) const { for (auto &kv : o) if (kv.first == k) return &kv.second; return nullptr; }
};
static void jws(const char *&p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; }
static unsigned jhex(const char *&p) {
  unsigned v = 0;
  for (int i = 0; i < 4; i++, p++) {
    if (!isxdigit((unsigned char)*p)) throw std::runtime_error("bad \\u escape");
    v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (tolower(*p) - 'a' + 10));
  }
  return v;
}
static std::string jstr(const char *&p) {
  std::string o;
  for (p++; *p != '"'; ) {
    if (!*p) throw std::runtime_error("unterminated string");
    if (*p != '\\') { o += *p++; continue; }
    char c = *++p;
    p++;
    if (c == 'n') o += '\n'; else if (c == 't') o += '\t'; else if (c == 'r') o += '\r'; else if (c == 'b') o += '\b'; else if (c == 'f') o += '\f';
    else if (c == 'u') {
      unsigned cp = jhex(p);
      if (cp >= 0xD800 && cp < 0xDC00 && p[0] == '\\' && p[1] == 'u') { p += 2; cp = 0x10000 + ((cp - 0xD800) << 10) + (jhex(p) - 0xDC00); }
      if (cp < 0x80) o += (char)cp;
      else if (cp < 0x800) { o += (char)(0xC0 | cp >> 6); o += (char)(0x80 | (cp & 63)); }
      else if (cp < 0x10000) { o += (char)(0xE0 | cp >> 12); o += (char)(0x80 | (cp >> 6 & 63)); o += (char)(0x80 | (cp & 63)); }
      else { o += (char)(0xF0 | cp >> 18); o += (char)(0x80 | (cp >> 12 & 63)); o += (char)(0x80 | (cp >> 6 & 63)); o += (char)(0x80 | (cp & 63)); }
    } else if (c) o += c;
    else throw std::runtime_error("unterminated string");
  }
  p++;
  return o;
}
static J jval(const char *&p) {
  jws(p);
  J v;
  if (*p == '"') { v.t = 's'; v.s = jstr(p); return v; }
  if (*p == '{' || *p == '[') {
    char close = *p == '{' ? '}' : ']';
    v.t = *p == '{' ? 'o' : 'a';
    p++;
    jws(p);
    if (*p == close) { p++; return v; }
    for (;;) {
      jws(p);
      if (v.t == 'o') {
        if (*p != '"') throw std::runtime_error("expected a key");
        std::string k = jstr(p);
        jws(p);
        if (*p++ != ':') throw std::runtime_error("expected ':'");
        v.o.emplace_back(k, jval(p));
      } else v.a.push_back(jval(p));
      jws(p);
      if (*p == ',') { p++; continue; }
      if (*p++ == close) return v;
      throw std::runtime_error("expected ',' or a closing bracket");
    }
  }
  const char *start = p;
  while (*p && !strchr(",}] \n\r\t", *p)) p++;
  if (p == start) throw std::runtime_error("unexpected end");
  v.t = 'x';
  v.s.assign(start, p);  // kept verbatim, so a rewritten file keeps its numbers, true, false and null
  return v;
}
static J parse_json(const std::string &text) { const char *p = text.c_str(); J v = jval(p); jws(p); if (*p) throw std::runtime_error("trailing data"); return v; }
static J jstring(const std::string &s) { J v; v.t = 's'; v.s = s; return v; }
static J jraw(const std::string &s) { J v; v.t = 'x'; v.s = s; return v; }
// Python json.dump(indent=2): ", " becomes ",\n", ": " between key and value; ascii=true is ensure_ascii.
static void jdump(const J &v, std::string &out, bool ascii, int depth = 0) {
  auto str = [&](const std::string &s) {
    out += '"';
    for (size_t i = 0; i < s.size(); i++) {
      unsigned char c = s[i];
      const char *esc = c == '"' ? "\\\"" : c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : c == '\b' ? "\\b" : c == '\f' ? "\\f" : nullptr;
      char u[16];
      if (esc) out += esc;
      else if (c < 0x20 || (ascii && c == 0x7f)) { snprintf(u, sizeof u, "\\u%04x", c); out += u; }
      else if (c < 0x80 || !ascii) out += (char)c;
      else {  // UTF-8 sequence to \uXXXX, astral code points as a surrogate pair
        int n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
        unsigned cp = c & (0x3f >> n);
        for (int k = 0; k < n && i + 1 < s.size(); k++) cp = cp << 6 | (s[++i] & 63);
        if (cp >= 0x10000) { cp -= 0x10000; snprintf(u, sizeof u, "\\u%04x\\u%04x", 0xd800 + (cp >> 10), 0xdc00 + (cp & 1023)); }
        else snprintf(u, sizeof u, "\\u%04x", cp);
        out += u;
      }
    }
    out += '"';
  };
  std::string pad(2 * (depth + 1), ' '), close(2 * depth, ' ');
  if (v.t == 's') str(v.s);
  else if (v.t == 'x') out += v.s;
  else if (v.t == 'a') {
    if (v.a.empty()) { out += "[]"; return; }
    out += "[\n";
    for (size_t i = 0; i < v.a.size(); i++) { out += pad; jdump(v.a[i], out, ascii, depth + 1); out += i + 1 < v.a.size() ? ",\n" : "\n"; }
    out += close + "]";
  } else {
    if (v.o.empty()) { out += "{}"; return; }
    out += "{\n";
    for (size_t i = 0; i < v.o.size(); i++) {
      out += pad; str(v.o[i].first); out += ": "; jdump(v.o[i].second, out, ascii, depth + 1);
      out += i + 1 < v.o.size() ? ",\n" : "\n";
    }
    out += close + "}";
  }
}
static J *jset(J &obj, const std::string &k, J v) {  // dict assignment: replaces in place, else appends
  for (auto &kv : obj.o) if (kv.first == k) { kv.second = std::move(v); return &kv.second; }
  obj.o.emplace_back(k, std::move(v));
  return &obj.o.back().second;
}
static void jerase(J &obj, const std::string &k) {
  obj.o.erase(std::remove_if(obj.o.begin(), obj.o.end(), [&](const auto &kv) { return kv.first == k; }), obj.o.end());
}

// tools/model_data.py model_sort_key: text runs casefolded, digit runs as numbers; then casefolded name, then name.
static bool natural_less(const std::string &a, const std::string &b) {
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    bool da = isdigit((unsigned char)a[i]), db = isdigit((unsigned char)b[j]);
    if (da && db) {
      size_t ei = i, ej = j;
      while (ei < a.size() && isdigit((unsigned char)a[ei])) ei++;
      while (ej < b.size() && isdigit((unsigned char)b[ej])) ej++;
      size_t si = i, sj = j;
      while (si + 1 < ei && a[si] == '0') si++;
      while (sj + 1 < ej && b[sj] == '0') sj++;
      if (ei - si != ej - sj) return ei - si < ej - sj;
      int c = a.compare(si, ei - si, b, sj, ej - sj);
      if (c) return c < 0;
      i = ei; j = ej;
    } else if (da != db) {
      return da;  // a text run ends where digits start; the shorter text run sorts first
    } else {
      unsigned char ca = (unsigned char)tolower((unsigned char)a[i]), cb = (unsigned char)tolower((unsigned char)b[j]);
      if (ca != cb) return ca < cb;
      i++; j++;
    }
  }
  if ((i < a.size()) != (j < b.size())) return j < b.size();
  std::string la = lower(a), lb = lower(b);
  return la != lb ? la < lb : a < b;
}

// ---- library ----
struct Entry { std::string name, path, family, import_family, label, type; };  // type: a map's $MDESC::Type
struct TexItem {
  std::string name, path, search;
  std::vector<std::string> tags;  // texture-tags.json["t1"][name]
  int w = 0, h = 0, meta = 0;     // meta: 0 not read yet, 1 read, 2 unreadable
  double hue = -1;                // degrees, or -1: neutral (texture_workshop hue None)
};
struct Library {
  std::string dir;
  std::vector<Entry> models;
  std::vector<Entry> maps;                     // loose .mis files; family is the mod folder (the one holding missions/)
  std::vector<std::string> map_folders;        // sorted, distinct
  std::vector<TexItem> textures;
  std::map<std::string, std::string> by_name;  // lowercased texture file name -> first path
  std::map<std::string, std::string> parts;    // lowercased .dig/.dml name -> first path (DIS interiors' pieces)
  std::map<std::string, std::vector<std::string>> sounds;  // lowercased .wav/.ogg name -> its paths, in scan order
  std::vector<std::string> scripts;            // .cs files, in the scan's (sorted) order
  std::vector<std::string> families;           // sorted, distinct
  std::string note;                            // families/tags file problems
  int gen = 0;                                 // bumped when families or tags change, so the lists refilter
} L;
static std::string tag_search(const TexItem &t) {  // skinner.js: `${name} ${tags.join(' ')}`, lowercased
  std::string s = t.name + " ";
  for (size_t i = 0; i < t.tags.size(); i++) s += (i ? " " : "") + t.tags[i];
  return ulower(s);
}
static void apply_family_file(const J &root);  // model-families.json and texture-tags.json onto the library
static void apply_tag_file(const J &root);
static void list_families() {
  L.families.clear();
  for (auto &m : L.models) L.families.push_back(m.family);
  std::sort(L.families.begin(), L.families.end(), natural_less);
  L.families.erase(std::unique(L.families.begin(), L.families.end()), L.families.end());
  L.gen++;
}

static std::string app_dir() {  // as tools/local_data.py: %LOCALAPPDATA%/DTS-Skinner, else ~/DTS-Skinner
  const char *l = getenv("LOCALAPPDATA");
  if (!l || !*l) l = getenv("HOME");
  return l && *l ? std::string(l) + "/DTS-Skinner" : "";
}
static std::string data_dir() {  // the web app's shared data folder (read only here)
  if (const char *d = getenv("SKINNER_DATA_DIR")) return d;
  std::string a = app_dir();
  return a.empty() ? "" : a + "/local-data";
}
static J read_json_file(const std::string &path, std::string &note) {
  std::vector<uint8_t> bytes;
  if (path.empty() || !read_plain(path, bytes)) return J();
  try {
    return parse_json(std::string(bytes.begin(), bytes.end()));
  } catch (const std::exception &e) {
    note += base_of(path) + " not read (" + e.what() + "). ";
    return J();
  }
}

static void busy_start();  // progress screen for long steps (defined with the drawing code)
static void busy(const std::string &what, size_t done, size_t total);
static void busy_end();

// The listing's own entry types: stat opens a handle per file on Windows (WinSxS's 89k files: 271 s with stat,
// 22 s through Cosmopolitan's readdir, which opens each entry for its inode). Only links and junctions (followed, as
// before) and unknown types are stat'ed. kind: 1 file, 2 directory, else unknown.
static void scan_dir(const std::string &dir, int depth, std::vector<std::string> &files) {
  if (depth > 12 || files.size() > 200000) return;
  busy("Scanning " + dir, files.size(), 0);
  std::vector<std::pair<std::string, int>> found;  // collected first: no handle stays open through the recursion
  auto each = [](void *ctx, const char *name, int kind) { ((std::vector<std::pair<std::string, int>> *)ctx)->emplace_back(name, kind); };
  if (plat_list_dir(dir.c_str(), each, &found)) {
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent *e = readdir(d))
      if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) found.emplace_back(e->d_name, e->d_type == DT_REG ? 1 : e->d_type == DT_DIR ? 2 : 0);
    closedir(d);
  }
  for (auto &[n, kind] : found) {
    std::string p = dir + (dir.empty() || dir.back() == '/' || dir.back() == '\\' ? "" : "/") + n;
    bool is_dir = kind == 2, is_file = kind == 1;
    if (!is_dir && !is_file) {
      struct stat st;
      if (stat(p.c_str(), &st)) continue;
      is_dir = S_ISDIR(st.st_mode);
      is_file = S_ISREG(st.st_mode);
    }
    if (is_dir) scan_dir(p, depth + 1, files);
    else if (is_file) files.push_back(p);
  }
}

// import_t1_map: the mission type, $MDESC::Type\s*=\s*"([^"]*)" in its .dsc (cp1252; 0x80-0x9F shown as '?').
static std::string dsc_type(const std::string &path) {
  std::vector<uint8_t> b;
  if (path.empty() || !read_any(path, b)) return "";
  std::string s(b.begin(), b.end()), out;
  for (size_t at = s.find("$MDESC::Type"); at != std::string::npos; at = s.find("$MDESC::Type", at + 1)) {
    size_t i = at + 12;
    while (i < s.size() && isspace((unsigned char)s[i])) i++;
    if (i >= s.size() || s[i++] != '=') continue;
    while (i < s.size() && isspace((unsigned char)s[i])) i++;
    size_t end = i < s.size() && s[i] == '"' ? s.find('"', i + 1) : std::string::npos;
    if (end == std::string::npos) continue;
    for (unsigned char c : s.substr(i + 1, end - i - 1))
      if (c < 0x80) out += (char)c;
      else if (c < 0xa0) out += '?';
      else { out += (char)(0xc0 | c >> 6); out += (char)(0x80 | (c & 0x3f)); }
    return out;
  }
  return "";
}

static void scan_library(const std::string &dir) {
  Library n;
  n.dir = dir;
  std::vector<std::string> files, items;
  busy_start();
  if (!dir.empty()) scan_dir(dir, 0, files);
  std::sort(files.begin(), files.end());
  int packed = 0;
  std::set<std::string> from_volume;  // members of .vol files: their bitmaps join the texture list
  for (size_t i = 0; i < files.size(); i++) {
    const std::string &f = files[i];
    busy("Reading zip and volume directories", i, files.size());
    bool vol = ends_with_ci(f, ".vol");
    if (ends_with_ci(f, ".zip") || vol)
      for (auto &e : zip_index(f).entries) {
        if (e.method == PVOL_PACKED) { packed++; continue; }
        items.push_back(f + "|" + e.name);
        if (vol) from_volume.insert(items.back());
      }
    else items.push_back(f);
  }
  if (packed) n.note += std::to_string(packed) + " volume members of an unknown packing skipped. ";
  // Palettes before anything decodes (texture metadata threads read them): every PL98 set, sorted by name.
  pal_sets.clear();
  for (auto &p : items)
    if (ends_with_ci(p, ".ppl")) {
      std::vector<uint8_t> b;
      std::map<uint32_t, Pal> set;
      if (read_any(p, b) && read_pl98(b, set)) pal_sets.emplace_back(lower(base_of(p)), std::move(set));
    }
  std::stable_sort(pal_sets.begin(), pal_sets.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  std::map<std::string, std::string> shipped, shipped_lower;
  J s = parse_json(skinner_t1_families);
  for (auto &kv : s.o) if (kv.second.t == 's') { shipped[kv.first] = kv.second.s; shipped_lower.emplace(lower(kv.first), kv.second.s); }
  // app.py: receipt interiors are "Custom map buildings", ahead of the shipped families. add_t1_buildings merged six
  // team pairs whose geometry is identical (be_rig + ds_rig = rig): stem -> the model name it is listed under.
  std::map<std::string, std::string> buildings;
  for (const char *c = skinner_t1_buildings; *c;) {
    const char *e = strchr(c, '\n'), *t = (const char *)memchr(c, '\t', e ? e - c : 0);
    if (!e) break;
    if (t) buildings.emplace(std::string(c, t), std::string(t + 1, e));
    c = e + 1;
  }
  // A mission keeps its own copy of each interior it places (NAME.0.dis, NAME.1.dis): add_t1_buildings' interior_stem
  // folds them into NAME, and a NAME.dis elsewhere is the one listed.
  auto dis_stem = [](const std::string &name) {
    size_t dot = name.rfind('.');
    bool digits = dot != std::string::npos && dot + 1 < name.size() && name.find_first_not_of("0123456789", dot + 1) == std::string::npos;
    return digits ? name.substr(0, dot) : name;
  };
  std::set<std::string> plain_dis, instances;
  std::map<std::string, std::string> pair_source;  // merged model -> the stem listed for it: the first by name (the BE
  for (auto &p : items)                            // one, as the receipt's models[name].source) the library has
    if (ends_with_ci(p, ".dis")) {
      std::string st = lower(dis_stem(stem_of(p)));
      if (st == lower(stem_of(p))) plain_dis.insert(st);
      auto b = buildings.find(st);
      if (b != buildings.end() && b->second != b->first) {
        auto [it, fresh] = pair_source.emplace(b->second, st);
        if (!fresh && st < it->second) it->second = st;
      }
    }
  std::map<std::string, int> seen;
  for (auto &p : items) {
    std::string b = base_of(p);
    if (ends_with_ci(b, ".dig") || ends_with_ci(b, ".dml")) n.parts.emplace(lower(b), p);  // what a DIS names
    if (ends_with_ci(b, ".wav") || ends_with_ci(b, ".ogg")) n.sounds[lower(b)].push_back(p);  // a weapon's sounds
    if (ends_with_ci(b, ".cs")) n.scripts.push_back(p);                                     // and its wiring
    if (is_model(b)) {
      std::string name = stem_of(p);
      bool dis = ends_with_ci(b, ".dis");
      if (dis && dis_stem(name) != name) {
        name = dis_stem(name);
        if (plain_dis.count(lower(name)) || !instances.insert(lower(name)).second) continue;
      }
      auto bm = dis ? buildings.find(lower(name)) : buildings.end();
      if (bm != buildings.end() && bm->second != bm->first) {  // half of a merged pair: one entry, the neutral name
        if (pair_source[bm->second] != bm->first) continue;
        name = bm->second;
      }
      auto a = shipped.find(name);
      auto l = a == shipped.end() ? shipped_lower.find(lower(name)) : shipped_lower.end();
      std::string import_family = bm != buildings.end() ? "Custom map buildings"
                                  : a != shipped.end() ? a->second : l != shipped_lower.end() ? l->second : "Complete T1 catalog";
      n.models.push_back({name, p, import_family, import_family, name});
      seen[lower(name)]++;
    } else if (ends_with_ci(b, ".mis")) {
      // The folder that holds missions/ names the mod (base, HaVoC); the same mission ships in several. A mission
      // inside a zip (a downloaded pack) is named by its zip.
      std::string dir = prefix_of(p).substr(0, prefix_of(p).size() - 1), folder = base_of(dir);
      if (lower(folder) == "missions") folder = base_of(prefix_of(dir).substr(0, std::max<size_t>(prefix_of(dir).size(), 1) - 1));
      if (p.find('|') != std::string::npos) folder = base_of(p.substr(0, p.find('|')));
      n.maps.push_back({stem_of(p), p, folder, folder});  // labelled below, once the types and folders are known
    } else if (is_texture(b) || (ends_with_ci(b, ".bmp") && from_volume.count(p))) {  // the web lists png/dds/jpg only
      TexItem t;
      t.name = b; t.path = p;
      n.textures.push_back(t);
      n.by_name.emplace(lower(b), p);
    }
  }
  for (auto &m : n.models)  // same name in two places: say where
    if (seen[lower(m.name)] > 1) m.label = m.name + " (" + base_of(prefix_of(m.path).substr(0, prefix_of(m.path).size() - 1)) + ")";
  std::stable_sort(n.models.begin(), n.models.end(), [](const Entry &a, const Entry &b) { return natural_less(a.label, b.label); });
  std::stable_sort(n.textures.begin(), n.textures.end(), [](const TexItem &a, const TexItem &b) { return natural_less(a.name, b.name); });
  std::map<std::string, std::string> dscs;  // each .dsc (loose or in a zip) by its lowercased path less the extension
  for (auto &p : items)
    if (ends_with_ci(p, ".dsc")) dscs.emplace(lower(p.substr(0, p.size() - 4)), p);
  for (auto &m : n.maps) n.map_folders.push_back(m.family);
  std::sort(n.map_folders.begin(), n.map_folders.end(), natural_less);
  n.map_folders.erase(std::unique(n.map_folders.begin(), n.map_folders.end()), n.map_folders.end());
  for (auto &m : n.maps) {  // the web Maps page lists "name · type"; with several folders the folder follows, as the same name ships in several
    auto d = dscs.find(lower(m.path.substr(0, m.path.size() - 4)));
    m.type = dsc_type(d == dscs.end() ? "" : d->second);
    m.label = m.name + (m.type.empty() ? "" : " \xc2\xb7 " + m.type) + (n.map_folders.size() > 1 ? " \xc2\xb7 " + m.family : "");
  }
  std::stable_sort(n.maps.begin(), n.maps.end(), [](const Entry &a, const Entry &b) { return natural_less(a.label, b.label); });
  std::string dd = data_dir();
  J fam = read_json_file(dd.empty() ? "" : dd + "/model-families.json", n.note), tags = read_json_file(dd.empty() ? "" : dd + "/texture-tags.json", n.note);
  int gen = L.gen;
  L = std::move(n);
  L.gen = gen;
  apply_family_file(fam);
  apply_tag_file(tags);
  busy_end();
}

// texture_workshop._image_metadata: size, and the alpha-weighted circular mean hue of a 64 px NEAREST thumbnail
// (Pillow Image.thumbnail: aspect-preserving size, then ImagingScaleAffine's pixel-centre sampling).
static void texture_meta(TexItem &t) {
  if (t.meta) return;
  std::vector<uint8_t> bytes;
  int w, h;
  unsigned char *px = read_any(t.path, bytes) ? decode_image(bytes, &w, &h, t.path) : nullptr;
  if (!px) { t.meta = 2; return; }
  int tw = w, th = h;
  if (!(64 >= w && 64 >= h)) {
    double aspect = (double)w / h;
    auto round_aspect = [](double number, const std::function<double(int)> &key) {
      int a = (int)floor(number), b = (int)ceil(number);
      return std::max(key(b) < key(a) ? b : a, 1);
    };
    tw = 64; th = 64;
    if (64.0 / 64 >= aspect) tw = round_aspect(64 * aspect, [&](int n) { return fabs(aspect - n / 64.0); });
    else th = round_aspect(64 / aspect, [&](int n) { return n == 0 ? 0.0 : fabs(aspect - 64.0 / n); });
  }
  std::vector<int> xs(tw), ys(th);
  double sx = (double)w / tw, sy = (double)h / th, xo = sx * .5, yo = sy * .5;
  for (int i = 0; i < tw; i++, xo += sx) xs[i] = xo < 0 ? -1 : (int)xo;  // accumulated like Pillow, then truncated
  for (int i = 0; i < th; i++, yo += sy) ys[i] = yo < 0 ? -1 : (int)yo;
  double x = 0, y = 0, weight = 0;
  for (int j = 0; j < th; j++)
    for (int i = 0; i < tw; i++) {
      const unsigned char *p = &px[((size_t)ys[j] * w + xs[i]) * 4];
      int mx = std::max({p[0], p[1], p[2]}), mn = std::min({p[0], p[1], p[2]});
      double amount = (mx - mn) / 255.0 * (p[3] / 255.0);
      double r = p[0] / 255.0, g = p[1] / 255.0, b = p[2] / 255.0, maxc = mx / 255.0, minc = mn / 255.0, hue = 0;
      if (mx != mn) {  // colorsys.rgb_to_hsv
        double range = maxc - minc, rc = (maxc - r) / range, gc = (maxc - g) / range, bc = (maxc - b) / range;
        hue = r == maxc ? bc - gc : g == maxc ? 2.0 + rc - bc : 4.0 + gc - rc;
        hue = fmod(hue / 6.0, 1.0);
        if (hue < 0) hue += 1.0;
      }
      hue *= 2 * M_PI;
      x += cos(hue) * amount;
      y += sin(hue) * amount;
      weight += amount;
    }
  stbi_image_free(px);
  t.w = w; t.h = h; t.meta = 1;
  t.hue = -1;
  if (weight && hypot(x, y) / weight > .05) {
    t.hue = fmod(atan2(y, x) * (180.0 / M_PI), 360.0);  // math.degrees, then Python's float %
    if (t.hue < 0) t.hue += 360;
  }
}

// ---- settings: key=value lines beside the shared data folder, never inside it ----
struct Settings { std::string path; std::map<std::string, std::string> kv; } CFG;
static void load_settings(const std::string &path) {
  CFG.path = path;
  std::vector<uint8_t> b;
  if (path.empty() || !read_plain(path, b)) return;
  std::string text(b.begin(), b.end()), line;
  for (size_t i = 0; i <= text.size(); i++) {
    if (i < text.size() && text[i] != '\n') { if (text[i] != '\r') line += text[i]; continue; }
    size_t eq = line.find('=');
    if (eq != std::string::npos) CFG.kv[line.substr(0, eq)] = line.substr(eq + 1);
    line.clear();
  }
}
static void save_settings() {
  if (CFG.path.empty()) return;
  std::string text = "# DTS Skinner native settings\n";
  for (auto &kv : CFG.kv) text += kv.first + "=" + kv.second + "\n";
  std::string dir = prefix_of(CFG.path);
  if (!dir.empty()) mkdir(dir.substr(0, dir.size() - 1).c_str(), 0755);
  write_file(CFG.path, std::vector<uint8_t>(text.begin(), text.end()));
}
static std::string setting(const char *k, const char *fallback) { auto it = CFG.kv.find(k); return it == CFG.kv.end() ? fallback : it->second; }

// ---- document: one DTS and its slots' current textures ----
struct Doc {
  std::string path, texdir;
  dts::Shape shape;
  dts::Model pose;                              // the viewer's static preview pose (export_model.py)
  std::vector<std::string> base, names, files;  // original slot names, current names, current texture files
  std::vector<TexXform> xf;                     // each slot's texture copy transform (skinner.js override transform)
  bool interior = false;                        // a DIS (export_interior.py): static, no shape
};

// Beside the model, else in the library. A classic install has NAME.bmp where the slot says NAME.png (import_mission
// tries .png, then .bmp); same-named bitmaps in other volumes differ, so beside the model comes first for both.
static std::string slot_file(const Doc &d, const std::string &name) {
  if (name.empty() || name[0] == '[') return "";
  std::string dir = d.texdir.empty() ? prefix_of(d.path) : d.texdir + "/", here = dir + name, bmp = stem_of(name) + ".bmp";
  if (exists_any(here)) return here;
  if (exists_any(dir + bmp)) return dir + bmp;
  auto it = L.by_name.find(lower(name));
  if (it == L.by_name.end()) it = L.by_name.find(lower(bmp));
  return it != L.by_name.end() ? it->second : here;
}

static void load_doc(Doc &d, const std::string &path, const std::string &texdir) {
  std::vector<uint8_t> bytes;
  if (!read_any(path, bytes)) throw std::runtime_error("cannot read " + path);
  Doc n;
  n.path = path;
  n.texdir = texdir;
  if ((n.interior = ends_with_ci(path, ".dis"))) {
    // export_interior reads the DML and DIG beside the DIS; a library may keep them elsewhere, so then by name.
    auto read_named = [&](const std::string &name, std::vector<uint8_t> &out) {
      if (read_any(prefix_of(path) + name, out)) return true;
      auto it = L.parts.find(lower(base_of(name)));
      return it != L.parts.end() && read_any(it->second, out);
    };
    auto texture_size = [&](const std::string &png, int *w, int *h) {
      std::vector<uint8_t> b;
      std::string f = slot_file(n, png);
      unsigned char *px = !f.empty() && read_any(f, b) ? decode_image(b, w, h, f) : nullptr;
      bool ok = px != nullptr;
      free(px);
      return ok;
    };
    n.pose = dts::interior(bytes, read_named, texture_size);
  } else {
    n.shape = dts::parse(bytes);
    n.pose = dts::preview(n.shape);
  }
  if (n.pose.vertices.empty()) throw std::runtime_error("no visible geometry in this model");
  n.base = n.names = n.pose.material_textures;
  for (auto &name : n.names) n.files.push_back(slot_file(n, name));
  n.xf.assign(n.names.size(), TexXform());
  d = std::move(n);
}

// Skinner's material override: the slot takes the image's file name, read from where the user picked it.
static void set_slot(Doc &d, int slot, const std::string &file, TexXform xf = TexXform()) {
  d.names[slot] = base_of(file); d.files[slot] = file; d.xf[slot] = xf;
}
static void reset_slot(Doc &d, int slot) { d.names[slot] = d.base[slot]; d.files[slot] = slot_file(d, d.base[slot]); d.xf[slot] = TexXform(); }
static std::string xf_label(const TexXform &t) {
  return (t.rotation ? " r" + std::to_string(t.rotation) : "") + (t.flip_x ? " H" : "") + (t.flip_y ? " V" : "");
}

// GLB with the current slot textures and the DTS sequences baked as clips (app.py export_glb for t1).
static std::vector<uint8_t> export_glb(const Doc &d, std::string &note, int *clips) {
  dts::Model m = d.pose;
  m.material_textures = d.names;
  if (d.interior) {  // animate_t1.load_animated_model: a DIS is static
    if (clips) *clips = 0;
    return model_to_glb(m, d.files, "{\"animation_status\":\"Static DIS interior; no DTS model sequences\",\"exporter\":\"DTS Skinner native\"}", d.xf, false);
  }
  std::string status = "Source DTS sequences baked";
  try {
    m = dts::animated(d.shape, m);
    if (d.shape.sequences.empty()) status = "Source DTS has no sequences";
    else if (!m.unsupported.empty()) status = "Partial: malformed source sequences excluded";
  } catch (const std::exception &e) {
    status = std::string("Animation not exported: ") + e.what();
    note = status;
  }
  std::string meta = "{\"game\":\"t1\",\"animation_source\":" + json_string(base_of(d.path)) + ",\"animation_status\":" + json_string(status) +
                     ",\"source_sequence_count\":" + std::to_string(d.shape.sequences.size()) + ",\"sample_rate\":30,\"source_version\":" +
                     std::to_string(d.shape.version) + ",\"unsupported_sequences\":[";
  for (size_t i = 0; i < m.unsupported.size(); i++) meta += (i ? "," : "") + json_string(m.unsupported[i]);
  meta += "],\"exporter\":\"DTS Skinner native\"}";
  if (clips) *clips = (int)m.clips.size();
  return model_to_glb(m, d.files, meta, d.xf);
}

// ---- OBJ + MTL + textures in a ZIP (tools/obj_exporter.py json_to_obj_zip, for t1) ----
static uint32_t crc32_of(const std::vector<uint8_t> &d) {
  static uint32_t table[256];
  if (!table[1])
    for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >> 1) : c >> 1; table[i] = c; }
  uint32_t c = 0xFFFFFFFF;
  for (uint8_t b : d) c = table[(c ^ b) & 255] ^ (c >> 8);
  return c ^ 0xFFFFFFFF;
}
static std::vector<uint8_t> raw_deflate(const std::vector<uint8_t> &in) {  // zipfile's ZIP_DEFLATED: zlib level 6, no header
  z_stream z{};
  std::vector<uint8_t> out(compressBound((uLong)in.size()) + 64);
  if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) throw std::runtime_error("deflate init");
  z.next_in = (Bytef *)in.data();
  z.avail_in = (uInt)in.size();
  z.next_out = out.data();
  z.avail_out = (uInt)out.size();
  int r = deflate(&z, Z_FINISH);
  out.resize(z.total_out);
  deflateEnd(&z);
  if (r != Z_STREAM_END) throw std::runtime_error("deflate");
  return out;
}
// tools/obj_exporter.py json_to_obj_zip: zipfile.ZipFile(..., ZIP_DEFLATED), every entry deflated.
static std::vector<uint8_t> zip_deflated(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &files) {
  std::vector<uint8_t> out, cd;
  auto put16 = [](std::vector<uint8_t> &v, uint32_t x) { v.push_back(x & 255); v.push_back(x >> 8 & 255); };
  auto put32 = [&](std::vector<uint8_t> &v, uint32_t x) { put16(v, x & 0xffff); put16(v, x >> 16); };
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  uint32_t dtime = lt.tm_hour << 11 | lt.tm_min << 5 | lt.tm_sec / 2, ddate = (lt.tm_year - 80) << 9 | (lt.tm_mon + 1) << 5 | lt.tm_mday;
  for (auto &[name, data] : files) {
    uint32_t crc = crc32_of(data), off = (uint32_t)out.size(), utf8 = 0;
    for (char c : name) if ((unsigned char)c >= 0x80) utf8 = 0x800;
    std::vector<uint8_t> packed = raw_deflate(data);
    for (int central = 0; central < 2; central++) {
      std::vector<uint8_t> &v = central ? cd : out;
      put32(v, central ? 0x02014b50 : 0x04034b50);
      if (central) put16(v, 20);
      put16(v, 20); put16(v, utf8); put16(v, 8); put16(v, dtime); put16(v, ddate);  // method 8: deflate
      put32(v, crc); put32(v, (uint32_t)packed.size()); put32(v, (uint32_t)data.size()); put16(v, (uint32_t)name.size()); put16(v, 0);
      if (central) { put16(v, 0); put16(v, 0); put16(v, 0); put32(v, 0); put32(v, off); }
      v.insert(v.end(), name.begin(), name.end());
    }
    out.insert(out.end(), packed.begin(), packed.end());
  }
  uint32_t cd_off = (uint32_t)out.size();
  out.insert(out.end(), cd.begin(), cd.end());
  put32(out, 0x06054b50); put16(out, 0); put16(out, 0); put16(out, (uint32_t)files.size()); put16(out, (uint32_t)files.size());
  put32(out, (uint32_t)cd.size()); put32(out, cd_off); put16(out, 0);
  return out;
}
static std::vector<uint8_t> text_file(const std::string &s) {  // Python text mode on Windows: \n is written as \r\n
  std::vector<uint8_t> v;
  for (char c : s) { if (c == '\n') v.push_back('\r'); v.push_back((uint8_t)c); }
  return v;
}
static const char *OBJ_README = R"(DTS Skinner - OBJ Export
========================================

Model: %s
Export Date: Auto-generated
Scale Factor: 1.0 (pre-applied)

Contents:
---------
- %s.obj   (3D geometry)
- %s.mtl   (material definitions)
- *.png             (textures)

Import Instructions:
--------------------
1. Extract all files to your project folder
2. Import the .obj file into your 3D application
3. Materials should auto-link via the .mtl file
4. If textures don't appear, manually assign them to materials

Coordinate System:
------------------
- Right-handed, Y-up coordinate system
- Standard OBJ format
- UV coordinates: Bottom-left origin

Troubleshooting:
----------------
- Model too large/small: Adjust scale in your 3D application
- Textures not loading: Check texture files are in same folder as .obj
- Materials appear grey: Manually assign textures to material slots
- Wrong orientation: May need rotation adjustment depending on target application

Notes:
------
- Original format: Tribes 1 DTS/DIS
- Processed by DTS Skinner
- GitHub: https://github.com/shadoh420/DTS_Skinner

For issues or questions, please open an issue on GitHub.
)";
static unsigned char *load_image(const std::string &path, int *w, int *h, bool keep_alpha = true);
static std::vector<uint8_t> export_obj_zip(const Doc &d, const std::string &model, int *texture_count = nullptr) {
  const dts::Model &m = d.pose;
  const auto &p = m.vertices;
  const auto &ix = m.indices;
  size_t n = d.names.size();
  auto f6 = [](double v) { char s[48]; snprintf(s, sizeof s, "%.6f", v); return std::string(s); };
  auto is_jpg = [](const std::string &f) {  // obj_exporter's copies (.dds, .jpg), and a classic install's bitmaps
    return ends_with_ci(f, ".jpg") || ends_with_ci(f, ".jpeg") || ends_with_ci(f, ".dds") || ends_with_ci(f, ".bmp");
  };
  // Transformed copies (and JPGs) are written as PNGs under texture_workshop.transformed_name, never over another file's name.
  std::vector<std::string> names = d.names;
  std::map<std::string, int> reserved;
  for (auto &s : names) reserved[lower(s)] = 1;
  std::map<std::pair<std::string, std::string>, std::string> copies;
  for (size_t s = 0; s < n; s++) {
    if (!(!d.xf[s].identity() || is_jpg(d.files[s])) || d.names[s].rfind("[", 0) == 0) continue;
    auto key = std::make_pair(d.files[s], xform_json(d.xf[s]));
    if (!copies.count(key)) {
      const TexXform &t = d.xf[s];
      std::string suffix = (t.rotation ? "_r" + std::to_string(t.rotation) : "") + (t.flip_x ? "_flipx" : "") + (t.flip_y ? "_flipy" : "");
      std::string c = stem_of(names[s]) + (suffix.empty() ? "_copy" : suffix) + ".png";
      while (reserved.count(lower(c))) c = "_" + c;
      reserved[lower(c)] = 1;
      copies[key] = c;
    }
    names[s] = copies[key];
  }
  // compute_smooth_normals: (v1 - v0) x (v2 - v0) summed per vertex; written negated with the winding reversed (t1 is cw).
  std::vector<double> acc(p.size(), 0.0);
  for (size_t i = 0; i + 2 < ix.size(); i += 3) {
    const double *a = &p[ix[i] * 3], *b = &p[ix[i + 1] * 3], *c = &p[ix[i + 2] * 3];
    double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    double f[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    for (int v = 0; v < 3; v++)
      for (int k = 0; k < 3; k++) acc[ix[i + v] * 3 + k] += f[k];
  }
  std::string o = "# Exported from DTS Skinner\n# Model: " + model + "\n# Right-handed, Y-up coordinate system\n# Scale factor: 1.0 applied\nmtllib " + model + ".mtl\n\n";
  o += "# Vertices: " + std::to_string(p.size() / 3) + "\n";
  for (size_t i = 0; i + 2 < p.size(); i += 3) o += "v " + f6(p[i]) + " " + f6(p[i + 1]) + " " + f6(p[i + 2]) + "\n";
  o += "\n# Texture coordinates: " + std::to_string(m.uvs.size() / 2) + "\n";
  for (size_t i = 0; i + 1 < m.uvs.size(); i += 2) o += "vt " + f6(m.uvs[i]) + " " + f6(1.0 - (double)m.uvs[i + 1]) + "\n";
  o += "\n# Normals: " + std::to_string(p.size() / 3) + "\n";
  for (size_t i = 0; i < acc.size(); i += 3) {
    double l = sqrt(acc[i] * acc[i] + acc[i + 1] * acc[i + 1] + acc[i + 2] * acc[i + 2]);
    double nx = l < 1e-6 ? 0 : acc[i] / l, ny = l < 1e-6 ? 1 : acc[i + 1] / l, nz = l < 1e-6 ? 0 : acc[i + 2] / l;
    o += "vn " + f6(-1 * nx) + " " + f6(-1 * ny) + " " + f6(-1 * nz) + "\n";
  }
  o += "\n# Faces\n";
  auto faces = [&](size_t start, size_t count) {
    for (size_t i = start; i < start + count; i += 3) {
      if (i + 2 >= ix.size()) break;
      std::string a = std::to_string(ix[i] + 1), b = std::to_string(ix[i + 1] + 1), c = std::to_string(ix[i + 2] + 1);
      o += "f " + a + "/" + a + "/" + a + " " + c + "/" + c + "/" + c + " " + b + "/" + b + "/" + b + "\n";
    }
  };
  if (!m.groups.empty())
    for (auto &g : m.groups) {
      int mat = g.material < 0 || g.material >= (int)n ? 0 : g.material;
      o += "usemtl material_" + std::to_string(mat) + "\n";
      faces(g.start, g.count);
      o += "\n";
    }
  else { o += "usemtl material_0\n"; faces(0, ix.size()); }
  if (!o.empty() && o.back() == '\n') o.pop_back();  // '\n'.join(lines): no newline after the last line
  std::string mtl = "# Material library for " + model + "\n# Generated by DTS Skinner\n\n";
  for (size_t s = 0; s < n; s++) {
    mtl += "newmtl material_" + std::to_string(s) + "\nKa 1.000 1.000 1.000\nKd 1.000 1.000 1.000\nKs 0.000 0.000 0.000\nNs 0.000\nd 1.0\nillum 1\n";
    if (!names[s].empty() && names[s].rfind("[Slot", 0) != 0) {
      mtl += "map_Kd " + names[s] + "\n";
      if (s < m.material_flags.size() && !m.material_flags.empty() && (m.material_flags[s] & 4)) mtl += "map_d " + names[s] + "\n";
    }
    mtl += "\n";
  }
  mtl.pop_back();
  std::string readme = OBJ_README;
  for (size_t at = 0; (at = readme.find("%s", at)) != std::string::npos; at += model.size()) readme.replace(at, 2, model);
  std::vector<std::string> missing;
  for (size_t s = 0; s < n; s++)
    if (names[s].rfind("[", 0) != 0 && (d.files[s].empty() || !exists_any(d.files[s])) && std::find(missing.begin(), missing.end(), names[s]) == missing.end())
      missing.push_back(names[s]);
  if (!missing.empty()) {
    readme += "\nMissing textures (not included):\n";
    for (size_t i = 0; i < missing.size(); i++) readme += (i ? "\n" : "") + missing[i];
    readme += "\n";
  }
  std::vector<std::pair<std::string, std::vector<uint8_t>>> files = {
      {model + ".obj", text_file(o)}, {model + ".mtl", text_file(mtl)}, {"README.txt", text_file(readme)}};
  if (!copies.empty()) {  // metadata.json: json.dumps(indent=2), written as bytes
    J meta;
    meta.t = 'o';
    J a[5];
    for (auto &x : a) x.t = 'a';
    for (size_t s = 0; s < n; s++) {
      a[0].a.push_back(jstring(d.names[s]));
      a[1].a.push_back(jstring("t1"));
      a[2].a.push_back(jstring(names[s]));
      J t;
      t.t = 'o';
      jset(t, "rotation", jraw(std::to_string(d.xf[s].rotation)));
      jset(t, "flip_x", jraw(d.xf[s].flip_x ? "true" : "false"));
      jset(t, "flip_y", jraw(d.xf[s].flip_y ? "true" : "false"));
      a[3].a.push_back(t);
    }
    for (auto f : m.material_flags) a[4].a.push_back(jraw(std::to_string(f)));
    const char *keys[5] = {"material_textures", "material_texture_games", "material_texture_paths", "material_texture_transforms", "material_flags"};
    for (int k = 0; k < 5; k++) jset(meta, keys[k], a[k]);
    std::string text;
    jdump(meta, text, true);
    files.push_back({"metadata.json", std::vector<uint8_t>(text.begin(), text.end())});
  }
  // Each exported name once, in first-seen order, from the last slot that uses it (dict(zip(...)) in the server).
  std::vector<std::string> order;
  std::map<std::string, size_t> last;
  for (size_t s = 0; s < n; s++) { if (!last.count(names[s])) order.push_back(names[s]); last[names[s]] = s; }
  int copied = 0;
  for (auto &name : order) {
    size_t s = last[name];
    if (name.empty() || name[0] == '[' || d.files[s].empty() || !exists_any(d.files[s])) continue;
    std::vector<uint8_t> bytes;
    if (!d.xf[s].identity() || is_jpg(d.files[s])) {
      int w, h, tw, th;
      unsigned char *px = load_image(d.files[s], &w, &h, !d.interior);
      if (!px) continue;
      std::vector<unsigned char> turned = transform_rgba(px, w, h, d.xf[s], &tw, &th);
      stbi_image_free(px);
      stbi_write_png_to_func([](void *ctx, void *data, int size) { auto *v = (std::vector<uint8_t> *)ctx; v->insert(v->end(), (uint8_t *)data, (uint8_t *)data + size); },
                             &bytes, tw, th, 4, turned.data(), tw * 4);
    } else if (!read_any(d.files[s], bytes)) continue;
    files.push_back({name, bytes});
    copied++;
  }
  if (texture_count) *texture_count = copied;
  return zip_deflated(files);
}

// ---- view state ----
struct Tex { unsigned id = 0; bool alpha = false, missing = false; };
struct Thumb { unsigned id = 0; int w = 0, h = 0, state = 0; };  // state: 1 queued, 2 ready, 3 unreadable
// The VGA font at 1x: 8 px cells, glyphs 13 px tall; LINE is the pitch of stacked (wrapped) text lines.
static const int LP = 300, RP = 340, GLYPH = 8, GLYPH_H = 13, ROW = 20, LINE = 16;
struct Rect { int x = 0, y = 0, w = 0, h = 0; int cx() const { return x + w / 2; } int cy() const { return y + h / 2; } };

// skinner.js view settings that undo records (its historyFields), and the model group's rotation and position.
struct Opts {
  bool wire = false, light = false, turn = false, fly = false;  // fly: navigationStyle "fly" (else walk)
  unsigned bg = 0x182229;
  int fov = 45, preset = 0;              // preset: index into PRESETS
  double step = 1, speed = 5;            // Move step; walkSpeed (model units / second)
  double rot[3] = {0, 0, 0};             // group.rotation, three.js Euler XYZ
  double pos[3] = {0, 0, 0};             // group.position
  bool operator==(const Opts &) const = default;
};
// skinner.js texture filters: the search, size bounds, tolerances and the size/hue references (sizeReference, hueReference).
struct TexRef { bool on = false; std::string name; int w = 0, h = 0; double hue = -1; bool operator==(const TexRef &) const = default; };
struct Filters {
  std::string query, wmin, wmax, hmin, hmax, stol = "16", htol = "20";
  TexRef size, hue;
  bool operator==(const Filters &) const = default;
};
static const char *PRESETS[7] = {"Perspective", "Front", "Back", "Left", "Right", "Top", "Bottom"};
static const double PRESET_DIRS[7][3] = {{0, .25, 1}, {0, 0, 1}, {0, 0, -1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, .0001}, {0, -1, .0001}};
// Text boxes. Below F_FOV the text is live (searches, filter fields, tags, family name); from F_FOV on a box edits a
// copy in V.edit that Enter or leaving the box commits. F_POSX + 0..2 are the position fields.
enum { F_MODEL = 1, F_TEX, F_WMIN, F_WMAX, F_HMIN, F_HMAX, F_STOL, F_HTOL, F_TAGS, F_FAMILY, F_NOTE, F_FOV, F_BG, F_STEP, F_SPEED, F_MAPFOV, F_POSX };

struct View {
  Doc doc;
  bool loaded = false;
  std::vector<Tex> tex;
  std::vector<float> verts, uvs, norms;
  double radius = 1, centre[3] = {0, 0, 0};  // the pose's bounding-sphere centre, taken off every vertex drawn
  // Animation playback: one sequence baked alone (its own vertex order, uvs and triangles), drawn in the pose's place.
  struct Anim {
    int seq = -1;  // in doc.shape.sequences; -1: the still pose
    dts::Model m;
    double t = 0, speed = 1;
    bool playing = false, list_open = false, scrub = false, vol_drag = false;
    bool chain = false;  // picked activation or fire on a weapon: the next state's sequence follows, as in the game
    int list_scroll = 0;
  } anim;
  Rect r_anim, r_anim_drop, r_scrub, r_vol;  // the strip over the view, its open list, its sliders
  Opts o;
  std::map<std::string, TexXform> drafts;  // texture copy transforms by texture path (skinner.js drafts)
  Filters f;
  std::string tags_edit, tags_for;         // the tag box's text, and the texture it was filled from
  std::string family_name;                 // the Family name box
  // the Notes box (static/notes.js): its text, the text last saved, whose note it is, and the line under it
  std::string note, note_saved, note_page, note_subject, note_status;
  bool note_loaded = false, notes_open = false, note_was_focused = false;
  Rect r_notes, r_note_panel;
  bool walking = false, full = false;      // walk/fly navigation; fullscreen 3D view
  std::map<int, bool> keys;                // keys held (virtual key codes), from key-down/up messages
  int tab = 0;                             // right panel: 0 textures, 1 find, 2 view and model, 3 info
  bool preset_open = false;
  std::string edit;                        // the focused number/colour box's text while typing
  std::map<int, Rect> boxes;               // text boxes drawn last frame, for focus at mouse-down
  std::string png_request;                 // Save view PNG: written right after the next 3D draw
  Rect r_tab[4], r_light, r_wire, r_rotx, r_walk, r_full, r_similar_size, r_similar_hue, r_save_tags, r_move_sel, r_obj;
  Rect r_fov, r_pick;                      // the FOV slider, when drawn this frame; the colour button
  Rect r_drop;                             // an open drop-down list, over other widgets: they take no mousedown there
  Rect r_preset;                           // the camera view button, which opens and closes its list
  bool fov_drag = false;
  int fov_before = 45;                     // the FOV when the drag began: the drag is one undo step
  double target[3] = {0, 0, 0}, theta = 0, phi = 1, dist = 1, near_ = .01, far_ = 1000;
  int slot = 0, drag = -1, last_x = 0, last_y = 0, click_x = -1, click_y = -1, mouse_x = 0, mouse_y = 0;
  float wheel = 0;
  int focus = 0;  // text box with keyboard focus (an F_ id), 0 none
  std::string model_query, family, tex_sel, hover_tex;
  bool family_open = false;
  const char *tip = nullptr, *tip_last = nullptr;  // the hovered button's tooltip, drawn last after half a second
  double tip_since = 0;
  std::set<std::string> cut_labels;     // fixed labels that did not fit (the self-test fails on any)
  std::map<std::string, std::array<int, 4>> buttons;  // each button label's last rectangle, for self-test clicks
  std::string chosen;  // library entry last picked from the list or by Previous/Next
  bool maps = false;   // the library list shows maps (search, folder filter, Prev/Next act on them), not models
  std::string other_query, other_family;  // the other list's search and filter, kept while this one shows
  int model_scroll = 0, model_rows = 1, slot_scroll = 0, tex_scroll = 0, thumb = 120;
  std::vector<int> shown_models, shown_tex;
  std::string shown_key;
  std::map<std::string, Thumb> thumbs;
  std::deque<std::string> thumb_queue;
  Rect view, r_msearch, r_mrow0, r_tsearch, r_thumb0, r_apply, r_models, r_maps;
  std::string status = "Choose library: pick your Tribes folder. Or open a .dts.";
  unsigned font = 0;
} V;
static std::vector<Entry> &listed() { return V.maps ? L.maps : L.models; }  // what the library list shows
static void show_maps(bool maps) {  // Models / Maps: each list keeps its own search and filter
  if (maps == V.maps) return;
  V.maps = maps;
  std::swap(V.model_query, V.other_query);
  std::swap(V.family, V.other_family);
  V.family_open = false;
  V.chosen.clear();
  V.shown_key.clear();
}

static unsigned upload(const unsigned char *rgba, int w, int h, unsigned into = 0) {  // into: replace that texture's pixels
  unsigned id = into;
  if (!id) glGenTextures(1, &id);
  glBindTexture(GL_TEXTURE_2D, id);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  return id;
}
// Map textures as the map page's loader makes them: linear, mipmapped (box-filtered levels; GL 1.1 has no
// generator), anisotropy 8 where the driver offers it.
static unsigned upload_mip(const unsigned char *rgba, int w, int h, unsigned into = 0) {
  unsigned id = upload(rgba, w, h, into);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, 0x2703);  // GL_LINEAR_MIPMAP_LINEAR
  static int aniso = -1;
  if (aniso < 0) { const char *ext = (const char *)glGetString(0x1F03); aniso = ext && strstr(ext, "GL_EXT_texture_filter_anisotropic"); }
  if (aniso) glTexParameteri(GL_TEXTURE_2D, 0x84FE, 8);  // GL_TEXTURE_MAX_ANISOTROPY_EXT
  std::vector<unsigned char> a(rgba, rgba + (size_t)w * h * 4), b;
  for (int level = 1; w > 1 || h > 1; level++) {
    int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
    b.assign((size_t)nw * nh * 4, 0);
    for (int y = 0; y < nh; y++)
      for (int x = 0; x < nw; x++)
        for (int c = 0; c < 4; c++) {
          int x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1), y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
          b[((size_t)y * nw + x) * 4 + c] = (unsigned char)((a[((size_t)y0 * w + x0) * 4 + c] + a[((size_t)y0 * w + x1) * 4 + c] +
                                                             a[((size_t)y1 * w + x0) * 4 + c] + a[((size_t)y1 * w + x1) * 4 + c] + 2) / 4);
        }
    glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, nw, nh, 0, GL_RGBA, GL_UNSIGNED_BYTE, b.data());
    a.swap(b);
    w = nw;
    h = nh;
  }
  return id;
}
// viewer.js loads terrain tiles without repeat: clamped to the edge (GL 1.2's; GL_CLAMP would blend the border).
static unsigned terrain_upload(const unsigned char *rgba, int w, int h, unsigned into = 0) {
  unsigned id = upload_mip(rgba, w, h, into);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
  return id;
}
static unsigned char *load_image(const std::string &path, int *w, int *h, bool keep_alpha) {
  std::vector<uint8_t> bytes;
  return read_any(path, bytes) ? decode_image(bytes, w, h, path, keep_alpha) : nullptr;
}

// skinner.js makeTexture for t1: flipY false, nearest, repeat; any alpha < 255 makes the material transparent.
static void load_slot_texture(int slot) {
  Tex &t = V.tex[slot];
  if (t.id) glDeleteTextures(1, &t.id);
  t = Tex();
  const std::string &file = V.doc.files[slot];
  if (file.empty()) return;  // placeholder slot: grey
  int w, h;
  unsigned char *px = load_image(file, &w, &h, !V.doc.interior);
  if (!px) { t.missing = true; return; }
  for (int i = 0; i < w * h && !t.alpha; i++) t.alpha = px[i * 4 + 3] < 255;
  const TexXform &xf = V.doc.xf[slot];
  if (xf.identity()) t.id = upload(px, w, h);
  else {  // the server's transformed copy (texture_workshop.transform_image)
    int tw, th;
    std::vector<unsigned char> turned = transform_rgba(px, w, h, xf, &tw, &th);
    t.id = upload(turned.data(), tw, th);
  }
  stbi_image_free(px);
}

// ---- Tribes 1 maps, step 1: a mission's objects in place, read straight from the install. Ports the parts of
// tools/import_t1_map.py (import_mission) that find and place objects, and t1-maps/viewer.js's camera. ponytail: no
// terrain, lightmaps, sun, sky, item spin, lights or power animations yet; objects draw unlit. ----
struct MisNode {
  std::string cls, name;
  std::map<std::string, std::string> fields;  // lowercase key -> value; a later line of the key wins, as the dict
  std::vector<MisNode> kids;
  std::string get(const char *k, const char *fallback = "") const { auto it = fields.find(k); return it == fields.end() ? fallback : it->second; }
};
static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_'; }
static bool space_char(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }
// parse_mission: nested `instant Class "name" { key = "value"; };` objects up to the export end marker.
// re.sub(r'^([ \t]*instant[ \t]+\w+(?:[ \t]+"[^"\n]*")?)[ \t]*\r?\n[ \t]*\{', r'\1 {', text, flags=re.M): an opening
// brace on a line of its own (Tribal Combat) joins its instant line, as the engine reads it. Lines end in \n here.
static std::string join_brace_lines(const std::string &text) {
  auto blank = [](char c) { return c == ' ' || c == '\t'; };
  std::string out;
  out.reserve(text.size());
  size_t ls = 0;
  while (ls < text.size()) {
    size_t le = std::min(text.find('\n', ls), text.size()), head = std::string::npos, i = ls;
    while (i < le && blank(text[i])) i++;
    if (text.compare(i, 7, "instant") == 0 && i + 7 < le && blank(text[i + 7])) {
      size_t k = i + 7;
      while (k < le && blank(text[k])) k++;
      size_t w = k;
      while (w < le && word_char(text[w])) w++;
      if (w > k) {
        size_t end = w, q = w;
        while (q < le && blank(text[q])) q++;
        if (q > w && q < le && text[q] == '"') {  // the name, when only blanks follow it
          size_t c = text.find('"', q + 1), t = c + 1;
          while (c < le && t < le && blank(text[t])) t++;
          if (c < le && t == le) end = c + 1;
        }
        size_t t = end;
        while (t < le && blank(text[t])) t++;
        if (t == le) head = end;
      }
    }
    size_t brace = le + 1;
    while (head != std::string::npos && brace < text.size() && blank(text[brace])) brace++;
    if (head == std::string::npos || brace >= text.size() || text[brace] != '{') {
      out.append(text, ls, le - ls + 1);  // with its \n (none on the last line)
      ls = le + 1;
      continue;
    }
    size_t next = std::min(text.find('\n', brace), text.size());
    out.append(text, ls, head - ls);
    out += " {";
    out.append(text, brace + 1, next - brace);  // the rest of the brace's line, with its \n
    ls = next + 1;
  }
  return out;
}
static MisNode parse_mission(const std::string &all) {
  std::string text = join_brace_lines(all.substr(0, all.find("//--- export object end ---//")));
  MisNode root;
  root.cls = "root";
  std::vector<MisNode *> stack{&root};  // ancestors only: a new child never moves them
  size_t ls = 0;
  while (ls <= text.size()) {
    size_t le = text.find_first_of("\r\n", ls);
    if (le == std::string::npos) le = text.size();
    size_t a = ls, b = le;
    while (a < b && space_char(text[a])) a++;
    while (b > a && space_char(text[b - 1])) b--;
    std::string s = text.substr(a, b - a), cls, name;
    ls = le + 1;
    size_t i = 0;
    auto lit = [&](const char *w) { size_t n = strlen(w); if (s.compare(i, n, w)) return false; i += n; return true; };
    auto ws = [&] { size_t at = i; while (i < s.size() && space_char(s[i])) i++; return i > at; };
    auto word = [&](std::string &out) { size_t at = i; while (i < s.size() && word_char(s[i])) i++; out = s.substr(at, i - at); return i > at; };
    auto quoted = [&](std::string &out) {
      if (i >= s.size() || s[i] != '"') return false;
      size_t e = s.find('"', i + 1);
      if (e == std::string::npos) return false;
      out = s.substr(i + 1, e - i - 1);
      i = e + 1;
      return true;
    };
    bool empty = (i = 0, lit("instant") && ws() && word(cls) && ws() && quoted(name) && (ws(), true) && lit(";") && i == s.size());
    bool opened = false;
    if (!empty) {
      name.clear();
      i = 0;
      if (lit("instant") && ws() && word(cls)) {
        size_t at = i;
        if (!(ws() && quoted(name))) { i = at; name.clear(); }
        ws();
        opened = lit("{") && (ws(), i == s.size() || s.compare(i, 2, "//") == 0);  // \{(?:\s*//.*)?: a comment may follow
      }
    }
    if (empty) { MisNode n; n.cls = lower(cls); n.name = name; stack.back()->kids.push_back(n); }
    else if (opened) {
      MisNode n;
      n.cls = lower(cls);
      n.name = name;
      stack.back()->kids.push_back(n);
      stack.push_back(&stack.back()->kids.back());
    } else if (s == "};") {
      if (stack.size() == 1) throw std::runtime_error("unbalanced mission file");
      stack.pop_back();
    } else {  // ([\w\[\]]+)\s*=\s*"(.*)";
      i = 0;
      while (i < s.size() && (word_char(s[i]) || s[i] == '[' || s[i] == ']')) i++;
      std::string key = s.substr(0, i);
      ws();
      if (!key.empty() && lit("=")) {
        ws();
        if (i < s.size() && s[i] == '"' && s.size() >= i + 3 && s.compare(s.size() - 2, 2, "\";") == 0)
          stack.back()->fields[lower(key)] = s.substr(i + 1, s.size() - 2 - (i + 1));
      }
    }
  }
  if (stack.size() != 1) throw std::runtime_error("unbalanced mission file");
  return root;
}
struct MisItem { const MisNode *node; std::vector<std::string> groups; };  // walk(): the node, its ancestors' names
static void mis_walk(const MisNode &n, std::vector<std::string> &groups, std::vector<MisItem> &out) {
  out.push_back({&n, groups});
  groups.push_back(lower(n.name));
  for (auto &k : n.kids) mis_walk(k, groups, out);
  groups.pop_back();
}
static bool py_number(const std::string &text, double *out, bool integer = false) {  // float() / int() of a field
  const char *s = text.c_str();
  while (*s && space_char(*s)) s++;
  char *end;
  if (integer) { long v = strtol(s, &end, 10); *out = (double)v; }
  else *out = strtod(s, &end);
  if (end == s || (!integer && strpbrk(s, "xX"))) return false;
  while (*end && space_char(*end)) end++;
  return *end == 0;
}
static bool mis_floats(const std::string &text, double *out, int count) {  // floats(): exactly `count` finite numbers
  int n = 0;
  for (size_t i = 0; i < text.size();) {
    while (i < text.size() && space_char(text[i])) i++;
    if (i >= text.size()) break;
    size_t e = i;
    while (e < text.size() && !space_char(text[e])) e++;
    std::string tok = text.substr(i, e - i);
    char *end;
    double v = strtod(tok.c_str(), &end);
    if (*end || !std::isfinite(v) || n == count) return false;
    out[n++] = v;
    i = e;
  }
  return n == count;
}
// placement(): three.js column-major matrix for a mission position and DarkStar Euler rotation; file (x, y, z-up)
// maps to viewer (x, z, -y), the basis the models use. rotation_rows: row k is where the object's k axis points.
static void mis_rows(const double r[3], double rows[3][3]) {
  double sx = sin(r[0]), sy = sin(r[1]), sz = sin(r[2]), cx = cos(r[0]), cy = cos(r[1]), cz = cos(r[2]);
  double out[3][3] = {{cy * cz - sy * sz * sx, cy * sz + sy * cz * sx, -cx * sy}, {-cx * sz, cx * cz, sx}, {sy * cz + cy * sz * sx, sy * sz - cy * cz * sx, cx * cy}};
  memcpy(rows, out, sizeof out);
}
static void mis_placement(const double p[3], const double r[3], double m[16]) {
  double rows[3][3];
  mis_rows(r, rows);
  auto viewer = [](const double *v, double *o, double s) { o[0] = s * v[0]; o[1] = s * v[2]; o[2] = s * -v[1]; };
  viewer(rows[0], m, 1);
  viewer(rows[2], m + 4, 1);
  viewer(rows[1], m + 8, -1);
  viewer(p, m + 12, 1);
  m[3] = m[7] = m[11] = 0;
  m[15] = 1;
}
static std::string path_stem(const std::string &s) {  // pathlib's Path(s).stem (Windows separators)
  std::string n = base_of(s);
  size_t i = n.rfind('.');
  return i != std::string::npos && i > 0 && i + 1 < n.size() ? n.substr(0, i) : n;
}
static std::string norm_path(std::string p) {  // for comparing folders: forward slashes, lowercase, no trailing slash
  for (char &c : p) c = c == '\\' ? '/' : (char)tolower((unsigned char)c);
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}
static std::string parent_of(const std::string &p) { std::string d = prefix_of(p); return d.empty() ? "" : d.substr(0, d.size() - 1); }

struct BaseIndex { std::map<std::string, std::pair<std::string, int>> all; std::vector<std::string> order; };  // order: as first seen
// While the lists' scan opens every mission of a library (scan_lists): folder listings, volumes' members and base
// indexes and files' CRCs, kept for that scan only (nothing changes in its second). A 523-mission library took 9.8 s
// to scan without, 1.1 s with. ponytail: each mission still mounts its volumes afresh (0.7 s of it).
struct ScanCache {
  std::map<std::string, std::map<std::string, std::string>> listed;
  std::map<std::string, std::vector<std::pair<std::string, int>>> members;
  std::map<std::string, std::shared_ptr<const BaseIndex>> index;
  std::map<std::string, std::string> ids;  // a file's place -> MapFiles::bytes_id
};
static ScanCache *SCAN = nullptr;
// Install + mission_resources: loose files by case-insensitive name, the mission's mounted volumes (later win), then
// every volume directly in the base folder (first wins), then loose files in the mission's folders.
struct MapFiles {
  std::string base;
  std::vector<std::string> folders;
  std::map<std::string, std::map<std::string, std::string>> listed;  // folder -> lowercase name -> path
  std::map<std::string, std::pair<std::string, int>> mounted;        // lowercase member name -> volume, entry
  using Index = BaseIndex;
  std::shared_ptr<const Index> index = std::make_shared<Index>();    // the base folder's volumes (index_base)
  // A mission inside a zip: its own folder in the zip, then that folder's parent (lowercase name -> "zip|member"),
  // searched where a loose mission's folder and its parent are, ahead of `folders`.
  std::vector<std::map<std::string, std::string>> inner;
  const std::map<std::string, std::string> &files(const std::string &folder) {
    auto &listing = SCAN ? SCAN->listed : listed;
    auto it = listing.find(folder);
    if (it != listing.end()) return it->second;
    auto &m = listing[folder];
    std::vector<std::string> found;
    scan_dir(folder, 12, found);  // depth 12: this folder's files only
    for (auto &p : found) m[lower(base_of(p))] = p;
    return m;
  }
  std::string find(const std::string &name) {  // a newer install ships .zip where the mission says .vol
    std::string n = lower(base_of(name)), suffix = n.rfind('.') == std::string::npos ? "" : n.substr(n.rfind('.')), other;
    if (suffix == ".vol") other = n.substr(0, n.size() - 4) + ".zip";
    if (suffix == ".zip") other = n.substr(0, n.size() - 4) + ".vol";
    auto in = [&](const std::map<std::string, std::string> &m) -> std::string {
      for (const std::string &c : {n, other}) {
        auto it = c.empty() ? m.end() : m.find(c);
        if (it != m.end()) return it->second;
      }
      return "";
    };
    for (auto &m : inner) if (std::string p = in(m); !p.empty()) return p;
    for (auto &f : folders) if (std::string p = in(files(f)); !p.empty()) return p;
    return "";
  }
  static std::vector<std::pair<std::string, int>> members(const std::string &volume) {  // open_volume: a later member wins
    if (SCAN) {
      auto it = SCAN->members.find(volume);
      if (it != SCAN->members.end()) return it->second;
    }
    std::map<std::string, int> last;
    std::vector<std::string> order;
    const Zip &z = zip_index(volume);
    for (size_t i = 0; i < z.entries.size(); i++) {
      std::string k = lower(base_of(z.entries[i].name));
      if (!last.count(k)) order.push_back(k);
      last[k] = (int)i;
    }
    std::vector<std::pair<std::string, int>> out;
    for (auto &k : order) out.push_back({k, last[k]});
    if (SCAN) SCAN->members[volume] = out;
    return out;
  }
  void mount(const std::string &volume) { for (auto &[k, i] : members(volume)) mounted[k] = {volume, i}; }
  void index_base() {  // Install.everything
    if (SCAN)
      if (auto it = SCAN->index.find(base); it != SCAN->index.end()) { index = it->second; return; }
    auto n = std::make_shared<Index>();
    for (auto &[k, p] : files(base))  // by lowercase name, as sorted(folder.iterdir()) on Windows
      if ((ends_with_ci(k, ".vol") || ends_with_ci(k, ".zip")) && zip_index(p).ok)
        for (auto &[name, i] : members(p))
          if (n->all.emplace(name, std::make_pair(p, i)).second) n->order.push_back(name);
    if (SCAN) SCAN->index[base] = n;
    index = n;
  }
  std::string bytes_id(const std::string &name) {  // "|size:crc" of the bytes read() reads ("" none); kept per place while scanning
    std::string n = lower(base_of(name)), at;
    if (auto it = mounted.find(n); it != mounted.end()) at = it->second.first + "#" + std::to_string(it->second.second);
    else if (auto a = index->all.find(n); a != index->all.end()) at = a->second.first + "#" + std::to_string(a->second.second);
    else at = find(n);
    if (at.empty()) return "";
    if (SCAN)
      if (auto c = SCAN->ids.find(at); c != SCAN->ids.end()) return c->second;
    std::vector<uint8_t> b;
    char id[32] = "";
    if (read(name, b)) snprintf(id, sizeof id, "|%zu:%08x", b.size(), crc32_of(b));
    if (SCAN) SCAN->ids[at] = id;
    return id;
  }
  bool read(const std::string &name, std::vector<uint8_t> &out) {
    std::string n = lower(base_of(name));
    auto it = mounted.find(n);
    if (it != mounted.end()) return read_zip_at(it->second.first, it->second.second, out);
    if (auto at = index->all.find(n); at != index->all.end()) return read_zip_at(at->second.first, at->second.second, out);
    std::string p = find(n);
    return !p.empty() && read_any(p, out);
  }
};
// Install.datablocks' scan: `XxxData name { ... shapeFile = "file"; ... };` at a line start; a later one wins, key by
// key. light: Item::getLight's lightType 1 (constant) or 2 (pulsing), radius 3, period 1.5 s and white unless set.
// A mod's entries replace the base's whole ({**base, **mod}), so a mod block with a light and no shape hides the shape.
struct Datablock { std::string shape; bool light = false; int type = 0; double radius = 3, time = 1.5; std::vector<double> color; };
// Universal newlines (Path.read_text; the importer's scan does the same to every script): \r\n and a lone \r both end
// a line. The RPG mod's rpgstaticshape.cs and rpgmap6.mis end lines with a lone \r.
static std::string loose_text(const std::string &b) {
  std::string t;
  t.reserve(b.size());
  for (size_t i = 0; i < b.size(); i++)
    if (b[i] != '\r') t += b[i];
    else { t += '\n'; if (i + 1 < b.size() && b[i + 1] == '\n') i++; }
  return t;
}
// Each `XxxData name { body };` at a line start, in order: fn(kind, name, body). The importer's blocks end at the first
// `};`, which can be a field's own (lightColor = { .6, 1, 1 };); balanced: at the `}` that matches the block's `{`.
template <class Fn> static void each_block(const std::string &raw, Fn fn, bool balanced = false) {
  const std::string text = loose_text(raw);
  size_t ls = 0;
  while (ls < text.size()) {
    size_t i = ls, next_line = text.find('\n', ls);
    auto skip_line = [&] { ls = next_line == std::string::npos ? text.size() : next_line + 1; };
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) i++;
    size_t w0 = i;
    while (i < text.size() && word_char(text[i])) i++;
    std::string kind = text.substr(w0, i - w0);
    if (kind.size() <= 4 || kind.compare(kind.size() - 4, 4, "Data") || i >= text.size() || (text[i] != ' ' && text[i] != '\t')) { skip_line(); continue; }
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) i++;
    size_t n0 = i;
    while (i < text.size() && word_char(text[i])) i++;
    std::string name = text.substr(n0, i - n0);
    while (i < text.size() && space_char(text[i])) i++;
    size_t close = i < text.size() && text[i] == '{' ? text.find("};", i + 1) : std::string::npos;
    if (balanced && close != std::string::npos) {
      close = std::string::npos;
      for (size_t j = i, depth = 0; j < text.size(); j++)
        if (text[j] == '{') depth++;
        else if (text[j] == '}' && !--depth) { close = j; break; }
    }
    if (name.empty() || close == std::string::npos) { skip_line(); continue; }
    fn(kind, name, text.substr(i + 1, close - i - 1));
    next_line = text.find('\n', close + 2);  // a match ends mid-line; the next can only start on a later line
    skip_line();
  }
}
static void scan_datablocks(const std::string &raw, std::map<std::string, Datablock> &found) {
  each_block(raw, [&](const std::string &, const std::string &name, const std::string &body) {
    for (size_t at = body.find("shapeFile"); at != std::string::npos; at = body.find("shapeFile", at + 1)) {
      size_t j = at + 9;
      while (j < body.size() && space_char(body[j])) j++;
      if (j >= body.size() || body[j] != '=') continue;
      j++;
      while (j < body.size() && space_char(body[j])) j++;
      if (j >= body.size() || body[j] != '"') continue;
      size_t q = body.find('"', j + 1);
      if (q == std::string::npos || q == j + 1) continue;
      found[lower(name)].shape = path_stem(body.substr(j + 1, q - j - 1));
      break;
    }
    // re.search(key + r'\s*=\s*\{?([^;}]+)', body)[1], else the default; float() of it (None: not a number, where
    // the importer stops)
    auto value = [&](const char *key, const char *fallback) -> std::string {
      size_t kl = strlen(key);
      for (size_t at = body.find(key); at != std::string::npos; at = body.find(key, at + 1)) {
        size_t j = at + kl;
        while (j < body.size() && space_char(body[j])) j++;
        if (j >= body.size() || body[j] != '=') continue;
        j++;
        while (j < body.size() && space_char(body[j])) j++;
        if (j < body.size() && body[j] == '{') j++;
        size_t e = j;
        while (e < body.size() && body[e] != ';' && body[e] != '}') e++;
        if (e > j) return body.substr(j, e - j);
      }
      return fallback;
    };
    auto number = [](const std::string &t, double *out) {
      char *end;
      const char *s = t.c_str();
      while (*s && space_char(*s)) s++;
      *out = strtod(s, &end);
      if (end == s || strpbrk(s, "xX")) return false;
      while (*end && space_char(*end)) end++;
      return *end == 0;
    };
    for (size_t at = body.find("lightType"); at != std::string::npos; at = body.find("lightType", at + 1)) {
      size_t j = at + 9;
      while (j < body.size() && space_char(body[j])) j++;
      if (j >= body.size() || body[j] != '=') continue;
      j++;
      while (j < body.size() && space_char(body[j])) j++;
      size_t d = j;
      while (j < body.size() && isdigit((unsigned char)body[j])) j++;
      if (j == d) continue;
      std::string kind = body.substr(d, j - d);
      if (kind == "1" || kind == "2") {
        Datablock glow;
        bool ok = number(value("lightRadius", "3"), &glow.radius) && number(value("lightTime", "1.5"), &glow.time);
        std::string c = value("lightColor", "1 1 1");  // re.split(r'[\s,]+', value.strip()), [:3]
        for (size_t a = 0; ok && glow.color.size() < 3;) {
          while (a < c.size() && (space_char(c[a]) || c[a] == ',')) a++;
          if (a >= c.size()) break;
          size_t b = a;
          while (b < c.size() && !space_char(c[b]) && c[b] != ',') b++;
          double v;
          ok = number(c.substr(a, b - a), &v);
          glow.color.push_back(v);
          a = b;
        }
        if (ok) {
          Datablock &f = found[lower(name)];
          f.light = true;
          f.type = kind[0] - '0';
          f.radius = glow.radius;
          f.time = glow.time;
          f.color = glow.color;
        }
      }
      break;
    }
  });
}

// ---- terrain: import_t1_map.lzh_expand, read_terrain_block, read_terrain_index, stitch_terrain ----
// DarkStar LZH (LZHUF: 4096 window, adaptive Huffman). Returns `length` bytes; *consumed counts the bytes read,
// including the up to two the bit buffer read ahead, as the Python does (the next array starts after them).
static std::vector<uint8_t> lzh_expand(const std::vector<uint8_t> &data, size_t offset, size_t length, size_t *consumed) {
  const int window_size = 4096, lookahead = 60, threshold = 2, symbols = 256 - threshold + lookahead, table = symbols * 2 - 1, root = table - 1;
  std::vector<int> frequency(table + 1, 0), child(table, 0), parent(table + symbols, 0);
  for (int i = 0; i < symbols; i++) { frequency[i] = 1; child[i] = i + table; parent[i + table] = i; }
  for (int node = symbols, leaf = 0; node < table; node++, leaf += 2) {
    frequency[node] = frequency[leaf] + frequency[leaf + 1];
    child[node] = leaf;
    parent[leaf] = parent[leaf + 1] = node;
  }
  frequency[table] = 0xffff;
  parent[root] = 0;
  size_t position = offset;
  unsigned buffer = 0;
  int bits = 0;
  auto bit = [&]() -> int {
    while (bits <= 8) {
      if (position >= data.size()) throw std::runtime_error("Truncated LZH block");
      buffer |= (unsigned)data[position++] << (8 - bits);
      bits += 8;
    }
    int v = buffer >> 15;
    buffer = (buffer << 1) & 0xffff;
    bits--;
    return v;
  };
  auto rebuild = [&] {
    int count = 0;
    for (int i = 0; i < table; i++)
      if (child[i] >= table) { frequency[count] = (frequency[i] + 1) / 2; child[count] = child[i]; count++; }
    for (int node = symbols, leaf = 0; node < table; node++, leaf += 2) {
      int total = frequency[leaf] + frequency[leaf + 1], insert = node;
      while (insert > 0 && total < frequency[insert - 1]) insert--;
      for (int k = node; k > insert; k--) { frequency[k] = frequency[k - 1]; child[k] = child[k - 1]; }
      frequency[insert] = total;
      child[insert] = leaf;
    }
    for (int node = 0; node < table; node++) {
      parent[child[node]] = node;
      if (child[node] < table) parent[child[node] + 1] = node;
    }
  };
  std::vector<uint8_t> output;
  output.reserve(length);
  uint8_t window[window_size];
  memset(window, ' ', sizeof window);
  int write = window_size - lookahead;
  static const int lo[9] = {1, 1, 1, 0, 2, 10, 36, 96, 240}, hi[9] = {0, 0, 0, 0, 4, 17, 47, 119, 255}, sub[9] = {0, 0, 0, 0, 1, 6, 24, 72, 192};
  while (output.size() < length) {
    int node = child[root];
    while (node < table) {
      int next = node + bit();
      if (next >= table) throw std::runtime_error("Truncated LZH block");  // the Python's IndexError
      node = child[next];
    }
    int symbol = node - table;
    if (frequency[root] == 0x8000) rebuild();
    node = parent[symbol + table];
    while (true) {
      int value = ++frequency[node], swap = node + 1;
      if (value > frequency[swap]) {
        swap++;
        while (value > frequency[swap]) swap++;
        swap--;
        frequency[node] = frequency[swap];
        frequency[swap] = value;
        int first = child[node], second = child[swap];
        parent[first] = swap;
        if (first < table) parent[first + 1] = swap;
        child[swap] = first;
        parent[second] = node;
        if (second < table) parent[second + 1] = node;
        child[node] = second;
        node = swap;
      }
      node = parent[node];
      if (!node) break;
    }
    if (symbol < 256) {
      output.push_back((uint8_t)symbol);
      window[write] = (uint8_t)symbol;
      write = (write + 1) & (window_size - 1);
      continue;
    }
    int code = 0, upper = 0;
    bool found = false;
    for (int size = 1; size <= 8 && !found; size++) {
      code = code << 1 | bit();
      if (lo[size] <= code && code <= hi[size]) { upper = code - sub[size]; found = true; }
    }
    if (!found) throw std::runtime_error("Invalid LZH position code");
    for (int k = 0; k < 6; k++) upper = upper << 1 | bit();
    int read = write - upper - 1;
    for (int k = 0; k < symbol - 255 + threshold && output.size() < length; k++) {
      uint8_t v = window[(read + k) & (window_size - 1)];
      output.push_back(v);
      window[write] = v;
      write = (write + 1) & (window_size - 1);
    }
  }
  *consumed = position - offset;
  return output;
}
struct TBlock {
  int size = 0, light_width = 0;
  bool wide = false;
  std::vector<float> heights;     // (size + 1)^2, rows along file y
  std::vector<uint16_t> pairs;    // (flags, material index) per square; a hole has a nonzero empty level (flags >> 3 & 7)
  std::vector<uint16_t> light;    // light_width^2 4:4:4:4 words
};
static int32_t s32_at(const std::vector<uint8_t> &d, size_t at) {
  if (at + 4 > d.size()) throw std::runtime_error("Truncated terrain data");
  return (int32_t)le32(&d[at]);
}
static float f32_at(const std::vector<uint8_t> &d, size_t at) { int32_t v = s32_at(d, at); float f; memcpy(&f, &v, 4); return f; }
// GBLK: version 5 is the game's (LZH arrays), 0 newer editors' (raw); Starsiege's 4 as 5, 6 with wide materials,
// 3 with delta-coded height rows.
static TBlock read_terrain_block(const std::vector<uint8_t> &d) {
  if (d.size() < 52 || memcmp(d.data(), "GBLK", 4)) throw std::runtime_error("Unsupported terrain block");
  int32_t version = s32_at(d, 8), light_scale = s32_at(d, 32), sx = s32_at(d, 44), sy = s32_at(d, 48);
  float lowest = f32_at(d, 36), highest = f32_at(d, 40);
  if ((version != 0 && (version < 3 || version > 6)) || sx != sy || light_scale < 0 || sx <= 0 || sx > 4096 || light_scale > 4)
    throw std::runtime_error("Unsupported terrain block");
  size_t offset = 52;
  auto compressed = [&](size_t expected) {
    if (version == 0 || version == 3) {
      if (offset + expected > d.size()) throw std::runtime_error("Truncated terrain block");
      offset += expected;
      return std::vector<uint8_t>(d.begin() + (offset - expected), d.begin() + offset);
    }
    if ((size_t)s32_at(d, offset) != expected) throw std::runtime_error("Unexpected terrain block layout");
    size_t used;
    std::vector<uint8_t> out = lzh_expand(d, offset + 4, expected, &used);
    offset += 4 + used;
    return out;
  };
  TBlock b;
  b.size = sx;
  size_t row = sx + 1;
  if (version == 3) {  // scale, leading height, a signed byte step per height, trailing height
    for (size_t k = 0; k < row; k++) b.heights.push_back(f32_at(d, offset + k * 4));
    offset += row * 4;
    for (int r = 1; r < sx; r++) {
      double scale = f32_at(d, offset), h = f32_at(d, offset + 4);
      if (offset + 8 + sx - 1 > d.size()) throw std::runtime_error("Truncated terrain block");
      b.heights.push_back((float)h);
      for (int k = 0; k < sx - 1; k++) { h += (int8_t)d[offset + 8 + k] * scale; b.heights.push_back((float)h); }
      b.heights.push_back(f32_at(d, offset + 8 + sx - 1));
      offset += 8 + sx - 1 + 4;
    }
    for (size_t k = 0; k < row; k++) b.heights.push_back(f32_at(d, offset + k * 4));
    offset += row * 4;
  } else {
    std::vector<uint8_t> raw = compressed(row * row * 4);
    b.heights.resize(row * row);
    memcpy(b.heights.data(), raw.data(), raw.size());
  }
  auto mm = std::minmax_element(b.heights.begin(), b.heights.end());
  double tolerance = version == 3 ? 1 : .01;
  if (fabs(*mm.first - lowest) > tolerance || fabs(*mm.second - highest) > tolerance)
    throw std::runtime_error("Decoded terrain heights do not match the block height range");
  size_t squares = (size_t)sx * sx;
  std::vector<uint8_t> mat = compressed(squares * (version == 6 ? 3 : 2));
  b.wide = version == 6;
  b.pairs.resize(squares * 2);
  for (size_t i = 0; i < squares; i++) {
    if (!b.wide) { b.pairs[i * 2] = mat[i * 2]; b.pairs[i * 2 + 1] = mat[i * 2 + 1]; continue; }
    uint16_t flags = mat[i * 3], index = mat[i * 3 + 1] | mat[i * 3 + 2] << 8;
    if (index >= 4096) { flags |= 8; index = 0xffff; }  // unpack_wide_materials: holes, Joe's 0xffff NoMaterial
    b.pairs[i * 2] = flags;
    b.pairs[i * 2 + 1] = index;
  }
  for (int k = 0; k < (version ? 11 : 0); k++) {  // pin maps: level-of-detail hints, unused
    if (offset + 2 > d.size()) throw std::runtime_error("Truncated terrain data");
    offset += 2 + (d[offset] | d[offset + 1] << 8);
  }
  b.light_width = (sx << light_scale) + 1;
  std::vector<uint8_t> light = compressed((size_t)b.light_width * b.light_width * 2);
  if (!version && offset != d.size()) throw std::runtime_error("Unexpected terrain block layout");
  bool any_high = false;
  for (size_t i = 1; i < light.size() && !any_high; i += 2) any_high = light[i];
  b.light.resize(light.size() / 2);
  for (size_t i = 0; i < b.light.size(); i++)  // a raw block's one 8-bit level per word, widened to 4:4:4:4 grey
    b.light[i] = !version && !any_high ? (uint16_t)((light[i * 2] >> 4) * 0x1111) : (uint16_t)(light[i * 2] | light[i * 2 + 1] << 8);
  return b;
}
struct TIndex { std::string material_list; int unit = 0, columns = 0, rows = 0; std::vector<int32_t> block_map; };
static TIndex read_terrain_index(const std::vector<uint8_t> &d) {  // GFIL (.dtf): material list, square scale, block grid
  if (d.size() < 16 || memcmp(d.data(), "GFIL", 4)) throw std::runtime_error("Unsupported terrain index");
  int32_t version = s32_at(d, 8), length = s32_at(d, 12);
  if (length < 0 || 16 + (size_t)length > d.size()) throw std::runtime_error("Truncated terrain data");
  TIndex t;
  t.material_list.assign((const char *)&d[16], length);
  size_t at = 16 + length;
  int32_t scale = s32_at(d, at + 8);
  t.columns = s32_at(d, at + 52);
  t.rows = s32_at(d, at + 56);
  if (scale < 0 || scale > 16 || t.columns <= 0 || t.rows <= 0 || t.columns > 64 || t.rows > 64) throw std::runtime_error("Unsupported terrain index");
  t.unit = 1 << scale;
  size_t offset = at + 60 + (version == 1 ? 4 : 0);
  for (int i = 0; i < t.columns * t.rows; i++) t.block_map.push_back(s32_at(d, offset + i * 4));
  return t;
}
// stitch_terrain: a grid of different blocks as one, neighbours sharing their edge rows.
static TBlock stitch_terrain(const TIndex &index, const std::function<TBlock(int)> &read_block) {
  std::map<int, TBlock> blocks;
  for (int n : index.block_map) if (!blocks.count(n)) blocks[n] = read_block(n);
  const TBlock &first = blocks[index.block_map[0]];
  int size = first.size, lw = first.light_width, columns = index.columns, rows = index.rows, step = lw - 1;
  for (auto &[n, b] : blocks) if (b.size != size || b.light_width != lw) throw std::runtime_error("Terrain blocks differ in size");
  if (rows != columns) throw std::runtime_error("Only square terrain grids are supported");
  TBlock out;
  out.size = rows * size;
  out.light_width = rows * step + 1;
  for (auto &[n, b] : blocks) out.wide = out.wide || b.wide;
  int hw = columns * size + 1, mw = columns * size, Lw = columns * step + 1;
  out.heights.assign((size_t)(rows * size + 1) * hw, 0);
  out.pairs.assign((size_t)rows * size * mw * 2, 0);
  out.light.assign((size_t)(rows * step + 1) * Lw, 0);
  for (int r = 0; r < rows; r++)
    for (int c = 0; c < columns; c++) {
      const TBlock &b = blocks[index.block_map[r * columns + c]];
      for (int y = 0; y <= size; y++)
        for (int x = 0; x <= size; x++) out.heights[(size_t)(r * size + y) * hw + c * size + x] = b.heights[(size_t)y * (size + 1) + x];
      for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
          for (int k = 0; k < 2; k++) out.pairs[((size_t)(r * size + y) * mw + c * size + x) * 2 + k] = b.pairs[((size_t)y * size + x) * 2 + k];
      for (int y = 0; y < lw; y++)
        for (int x = 0; x < lw; x++) out.light[(size_t)(r * step + y) * Lw + c * step + x] = b.light[(size_t)y * lw + x];
    }
  return out;
}
static std::vector<std::string> dml_names(const std::vector<uint8_t> &d) {  // interior_module dml.load_binary: material names
  if (d.size() < 26 || memcmp(d.data(), "PERS", 4) || memcmp(&d[10], "TS::MaterialList", 16)) throw std::runtime_error("Not a TS::MaterialList");
  int32_t version = s32_at(d, 26), details = s32_at(d, 30), mats = s32_at(d, 34);
  if (version <= 1) throw std::runtime_error("Unsupported material list version");
  std::vector<std::string> names;
  size_t at = 38, rec = 48 + (version > 2 ? 12 : 0) + (version > 3 ? 4 : 0);
  for (int64_t i = 0; i < (int64_t)mats * details; i++, at += rec) {
    if (at + rec > d.size()) throw std::runtime_error("Truncated material list");
    names.emplace_back((const char *)&d[at + 16], strnlen((const char *)&d[at + 16], 32));
  }
  return names;
}

// ---- building lightmaps: import_t1_map.read_lighting, light_colours, bake_lightmap ----
static void py_slice(int64_t n, int64_t a, int64_t b, int64_t &lo, int64_t &hi) {  // Python's [a:b] bounds
  auto f = [n](int64_t i) { if (i < 0) i += n; return std::max<int64_t>(0, std::min(n, i)); };
  lo = f(a);
  hi = std::max(lo, f(b));
}
struct Lighting {  // ITRLighting or ITRMissionLighting (.dil, version 6 or 7)
  uint32_t build = 0;
  int32_t shift = 0;
  struct State { uint16_t c[4]; float time; int16_t count, first; };
  struct Data { int16_t surface, slot; int32_t start; };
  struct Light { int32_t count, first; float duration; uint32_t flags; };
  struct Surface { int32_t value; uint8_t width, height, left, top; };
  std::vector<State> states;
  std::vector<Data> data;
  std::vector<Light> lights;
  std::vector<Surface> surfaces;
  std::vector<uint8_t> maps;
  std::vector<std::array<int32_t, 2>> nodes;  // Huffman tree: (branch on 1, branch on 0), negative = leaf
  std::vector<uint32_t> leaves;
  bool mission = false;
  std::map<int32_t, int32_t> replaced;  // base map offset -> this file's map offset
};
static Lighting read_lighting(const std::vector<uint8_t> &d) {
  auto bad = [] { return std::runtime_error("Unsupported interior lighting"); };
  auto need = [&](size_t at, size_t n) { if (at + n > d.size() || at + n < at) throw bad(); };
  Lighting L;
  need(0, 10);
  size_t size = d[8] | d[9] << 8;
  need(10, size);
  std::string kind((const char *)&d[10], size);
  size_t at = 10 + size + (size & 1);
  if (memcmp(d.data(), "PERS", 4) || (kind != "ITRLighting" && kind != "ITRMissionLighting")) throw bad();
  need(at, 36);
  int32_t version = s32_at(d, at);
  if (version != 6 && version != 7) throw bad();
  L.build = (uint32_t)s32_at(d, at + 4);
  L.shift = s32_at(d, at + 8);
  int32_t counts[5];
  for (int k = 0; k < 5; k++) if ((counts[k] = s32_at(d, at + 16 + k * 4)) < 0) throw bad();
  at += 36;
  auto u16 = [&](size_t o) { return (uint16_t)(d[o] | d[o + 1] << 8); };
  need(at, (size_t)counts[0] * 16);
  for (int32_t i = 0; i < counts[0]; i++, at += 16) {
    Lighting::State s;
    for (int k = 0; k < 4; k++) s.c[k] = u16(at + k * 2);
    s.time = f32_at(d, at + 8);
    s.count = (int16_t)u16(at + 12);
    s.first = (int16_t)u16(at + 14);
    L.states.push_back(s);
  }
  need(at, (size_t)counts[1] * 8);
  for (int32_t i = 0; i < counts[1]; i++, at += 8) L.data.push_back({(int16_t)u16(at), (int16_t)u16(at + 2), s32_at(d, at + 4)});
  need(at, (size_t)counts[2] * 24);
  for (int32_t i = 0; i < counts[2]; i++, at += 24) L.lights.push_back({s32_at(d, at + 8), s32_at(d, at + 12), f32_at(d, at + 16), (uint32_t)s32_at(d, at + 20)});
  need(at, (size_t)counts[3] * 12);
  for (int32_t i = 0; i < counts[3]; i++, at += 12) L.surfaces.push_back({s32_at(d, at), d[at + 8], d[at + 9], d[at + 10], d[at + 11]});
  need(at, (size_t)counts[4]);
  L.maps.assign(d.begin() + at, d.begin() + at + counts[4]);
  at += counts[4];
  need(at, 4);
  at += 4 + (uint32_t)s32_at(d, at);  // light names
  need(at, 1);
  if (d[at++]) {
    need(at, 8);
    int32_t node_count = s32_at(d, at), leaf_count = s32_at(d, at + 4);
    if (node_count < 0 || leaf_count < 0) throw bad();
    at += 8;
    need(at, (size_t)node_count * 8 + (size_t)leaf_count * 4);
    for (int32_t i = 0; i < node_count; i++, at += 8) L.nodes.push_back({s32_at(d, at), s32_at(d, at + 4)});
    for (int32_t i = 0; i < leaf_count; i++, at += 4) L.leaves.push_back((uint32_t)s32_at(d, at));
  }
  if (kind == "ITRMissionLighting") {
    L.mission = true;
    need(at, 4);
    int32_t count = s32_at(d, at);
    if (count < 0) throw bad();
    size_t used = 0;
    std::vector<uint8_t> pairs = lzh_expand(d, at + 4, (size_t)count * 8, &used);
    at += 4 + used + (count == 0);  // an empty LZH stream is still one byte
    for (int32_t i = 0; i < count; i++) L.replaced[s32_at(pairs, i * 8)] = s32_at(pairs, i * 8 + 4);
  }
  if (at != d.size()) throw bad();
  return L;
}
// One surface light map's 4:4:4 texels: a packed colour, raw words or Huffman-coded words.
static std::vector<uint16_t> light_colours(const Lighting &L, int index) {
  if (index < 0 || index >= (int)L.surfaces.size()) throw std::runtime_error("light map index");
  const auto &s = L.surfaces[index];
  size_t n = (size_t)s.width * s.height;
  if (s.value < 0) return std::vector<uint16_t>(n, (uint16_t)(s.value & 0xffff));
  size_t start = (size_t)(s.value & ~0x40000000);
  std::vector<uint16_t> out;
  if (!(s.value & 0x40000000)) {
    if (start + n * 2 > L.maps.size()) throw std::runtime_error("light map out of range");
    for (size_t i = 0; i < n; i++) out.push_back((uint16_t)(L.maps[start + i * 2] | L.maps[start + i * 2 + 1] << 8));
    return out;
  }
  size_t bit = start * 8;
  for (size_t i = 0; i < n; i++) {
    int64_t node = 0;
    while (node >= 0) {
      if (node >= (int64_t)L.nodes.size() || (bit >> 3) >= L.maps.size()) throw std::runtime_error("light map code out of range");
      node = L.nodes[node][!(L.maps[bit >> 3] >> (bit & 7) & 1)];
      bit++;
    }
    if (-node - 1 >= (int64_t)L.leaves.size()) throw std::runtime_error("light map code out of range");
    out.push_back((uint16_t)(L.leaves[-node - 1] & 0xffff));
  }
  return out;
}
static uint16_t add_light(uint16_t c, int r, int g, int b) {  // saturating add of 4-bit channels
  return (uint16_t)(std::min(15, (c >> 8 & 15) + r) << 8 | std::min(15, (c >> 4 & 15) + g) << 4 | std::min(15, (c & 15) + b));
}
struct Baked {
  int w = 0, h = 0;
  std::vector<uint8_t> rgb;     // the importer's atlas: mission light, the lights that never change, the sun
  std::vector<float> uv;        // atlas coordinates per exported vertex, in export_interior's order
  std::vector<uint8_t> anim;    // the importer's .anim: the lights the game animates (empty: none)
  uint32_t crc_rgb = 0, crc_uv = 0;
};
// bake_lightmap for one placed interior. sun (may be empty): the 4-bit channels added to a face flagged as seen from
// outside, given its file-space normal. The importer leaves lights the game animates out of the atlas for the page to
// add as they change; with `first_states` each one's state at time 0 is added after the CRCs, as the page's step(0)
// shows before any time passes.
static Baked bake_lightmap(const dts::Dig &geo, const Lighting &base, const Lighting *mission,
                           const std::function<std::array<int, 3>(const double *)> &sun) {
  if (geo.build != base.build || (mission && mission->build != base.build) || geo.surfaces.size() != base.surfaces.size())
    throw std::runtime_error("Interior lighting does not match its geometry");
  static const std::map<int32_t, int32_t> none;
  const auto &replaced = mission ? mission->replaced : none;
  std::map<int32_t, int> targets;
  if (mission)
    for (size_t i = 0; i < mission->surfaces.size(); i++)
      if (mission->surfaces[i].value >= 0) targets.emplace(mission->surfaces[i].value & ~0x40000000, (int)i);
  auto states_of = [&](const Lighting::Light &l, int64_t &lo, int64_t &hi) { py_slice((int64_t)base.states.size(), l.first, (int64_t)l.first + l.count, lo, hi); };
  auto data_of = [&](const Lighting::State &s, int64_t &lo, int64_t &hi) { py_slice((int64_t)base.data.size(), s.first, (int64_t)s.first + s.count, lo, hi); };
  struct Slot { int c[3]; int32_t start; };
  std::map<int, std::map<int, Slot>> slots;  // later state data replaces earlier in the same light-map slot
  std::vector<const Lighting::Light *> animated;
  for (auto &l : base.lights) {
    int64_t lo, hi;
    states_of(l, lo, hi);
    bool animates = (l.flags & 1) && l.count > 1 && l.duration > 0;
    if (animates && (l.flags & 4)) {  // a flicker light redraws every states[1].time; the game cannot run one where that is 0
      if (hi - lo < 2) throw std::runtime_error("light states out of range");
      animates = base.states[lo + 1].time > 0;
    }
    if (animates) animated.push_back(&l);
    else if (l.count) {
      if (hi <= lo) throw std::runtime_error("light states out of range");
      const auto &s = base.states[lo];
      int64_t a, b;
      data_of(s, a, b);
      for (int64_t k = a; k < b; k++) {
        const auto &e = base.data[k];
        slots[e.surface][e.slot] = {{(s.c[0] + 128) >> 8 & 255, (s.c[1] + 128) >> 8 & 255, (s.c[2] + 128) >> 8 & 255}, e.start};
      }
    }
  }
  struct Cell { int index, w, h; std::vector<uint16_t> c; };
  std::vector<Cell> cells;
  for (size_t index = 0; index < geo.surfaces.size(); index++) {
    const auto &sf = geo.surfaces[index];
    if (sf.num_verts < 3) continue;  // not exported
    const auto &bs = base.surfaces[index];
    if (!(bs.width * bs.height)) { cells.push_back({(int)index, 1, 1, {0xfff}}); continue; }  // surfaces the game does not draw
    const Lighting *source = &base;
    int at = (int)index;
    if (bs.value >= 0 && replaced.count(bs.value & ~0x40000000)) {
      auto t = targets.find(replaced.at(bs.value & ~0x40000000));
      if (t == targets.end()) throw std::runtime_error("mission light map missing");
      source = mission;
      at = t->second;
      if (mission->surfaces[at].width != bs.width || mission->surfaces[at].height != bs.height) throw std::runtime_error("Mission light map does not match its surface");
    }
    std::vector<uint16_t> c = light_colours(*source, at);
    auto it = slots.find((int)index);
    if (it != slots.end())
      for (auto &[slot, s] : it->second) {
        if (s.start < 0) continue;
        int64_t lo, hi;
        py_slice((int64_t)base.maps.size(), s.start, (int64_t)s.start + c.size(), lo, hi);
        for (int64_t p = lo; p < hi; p++) {
          int i = base.maps[p];
          if (i >= 16) c[p - lo] = add_light(c[p - lo], s.c[0] * i >> 12, s.c[1] * i >> 12, s.c[2] * i >> 12);
        }
      }
    if (sun && (sf.flags & 0x40)) {
      if (sf.plane >= (int)geo.planes.size()) throw std::runtime_error("plane out of range");
      const auto &pl = geo.planes[sf.plane];
      int side = sf.flags & 0x80 ? 1 : -1;
      double n[3] = {(double)pl[0] * side, (double)pl[1] * side, (double)pl[2] * side};
      std::array<int, 3> add = sun(n);
      for (auto &v : c) v = add_light(v, add[0], add[1], add[2]);
    }
    cells.push_back({(int)index, bs.width, bs.height, std::move(c)});
  }
  if (cells.empty()) throw std::runtime_error("Interior has no surfaces");
  if (base.shift < 0 || base.shift > 30) throw std::runtime_error("bad light map scale");
  // Shelf packing, tallest first, into the smallest power-of-two width that is not taller than wide.
  std::stable_sort(cells.begin(), cells.end(), [](const Cell &a, const Cell &b) { return a.h > b.h; });
  int64_t widest = 0, area = 0;
  for (auto &c : cells) { widest = std::max<int64_t>(widest, c.w + 2); area += (int64_t)(c.w + 2) * (c.h + 2); }
  int64_t root = (int64_t)sqrtl((long double)area);  // math.isqrt
  while (root * root > area) root--;
  while ((root + 1) * (root + 1) <= area) root++;
  int64_t want = std::max(widest, root), width = 1;
  while (width < want) width *= 2;
  std::map<int, std::pair<int, int>> placed;
  int64_t height;
  for (;;) {
    int64_t x = 0, y = 0, row = 0;
    placed.clear();
    for (auto &c : cells) {
      if (x + c.w + 2 > width) { x = 0; y += row; row = 0; }
      placed[c.index] = {(int)x + 1, (int)y + 1};
      x += c.w + 2;
      row = std::max<int64_t>(row, c.h + 2);
    }
    height = y + row;
    if (height <= width) break;
    width *= 2;
  }
  Baked out;
  out.w = (int)width;
  out.h = (int)height;
  auto paint = [&](const Cell &c) {  // the cell and a gutter of its repeated edge texels
    auto [px, py] = placed[c.index];
    for (int v = -1; v <= c.h; v++)
      for (int u = -1; u <= c.w; u++) {
        uint16_t t = c.c[(size_t)std::max(0, std::min(c.h - 1, v)) * c.w + std::max(0, std::min(c.w - 1, u))];
        uint8_t *o = &out.rgb[((size_t)(py + v) * width + px + u) * 3];
        o[0] = (uint8_t)((t >> 8 & 15) * 17); o[1] = (uint8_t)((t >> 4 & 15) * 17); o[2] = (uint8_t)((t & 15) * 17);
      }
  };
  out.rgb.assign((size_t)width * height * 3, 0);
  for (auto &c : cells) paint(c);
  double scale = (double)(1 << base.shift);
  for (size_t index = 0; index < geo.surfaces.size(); index++) {
    const auto &sf = geo.surfaces[index];
    if (sf.num_verts < 3) continue;
    const auto &bs = base.surfaces[index];
    int64_t lo, hi;
    py_slice((int64_t)geo.verts.size(), sf.vert_id, (int64_t)sf.vert_id + sf.num_verts, lo, hi);
    for (int64_t k = lo; k < hi; k++) {
      int t = geo.verts[k].second;
      if (t >= (int)geo.p2.size()) throw std::runtime_error("texture point out of range");
      double u = geo.p2[t][0], v = geo.p2[t][1], left = bs.left, top = bs.top;
      if (!(bs.width * bs.height)) u = v = left = top = 0;
      out.uv.push_back((float)((placed[(int)index].first + (u * (sf.tsx + 1) + left) / scale + .5) / width));
      out.uv.push_back((float)((placed[(int)index].second + (v * (sf.tsy + 1) + top) / scale + .5) / height));
    }
  }
  out.crc_rgb = crc32_of(out.rgb);
  out.crc_uv = crc32_of(std::vector<uint8_t>((const uint8_t *)out.uv.data(), (const uint8_t *)(out.uv.data() + out.uv.size())));
  // The lights the game animates, as the importer packs them for the viewer (little-endian): light and cell counts
  // (2i); each cell's atlas rectangle (4H); per light flags, duration, state count (Ifi); per state its time, 16-bit
  // colour and entry count (f3H2xi), per entry a cell and the offset of its intensity map (2i); then the maps, a byte
  // per texel, each distinct map once.
  std::map<int, std::pair<int, int>> sizes;  // cells the game draws
  for (auto &c : cells) if (base.surfaces[c.index].width * base.surfaces[c.index].height) sizes[c.index] = {c.w, c.h};
  std::vector<int> used;  // surfaces in order of first use; the cell number is the position
  std::map<std::vector<uint8_t>, int32_t> offsets;
  std::vector<uint8_t> intensities, lights;
  int light_count = 0;
  auto put = [](std::vector<uint8_t> &v, const void *p, size_t n) { v.insert(v.end(), (const uint8_t *)p, (const uint8_t *)p + n); };
  for (auto *l : animated) {
    int64_t lo, hi;
    states_of(*l, lo, hi);
    std::vector<uint8_t> packed;
    bool any = false;
    for (int64_t si = lo; si < hi; si++) {
      const auto &s = base.states[si];
      std::vector<uint8_t> entries;
      int32_t count = 0;
      int64_t a, b;
      data_of(s, a, b);
      for (int64_t k = a; k < b; k++) {
        const auto &e = base.data[k];
        auto size = sizes.find(e.surface);
        if (e.start < 0 || size == sizes.end()) continue;
        size_t n = (size_t)size->second.first * size->second.second;
        if ((size_t)e.start + n > base.maps.size()) continue;
        std::vector<uint8_t> texels(base.maps.begin() + e.start, base.maps.begin() + e.start + n);
        if (texels.empty() || *std::max_element(texels.begin(), texels.end()) < 16) continue;  // the game adds nothing under 16
        auto off = offsets.find(texels);
        if (off == offsets.end()) {
          off = offsets.emplace(texels, (int32_t)intensities.size()).first;
          intensities.insert(intensities.end(), texels.begin(), texels.end());
        }
        auto at = std::find(used.begin(), used.end(), (int)e.surface);
        int32_t cell = (int32_t)(at - used.begin());
        if (at == used.end()) used.push_back(e.surface);
        put(entries, &cell, 4);
        put(entries, &off->second, 4);
        count++;
      }
      uint16_t c3[3] = {s.c[0], s.c[1], s.c[2]}, pad = 0;
      put(packed, &s.time, 4);
      put(packed, c3, 6);
      put(packed, &pad, 2);
      put(packed, &count, 4);
      packed.insert(packed.end(), entries.begin(), entries.end());
      any = any || count;
    }
    if (!any) continue;
    int32_t states = (int32_t)(hi - lo);
    put(lights, &l->flags, 4);
    put(lights, &l->duration, 4);
    put(lights, &states, 4);
    lights.insert(lights.end(), packed.begin(), packed.end());
    light_count++;
  }
  if (light_count) {
    int32_t head[2] = {light_count, (int32_t)used.size()};
    put(out.anim, head, 8);
    for (int surface : used) {
      uint16_t r[4] = {(uint16_t)placed[surface].first, (uint16_t)placed[surface].second, (uint16_t)sizes[surface].first, (uint16_t)sizes[surface].second};
      put(out.anim, r, 8);
    }
    out.anim.insert(out.anim.end(), lights.begin(), lights.end());
    out.anim.insert(out.anim.end(), intensities.begin(), intensities.end());
  }
  return out;
}
// viewer.js loadLightMap's stepping, after DarkStar's ITRInstance: each light loops through its states (a flicker
// light, flag 4, picks a state at random every states[1].time, weighted by how long each lasts; any other blends
// from each state's colour to the next one's), and colour x intensity is added to the 4-bit atlas, saturating.
// Blended on the CPU as the page does; only the changed cells are uploaded (the page uploads the whole atlas, which
// on CAMPAIGN is 7.5M texels a step).
struct LightAnim {
  struct Cell { int x, y, w, h; std::vector<int> lights; bool dirty = false; };
  struct State { float time; int c[3]; std::map<int, int32_t> maps; };  // cell -> intensity map offset
  struct Light { uint32_t flags; float duration; double time = 0; int state = -1, colour[3] = {0, 0, 0}; std::vector<State> states; };
  std::vector<Cell> cells;
  std::vector<Light> lights;
  std::vector<uint8_t> intensity, base;  // base: the atlas without them, RGB
  int width = 0;
  uint32_t rng = 1;
};
static bool parse_light_anim(const std::vector<uint8_t> &d, LightAnim &a) {
  size_t at = 0;
  auto need = [&](size_t n) { return at + n <= d.size(); };
  auto i32 = [&] { int32_t v; memcpy(&v, &d[at], 4); at += 4; return v; };
  auto u16 = [&] { uint16_t v; memcpy(&v, &d[at], 2); at += 2; return v; };
  if (!need(8)) return false;
  int lights = i32(), cells = i32();
  if (lights < 0 || cells < 0 || !need((size_t)cells * 8)) return false;
  for (int i = 0; i < cells; i++) { LightAnim::Cell c; c.x = u16(); c.y = u16(); c.w = u16(); c.h = u16(); a.cells.push_back(c); }
  for (int i = 0; i < lights; i++) {
    if (!need(12)) return false;
    LightAnim::Light l;
    l.flags = (uint32_t)i32();
    memcpy(&l.duration, &d[at], 4);
    at += 4;
    int states = i32();
    for (int s = 0; s < states; s++) {
      if (!need(16)) return false;
      LightAnim::State st;
      memcpy(&st.time, &d[at], 4);
      at += 4;
      for (int k = 0; k < 3; k++) st.c[k] = u16();
      at += 2;
      int entries = i32();
      if (entries < 0 || !need((size_t)entries * 8)) return false;
      for (int e = 0; e < entries; e++) {
        int cell = i32();
        int32_t offset = i32();
        if (cell < 0 || cell >= cells) return false;
        st.maps[cell] = offset;
        auto &ls = a.cells[cell].lights;
        if (std::find(ls.begin(), ls.end(), i) == ls.end()) ls.push_back(i);
      }
      l.states.push_back(std::move(st));
    }
    if (l.states.empty() || !(l.duration > 0) || ((l.flags & 4) && (l.states.size() < 2 || !(l.states[1].time > 0)))) return false;
    a.lights.push_back(std::move(l));
  }
  a.intensity.assign(d.begin() + at, d.end());
  for (auto &c : a.cells)
    for (int li : c.lights)
      for (auto &st : a.lights[li].states) {
        auto m = st.maps.find((int)(&c - a.cells.data()));
        if (m != st.maps.end() && (m->second < 0 || (size_t)m->second + (size_t)c.w * c.h > a.intensity.size())) return false;
      }
  return true;
}
// One step of `seconds`; px is the RGBA atlas (rows of a.width). True when a texel changed.
static bool step_light_anim(LightAnim &a, double seconds, std::vector<uint8_t> &px) {
  std::set<int> changed;
  for (auto &l : a.lights) {
    auto &states = l.states;
    int last = (int)states.size() - 1, index = 0;
    double mix = 0;
    l.time += seconds;
    while (l.time > l.duration) l.time -= l.duration;
    if (l.flags & 4) {
      if (l.state >= 0) {
        if (l.time < states[1].time) continue;
        l.time = fmod(l.time, states[1].time);
        a.rng = a.rng * 1103515245u + 12345u;  // ponytail: a fixed sequence in place of Math.random, so runs repeat
        double pick = (a.rng >> 8) / 16777216.0 * l.duration;
        index = -1;
        for (int n = 1; n <= last; n++) if (states[n].time > pick) { index = n - 1; break; }
        if (index < 0) index = last;
      }
    } else {
      while (index < last && l.time > states[index + 1].time) index++;
      double span = (index < last ? states[index + 1].time : l.duration) - states[index].time;
      mix = span ? (l.time - states[index].time) / span : 1;
    }
    const int *from = states[index].c, *to = states[index < last ? index + 1 : 0].c;
    int colour[3];
    for (int k = 0; k < 3; k++) colour[k] = (int)floor((from[k] + (to[k] - from[k]) * mix) / 256 + .5) & 255;
    if (index == l.state && !memcmp(colour, l.colour, sizeof colour)) continue;
    for (auto &[cell, off] : states[std::max(l.state, 0)].maps) changed.insert(cell);
    for (auto &[cell, off] : states[index].maps) changed.insert(cell);
    l.state = index;
    memcpy(l.colour, colour, sizeof colour);
  }
  for (int ci : changed) {
    auto &c = a.cells[ci];
    c.dirty = true;
    std::vector<std::pair<const int *, int32_t>> sources;
    for (int li : c.lights) {
      const auto &l = a.lights[li];
      auto m = l.states[l.state].maps.find(ci);
      if (m != l.states[l.state].maps.end() && (l.colour[0] || l.colour[1] || l.colour[2])) sources.push_back({l.colour, m->second});
    }
    for (int v = -1; v <= c.h; v++)  // one texel beyond each edge is the gutter, which repeats the edge
      for (int u = -1; u <= c.w; u++) {
        int s = std::max(0, std::min(c.w - 1, u)), t = std::max(0, std::min(c.h - 1, v));
        size_t src = ((size_t)(c.y + t) * a.width + c.x + s) * 3, dst = ((size_t)(c.y + v) * a.width + c.x + u) * 4;
        int rgb[3] = {a.base[src] / 17, a.base[src + 1] / 17, a.base[src + 2] / 17};
        for (auto &[colour, start] : sources) {
          int level = a.intensity[start + (size_t)t * c.w + s];
          if (level < 16) continue;
          for (int k = 0; k < 3; k++) rgb[k] += colour[k] * level >> 12;
        }
        for (int k = 0; k < 3; k++) px[dst + k] = (uint8_t)(std::min(15, rgb[k]) * 17);
      }
  }
  return !changed.empty();
}
struct MapTerrain {
  bool ok = false;
  TIndex index;
  TBlock block;
  double pos[3] = {0, 0, 0}, visible = 500, haze = 250;
  std::vector<std::string> names;  // the material list's slot names
  std::map<int, unsigned> tex;     // slot -> texture (0: missing, drawn magenta)
  unsigned list = 0;               // the tile's draw, compiled once and called per tile
};

// mode: 0 opaque, 1 keyed, 2 blended. cut: three's alphaTest (texels under it are dropped; 0 none). unlit: a shape's
// TS flags draw it without the sun (0x100 unshaded, 0x1000 transparent, 0x2000 translucent); add: translucent with an
// additive bitmap, which adds itself.
struct MapTex { unsigned id = 0; int mode = 0; float cut = 0; bool missing = false, blank = false, unlit = false, add = false, nofog = false; };
struct MapPart {
  std::string shape;  // lowercase stem
  bool interior = false, ok = false;
  dts::Model model;
  std::vector<float> v, uv, n;
  std::vector<uint32_t> idx;        // merged: one run per material, as the viewer draws
  std::vector<dts::Group> runs;
  std::vector<MapTex> tex;
};
// What a building's BSP says about seeing out (DarkStar's SimInteriorShape::renderLinks and ITRGeometry::getOutsideBits).
struct Shell {
  float box[6];
  std::vector<std::array<float, 4>> planes;
  std::vector<dts::Dig::Node> nodes;
  int solid = 0;
  std::vector<uint8_t> outside;  // per empty leaf: the faces of the box seen from it (0x80 >> face); 0 sees nothing out
};
struct MapObject {
  std::string name, cls, shape, datablock, file;  // file: an interior's placed .dis (name.N.dis: the mission's lit instance)
  bool interior = false, container = true;
  bool npc = false;                   // an RPG town bot, player or AI player: the NPCs switch hides it
  std::shared_ptr<Shell> shell;       // an unlinked building's BSP, for the camera closed inside it
  std::shared_ptr<Shell> shelter;     // what keeps rain and snow out (pack_shelter): any building's; a linked one's box alone
  int inside = -1;                    // the building whose box holds this object's whole box (its container), else -1
  double lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};  // world box
  int entity = 0, part = -1;
  double m[16], rot[3] = {0, 0, 0};  // rot: the mission's DarkStar Euler rotation
  Baked lm;                           // a building's lightmap atlas (lm.w 0: none, drawn sun-lit)
  std::string light_from;             // the .dis it was baked from
  char light_mode = 0;                // m: the mission's relit instance, s: own lighting + sun, b: own lighting (linked)
  unsigned light_tex = 0;
  bool spin = false;                  // an item that rotates: 3 rad/s about up (Item::clientProcess)
  int clip = -1;                      // its shape's "power" sequence in MapScene::clips (StaticShape::onPower)
  std::shared_ptr<LightAnim> anim;    // its lights the game animates, stepping lm_px (the atlas as uploaded)
  std::vector<uint8_t> lm_px;
  bool lm_dirty = false;
};
struct MapSun { double azimuth = 0, incidence = 45, intensity[3] = {.6, .6, .6}, ambient[3] = {.4, .4, .4}; };
// import_mission's sky: sixteen panels of the sky material list's textures (slot -1: no panel) with caps coloured from
// the first texture's corners, or a plain colour when the list cannot be read.
struct MapImage { int w = 0, h = 0; std::vector<unsigned char> px; unsigned id = 0; };  // RGBA until uploaded
struct MapSky {
  bool textured = false;
  int color[3] = {128, 140, 150}, top[3] = {0, 0, 0}, bottom[3] = {0, 0, 0};
  double size = 600, feature = 0;
  double visible = 0;            // another mission's sky: that mission's visible distance (0: the open map's)
  std::string key;               // tells the Sky list's skies apart (load_mission)
  int slot[16];                  // index into images, -1 none
  std::vector<MapImage> images;  // the material list's textures in order (w 0: the install lacks it)
};
struct MapPlanet { MapImage image; double azimuth, incidence, size, distance, intensity[3]; bool flare; };
// A point light: a type-2 SimLight, or an item whose datablock glows (Item::getLight, pulse: its period, s). fixed:
// isStatic, already in the bakes, so it lights shapes only.
struct MapLight { double pos[3], range, color[3]; bool fixed = false; double pulse = 0; };
struct MapScene {
  bool on = false;
  std::string path, name;
  MapFiles files;
  MisPal pal;
  bool night = false;  // its palette is a world's night one (lush.night.ppl): the Terrain list's other worlds take theirs
  std::vector<std::string> volumes, warnings;
  std::vector<MapObject> objects;
  std::vector<std::array<double, 16>> views;
  bool view_fallback = false;  // no observer drop points: a view above the objects (the importer uses the terrain top)
  std::vector<MapPart> parts;
  MapTerrain terrain;
  MapSun sun;
  MapSky sky;
  int haze[3] = {128, 140, 150};  // the palette's haze colour, else the first sky texture's bottom-left texel, else the sky colour
  bool stars = false;
  double star_colors[3][3] = {{1, 1, 1}, {.5, .5, .5}, {.25, .25, .25}};
  std::vector<MapPlanet> planets;
  std::vector<MapImage> flare;  // lensflare.dml's first six bitmaps, when a planet asks for a flare (else empty)
  // The mission's first Snowfall, when it shows (suspendRendering "false"): rain or snow, intensity 0-1, wind.
  // drops: x, y, z of each, moved by the tick and wrapped around the eye as drawn.
  struct Weather { bool on = false, rain = false; double intensity = 0, wind[3] = {0, 0, 0}; std::vector<float> drops; } weather;
  // An RPG mission's named zones (import_t1_map.rpg_places): kind (TOWN, PROTECTED, DUNGEON...), name and where
  // players land, viewer axes. zone: the one the panel last stepped to (-1 none).
  struct Zone { std::string kind, name; double pos[3]; };
  std::vector<Zone> zones;
  int zone = -1;
  bool npcs = true;  // the page's NPCs switch, on
  // The Sky, Weather and Terrain lists' choices (scan_lists, show_sky...): -1 the map's own, weather -2 none, terrain
  // a T1 world (0-5). list_open: the list dropped down in the panel (1 sky, 2 weather, 3 terrain).
  int sky_pick = -1, weather_pick = -1, terrain_pick = -1, list_open = 0;
  MapSky own_sky;  // the map's own while another shows
  int own_haze[3] = {0, 0, 0};
  bool probe = false;  // a swapped sky's haze to measure before the next frame (probe_haze)
  Weather own_weather;  // without drops
  struct TileSets {
    bool built = false;
    std::vector<std::string> file[6];          // each world's tile files in .dml order (none: the install lacks the world)
    std::vector<std::array<int, 4>> corners[6];
    std::map<int, std::pair<int, int>> stock;  // terrain slot -> (world, tile)
    std::map<int, std::vector<std::array<float, 3>>> palette[6];  // type_palettes, per world once needed
    bool paletted[6] = {};
    MisPal pal[6];                             // each world's own palette, for its classic bitmaps (world_texture)
    bool pal_read[6] = {};
    std::set<int> swapped;                     // slots showing another world (same texture id: the terrain's draw is compiled)
  } tiles;
  double flare_eye[3] = {NAN, NAN, NAN};  // where the flare's line of sight was last tested, and whether it was blocked
  bool flare_blocked = false;
  std::vector<MapLight> lights;
  // A shape's baked "power" sequence: its own geometry (animate_t1's), whose vertices step through the frames, drawn
  // with the part's textures; IFL tracks keep the IFL keys in range of the part's slots. Placements share it.
  struct Clip { int part; dts::Clip c; std::vector<float> v, uv, n; std::vector<uint32_t> idx; std::vector<dts::Group> groups; std::vector<int> slot; };
  std::vector<Clip> clips;
  struct Px { int w = 0, h = 0; std::vector<unsigned char> px; };
  std::map<int, Px> terrain_px;  // decoded terrain textures by slot, until uploaded
  size_t triangles = 0;
  double ground = 0, lo[2] = {0, 0}, hi[2] = {0, 0};  // the lowest object (viewer y) and the objects' x/z bounds
  int view = 0;
  double speed = 40, fov = 90;  // the map page's start speed and field of view
  bool fog = true, animate = true;  // the page's Fog and Lights (building lights that change) switches, both on
  bool invert_x = false, invert_y = false;  // the page's Invert horizontal / vertical (mouse look)
  int closed = -1;                  // the building the last frame's camera was shut inside (closed_in)
  double clock = 0, light_time = 0;  // seconds since the map opened; building light time not yet stepped
} M;

// import_t1_map.bitmap_attributes: a PBMP's head flags (BMA_*: 1 transparent, 4 translucent, 16 additive), else 0.
static uint32_t pbmp_attributes(const std::vector<uint8_t> &d) {
  if (d.size() < 4 || memcmp(d.data(), "PBMP", 4)) return 0;
  uint32_t flags = 0;
  for (size_t o = 8; o + 8 <= d.size();) {
    size_t n = le32(&d[o + 4]), len = std::min(n, d.size() - (o + 8));
    if (!memcmp(&d[o], "head", 4)) {  // a later head chunk replaces an earlier one, as the dict keeps
      flags = 0;
      for (size_t k = 16; k < std::min<size_t>(20, len); k++) flags |= (uint32_t)d[o + 8 + k] << ((k - 16) * 8);
    }
    if (n > d.size()) break;
    o += 8 + n;
  }
  return flags;
}
// import_mission's texture(): NAME.png, else NAME.bmp, from the mission's files, in the mission's palette.
static unsigned char *map_texture(MapScene &s, const std::string &name, bool alpha, int *w, int *h) {
  const MisPal *was = mission_pal;
  mission_pal = &s.pal;
  unsigned char *px = nullptr;
  for (const char *ext : {".png", ".bmp"}) {
    std::vector<uint8_t> b;
    if (s.files.read(path_stem(name) + ext, b) && (px = decode_image(b, w, h, "", alpha))) break;
  }
  mission_pal = was;
  return px;
}
// Each drop anywhere in the box (the page's Math.random; a fixed sequence here, so captures repeat); none when off.
static void seed_drops(MapScene::Weather &w) {
  uint32_t state = 1;
  w.drops.resize(w.on ? (size_t)std::floor(w.intensity * (w.rain ? 2048 : 1024)) * 3 : 0);
  for (float &d : w.drops) {
    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
    d = (float)((state >> 8) / 16777216.0 * (w.rain ? 220 : 400));
  }
}
// The mission's objects, views and parts' geometry (no GL). Throws when the mission itself cannot be read. mode 1:
// only its sky (first texture decoded) and weather, for the lists' scan; 2: its sky decoded whole, for showing it.
static void load_mission(MapScene &s, const std::string &path, const std::string &base_dir, int mode = 0) {
  std::vector<uint8_t> bytes;
  if (!read_any(path, bytes)) throw std::runtime_error("cannot read " + path);
  MisNode root = parse_mission(loose_text(std::string(bytes.begin(), bytes.end())));  // read_text's newlines
  std::vector<MisItem> items;
  std::vector<std::string> groups;
  mis_walk(root, groups, items);
  s = MapScene();
  s.path = path;
  s.name = stem_of(path);
  // Install: a folder holding base/ means base/. Without one given, the nearest folder above the mission that holds
  // base/ (stock missions in base/missions, a mod's in Mod/missions), else missions/.. . A mission inside a zip (a
  // downloaded pack, which the importer does not read) searches above the zip, then above the library (the user's
  // choice: a pack kept outside an install uses the library's), else the zip's folder.
  size_t bar = path.find('|');
  std::string archive = bar == std::string::npos ? "" : path.substr(0, bar), member = bar == std::string::npos ? "" : path.substr(bar + 1);
  struct stat st;
  auto has_base = [&](const std::string &d) { return !d.empty() && stat((d + "/base").c_str(), &st) == 0 && S_ISDIR(st.st_mode); };
  std::string base = base_dir;
  auto search = [&](const std::string &from) {
    for (std::string d = from; base.empty() && !d.empty() && d != parent_of(d); d = parent_of(d))
      if (has_base(d)) base = d;
  };
  search(parent_of(archive.empty() ? path : archive));
  if (!archive.empty()) search(L.dir);
  // A zip with no install anywhere gets none: its own folder (often a folder of other packs) is not an install.
  if (base.empty() && archive.empty()) base = parent_of(parent_of(path));
  if (has_base(base)) base += "/base";
  std::string mdir = archive.empty() ? parent_of(path) : "";  // a zip's own folders are s.files.inner
  s.files.base = base;
  s.files.folders = {mdir, parent_of(mdir), base + "/missions", base};
  auto dir_of = [](const std::string &m) { size_t i = m.rfind('/'); return i == std::string::npos ? std::string() : m.substr(0, i); };
  std::string own = lower(dir_of(member));  // the mission's folder inside its zip (case as Windows extracts it)
  if (!archive.empty()) {
    s.files.folders.erase(s.files.folders.begin(), s.files.folders.begin() + (base.empty() ? 4 : 2));
    std::string up = own.empty() ? "\x01" : dir_of(own);  // a root member has no parent folder
    s.files.inner.resize(2);
    for (auto &e : zip_index(archive).entries) {
      std::string d = lower(dir_of(e.name));
      if (d == own || d == up) s.files.inner[d == own ? 0 : 1][lower(base_of(e.name))] = archive + "|" + e.name;
    }
  }
  if (!base.empty()) s.files.index_base();
  auto first = [&](const char *cls) -> const MisNode * { for (auto &it : items) if (it.node->cls == cls) return it.node; return nullptr; };
  for (auto &it : items)
    if (it.node->cls == "simvolume" && !it.node->get("filename").empty()) {
      std::string v = s.files.find(it.node->get("filename"));
      if (v.empty()) { s.warnings.push_back("Volume not found: " + it.node->get("filename")); continue; }
      s.files.mount(v);
      s.volumes.push_back(base_of(v));
    }
  bool palette_haze = false;
  if (const MisNode *p = first("simpalette")) {  // read_palettes; an install with PNG textures ships none
    s.night = lower(p->get("filename")).find(".night.") != std::string::npos;
    std::vector<uint8_t> b;
    if (!p->get("filename").empty() && s.files.read(p->get("filename"), b) && read_pl98(b, s.pal.by_id) && b.size() >= 52 + 1028) {
      s.pal.first = le32(&b[52 + 1024]);
      int32_t at = (int32_t)le32(&b[16]);  // read_palettes: the haze index into the first palette
      if (at >= 0 && at < 256 && !s.pal.by_id.empty()) { for (int k = 0; k < 3; k++) s.haze[k] = b[52 + at * 4 + k]; palette_haze = true; }
    } else s.pal.by_id.clear();
  }
  const MisNode *terrain = first("simterrain");
  std::string ted = terrain ? terrain->get("tedfilename") : "";
  if (ted.empty()) s.warnings.push_back("Mission has no terrain");
  else if (!s.files.mounted.count(lower(base_of(ted)))) {  // missions mount their terrain volume by convention
    std::string v = s.files.find(path_stem(ted) + ".ted");
    if (!v.empty()) { s.files.mount(v); s.volumes.push_back(base_of(v)); }
  }
  // The sky, as import_mission: the sky material list's textures on sixteen panels (textures[n], default n % 2, -1
  // none) with caps from the first texture's corners; any failure leaves the plain sky colour. The haze: the
  // palette's, else the first texture's bottom-left texel, else the sky colour. key: where its files come from and
  // its fields, telling the Sky list's skies apart (the list's scan decodes the first texture only).
  {
    const MisNode *sky = first("sky");
    double c[3];
    if (sky && mis_floats(sky->get("skycolor"), c, 3))
      for (int k = 0; k < 3; k++) s.sky.color[k] = (int)std::nearbyint(std::max(0.0, std::min(1.0, c[k])) * 255);  // round(): half to even
    MapSky dome = s.sky;
    std::vector<uint8_t> b;
    bool ok = sky && sky->fields.count("dmlname") && s.files.read(sky->get("dmlname"), b);
    std::vector<std::string> names;
    if (ok) try { names = dml_names(b); } catch (const std::exception &) { ok = false; }
    ok = ok && !names.empty();
    // key: the bytes of its files (the page's key is its stored images), as CRCs and sizes; the palette's only when a
    // texture is a bitmap, which it may colour
    bool bitmap = false;
    if (ok) dome.key = s.files.bytes_id(sky->get("dmlname"));
    for (size_t i = 0; ok && i < names.size(); i++) {
      MapImage im;
      std::string id = s.files.bytes_id(path_stem(names[i]) + ".png");
      if (id.empty() && !(id = s.files.bytes_id(path_stem(names[i]) + ".bmp")).empty()) bitmap = true;
      dome.key += id.empty() ? "|" : id;
      unsigned char *px = mode == 1 && i ? nullptr : map_texture(s, names[i], false, &im.w, &im.h);
      if (px) { im.px.assign(px, px + (size_t)im.w * im.h * 4); free(px); }
      else im.w = im.h = 0;
      dome.images.push_back(std::move(im));
    }
    ok = ok && dome.images[0].w > 0;
    for (int slot = 0; ok && slot < 16; slot++) {
      double v = slot % 2;
      std::string key = "textures[" + std::to_string(slot) + "]";
      if (sky->fields.count(key) && !py_number(sky->get(key.c_str()), &v, true)) ok = false;
      int n = (int)names.size();
      dome.slot[slot] = v < 0 ? -1 : (int)(((long)v % n + n) % n);
      dome.key += "|" + std::to_string(dome.slot[slot]);
    }
    ok = ok && (!sky->fields.count("size") || py_number(sky->get("size"), &dome.size)) &&
         (!sky->fields.count("featureposition") || py_number(sky->get("featureposition"), &dome.feature));
    if (ok) {
      const MapImage &im = dome.images[0];
      auto px = [&](int x, int y, int *out) { for (int k = 0; k < 3; k++) out[k] = im.px[((size_t)y * im.w + x) * 4 + k]; };
      px(0, 0, dome.top);
      px(im.w - 1, im.h - 1, dome.bottom);
      if (!palette_haze) px(0, im.h - 1, s.haze);
      dome.textured = true;
      char f[96];
      snprintf(f, sizeof f, "|%.17g|%.17g", dome.size, dome.feature);
      dome.key += f;
      const MisNode *pal = first("simpalette");
      if (bitmap && pal) dome.key += s.files.bytes_id(pal->get("filename"));
      s.sky = std::move(dome);
    } else if (!palette_haze) std::copy(s.sky.color, s.sky.color + 3, s.haze);
  }
  // Rain or snow: the first Snowfall, shown only when the mission says suspendRendering "false".
  if (const MisNode *fall = first("snowfall"); fall && lower(fall->get("suspendrendering")) == "false" && fall->fields.count("intensity")) {
    auto &w = s.weather;
    w.on = py_number(fall->get("intensity"), &w.intensity) && mis_floats(fall->get("wind", "0 0 0"), w.wind, 3);
    w.intensity = std::max(0.0, std::min(1.0, w.intensity));
    w.rain = lower(fall->get("rain")) == "true";
    seed_drops(w);
  }
  if (mode) {  // the Sky list's scan or a chosen sky: the dome and weather are all it needs, and the dome's shape
    if (terrain) s.terrain.visible = atof(terrain->get("visibledistance", "500").c_str());
    else s.terrain.visible = 0;  // no terrain: the open map's visible distance
    return;
  }
  if (!ted.empty()) {  // the index, its block (or a stitched grid of blocks), the material list, each used slot's texture
    MapTerrain &t = s.terrain;
    try {
      auto need = [&](const std::string &name) {
        std::vector<uint8_t> b;
        if (!s.files.read(name, b)) throw std::runtime_error("Required map resource missing: " + lower(base_of(name)));
        return b;
      };
      t.index = read_terrain_index(need(ted));
      auto block_file = [&](int n) { return read_terrain_block(need(path_stem(ted) + "#" + std::to_string(n) + ".dtb")); };
      if (std::set<int32_t>(t.index.block_map.begin(), t.index.block_map.end()).size() == 1) t.block = block_file(t.index.block_map[0]);
      else {  // drawn once, as one big block
        t.block = stitch_terrain(t.index, block_file);
        t.index.columns = t.index.rows = 1;
      }
      t.names = dml_names(need(t.index.material_list));
      if (!mis_floats(terrain->get("position", "0 0 0"), t.pos, 3)) throw std::runtime_error("bad terrain position");
      t.visible = atof(terrain->get("visibledistance", "500").c_str());
      t.haze = atof(terrain->get("hazedistance", "250").c_str());
      t.ok = true;
    } catch (const std::exception &e) {
      s.warnings.push_back(std::string("Terrain not drawn: ") + e.what());  // the importer stops here
      t = MapTerrain();
    }
    std::set<int> slots;
    for (size_t i = 1; t.ok && i < t.block.pairs.size(); i += 2) if (t.block.pairs[i] != 0xffff) slots.insert(t.block.pairs[i]);
    for (int slot : slots) {
      int w, h;
      unsigned char *px = slot < (int)t.names.size() ? map_texture(s, t.names[slot], false, &w, &h) : nullptr;
      if (px) { s.terrain_px[slot] = {w, h, std::vector<unsigned char>(px, px + (size_t)w * h * 4)}; free(px); }
      else s.warnings.push_back("Missing terrain texture: " + (slot < (int)t.names.size() ? t.names[slot] : "slot " + std::to_string(slot)));
    }
  }
  // Datablock -> shape: every script in the base volumes, then loose under base, then a mod's beside its missions.
  std::map<std::string, Datablock> blocks, mod_blocks;
  for (auto &n : s.files.index->order)
    if (ends_with_ci(n, ".cs")) {
      std::vector<uint8_t> b;
      auto &e = s.files.index->all.at(n);
      if (read_zip_at(e.first, e.second, b)) scan_datablocks(std::string(b.begin(), b.end()), blocks);
    }
  std::vector<std::string> loose, scripts;
  if (!base.empty()) scan_dir(base, 0, loose);
  for (auto &f : loose) if (ends_with_ci(f, ".cs")) scripts.push_back(f);
  auto parts_of = [](const std::string &p) {  // pathlib sorts by lowercase components
    std::vector<std::string> v;
    std::string n = norm_path(p);
    for (size_t a = 0, b; a <= n.size(); a = b + 1) { b = n.find('/', a); if (b == std::string::npos) b = n.size(); v.push_back(n.substr(a, b - a)); }
    return v;
  };
  std::sort(scripts.begin(), scripts.end(), [&](const std::string &a, const std::string &b) { return parts_of(a) < parts_of(b); });
  for (auto &f : scripts) { std::vector<uint8_t> b; if (read_plain(f, b)) scan_datablocks(std::string(b.begin(), b.end()), blocks); }
  std::string nb = norm_path(base), nm = norm_path(mdir);
  if (!archive.empty() || (nm != nb && nm.compare(0, nb.size() + 1, nb + "/") != 0)) {  // a mod's (a zip is never base)
    std::vector<std::string> mod;
    if (lower(base_of(archive.empty() ? mdir : own)) == "missions") {
      std::vector<std::string> all;
      if (archive.empty()) {
        // Classic mods (Tribes RPG) pack their scripts in volumes beside missions/: every .cs member of the mod
        // folder's volumes and zips, in name order, then the mod folder's loose .cs, then scripts/ below.
        const std::string root = parent_of(mdir);
        for (auto &[k, p] : s.files.files(root))
          if (ends_with_ci(k, ".vol") || ends_with_ci(k, ".zip")) {
            const Zip &z = zip_index(p);
            for (size_t e = 0; z.ok && e < z.entries.size(); e++)
              if (ends_with_ci(z.entries[e].name, ".cs")) {
                std::vector<uint8_t> b;
                if (read_zip_at(p, (int)e, b)) scan_datablocks(std::string(b.begin(), b.end()), mod_blocks);
              }
          }
        for (auto &[k, p] : s.files.files(root)) if (ends_with_ci(k, ".cs")) mod.push_back(p);
        scan_dir(root + "/scripts", 12, all);  // depth 12: this folder only
      }
      else {  // the same folder inside the zip
        std::string scripts_dir = lower(dir_of(own).empty() ? "scripts" : dir_of(own) + "/scripts");
        for (auto &e : zip_index(archive).entries) if (lower(dir_of(e.name)) == scripts_dir) all.push_back(archive + "|" + e.name);
      }
      std::vector<std::string> sub;  // sorted apart from the mod folder's own, as the importer's two globs
      for (auto &f : all) if (ends_with_ci(f, ".cs")) sub.push_back(f);
      std::sort(sub.begin(), sub.end(), [&](const std::string &a, const std::string &b) { return parts_of(a) < parts_of(b); });
      mod.insert(mod.end(), sub.begin(), sub.end());
    }
    std::vector<std::string> here;
    for (auto &[k, p] : archive.empty() ? s.files.files(mdir) : s.files.inner[0]) if (ends_with_ci(k, ".cs")) here.push_back(p);
    std::sort(here.begin(), here.end(), [&](const std::string &a, const std::string &b) { return parts_of(a) < parts_of(b); });
    mod.insert(mod.end(), here.begin(), here.end());
    for (auto &f : mod) { std::vector<uint8_t> b; if (read_any(f, b)) scan_datablocks(std::string(b.begin(), b.end()), mod_blocks); }
    for (auto &[k, v] : mod_blocks) blocks[k] = v;
  }
  std::map<std::string, std::string> shapes;
  for (auto &[k, v] : blocks) if (!v.shape.empty()) shapes[k] = v.shape;
  // import_t1_map.rpg_places (Mods/RPG scripts/zone.cs InitZones, Ai.cs InitTownBots): each named zone at its drop
  // points' mean when that lies in the box its first two markers span (x and y), else at the markers' mean; the
  // sound and water zones are not places. Each TownBots group with a marker and a RACE becomes a StaticShape of
  // datablock RACE + "TownBot" at the marker, as the game spawns them; they follow the mission's own nodes.
  std::deque<MisNode> bot_nodes;  // stable addresses for the items that point at them
  std::vector<MisItem> placed = items;
  for (auto &it : items) {
    const MisNode &g = *it.node;
    if (g.cls != "simgroup" || it.groups.empty()) continue;
    std::vector<const MisNode *> markers;
    std::map<std::string, std::string> words;  // a child group "WORD rest": WORD upper -> rest (a later one wins)
    for (auto &k : g.kids) {
      if (k.cls == "marker" && k.fields.count("position")) markers.push_back(&k);
      if (k.cls == "simgroup") {
        size_t sp = k.name.find(' ');
        std::string head = k.name.substr(0, sp);
        for (auto &c : head) c = (char)toupper((unsigned char)c);
        words[head] = sp == std::string::npos ? "" : k.name.substr(sp + 1);
      }
    }
    auto strip = [](std::string t) {
      size_t a = t.find_first_not_of(" \t\r\n"), b = t.find_last_not_of(" \t\r\n");
      return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
    };
    const std::string &parent = it.groups.back();
    if (parent == "zones" && g.name.find(' ') != std::string::npos && !markers.empty()) {
      std::string kind = g.name.substr(0, g.name.find(' ')), name = strip(g.name.substr(g.name.find(' ') + 1));
      for (auto &c : kind) c = (char)toupper((unsigned char)c);
      if (kind == "WATER" || kind == "MUSIC" || kind == "ENTERSOUND" || kind == "EXITSOUND" || kind == "AMBIENTSOUND") continue;
      std::vector<std::array<double, 3>> drops, corners;
      bool good = true;
      for (auto &k : g.kids)
        if (k.cls == "simgroup" && lower(k.name) == "droppoints")
          for (auto &d : k.kids)
            if (d.cls == "marker" && d.fields.count("position")) { std::array<double, 3> v; good = good && mis_floats(d.get("position"), v.data(), 3); drops.push_back(v); }
      for (size_t i = 0; i < markers.size() && i < 2; i++) { std::array<double, 3> v; good = good && mis_floats(markers[i]->get("position"), v.data(), 3); corners.push_back(v); }
      if (!good) { s.warnings.push_back("Zone " + g.name + ": bad position"); continue; }  // the importer stops here
      auto mean = [](const std::vector<std::array<double, 3>> &v) {
        std::array<double, 3> a = {0, 0, 0};
        for (auto &p : v) for (int k = 0; k < 3; k++) a[k] += p[k];
        for (int k = 0; k < 3; k++) a[k] /= v.size();
        return a;
      };
      std::array<double, 3> point = drops.empty() ? mean(corners) : mean(drops);
      if (!drops.empty() && corners.size() == 2)
        for (int k = 0; k < 2; k++)
          if (point[k] < std::min(corners[0][k], corners[1][k]) || point[k] > std::max(corners[0][k], corners[1][k])) { point = mean(corners); break; }
      MapScene::Zone z{kind, name, {point[0], point[2], -point[1]}};  // placement(): file (x, y, z up) as viewer (x, z, -y)
      s.zones.push_back(z);
    } else if (parent == "townbots" && !markers.empty() && words.count("RACE") && !words["RACE"].empty()) {
      MisNode b;
      b.cls = "staticshape";
      b.name = words.count("NAME") && !words["NAME"].empty() ? words["NAME"] : g.name;
      b.fields["datablock"] = strip(words["RACE"]) + "TownBot";
      b.fields["position"] = markers[0]->get("position");
      b.fields["rotation"] = markers[0]->get("rotation", "0 0 0");
      bot_nodes.push_back(std::move(b));
      MisItem item{&bot_nodes.back(), it.groups};
      item.groups.push_back(lower(g.name));
      placed.push_back(item);
    }
  }
  std::set<std::string> shapeless;  // town bots whose datablock names no shape: the mod's scripts are not beside it
  for (size_t i = items.size(); i < placed.size(); i++)
    if (!shapes.count(lower(placed[i].node->get("datablock")))) shapeless.insert(placed[i].node->get("datablock"));
  // Objects and views, as import_mission's loop.
  for (size_t entity = 0; entity < placed.size(); entity++) {
    const MisNode &n = *placed[entity].node;
    if (!n.fields.count("position") || n.cls == "simterrain") continue;
    double p[3], r[3] = {0, 0, 0}, m[16];
    if (!mis_floats(n.get("position"), p, 3) || !mis_floats(n.get("rotation", "0 0 0"), r, 3)) {
      s.warnings.push_back("Skipped " + n.cls + " " + n.name + ": bad position or rotation");  // the importer stops here
      continue;
    }
    mis_placement(p, r, m);
    if (n.cls == "simlight") {  // a point light (TS::Light type 2); static ones are already in the baked lightmaps
      MapLight l;
      char *end;
      std::string range = n.get("range", "0");
      l.range = strtod(range.c_str(), &end);
      if (n.get("type") == "2" && end != range.c_str() && l.range > 0) {
        if (!mis_floats(n.get("color", "1 1 1"), l.color, 3)) { s.warnings.push_back("Light " + n.name + ": bad colour"); continue; }  // the importer stops
        std::copy(m + 12, m + 15, l.pos);
        l.fixed = lower(n.get("isstatic")) == "true";
        s.lights.push_back(l);
      }
      continue;
    }
    if (n.cls == "marker") {
      const auto &g = placed[entity].groups;
      if (std::find(g.begin(), g.end(), "observerdroppoints") != g.end()) { std::array<double, 16> a; std::copy(m, m + 16, a.begin()); s.views.push_back(a); }
      continue;
    }
    if (n.cls == "droppoint") {  // Starsiege vehicle drop points: about a HERC's cockpit height
      double up[3] = {p[0], p[1], p[2] + 8};
      mis_placement(up, r, m);
      std::array<double, 16> a;
      std::copy(m, m + 16, a.begin());
      s.views.push_back(a);
      continue;
    }
    MapObject o;
    if (n.cls == "interiorshape") {  // re.sub(r'(\.\d+)?\.dis$', '', filename, flags=re.I)
      std::string f = n.get("filename");
      if (ends_with_ci(f, ".dis")) {
        f.resize(f.size() - 4);
        size_t dot = f.rfind('.');
        if (dot != std::string::npos && dot + 1 < f.size() && f.find_first_not_of("0123456789", dot + 1) == std::string::npos) f.resize(dot);
      }
      o.shape = f;
      o.interior = true;
      o.file = n.get("filename");
      std::string c = lower(n.get("iscontainer"));
      o.container = !(c == "0" || c == "false");  // SimInteriorShape: a container unless the mission says otherwise
    } else {
      auto it = shapes.find(lower(n.get("datablock")));
      o.shape = it != shapes.end() && !it->second.empty() ? it->second : path_stem(n.get("shapefile"));
    }
    if (o.shape.empty()) continue;
    o.name = !n.get("name").empty() ? n.get("name") : !n.name.empty() ? n.name : o.shape;
    o.cls = n.cls;
    o.datablock = n.get("datablock");
    o.entity = (int)entity;
    o.npc = entity >= items.size() || n.cls == "player" || n.cls == "aiplayer";
    std::copy(m, m + 16, o.m);
    std::copy(r, r + 3, o.rot);
    if (n.cls == "item") {
      o.spin = lower(n.get("rotates")) == "true";
      auto it = blocks.find(lower(o.datablock));
      if (it != blocks.end() && it->second.light) {  // Item::getLight
        const Datablock &g = it->second;
        MapLight l;
        std::copy(m + 12, m + 15, l.pos);
        l.range = g.radius;
        for (int k = 0; k < 3; k++) l.color[k] = k < (int)g.color.size() ? g.color[k] : 0;  // ponytail: the page reads a short colour as three's hex
        if (g.type == 2) l.pulse = g.time;
        s.lights.push_back(l);
      }
    }
    s.objects.push_back(o);
  }
  // The sun, as import_mission: a shadow-casting planet, else a directional SimLight shining along its aim. Every
  // light's ambient is added to the scene's (SimLightSet::getSceneLighting), the directional one's only with a planet.
  {
    const MisNode *planet = nullptr, *light = nullptr;
    for (auto &it : items) {
      if (!planet && it.node->cls == "planet" && lower(it.node->get("castshadows")) == "true") planet = it.node;
      if (!light && it.node->cls == "simlight" && it.node->get("type") == "1") light = it.node;
    }
    auto number = [](const std::string &t, double fallback) {  // float(): a number with spaces around it
      char *end;
      double v = strtod(t.c_str(), &end);
      while (*end && space_char(*end)) end++;
      return end == t.c_str() || *end ? fallback : v;
    };
    MapSun &sun = s.sun;
    std::vector<std::array<double, 3>> ambient;
    for (auto &it : items)
      if (it.node->cls == "simlight" && (planet || it.node != light)) {
        std::array<double, 3> a;
        if (mis_floats(it.node->get("ambient", "0 0 0"), a.data(), 3)) ambient.push_back(a);
        else s.warnings.push_back("Light " + it.node->name + ": bad ambient");  // the importer stops here
      }
    std::string intensity = ".6 .6 .6", amb = ".4 .4 .4";
    if (planet) {
      sun.azimuth = number(planet->get("azimuth", "0"), 0);
      sun.incidence = number(planet->get("incidence", "45"), 45);
      intensity = planet->get("intensity", "0.6 0.6 0.6");
      amb = planet->get("ambient", "0.4 0.4 0.4");
    } else if (light) {
      double a[3] = {0, 0, -1};
      if (!mis_floats(light->get("aim", "0 0 -1"), a, 3)) s.warnings.push_back("Sun: bad aim");
      double len = std::hypot(a[0], a[1], a[2]);
      sun.azimuth = a[0] || a[1] ? atan2(-a[1], -a[0]) * (180.0 / M_PI) - 90 : 0;
      sun.incidence = asin(std::max(-1.0, std::min(1.0, -a[2] / (len ? len : 1)))) * (180.0 / M_PI);
      intensity = light->get("color", "0.6 0.6 0.6");
      amb = light->get("ambient", "0.4 0.4 0.4");
    }
    if (!mis_floats(intensity, sun.intensity, 3) || !mis_floats(amb, sun.ambient, 3)) {
      s.warnings.push_back("Sun: bad intensity or ambient");
      sun = MapSun();
    }
    for (auto &a : ambient) for (int k = 0; k < 3; k++) sun.ambient[k] += a[k];
  }
  // Each distinct shape once: a DIS with its DML/DIG from the mission's files, or a DTS (export_model's pose).
  std::map<std::string, int> part_of;
  std::set<std::string> missing;
  for (auto &o : s.objects) {
    busy("Loading " + s.name + " shapes", &o - s.objects.data(), s.objects.size());
    std::string key = std::string(o.interior ? "i:" : "s:") + lower(o.shape);
    auto it = part_of.find(key);
    if (it == part_of.end()) {
      MapPart part;
      part.shape = lower(o.shape);
      part.interior = o.interior;
      std::vector<uint8_t> b;
      try {
        if (!s.files.read(o.shape + (o.interior ? ".dis" : ".dts"), b)) throw std::runtime_error("not found");
        if (o.interior) {
          auto read_named = [&](const std::string &name, std::vector<uint8_t> &out) { return s.files.read(name, out); };
          auto texture_size = [&](const std::string &png, int *w, int *h) {
            unsigned char *px = map_texture(s, png, false, w, h);
            free(px);
            return px != nullptr;
          };
          part.model = dts::interior(b, read_named, texture_size);
        } else part.model = dts::preview(dts::parse(b));
        part.ok = !part.model.vertices.empty();
      } catch (const std::exception &) {}
      if (!part.ok) missing.insert(std::string(o.interior ? "interior " : "shape ") + part.shape);
      it = part_of.emplace(key, (int)s.parts.size()).first;
      s.parts.push_back(std::move(part));
    }
    o.part = s.parts[it->second].ok ? it->second : -1;
    if (o.part >= 0) s.triangles += s.parts[o.part].model.indices.size() / 3;
  }
  for (auto &m : missing) s.warnings.push_back("No model for " + m);
  if (!shapeless.empty()) {  // the importer's order: after the missing models, before the unlit buildings
    std::string list;
    for (auto &d : shapeless) list += (list.empty() ? "" : ", ") + d;
    s.warnings.push_back("Town NPCs left out, no datablock for: " + list);
  }
  // import_mission power_animation: a powered shape's "power" sequence, which StaticShape::onPower plays on a powered
  // base (Tribes datablocks only); a shape it cannot read just stays still.
  std::map<int, int> clip_of;  // part -> clip, -1 none
  for (auto &o : s.objects) {
    if (o.part < 0 || o.interior || o.datablock.empty() || (o.cls != "staticshape" && o.cls != "sensor" && o.cls != "turret")) continue;
    auto it = clip_of.find(o.part);
    if (it == clip_of.end()) {
      busy("Loading " + s.name + " animations", &o - s.objects.data(), s.objects.size());
      int found = -1;
      try {
        std::vector<uint8_t> b;
        const MapPart &p = s.parts[o.part];
        if (s.files.read(o.shape + ".dts", b)) {
          dts::Model a = dts::animated(dts::parse(b), p.model, "power");
          if (!a.clips.empty()) {
            MapScene::Clip c;
            c.part = o.part;
            c.c = std::move(a.clips[0]);
            double slots = (double)p.model.material_textures.size();  // a remap to a slot the model lacks is dropped
            std::vector<std::vector<std::array<double, 3>>> ifl;
            for (auto &track : c.c.ifl) {
              std::vector<std::array<double, 3>> keys;
              for (auto &k : track) if (k[1] < slots && k[2] < slots) keys.push_back(k);
              if (!keys.empty()) ifl.push_back(std::move(keys));
            }
            c.c.ifl = std::move(ifl);
            c.uv.assign(a.uvs.begin(), a.uvs.end());
            c.idx = a.indices;
            c.groups = a.groups;
            found = (int)s.clips.size();
            s.clips.push_back(std::move(c));
          }
        }
      } catch (const std::exception &) {}
      it = clip_of.emplace(o.part, found).first;
    }
    o.clip = it->second;
  }
  // import_mission lightmap(): the mission's lit instance (name.N.dis), else the building's own .dis with the sun on
  // faces seen from outside; any failure tries the next, and none leaves the building sun-lit like a shape.
  double turn = (s.sun.azimuth + 90) * (M_PI / 180.0), climb = std::max(-89.0, std::min(89.0, s.sun.incidence)) * (M_PI / 180.0);
  const double toward[3] = {cos(climb) * cos(turn), cos(climb) * sin(turn), sin(climb)};  // file space
  std::set<std::string> unlit;
  for (auto &o : s.objects) {
    if (!o.interior || o.part < 0) continue;
    busy("Lighting " + s.name + " buildings", &o - s.objects.data(), s.objects.size());
    double rows[3][3];
    mis_rows(o.rot, rows);
    auto sunlight = [&](const double *n) {
      double sum = 0;
      for (int axis = 0; axis < 3; axis++) sum += (n[0] * rows[0][axis] + n[1] * rows[1][axis] + n[2] * rows[2][axis]) * toward[axis];
      double facing = (1 + sum) / 2;
      std::array<int, 3> c = {0, 0, 0};
      if (facing > 0)
        for (int k = 0; k < 3; k++) c[k] = std::min(15, (int)(std::max(0.0, s.sun.ambient[k] + s.sun.intensity[k] * facing) * 16));
      return c;
    };
    for (const std::string &candidate : {o.file, o.shape + ".dis"}) {
      try {
        auto need = [&](const std::string &name) {
          std::vector<uint8_t> b;
          if (!s.files.read(name, b)) throw std::runtime_error("missing " + name);
          return b;
        };
        dts::Dis dis = dts::read_dis(need(candidate));
        if (dis.lods.empty()) throw std::runtime_error("no detail levels");
        const dts::Dis::Lod *lod = &dis.lods[0];  // max(lods, key=min_pixels): the first of the largest
        for (auto &l : dis.lods) if (l.min_pixels > lod->min_pixels) lod = &l;
        auto name = [&](uint32_t offset) {
          size_t end = offset <= dis.names.size() ? dis.names.find('\0', offset) : std::string::npos;
          if (end == std::string::npos) throw std::runtime_error("bad name offset");
          return dis.names.substr(offset, end - offset);
        };
        dts::Dig geo = dts::read_dig(need(name(lod->geometry)));
        auto shell_of = [&](bool bsp) {  // the box, and the BSP with what each empty leaf sees of the box
          auto sh = std::make_shared<Shell>();
          std::copy(geo.box, geo.box + 6, sh->box);
          sh->solid = geo.solid;
          if (bsp) {
            sh->planes = geo.planes;
            sh->nodes = geo.nodes;
          }
          for (auto &[count, index] : geo.empty) sh->outside.push_back(count && index < geo.bits.size() ? geo.bits[index] & 0xfc : 0);
          return sh;
        };
        // import_mission shelter(): the first candidate whose geometry reads, lit or not; a linked building keeps
        // nothing but its box, so nothing falls inside it.
        // pack_shelter fails (and the next candidate is tried) when a reserved leaf or a PVS index is past its list.
        bool leaves_ok = (int)geo.empty.size() >= std::min(43, geo.solid + (int)geo.empty.size());
        for (auto &[count, index] : geo.empty) leaves_ok = leaves_ok && (!count || index < geo.bits.size());
        if (!o.shelter && leaves_ok) o.shelter = shell_of(!dis.linked);
        if (lod->light_state >= dis.lod_lights.size()) throw std::runtime_error("bad light state");
        std::string lit = name(dis.lod_lights[lod->light_state]);
        Lighting base = read_lighting(need(lit)), mission;
        bool relit = base.mission;
        if (relit) {  // name-<state><lod><light state>-<instance>.dil replaces maps of the building's own name-<...>.dil
          mission = std::move(base);
          size_t last = lit.rfind('-'), prev = last == std::string::npos || !last ? std::string::npos : lit.rfind('-', last - 1);
          std::string own = lit;
          if (prev != std::string::npos && last - prev > 1 &&
              std::all_of(lit.begin() + prev + 1, lit.begin() + last, [](char c) { return c >= '0' && c <= '9'; }))
            own = lit.substr(0, last) + ".dil";
          base = read_lighting(need(own));
        }
        if (!o.shell && !dis.linked && !geo.nodes.empty()) o.shell = shell_of(true);
        bool sun = !relit && !dis.linked;
        Baked b = bake_lightmap(geo, base, relit ? &mission : nullptr, sun ? std::function<std::array<int, 3>(const double *)>(sunlight) : nullptr);
        if (b.uv.size() / 2 != s.parts[o.part].model.vertices.size() / 3) continue;  // the model is of other geometry
        o.lm = std::move(b);
        o.light_from = candidate;
        o.light_mode = relit ? 'm' : sun ? 's' : 'b';
        break;
      } catch (const std::exception &) {}  // the interior readers are tolerant of stock files only: try the next
    }
    if (!o.lm.w) unlit.insert(lower(o.shape));
  }
  if (!unlit.empty()) {
    std::string list;
    for (auto &u : unlit) list += (list.empty() ? "" : ", ") + u;
    s.warnings.push_back("No lightmap, plain sun shading instead: " + list);
  }
  // Containers (SimContainer::isContained): an object whose world box lies wholly inside a container building's box
  // is that building's; the smallest such box wins. A building's box is its BSP box, anything else its vertices'.
  // ponytail: DarkStar's shape boxes are its bounds, here the vertices; and the building's PVS of its contents
  // (SimInteriorShapeDatabasePVS) is left out: all of a closed building's contents draw.
  for (auto &o : s.objects) {
    if (o.part < 0) continue;
    for (int k = 0; k < 3; k++) { o.lo[k] = 1e30; o.hi[k] = -1e30; }
    auto add = [&](double x, double y, double z) {
      double w[3];
      for (int k = 0; k < 3; k++) w[k] = o.m[k] * x + o.m[4 + k] * y + o.m[8 + k] * z + o.m[12 + k];
      for (int k = 0; k < 3; k++) { o.lo[k] = std::min(o.lo[k], w[k]); o.hi[k] = std::max(o.hi[k], w[k]); }
    };
    if (o.shell) {  // the box's corners, its z up as the drawn model's y, its y as -z
      const float *b = o.shell->box;
      for (int c = 0; c < 8; c++) add(b[c & 1 ? 3 : 0], b[c & 4 ? 5 : 2], -b[c & 2 ? 4 : 1]);
    } else {
      const auto &v = s.parts[o.part].model.vertices;
      for (size_t i = 0; i + 2 < v.size(); i += 3) add(v[i], v[i + 1], v[i + 2]);
    }
  }
  auto volume = [](const MapObject &o) { return (o.hi[0] - o.lo[0]) * (o.hi[1] - o.lo[1]) * (o.hi[2] - o.lo[2]); };
  for (auto &o : s.objects) {
    if (o.part < 0) continue;
    for (size_t b = 0; b < s.objects.size(); b++) {
      const MapObject &c = s.objects[b];
      if (&c == &o || !c.shell || !c.container) continue;
      bool held = true;
      for (int k = 0; k < 3; k++) held = held && c.lo[k] <= o.lo[k] && o.hi[k] <= c.hi[k];
      if (held && (o.inside < 0 || volume(c) < volume(s.objects[o.inside]))) o.inside = (int)b;
    }
  }
  {
    // Sky objects: the last star field's three colours; each planet that has a bitmap (suns and moons).
    for (auto &it : items) {
      const MisNode &n = *it.node;
      if (n.cls == "starfield") {
        s.stars = true;
        const char *fallback[3] = {"1 1 1", ".5 .5 .5", ".25 .25 .25"};
        for (int k = 0; k < 3; k++)
          if (!mis_floats(n.get(("colors[" + std::to_string(k) + "]").c_str(), fallback[k]), s.star_colors[k], 3)) mis_floats(fallback[k], s.star_colors[k], 3);
      }
      if (n.cls == "planet" && !n.get("filename").empty()) {
        MapPlanet p;
        unsigned char *px = map_texture(s, n.get("filename"), true, &p.image.w, &p.image.h);
        if (!px) { s.warnings.push_back("Missing planet bitmap: " + n.get("filename")); continue; }
        p.image.px.assign(px, px + (size_t)p.image.w * p.image.h * 4);
        free(px);
        bool good = py_number(n.get("azimuth", "0"), &p.azimuth) && py_number(n.get("incidence", "30"), &p.incidence) &&
                    py_number(n.get("size", "2000"), &p.size) && py_number(n.get("distance", "19000"), &p.distance) &&
                    mis_floats(n.get("intensity", "0 0 0"), p.intensity, 3);
        if (!good) { s.warnings.push_back("Planet " + n.name + ": bad field"); continue; }  // the importer stops
        p.flare = lower(n.get("uselensflare")) == "true";
        s.planets.push_back(std::move(p));
      }
    }
    // The six lens flare bitmaps, when a planet asks for a flare; all six or none.
    if (std::any_of(s.planets.begin(), s.planets.end(), [](const MapPlanet &p) { return p.flare; })) {
      std::vector<uint8_t> b;
      std::vector<std::string> names;
      if (s.files.read("lensflare.dml", b)) try { names = dml_names(b); } catch (const std::exception &) {}
      for (size_t i = 0; i < names.size() && i < 6; i++) {
        MapImage im;
        unsigned char *px = map_texture(s, names[i], true, &im.w, &im.h);
        if (!px) break;
        im.px.assign(px, px + (size_t)im.w * im.h * 4);
        free(px);
        s.flare.push_back(std::move(im));
      }
      if (s.flare.size() < 6) { s.flare.clear(); s.warnings.push_back("Lens flare bitmaps not found"); }
    }
  }
  if (!s.objects.empty()) {
    s.ground = INFINITY;
    s.lo[0] = s.lo[1] = INFINITY;
    s.hi[0] = s.hi[1] = -INFINITY;
    for (auto &o : s.objects) {
      s.ground = std::min(s.ground, o.m[13]);
      s.lo[0] = std::min(s.lo[0], o.m[12]); s.hi[0] = std::max(s.hi[0], o.m[12]);
      s.lo[1] = std::min(s.lo[1], o.m[14]); s.hi[1] = std::max(s.hi[1], o.m[14]);
    }
  }
  if (s.views.empty()) {  // training and some custom missions: look down on the placed objects
    s.view_fallback = true;
    double x = 0, y = 0, top = 0;
    if (const MisNode *c = first("missioncenterpos")) {
      x = atof(c->get("x", "0").c_str()) + atof(c->get("w", "0").c_str()) / 2;
      y = atof(c->get("y", "0").c_str()) + atof(c->get("h", "0").c_str()) / 2;
    }
    if (!s.objects.empty()) {
      x = y = 0;
      top = -INFINITY;
      for (auto &o : s.objects) { x += o.m[12]; y -= o.m[14]; top = std::max(top, o.m[13]); }
      x /= s.objects.size(); y /= s.objects.size();
    }
    if (s.terrain.ok) top = *std::max_element(s.terrain.block.heights.begin(), s.terrain.block.heights.end());  // the importer's (no z)
    double p[3] = {x, y - 150, top + 60}, r[3] = {-.5, 0, 0}, m[16];
    mis_placement(p, r, m);
    std::array<double, 16> a;
    std::copy(m, m + 16, a.begin());
    s.views.push_back(a);
  }
}

// three.js computeVertexNormals: area-weighted face normals (C-B) x (A-B), summed per index, normalised.
static std::vector<float> vertex_normals(const std::vector<float> &v, const std::vector<uint32_t> &ix) {
  std::vector<double> n(v.size(), 0.0);
  for (size_t i = 0; i + 2 < ix.size(); i += 3) {
    const float *a = &v[ix[i] * 3], *b = &v[ix[i + 1] * 3], *c = &v[ix[i + 2] * 3];
    double cb[3] = {(double)c[0] - b[0], (double)c[1] - b[1], (double)c[2] - b[2]}, ab[3] = {(double)a[0] - b[0], (double)a[1] - b[1], (double)a[2] - b[2]};
    double f[3] = {cb[1] * ab[2] - cb[2] * ab[1], cb[2] * ab[0] - cb[0] * ab[2], cb[0] * ab[1] - cb[1] * ab[0]};
    for (int k = 0; k < 3; k++)
      for (int j = 0; j < 3; j++) n[ix[i + k] * 3 + j] += f[j];
  }
  std::vector<float> out(n.size());
  for (size_t i = 0; i < n.size(); i += 3) {
    double l = sqrt(n[i] * n[i] + n[i + 1] * n[i + 1] + n[i + 2] * n[i + 2]);
    for (int k = 0; k < 3; k++) out[i + k] = (float)(l ? n[i + k] / l : n[i + k]);
  }
  return out;
}

static void frame_model() {  // skinner.js frameModel: the chosen view's direction, aimed at the model's position
  double fov = V.o.fov * M_PI / 180, aspect = (double)V.view.w / std::max(V.view.h, 1);
  double half = std::min(fov / 2, atan(tan(fov / 2) * aspect));
  V.dist = V.radius / sin(half) * 1.18;
  const double *d = PRESET_DIRS[V.o.preset];
  V.theta = atan2(d[0], d[2]);
  V.phi = acos(d[1] / sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
  for (int k = 0; k < 3; k++) V.target[k] = V.o.pos[k];
  V.near_ = std::max(std::min(V.radius / 10000, .01), .0001);
  V.far_ = std::max(V.radius * 100, 10.0);
}

// ---- the model group's transform: three.js Euler XYZ <-> rotation matrix (row-major m[row * 3 + col]) ----
static void euler_matrix(const double r[3], double m[9]) {  // Matrix4.makeRotationFromEuler, order XYZ
  double a = cos(r[0]), b = sin(r[0]), c = cos(r[1]), d = sin(r[1]), e = cos(r[2]), f = sin(r[2]);
  double ae = a * e, af = a * f, be = b * e, bf = b * f;
  double out[9] = {c * e, -c * f, d, af + be * d, ae - bf * d, -b * c, bf - ae * d, be + af * d, a * c};
  memcpy(m, out, sizeof out);
}
static void matrix_euler(const double m[9], double r[3]) {  // Euler.setFromRotationMatrix, order XYZ
  r[1] = asin(std::min(std::max(m[2], -1.0), 1.0));
  if (fabs(m[2]) < 0.9999999) { r[0] = atan2(-m[5], m[8]); r[2] = atan2(-m[1], m[0]); }
  else { r[0] = atan2(m[7], m[4]); r[2] = 0; }
}
// Per-model orientation and position, kept like skinner.js's localStorage keys (skinner.orientation.t1.<name>).
static std::string transform_key(const char *kind) { return std::string(kind) + ".t1." + base_of(V.doc.path); }
static void save_transform(int which = 3) {  // 1 orientation, 2 position: skinner.js saves each on its own
  const double *v[2] = {V.o.rot, V.o.pos};
  const char *kinds[2] = {"orientation", "position"};
  for (int i = 0; i < 2; i++) {
    if (!(which & (1 << i))) continue;
    if (!v[i][0] && !v[i][1] && !v[i][2]) { CFG.kv.erase(transform_key(kinds[i])); continue; }
    char s[96];
    snprintf(s, sizeof s, "%.17g,%.17g,%.17g", v[i][0], v[i][1], v[i][2]);
    CFG.kv[transform_key(kinds[i])] = s;
  }
  save_settings();
}
static void load_transform() {
  double *v[2] = {V.o.rot, V.o.pos};
  const char *kinds[2] = {"orientation", "position"};
  for (int i = 0; i < 2; i++) {
    double t[3];
    std::string s = setting(transform_key(kinds[i]).c_str(), "");
    bool ok = sscanf(s.c_str(), "%lf,%lf,%lf", &t[0], &t[1], &t[2]) == 3 && std::isfinite(t[0]) && std::isfinite(t[1]) && std::isfinite(t[2]);
    for (int k = 0; k < 3; k++) v[i][k] = ok ? t[k] : 0;
  }
}

// ---- sound: the install's own .wav (PCM) and .ogg (stb_vorbis) files, mixed here, played by plat_audio ----
struct Sound { std::vector<float> s; int ch = 1, rate = 22050; };
static std::shared_ptr<const Sound> decode_sound(const std::vector<uint8_t> &b) {
  auto out = std::make_shared<Sound>();
  if (b.size() > 4 && !memcmp(b.data(), "OggS", 4)) {
    short *pcm = nullptr;
    int n = stb_vorbis_decode_memory(b.data(), (int)b.size(), &out->ch, &out->rate, &pcm);
    if (n <= 0 || !pcm) return nullptr;
    out->s.resize((size_t)n * out->ch);
    for (size_t i = 0; i < out->s.size(); i++) out->s[i] = pcm[i] / 32768.f;
    free(pcm);
  } else {  // RIFF WAVE, PCM 8 (unsigned) or 16-bit
    if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return nullptr;
    int bits = 0;
    for (size_t o = 12; o + 8 <= b.size();) {
      uint32_t n = b[o + 4] | b[o + 5] << 8 | b[o + 6] << 16 | (uint32_t)b[o + 7] << 24;
      const uint8_t *d = &b[o + 8];
      size_t len = std::min<size_t>(n, b.size() - o - 8);
      if (!memcmp(&b[o], "fmt ", 4) && len >= 16) {
        if ((d[0] | d[1] << 8) != 1) return nullptr;  // not PCM
        out->ch = d[2] | d[3] << 8;
        out->rate = d[4] | d[5] << 8 | d[6] << 16 | d[7] << 24;
        bits = d[14] | d[15] << 8;
      } else if (!memcmp(&b[o], "data", 4) && out->ch > 0 && (bits == 8 || bits == 16)) {
        for (size_t i = 0; i + bits / 8 <= len; i += bits / 8)
          out->s.push_back(bits == 8 ? (d[i] - 128) / 128.f : (int16_t)(d[i] | d[i + 1] << 8) / 32768.f);
      }
      o += 8 + n + (n & 1);
    }
  }
  if (out->ch < 1 || out->ch > 2 || out->rate <= 0 || out->s.size() < (size_t)out->ch) return nullptr;
  return out;
}
static const int AUDIO_RATE = 44100;
static struct Audio {
  std::mutex lock;
  struct Voice { std::shared_ptr<const Sound> snd; double pos; bool loop; };
  std::vector<Voice> voices;
  float gain = .6f;
  bool muted = false;
  int state = 0;  // 0 not opened, 1 playing out, -1 no device (or a self-test: nothing is heard)
  int buffers = 0;  // filled by audio_mix (a self-test's check that the device thread runs)
  std::map<std::string, std::shared_ptr<const Sound>> cache;  // path -> decoded
} AU;
// Each voice at its own rate, linearly resampled to AUDIO_RATE, summed and clipped; 0 when none plays.
static int audio_mix(short *out, int frames) {
  std::lock_guard<std::mutex> g(AU.lock);
  if (AU.voices.empty()) return 0;
  AU.buffers++;
  std::vector<float> mix((size_t)frames * 2, 0.f);
  float gain = AU.muted ? 0 : AU.gain;
  for (auto &v : AU.voices) {
    const Sound &s = *v.snd;
    size_t n = s.s.size() / s.ch;
    double step = (double)s.rate / AUDIO_RATE;
    for (int i = 0; i < frames && v.snd; i++) {
      size_t a = (size_t)v.pos, b = a + 1 < n ? a + 1 : v.loop ? 0 : a;
      float u = (float)(v.pos - a);
      for (int c = 0; c < 2; c++) {
        int k = std::min(c, s.ch - 1);
        mix[i * 2 + c] += gain * (s.s[a * s.ch + k] * (1 - u) + s.s[b * s.ch + k] * u);
      }
      if ((v.pos += step) >= n) {
        if (v.loop) v.pos -= n;  // as the game loops it: the file as it is, end to start
        else v.snd = nullptr;
      }
    }
  }
  AU.voices.erase(std::remove_if(AU.voices.begin(), AU.voices.end(), [](auto &v) { return !v.snd; }), AU.voices.end());
  for (int i = 0; i < frames * 2; i++) out[i] = (short)lrintf(std::max(-1.f, std::min(1.f, mix[i])) * 32767);
  return 1;
}
static bool selftest_mode = false;
static void sound_stop() { std::lock_guard<std::mutex> g(AU.lock); AU.voices.clear(); }
static bool sound_play(const std::string &path, bool loop) {
  std::shared_ptr<const Sound> snd;
  {
    std::lock_guard<std::mutex> g(AU.lock);
    auto it = AU.cache.find(path);
    if (it != AU.cache.end()) snd = it->second;
  }
  if (!snd) {
    std::vector<uint8_t> b;
    if (!read_any(path, b) || !(snd = decode_sound(b))) return false;
    std::lock_guard<std::mutex> g(AU.lock);
    AU.cache[path] = snd;
  }
  // A self-test opens no device, unless SKINNER_AUDIO_TEST asks it to (then it plays muted: the device gets zeros)
  if (!AU.state) AU.state = (!selftest_mode || getenv("SKINNER_AUDIO_TEST")) && plat_audio_start(AUDIO_RATE, audio_mix) ? 1 : -1;
  {
    std::lock_guard<std::mutex> g(AU.lock);
    AU.voices.push_back({snd, 0, loop});
  }
  if (AU.state > 0) plat_audio_wake();
  return true;
}

// ---- a weapon's sounds, as the game's scripts wire them (playerInventory.cpp Player::setImageState) ----
// Entering a state plays its sound and its sequence: activation -> sfxActivate, fire -> sfxFire, reload -> sfxReload,
// ready -> sfxReady. The spin thread turns while the image is Ready, so spin takes sfxReady (else sfxSpinUp, the
// chaingun's). A sound loops when its profile's flags have SFX_IS_LOOPING; the file is wavFileName, else the .ogg of
// the same name (1.40 installs ship those). As the game loads a mod over base: base's scripts, then the model's own
// mod folder's (later blocks win), and its sound files before base's; other mods' are not read.
struct SeqSound { std::string block, file, path; bool loop = false; };
static std::map<std::string, std::map<std::string, SeqSound>> weapon_sounds;  // shape stem -> sequence -> sound
static std::map<std::string, int> weapon_types;  // shape stem -> weaponType: 0 single shot, 1 spinning, 2 sustained, 3 disc
static std::string weapon_sounds_for = "\n";                                   // the library and mod they were read for
// The mod folder a library path belongs to: the folder holding its scripts/ folder, else its archive's or file's folder.
// Compared in one spelling: the scan lists /C/dir/... while an opened model can be C:\dir\...
static std::string mod_root(const std::string &p) {
  std::string l = lower(p.substr(0, p.find('|')));
  for (auto &c : l) if (c == '\\') c = '/';
  if (l.size() > 1 && l[1] == ':') l = "/" + l.substr(0, 1) + l.substr(2);
  if (size_t at = l.find("/scripts/"); at != std::string::npos) return l.substr(0, at);
  size_t i = l.rfind('/');
  return i == std::string::npos ? "" : l.substr(0, i);
}
static std::string base_root(const std::string &mod) {  // the install's base folder beside a mod folder
  size_t i = last_sep(mod);
  return (i == std::string::npos ? "" : mod.substr(0, i + 1)) + "base";
}
static std::string block_field(const std::string &body, const char *key) {   // key = value; (quotes dropped), case ignored
  std::string lb = lower(body), k = lower(key);
  for (size_t at = lb.find(k); at != std::string::npos; at = lb.find(k, at + 1)) {
    if (at && word_char(lb[at - 1])) continue;
    size_t j = at + k.size();
    while (j < lb.size() && space_char(lb[j])) j++;
    if (j >= lb.size() || lb[j] != '=') continue;
    j++;
    while (j < lb.size() && space_char(lb[j])) j++;
    size_t e = lb.find(';', j);
    if (e == std::string::npos) return "";
    std::string v = body.substr(j, e - j);
    while (!v.empty() && space_char(v.back())) v.pop_back();
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    return v;
  }
  return "";
}
static void read_weapon_sounds(const std::string &mod) {
  if (weapon_sounds_for == L.dir + "|" + mod) return;
  weapon_sounds_for = L.dir + "|" + mod;
  weapon_sounds.clear();
  weapon_types.clear();
  double t0 = plat_time();
  std::map<std::string, std::map<std::string, std::string>> images, sounds;  // name -> fields
  std::set<std::string> looping;                                              // profiles
  const std::string base = base_root(mod);
  std::vector<std::string> scripts;
  for (const std::string &root : {base, mod})
    for (auto &p : L.scripts)
      if (mod_root(p) == root && (root == base || mod != base)) scripts.push_back(p);
  for (auto &p : scripts) {
    std::vector<uint8_t> b;
    if (!read_any(p, b)) continue;
    each_block(std::string(b.begin(), b.end()), [&](const std::string &kind, const std::string &name, const std::string &body) {
      std::string k = lower(kind), n = lower(name);
      if (k == "itemimagedata") {
        auto &f = images[n];
        f.clear();
        for (const char *key : {"shapeFile", "sfxActivate", "sfxFire", "sfxReload", "sfxReady", "sfxSpinUp", "weaponType"}) f[key] = block_field(body, key);
      } else if (k == "sounddata") {
        sounds[n] = {{"file", block_field(body, "wavFileName")}, {"profile", lower(block_field(body, "profile"))}};
      } else if (k == "soundprofiledata") {
        if (lower(block_field(body, "flags")).find("sfx_is_looping") != std::string::npos) looping.insert(n);
        else looping.erase(n);
      }
    }, true);
  }
  for (auto &[image, f] : images) {
    std::string shape = lower(path_stem(f["shapeFile"]));
    if (shape.empty()) continue;
    auto sound = [&](const std::string &field) {
      SeqSound s;
      std::string id = lower(f[field]);
      auto it = sounds.find(id);
      if (id.empty() || it == sounds.end() || it->second["file"].empty()) return s;
      s.block = f[field];
      s.file = it->second["file"];
      s.loop = looping.count(it->second["profile"]) > 0;
      auto at = L.sounds.find(lower(s.file));
      if (at == L.sounds.end()) at = L.sounds.find(lower(path_stem(s.file)) + ".ogg");
      if (at != L.sounds.end())  // the mod's own file, else base's, else the first found
        for (const std::string &root : {mod, base, std::string()})
          for (auto &p : at->second)
            if (s.path.empty() && (root.empty() || mod_root(p) == root)) s.path = p;
      return s;
    };
    std::map<std::string, SeqSound> by_seq;
    for (auto [seq, field] : {std::pair{"activation", "sfxActivate"}, {"fire", "sfxFire"}, {"reload", "sfxReload"}, {"ready", "sfxReady"}})
      if (SeqSound s = sound(field); !s.file.empty()) by_seq[seq] = s;
    if (SeqSound s = sound("sfxReady"); !s.file.empty()) by_seq["spin"] = s;
    else if (SeqSound u = sound("sfxSpinUp"); !u.file.empty()) by_seq["spin"] = u;
    if (weapon_sounds.count(shape) || weapon_types.count(shape)) continue;  // the first image for a shape
    if (!by_seq.empty()) weapon_sounds[shape] = by_seq;
    if (!f["weaponType"].empty()) weapon_types[shape] = atoi(f["weaponType"].c_str());
  }
  if (selftest_mode) printf("weapon sounds: %zu scripts under %s read in %.0f ms\n", scripts.size(), mod.c_str(), (plat_time() - t0) * 1000);
}
static const SeqSound *seq_sound(const std::string &seq) {
  if (V.doc.interior || V.doc.path.empty()) return nullptr;
  read_weapon_sounds(mod_root(V.doc.path));
  auto it = weapon_sounds.find(lower(path_stem(base_of(V.doc.path))));
  if (it == weapon_sounds.end()) return nullptr;
  auto s = it->second.find(lower(seq));
  return s == it->second.end() || s->second.path.empty() ? nullptr : &s->second;
}

// ---- animation playback: a sequence baked alone (dts::animated, as the GLB export bakes it), sampled each frame ----
static std::string seq_name(int i) { return i < 0 || i >= (int)V.doc.shape.sequences.size() ? "" : V.doc.shape.name(V.doc.shape.sequences[i].name); }
static const dts::Model &shown() { return V.anim.seq >= 0 ? V.anim.m : V.doc.pose; }
static void anim_pose() {  // the frame at t, linear between the baked samples; normals follow it
  const dts::Clip &c = V.anim.m.clips[0];
  size_t b = std::upper_bound(c.times.begin(), c.times.end(), (float)V.anim.t) - c.times.begin();
  size_t a = b ? b - 1 : 0;
  b = std::min(b, c.frames.size() - 1);
  double u = b > a && c.times[b] > c.times[a] ? (V.anim.t - c.times[a]) / (c.times[b] - c.times[a]) : 0;
  u = std::max(0.0, std::min(1.0, u));
  const auto &fa = c.frames[a], &fb = c.frames[b];
  V.verts.resize(fa.size());
  for (size_t i = 0; i < fa.size(); i++) V.verts[i] = (float)(fa[i] + (fb[i] - fa[i]) * u - V.centre[i % 3]);
  V.norms = vertex_normals(V.verts, V.anim.m.indices);
}
static void anim_sound_start(bool keep_oneshots = false) {  // the state's sound, as entering the state plays it
  if (!keep_oneshots) sound_stop();
  else {  // the game's setImageState stops only the last state's looping sound; a one-shot plays out
    std::lock_guard<std::mutex> g(AU.lock);
    AU.voices.erase(std::remove_if(AU.voices.begin(), AU.voices.end(), [](auto &v) { return v.loop; }), AU.voices.end());
  }
  if (const SeqSound *s = seq_sound(seq_name(V.anim.seq))) sound_play(s->path, s->loop);
}
static int weapon_type() {  // the scripts' weaponType for the open shape; -1: not a weapon image, or no scripts
  if (V.doc.interior || V.doc.path.empty()) return -1;
  read_weapon_sounds(mod_root(V.doc.path));
  auto it = weapon_types.find(lower(path_stem(base_of(V.doc.path))));
  return it == weapon_types.end() ? -1 : it->second;
}
static int seq_index(const std::string &name) {
  for (size_t i = 0; i < V.doc.shape.sequences.size(); i++) if (lower(seq_name((int)i)) == name) return (int)i;
  return -1;
}
// The state after a one-shot ends, as Player::updateImageState moves a weapon on with the trigger released:
// activation -> reload (the disc launcher) or Ready; fire -> reload; reload -> Ready (the disc's via a spin-up). A
// spinning weapon (the chaingun) goes to Idle: nothing follows. Ready shows the spin thread turning (spin), else ready.
static int chain_next(const std::string &ended) {
  int type = weapon_type(), reload = seq_index("reload"), ready = seq_index("spin") >= 0 ? seq_index("spin") : seq_index("ready");
  if (type == 1) return -1;
  if (ended == "activation") return type == 3 && reload >= 0 ? reload : ready;
  if (ended == "fire") return reload >= 0 ? reload : ready;
  if (ended == "reload") return ready;
  return -1;
}
static void anim_still() {  // back to the preview pose
  sound_stop();
  V.anim.seq = -1;
  V.anim.playing = false;
  V.anim.chain = false;
  V.anim.m = dts::Model();
  const auto &p = V.doc.pose.vertices;
  V.verts.resize(p.size());
  for (size_t i = 0; i < p.size(); i++) V.verts[i] = (float)(p[i] - V.centre[i % 3]);
  V.uvs.assign(V.doc.pose.uvs.begin(), V.doc.pose.uvs.end());
  V.norms = vertex_normals(V.verts, V.doc.pose.indices);
}
static void anim_select(int seq, bool chained = false) {  // pick a sequence and play it from the start
  if (seq < 0 || V.doc.interior) { anim_still(); return; }
  std::string name = seq_name(seq);
  // a picked activation or fire carries on as the game does (chain_next); any other pick plays alone
  bool chain = chained || (weapon_type() >= 0 && (lower(name) == "activation" || lower(name) == "fire"));
  dts::Model m;
  try {
    m = dts::animated(V.doc.shape, V.doc.pose, name);
  } catch (const std::exception &e) {
    V.status = name + ": " + e.what();
    anim_still();
    return;
  }
  if (m.clips.empty() || m.clips[0].frames.empty()) {
    V.status = name + ": " + (m.unsupported.empty() ? std::string("nothing to play") : m.unsupported[0]);
    anim_still();
    return;
  }
  V.anim.seq = seq;
  V.anim.m = std::move(m);
  V.uvs.assign(V.anim.m.uvs.begin(), V.anim.m.uvs.end());
  V.anim.t = 0;
  V.anim.playing = true;
  V.anim.chain = chain;
  anim_pose();
  anim_sound_start(chained);
}
static void anim_tick(double dt) {
  if (V.anim.seq < 0 || !V.anim.playing) return;
  const dts::Clip &c = V.anim.m.clips[0];
  V.anim.t += dt * V.anim.speed;
  if (V.anim.t >= c.duration) {
    if (c.loop && c.duration > 0) V.anim.t = fmod(V.anim.t, c.duration);
    else if (int next = V.anim.chain ? chain_next(lower(seq_name(V.anim.seq))) : -1; next >= 0) {
      double over = (V.anim.t - c.duration) / V.anim.speed;  // the time past the end, as dt
      anim_select(next, true);
      if (V.anim.seq == next) anim_tick(over);
      return;
    } else {  // a one-shot sequence stops on its last frame; a looping sound stops with it, a one-shot plays out
      V.anim.t = c.duration;
      V.anim.playing = false;
      std::lock_guard<std::mutex> g(AU.lock);
      AU.voices.erase(std::remove_if(AU.voices.begin(), AU.voices.end(), [](auto &v) { return v.loop; }), AU.voices.end());
    }
  }
  anim_pose();
}
static void anim_toggle() {  // pause stops the sound; play resumes, restarting from the top when it had ended
  if (V.anim.seq < 0) return;
  if (V.anim.playing) { V.anim.playing = false; sound_stop(); return; }
  if (V.anim.t >= V.anim.m.clips[0].duration) V.anim.t = 0;
  V.anim.playing = true;
  if (V.anim.t == 0) anim_sound_start();
  else if (const SeqSound *s = seq_sound(seq_name(V.anim.seq)); s && s->loop) { sound_stop(); sound_play(s->path, true); }
}

static bool open_model(const std::string &path, const std::string &texdir) {
  try {
    load_doc(V.doc, path, texdir);
  } catch (const std::exception &e) {
    V.status = std::string("Could not open ") + base_of(path) + ": " + e.what();
    return false;
  }
  for (auto &t : V.tex) if (t.id) glDeleteTextures(1, &t.id);
  V.tex.assign(V.doc.names.size(), Tex());
  for (size_t i = 0; i < V.tex.size(); i++) load_slot_texture((int)i);
  // three.js computeBoundingSphere: box centre, farthest vertex; the viewer centres geometry on it.
  const auto &p = V.doc.pose.vertices;
  double lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY}, c[3], r2 = 0;
  for (size_t i = 0; i < p.size(); i++) { lo[i % 3] = std::min(lo[i % 3], p[i]); hi[i % 3] = std::max(hi[i % 3], p[i]); }
  for (int k = 0; k < 3; k++) c[k] = (lo[k] + hi[k]) / 2;
  for (size_t i = 0; i < p.size(); i += 3) {
    double dx = p[i] - c[0], dy = p[i + 1] - c[1], dz = p[i + 2] - c[2];
    r2 = std::max(r2, dx * dx + dy * dy + dz * dz);
  }
  V.radius = std::max(sqrt(r2), 0.001);
  for (int k = 0; k < 3; k++) V.centre[k] = c[k];
  V.anim.list_open = false;
  anim_still();
  V.slot = 0;
  V.slot_scroll = 0;
  V.loaded = true;
  load_transform();
  V.o.preset = 0;  // skinner.js selectModel: Perspective
  frame_model();
  int missing = 0;
  for (auto &t : V.tex) missing += t.missing;
  V.status = missing ? "Loaded with " + std::to_string(missing) + " missing texture(s); shown magenta." : "Preview ready.";
  plat_title(("DTS Skinner - " + base_of(path)).c_str());
  CFG.kv["model"] = path;
  return true;
}

// ---- undo/redo: snapshots of the model and its slots, as skinner.js records actions (100 kept) ----
struct Snap {
  std::string path;
  std::vector<std::string> names, files;
  std::vector<TexXform> xf;
  std::map<std::string, TexXform> drafts;
  Opts o;
  int slot = 0;
  Filters f;
  double cam[6] = {0, 0, 0, 0, 0, 0};  // skinner.js snapshot camera and orbit target: target xyz, theta, phi, distance
};
// A step restores a snapshot, or (tag edits) writes a texture's tags back: skinner.js saveTextureTags {before, after}.
struct Step { std::string label; Snap before, after; std::string tag_file; std::vector<std::string> tags_before, tags_after; };
static std::vector<Step> history, future;
static Snap snap() {
  Snap s{V.loaded ? V.doc.path : "", V.doc.names, V.doc.files, V.doc.xf, V.drafts, V.o, V.slot, V.f};
  double c[6] = {V.target[0], V.target[1], V.target[2], V.theta, V.phi, V.dist};
  memcpy(s.cam, c, sizeof c);
  return s;
}
static bool same(const Snap &a, const Snap &b) {
  return a.path == b.path && a.names == b.names && a.files == b.files && a.xf == b.xf && a.drafts == b.drafts && a.o == b.o && a.f == b.f &&
         !memcmp(a.cam, b.cam, sizeof a.cam);
}
static Snap walk_start;
static void record(const std::string &label, const Snap &before) {
  Snap after = snap();
  if (same(before, after)) return;
  history.push_back({label, before, after});
  if (history.size() > 100) history.erase(history.begin());
  future.clear();
}
static void restore(const Snap &s) {
  V.drafts = s.drafts;
  V.f = s.f;
  V.o = s.o;
  if (s.path.empty()) { V.loaded = false; sound_stop(); return; }
  if (!V.loaded || s.path != V.doc.path) {
    std::string texdir = V.doc.texdir;
    if (!open_model(s.path, texdir)) return;
    V.o = s.o;
  }
  save_transform();
  for (int k = 0; k < 3; k++) V.target[k] = s.cam[k];  // the camera as it was (skinner.js restoreState)
  V.theta = s.cam[3]; V.phi = s.cam[4]; V.dist = s.cam[5];
  if (s.names.size() != V.doc.names.size()) return;
  V.doc.names = s.names;
  V.doc.files = s.files;
  V.doc.xf = s.xf;
  for (size_t i = 0; i < V.tex.size(); i++) load_slot_texture((int)i);
  V.slot = std::max(std::min(s.slot, (int)V.doc.names.size() - 1), 0);
}
static bool save_tags(const std::string &file, const std::vector<std::string> &tags, std::string &err);
static void undo(bool redo) {
  auto &from = redo ? future : history, &to = redo ? history : future;
  if (from.empty()) return;
  Step st = from.back();
  if (!st.tag_file.empty()) {  // tags live in the shared file: write the other side back
    std::string err;
    if (!save_tags(st.tag_file, redo ? st.tags_after : st.tags_before, err)) { V.status = err; return; }
  } else restore(redo ? st.after : st.before);
  from.pop_back();
  to.push_back(st);
  V.status = std::string(redo ? "Redid " : "Undid ") + st.label + ".";
}

static bool open_map(const std::string &path);
static void free_map();
static void select_model(const std::string &path, const std::string &texdir = "") {  // a .mis opens as a map
  if (ends_with_ci(path, ".mis")) { open_map(path); return; }
  if (M.on) free_map();
  Snap before = snap();
  if (open_model(path, texdir)) record("Select model", before);
}
static void apply_texture(int slot, const std::string &file, TexXform xf = TexXform()) {
  if (!V.loaded || slot < 0 || slot >= (int)V.tex.size()) return;
  Snap before = snap();
  set_slot(V.doc, slot, file, xf);
  load_slot_texture(slot);
  V.status = V.tex[slot].missing ? "Could not read " + base_of(file) : "Slot " + std::to_string(slot) + " now uses " + base_of(file) + xf_label(xf) + ".";
  record("Apply texture", before);
}
static TexXform draft_of(const std::string &path) { auto it = V.drafts.find(path); return it == V.drafts.end() ? TexXform() : it->second; }
// skinner.js transformCandidate: a quarter turn also swaps the flips; "reset" clears; otherwise toggles one flip.
static void transform_draft(int op) {  // op: -90, 90, 1 flip x, 2 flip y, 0 reset
  if (V.tex_sel.empty()) return;
  Snap before = snap();
  TexXform t = draft_of(V.tex_sel);
  if (op == 90 || op == -90) { t.rotation = (t.rotation + op + 360) % 360; std::swap(t.flip_x, t.flip_y); }
  else if (op == 0) t = TexXform();
  else if (op == 1) t.flip_x = !t.flip_x;
  else t.flip_y = !t.flip_y;
  if (t.identity()) V.drafts.erase(V.tex_sel); else V.drafts[V.tex_sel] = t;
  record("Transform texture copy", before);
}
static void set_opts(const char *label, const Opts &o) {  // one undo step for a view setting
  Snap before = snap();
  bool reframe = o.preset != V.o.preset;
  V.o = o;
  if (reframe && V.loaded) frame_model();
  record(label, before);
}
static void fov_from_slider(int mx) {  // step 1, 20..110, the knob centred under the pointer
  double t = (mx - V.r_fov.x - 6) / (double)std::max(V.r_fov.w - 12, 1);
  V.o.fov = (int)std::min(std::max(lround(20 + t * 90), 20L), 110L);
}
// The model rotate buttons: a world-axis quarter turn, premultiplied (skinner.js rotX90 etc.); stops the turntable.
static void rotate_model(int axis, int sign) {
  if (!V.loaded) return;
  Opts o = V.o;
  double r[9], q[9], m[9], c = cos(sign * M_PI / 2), s = sin(sign * M_PI / 2);
  double ax[3][9] = {{1, 0, 0, 0, c, -s, 0, s, c}, {c, 0, s, 0, 1, 0, -s, 0, c}, {c, -s, 0, s, c, 0, 0, 0, 1}};
  memcpy(q, ax[axis], sizeof q);
  euler_matrix(o.rot, r);
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++) m[i * 3 + j] = q[i * 3] * r[j] + q[i * 3 + 1] * r[3 + j] + q[i * 3 + 2] * r[6 + j];
  matrix_euler(m, o.rot);
  o.turn = false;
  set_opts("Rotate model", o);
  save_transform(1);
}
static void move_model(int axis, int sign) {
  if (!V.loaded) return;
  Opts o = V.o;
  o.pos[axis] += sign * o.step;
  set_opts("Move model", o);
  save_transform(2);
}
static void reset_orientation() {  // skinner.js resetRot: no rotation, Perspective, reframed
  if (!V.loaded) return;
  Opts o = V.o;
  o.rot[0] = o.rot[1] = o.rot[2] = 0;
  o.turn = false;
  Snap before = snap();
  V.o = o;
  V.o.preset = 0;
  frame_model();
  record("Reset orientation", before);
  save_transform(1);
}
static void reset_position() {
  if (!V.loaded) return;
  Opts o = V.o;
  o.pos[0] = o.pos[1] = o.pos[2] = 0;
  set_opts("Reset position", o);
  save_transform(2);
}
static void reset_all() {  // skinner.js resetAll: default view, no transform, original slots, no texture copy drafts
  if (!V.loaded) return;
  Snap before = snap();
  V.o = Opts();
  V.drafts.clear();
  V.f = Filters();  // skinner.js clearTextureFilters, and the tolerances back to their defaults
  for (size_t i = 0; i < V.doc.names.size(); i++) reset_slot(V.doc, (int)i);
  for (size_t i = 0; i < V.tex.size(); i++) load_slot_texture((int)i);
  save_transform();
  frame_model();
  V.status = "Defaults restored.";
  record("Reset all", before);
}

// Number and colour boxes: text shown when a box takes focus, and what Enter or leaving it commits.
static std::string number(double v) { char s[40]; snprintf(s, sizeof s, "%.10g", v); return s; }  // toPrecision(10)
static std::string field_value(int id) {
  char s[16];
  if (id == F_FOV) return std::to_string(V.o.fov);
  if (id == F_BG) { snprintf(s, sizeof s, "#%06x", V.o.bg); return s; }
  if (id == F_STEP) return number(V.o.step);
  if (id == F_SPEED) return number(V.o.speed);
  if (id == F_MAPFOV) return number(M.fov);
  if (id >= F_POSX && id < F_POSX + 3) return number(V.o.pos[id - F_POSX]);
  return "";
}
static std::string *live_text(int id) {  // the string a live box edits; nullptr for a number box (it edits V.edit)
  switch (id) {
    case F_MODEL: return &V.model_query;
    case F_TEX: return &V.f.query;
    case F_WMIN: return &V.f.wmin;
    case F_WMAX: return &V.f.wmax;
    case F_HMIN: return &V.f.hmin;
    case F_HMAX: return &V.f.hmax;
    case F_STOL: return &V.f.stol;
    case F_HTOL: return &V.f.htol;
    case F_TAGS: return &V.tags_edit;
    case F_FAMILY: return &V.family_name;
    case F_NOTE: return &V.note;
  }
  return nullptr;
}
static bool parse_number(const std::string &s, double *out) {
  char *end;
  *out = strtod(s.c_str(), &end);
  while (*end == ' ') end++;
  return !s.empty() && !*end && std::isfinite(*out);
}
static void commit_field(int id, const std::string &s) {
  Opts o = V.o;
  double v = 0;
  bool ok = parse_number(s, &v);
  if (id == F_FOV) {  // skinner.js updateFieldOfView: Number(value) || 45, rounded, 20..110
    o.fov = (int)std::min(std::max(floor((ok && v ? v : 45) + .5), 20.0), 110.0);
    set_opts("Field of view", o);
  } else if (id == F_BG) {
    std::string h = !s.empty() && s[0] == '#' ? s.substr(1) : s;
    if (h.size() != 6 || h.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) { V.status = "Background must be #rrggbb."; return; }
    o.bg = (unsigned)strtoul(h.c_str(), nullptr, 16);
    set_opts("Background color", o);
  } else if (id == F_STEP) {
    if (!ok || v <= 0) { V.status = "Move step must be a number above 0."; return; }
    o.step = v;
    set_opts("Preview settings", o);
  } else if (id == F_SPEED) {  // moveCamera: Math.max(.01, Math.min(100000, Number(value) || 5))
    o.speed = std::max(.01, std::min(100000.0, ok && v ? v : 5));
    set_opts("Preview settings", o);
  } else if (id == F_MAPFOV) {  // the map page's FOV box: Number(value) || 90, held to 30-110, kept for the next maps
    M.fov = std::max(30.0, std::min(110.0, ok && v ? v : 90));
    CFG.kv["map_fov"] = number(M.fov);
    save_settings();
  } else if (id >= F_POSX && id < F_POSX + 3 && V.loaded) {
    if (!ok) { V.status = "Position must be a number."; return; }
    o.pos[id - F_POSX] = v;
    set_opts("Position model", o);
    save_transform(2);
  }
}
static void reset_slot_action(int slot) {
  Snap before = snap();
  reset_slot(V.doc, slot);
  load_slot_texture(slot);
  V.status = "Slot reset.";
  record("Reset slot", before);
}

static bool save_glb(const std::string &out) {
  std::string note;
  int clips = 0;
  try {
    std::vector<uint8_t> glb = export_glb(V.doc, note, &clips);
    if (!write_file(out, glb)) { V.status = "Could not write " + out; return false; }
    V.status = "Exported " + base_of(out) + " (" + std::to_string(glb.size() / 1024) + " KB, " + std::to_string(clips) + " clips)." + (note.empty() ? "" : " " + note);
    return true;
  } catch (const std::exception &e) {
    V.status = std::string("Export failed: ") + e.what();
    return false;
  }
}

static void set_library(const std::string &dir) {
  for (auto &kv : V.thumbs) if (kv.second.id) glDeleteTextures(1, &kv.second.id);
  V.thumbs.clear();
  V.thumb_queue.clear();
  scan_library(dir);
  V.shown_key.clear();
  V.model_scroll = V.tex_scroll = 0;
  V.family.clear();
  V.other_family.clear();
  CFG.kv["library"] = dir;
  V.status = L.models.empty() && L.textures.empty() && L.maps.empty() ? "No .dts, maps or textures found in " + dir + " (loose files or .zip volumes)."
                                                    : std::to_string(L.models.size()) + " models, " + std::to_string(L.maps.size()) + " maps, " +
                                                          std::to_string(L.textures.size()) + " textures. " + L.note;
}

// skinner.js filterSkins bounds: empty is Any; otherwise a whole number above 0, and min <= max.
static bool parse_bound(const std::string &s, int *out) {
  double v;
  *out = 0;
  if (s.empty()) return true;
  if (!parse_number(s, &v) || v != floor(v) || v <= 0 || v > 1e9) return false;
  *out = (int)v;
  return true;
}
static bool bounds_valid(int b[4]) {
  const std::string *s[4] = {&V.f.wmin, &V.f.wmax, &V.f.hmin, &V.f.hmax};
  bool ok = true;
  for (int i = 0; i < 4; i++) ok = parse_bound(*s[i], &b[i]) && ok;
  return ok && !(b[0] && b[1] && b[0] > b[1]) && !(b[2] && b[3] && b[2] > b[3]);
}
static std::string similarity_status() {  // skinner.js similarityStatus
  int b[4];
  if (!bounds_valid(b)) return "Enter positive whole-pixel ranges with minimum <= maximum.";
  std::string s;
  if (V.f.size.on) s = "Size near " + V.f.size.name + " (" + std::to_string(V.f.size.w) + " x " + std::to_string(V.f.size.h) + ") +- " + V.f.stol + " px";
  if (V.f.hue.on)
    s += (s.empty() ? "" : " - ") + std::string("Hue near ") + V.f.hue.name + " (" + (V.f.hue.hue < 0 ? std::string("neutral") : std::to_string((int)lround(V.f.hue.hue)) + " deg") + ") +- " + V.f.htol + " deg";
  return s;
}
// Every texture's size and hue, once. Decoding dominates, so up to 4 threads share the list. Safe because every zip a
// texture path names was indexed by the scan (zip_index only reads), and each item is written by one thread.
static void ensure_meta() {
  if (std::all_of(L.textures.begin(), L.textures.end(), [](const TexItem &t) { return t.meta; })) return;
  std::atomic<size_t> next{0};
  size_t total = L.textures.size();
  auto work = [&](bool main) {  // only the main thread draws progress
    for (size_t i; (i = next++) < total;) {
      texture_meta(L.textures[i]);
      if (main) busy("Reading texture sizes and hues", std::min<size_t>(next, total), total);
    }
  };
  unsigned n = std::min(std::max(std::thread::hardware_concurrency(), 1u), 4u);
  busy_start();
  std::vector<std::thread> pool;
  for (unsigned k = 1; k < n; k++) pool.emplace_back(work, false);
  work(true);
  for (auto &t : pool) t.join();
  busy_end();
}
static void refilter() {  // skinner.js filterCatalog and filterSkins
  std::string key = L.dir + "\n" + V.model_query + "\n" + V.family + "\n" + V.f.query + "\n" + V.f.wmin + "," + V.f.wmax + "," + V.f.hmin + "," +
                    V.f.hmax + "," + V.f.stol + "," + V.f.htol + "," + std::to_string(V.f.size.on) + V.f.size.name + std::to_string(V.f.hue.on) + V.f.hue.name +
                    "\n" + std::to_string(V.maps) + "\n" + std::to_string(listed().size()) + "," + std::to_string(L.gen);
  if (key == V.shown_key) return;
  if (V.shown_key.substr(0, V.shown_key.rfind('\n')) != key.substr(0, key.rfind('\n'))) { V.model_scroll = 0; V.tex_scroll = 0; }
  V.shown_key = key;
  std::string q = ulower(V.model_query);
  V.shown_models.clear();
  for (size_t i = 0; i < listed().size(); i++) {
    const Entry &e = listed()[i];
    if ((V.family.empty() || e.family == V.family) && ulower(e.name + " " + e.family + " " + e.type).find(q) != std::string::npos) V.shown_models.push_back((int)i);
  }
  std::vector<std::string> terms;
  std::string t;
  for (char c : ulower(V.f.query) + " ") {
    if (c == ' ' || c == ',' || c == '\t') { if (!t.empty()) terms.push_back(t); t.clear(); }
    else t += c;
  }
  int b[4];
  bool valid = bounds_valid(b), any_bound = b[0] || b[1] || b[2] || b[3];
  double stol = NAN, htol = NAN;
  if (!parse_number(V.f.stol, &stol)) stol = NAN;
  if (!parse_number(V.f.htol, &htol)) htol = NAN;
  if (valid && (any_bound || V.f.size.on || V.f.hue.on)) ensure_meta();
  V.shown_tex.clear();
  for (size_t i = 0; i < L.textures.size() && valid; i++) {
    const TexItem &x = L.textures[i];
    bool ok = true;
    for (auto &term : terms) ok = ok && x.search.find(term) != std::string::npos;
    if (!ok) continue;
    bool readable = x.meta == 1 && x.w && x.h;
    if (any_bound && (!readable || (b[0] && x.w < b[0]) || (b[1] && x.w > b[1]) || (b[2] && x.h < b[2]) || (b[3] && x.h > b[3]))) continue;
    if (V.f.size.on && (!(stol >= 0) || !readable || abs(x.w - V.f.size.w) > stol || abs(x.h - V.f.size.h) > stol)) continue;
    if (V.f.hue.on) {
      if (!(htol >= 0 && htol <= 180) || !readable) continue;
      if (V.f.hue.hue < 0 || x.hue < 0) { if ((V.f.hue.hue < 0) != (x.hue < 0)) continue; }  // neutral matches neutral only
      else {
        double d = fabs(x.hue - V.f.hue.hue);
        if (std::min(d, 360 - d) > htol) continue;
      }
    }
    V.shown_tex.push_back((int)i);
  }
}

// ---- editing the shared data files (texture-tags.json, model-families.json), as app.py does ----
static bool write_data_file(const std::string &dir, const char *name, const J &root, std::string &err) {  // write_json_atomic
  std::string dumped, path = dir + "/" + name;
  jdump(root, dumped, false);
  std::vector<uint8_t> text = text_file(dumped);  // write_json_atomic's text-mode file: \r\n on Windows
  mkdir(dir.c_str(), 0755);
  std::string tmp = path + ".native.tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  bool ok = f && fwrite(text.data(), 1, text.size(), f) == text.size() && fflush(f) == 0 && fsync(fileno(f)) == 0;
  if (f && fclose(f) != 0) ok = false;
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0) { unlink(tmp.c_str()); err = std::string("Could not write ") + name + "."; return false; }
  return true;
}
// Reads the file fresh (edits the web app made since launch survive), changes its "t1" object, writes it through a
// temporary file and a rename. Other games' entries are kept as they are; a file that does not parse is left alone.
static bool edit_data_file(const char *name, const std::function<bool(J &)> &change, std::string &err, J *result = nullptr) {
  if (selftest_mode && !getenv("SKINNER_DATA_DIR")) { err = "Self-test: set SKINNER_DATA_DIR to a scratch folder before editing tags or families."; return false; }
  std::string dir = data_dir();
  if (dir.empty()) { err = "No shared data folder (neither LOCALAPPDATA nor HOME is set)."; return false; }
  std::string path = dir + "/" + name;
  J root;
  root.t = 'o';
  struct stat st;
  if (stat(path.c_str(), &st) == 0) {
    std::vector<uint8_t> bytes;
    if (!read_plain(path, bytes)) { err = std::string("Could not read ") + name + "."; return false; }
    try { root = parse_json(std::string(bytes.begin(), bytes.end())); }
    catch (const std::exception &e) { err = std::string(name) + " is not valid JSON (" + e.what() + "); existing data was preserved."; return false; }
    if (root.t != 'o') { err = std::string("Invalid ") + name + "; existing data was preserved."; return false; }
  }
  J *game = nullptr;
  for (auto &kv : root.o) if (kv.first == "t1") game = &kv.second;
  if (!game) { J empty; empty.t = 'o'; game = jset(root, "t1", empty); }  // data.setdefault(game, {})
  if (game->t != 'o') { err = std::string("Invalid ") + name + "; existing data was preserved."; return false; }
  if (!change(*game)) return false;
  if (!write_data_file(dir, name, root, err)) return false;
  if (result) *result = root;
  return true;
}
static std::string squeeze(const std::string &s) {  // ' '.join(s.split())
  std::string out, word;
  for (char c : s + " ") {
    if (isspace((unsigned char)c)) { if (!word.empty()) out += (out.empty() ? "" : " ") + word; word.clear(); }
    else word += c;
  }
  return out;
}
// texture_workshop.validate_tags: at most 32, each 1-48 printable characters, stripped, casefolded, without repeats.
static bool validate_tags(const std::vector<std::string> &in, std::vector<std::string> &out, std::string &err) {
  out.clear();
  if (in.size() > 32) { err = "Use at most 32 tags per texture"; return false; }
  for (auto &tag : in) {
    std::string t = ulower(tag);
    size_t a = t.find_first_not_of(" \t\r\n\f\v"), z = t.find_last_not_of(" \t\r\n\f\v");
    t = a == std::string::npos ? "" : t.substr(a, z - a + 1);
    bool printable = true;
    for (unsigned char c : tag) printable = printable && c >= 32 && c != 127;
    if (t.empty() || u8len(t) > 48 || !printable) { err = "Each tag must contain 1-48 printable characters"; return false; }
    if (std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
  }
  return true;
}
static void apply_tag_file(const J &root) {  // every texture of that name takes the file's tags
  const J *t1 = root.get("t1");
  for (auto &t : L.textures) {
    t.tags.clear();
    if (const J *list = t1 ? t1->get(t.name) : nullptr)
      for (auto &x : list->a) if (x.t == 's') t.tags.push_back(x.s);
    t.search = tag_search(t);
  }
  L.gen++;
}
static bool save_tags(const std::string &file, const std::vector<std::string> &tags, std::string &err) {
  std::vector<std::string> clean;
  if (!validate_tags(tags, clean, err)) return false;
  J root;
  bool ok = edit_data_file("texture-tags.json", [&](J &game) {
    for (auto &kv : game.o)
      if (kv.second.t != 'a') { err = "Invalid texture tags file; existing data was preserved"; return false; }
    if (clean.empty()) jerase(game, file);
    else {
      J list;
      list.t = 'a';
      for (auto &t : clean) list.a.push_back(jstring(t));
      jset(game, file, list);
    }
    return true;
  }, err, &root);
  if (ok) { apply_tag_file(root); V.tags_for.clear(); }
  return ok;
}
static TexItem *selected_texture() {
  for (auto &t : L.textures) if (t.path == V.tex_sel) return &t;
  return nullptr;
}
static void save_tags_action() {  // skinner.js saveTextureTags: comma separated, trimmed, empty ones dropped
  TexItem *t = selected_texture();
  if (!t) return;
  std::vector<std::string> typed;
  std::string part;
  for (char c : V.tags_edit + ",") {
    if (c != ',') { part += c; continue; }
    size_t a = part.find_first_not_of(" \t"), z = part.find_last_not_of(" \t");
    if (a != std::string::npos) typed.push_back(part.substr(a, z - a + 1));
    part.clear();
  }
  Step st;
  st.label = "Edit texture tags";
  st.tag_file = t->name;
  st.tags_before = t->tags;
  std::string err;
  if (!save_tags(t->name, typed, err)) { V.status = err; return; }
  st.tags_after = selected_texture() ? selected_texture()->tags : std::vector<std::string>();
  st.before = st.after = snap();
  history.push_back(st);
  if (history.size() > 100) history.erase(history.begin());
  future.clear();
  V.status = "Tags saved locally.";
}
static void find_similar(bool hue) {  // skinner.js similarSize / similarHue: clear the filters, then match the selection
  TexItem *t = selected_texture();
  if (!t) return;
  texture_meta(*t);
  if (t->meta != 1) { V.status = "The selected texture is no longer readable. Reload textures."; return; }
  Snap before = snap();
  std::string stol = V.f.stol, htol = V.f.htol;
  V.f = Filters();  // clearTextureFilters keeps the tolerances
  V.f.stol = stol; V.f.htol = htol;
  TexRef &r = hue ? V.f.hue : V.f.size;
  r = {true, t->name, t->w, t->h, t->hue};
  V.status = similarity_status();
  record(hue ? "Find similar hue" : "Find similar size", before);
}
static void clear_filters() {
  Snap before = snap();
  std::string stol = V.f.stol, htol = V.f.htol;
  V.f = Filters();
  V.f.stol = stol; V.f.htol = htol;
  record("Clear texture filters", before);
}

// Families (tools/model_data.py save_families, rename_family): the user's own family per model, over the import's.
static void apply_family_file(const J &root) {
  std::map<std::string, std::string> mine, mine_lower;
  if (const J *t1 = root.get("t1"))
    for (auto &kv : t1->o) if (kv.second.t == 's') { mine[kv.first] = kv.second.s; mine_lower.emplace(ulower(kv.first), kv.second.s); }
  for (auto &m : L.models) {
    auto a = mine.find(m.name);
    auto b = a == mine.end() ? mine_lower.find(ulower(m.name)) : mine_lower.end();
    m.family = a != mine.end() ? a->second : b != mine_lower.end() ? b->second : m.import_family;
  }
  list_families();
}
static std::string family_key(const J &game, const std::string &name) {  // the key the lookup above reads for this model
  if (game.get(name)) return name;
  for (auto &kv : game.o) if (ulower(kv.first) == ulower(name)) return kv.first;
  return name;
}
static int test_confirm = -1;  // self-test: the answer a confirm box gets (0 Cancel, 1 OK); -1 asks the user
static void move_to_family(std::vector<std::string> names) {
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  if (names.empty()) { V.status = "No models to move."; return; }
  std::string family = squeeze(V.family_name), err;
  if (family.size() > 80) { V.status = "Family names are at most 80 characters"; return; }
  size_t n = names.size();
  if (n > 1) {  // a whole list is a big change with no undo: say what it does first
    std::string q = family.empty() ? "Put " + std::to_string(n) + " models back in their imported families? This clears your family for each of them."
                                   : "Move " + std::to_string(n) + " models to the family " + family + "?";
    if (test_confirm >= 0 ? !test_confirm : !plat_confirm("Move models", q.c_str())) { V.status = "Nothing moved."; return; }
  }
  J root;
  bool ok = edit_data_file("model-families.json", [&](J &game) {
    for (auto &kv : game.o) if (kv.second.t != 's') { err = "Invalid model families file; existing data was preserved"; return false; }
    for (auto &n : names) {
      std::string k = family_key(game, n);
      if (family.empty()) jerase(game, k); else jset(game, k, jstring(family));
    }
    return true;
  }, err, &root);
  if (!ok) { V.status = err; return; }
  apply_family_file(root);
  V.status = std::to_string(n) + " model" + (n == 1 ? "" : "s") + " " +
             (family.empty() ? std::string("back in ") + (n == 1 ? "its" : "their") + " imported family" : "moved to " + family) + ".";
}
static void rename_family(bool remove, bool ask = true) {
  std::string family = V.family, name = remove ? "" : squeeze(V.family_name), err;
  if (family.empty()) { V.status = "Choose one of your families in the Family list first."; return; }
  if (!remove && name.empty()) { V.status = "Type the new name in Family name."; return; }
  if (name.size() > 80) { V.status = "Family names are at most 80 characters"; return; }
  if (remove && ask && !plat_confirm("Delete family", ("Delete the family " + family + "? Its models go back to their imported families.").c_str())) return;
  J root;
  size_t count = 0;
  bool ok = edit_data_file("model-families.json", [&](J &game) {
    for (auto &kv : game.o) if (kv.second.t != 's') { err = "Invalid model families file; existing data was preserved"; return false; }
    std::vector<std::string> models;
    for (auto &kv : game.o) if (kv.second.s == family) models.push_back(kv.first);
    if (models.empty()) { err = "'" + family + "' is not one of your families; families from an import cannot be renamed or deleted"; return false; }
    for (auto &m : models) { if (name.empty()) jerase(game, m); else jset(game, m, jstring(name)); }
    count = models.size();
    return true;
  }, err, &root);
  if (!ok) { V.status = err; return; }
  apply_family_file(root);
  V.family = name;
  V.status = family + (name.empty() ? " deleted; its models are back in their imported families" : " renamed to " + name) + " (" + std::to_string(count) +
             " model" + (count == 1 ? "" : "s") + ").";
}

// ---- the user's notes (local-data/notes.json), as tools/notes.py: a list of {page, subject, text, updated} ----
// page is "models/t1" or the map page's path "/maps/t1/"; subject the model's library name or the map's id. One note each.
static bool read_notes(J &notes, std::string &err) {
  notes = J();
  notes.t = 'a';
  std::string dir = data_dir(), path = dir + "/notes.json";
  if (dir.empty()) { err = "No shared data folder (neither LOCALAPPDATA nor HOME is set)."; return false; }
  struct stat st;
  if (stat(path.c_str(), &st) != 0) return true;
  std::vector<uint8_t> bytes;
  if (!read_plain(path, bytes)) { err = "Could not read notes.json."; return false; }
  try { notes = parse_json(std::string(bytes.begin(), bytes.end())); }
  catch (const std::exception &e) { err = std::string("notes.json is not valid JSON (") + e.what() + "); existing notes were preserved"; return false; }
  bool ok = notes.t == 'a';
  for (auto &n : notes.a) for (const char *k : {"page", "subject", "text"}) ok = ok && n.t == 'o' && n.get(k) && n.get(k)->t == 's';
  if (!ok) { err = "Invalid notes file; existing notes were preserved"; return false; }
  return true;
}
static bool save_note(const std::string &page, const std::string &subject, const std::string &text, std::string &err) {
  if (selftest_mode && !getenv("SKINNER_DATA_DIR")) { err = "Self-test: set SKINNER_DATA_DIR to a scratch folder before saving notes."; return false; }
  if (page.empty() || u8len(page) > 200 || u8len(subject) > 300) { err = "Expected a page, a subject and the note text"; return false; }
  if (u8len(text) > 100000) { err = "Notes are at most 100,000 characters"; return false; }
  J notes, kept;
  if (!read_notes(notes, err)) return false;
  kept.t = 'a';
  for (auto &n : notes.a) if (n.get("page")->s != page || n.get("subject")->s != subject) kept.a.push_back(n);
  if (text.find_first_not_of(" \t\r\n\f\v") != std::string::npos) {
    char stamp[40];
    time_t now = time(nullptr);
    struct tm t;
    gmtime_r(&now, &t);
    strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S+00:00", &t);  // isoformat(timespec='seconds') in UTC
    J n;
    n.t = 'o';
    jset(n, "page", jstring(page)); jset(n, "subject", jstring(subject)); jset(n, "text", jstring(text)); jset(n, "updated", jstring(stamp));
    kept.a.push_back(n);
  }
  // sorted by (page, subject.casefold()); ponytail: ulower stands in for casefold (they differ only on a few letters like ß)
  std::stable_sort(kept.a.begin(), kept.a.end(), [](const J &a, const J &b) {
    const std::string &pa = a.get("page")->s, &pb = b.get("page")->s;
    return pa != pb ? pa < pb : ulower(a.get("subject")->s) < ulower(b.get("subject")->s);
  });
  return write_data_file(data_dir(), "notes.json", kept, err);
}
static std::string map_id(const std::string &name) {  // import_t1_map.map_id: lowercased, other than [a-z0-9_-] as _
  std::string out;
  for (unsigned char c : name) {
    if ((c & 0xc0) == 0x80) continue;  // one _ per non-ASCII character
    c = (unsigned char)tolower(c);
    out += (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ? (char)c : '_';
  }
  return out;
}
static void note_save() {  // notes.js save: only a changed note
  if (!V.note_loaded || V.note == V.note_saved) return;
  std::string err;
  if (save_note(V.note_page, V.note_subject, V.note, err)) {
    V.note_saved = V.note;
    V.note_status = V.note.find_first_not_of(" \t\r\n\f\v") != std::string::npos ? "Saved" : "Note removed";
  } else V.note_status = "Not saved: " + err;
}
static std::string open_model_name() {  // its library entry's name (the web catalog's model_name), else the file's stem
  static std::string path, name;
  if (path != V.doc.path) {
    path = V.doc.path;
    name = stem_of(path);
    for (auto &m : L.models) if (m.path == path) name = m.name;
  }
  return name;
}
static void note_sync() {  // notes.js load: on a new model or map, save the last note and read this one's
  std::string page = M.on ? "/maps/t1/" : "models/t1", subject = M.on ? map_id(stem_of(M.path)) : V.loaded ? open_model_name() : "";
  if (V.note_loaded && page == V.note_page && subject == V.note_subject) return;
  note_save();
  V.note_page = page; V.note_subject = subject;
  V.note = V.note_saved = V.note_status = "";
  V.note_loaded = true;
  J notes;
  std::string err;
  if (!read_notes(notes, err)) { V.note_status = "Notes unavailable: " + err; return; }
  for (auto &n : notes.a) if (n.get("page")->s == page && n.get("subject")->s == subject) V.note = V.note_saved = n.get("text")->s;
}

static void step_model(int step) {  // skinner.js Previous/Next: wraps over the filtered list
  refilter();
  if (V.shown_models.empty()) return;
  // Step from the entry last chosen, even when it failed to open, so a broken model (or map) never traps Next.
  const std::string &from = !V.chosen.empty() ? V.chosen : V.maps ? M.path : V.loaded ? V.doc.path : V.chosen;
  int at = -1;
  for (size_t i = 0; i < V.shown_models.size(); i++) if (listed()[V.shown_models[i]].path == from) at = (int)i;
  int n = (int)V.shown_models.size(), next = at < 0 ? (step > 0 ? 0 : n - 1) : ((at + step) % n + n) % n;
  V.chosen = listed()[V.shown_models[next]].path;
  select_model(V.chosen);
  if (next < V.model_scroll) V.model_scroll = next;  // keep the selection on screen
  else if (next >= V.model_scroll + V.model_rows) V.model_scroll = next - V.model_rows + 1;
}

// Decodes queued thumbnails for up to `budget` seconds: the grid asks only for what it shows.
static void load_thumbs(double budget) {
  double end = plat_time() + budget;
  while (!V.thumb_queue.empty() && plat_time() < end) {
    std::string path = V.thumb_queue.front();
    V.thumb_queue.pop_front();
    Thumb &t = V.thumbs[path];
    int w, h;
    unsigned char *px = load_image(path, &w, &h);
    if (!px) { t.state = 3; continue; }
    int tw = w, th = h;
    while (tw > 128 || th > 128) { tw = std::max(1, tw / 2); th = std::max(1, th / 2); }
    std::vector<unsigned char> small((size_t)tw * th * 4);
    for (int y = 0; y < th; y++)
      for (int x = 0; x < tw; x++) memcpy(&small[((size_t)y * tw + x) * 4], &px[((size_t)(y * h / th) * w + x * w / tw) * 4], 4);
    stbi_image_free(px);
    t.id = upload(small.data(), tw, th);
    t.w = w; t.h = h; t.state = 2;
  }
}

// ---- camera (OrbitControls conventions: spherical offset around target, Y up) ----
static void eye(double out[3]) {
  out[0] = V.target[0] + V.dist * sin(V.phi) * sin(V.theta);
  out[1] = V.target[1] + V.dist * cos(V.phi);
  out[2] = V.target[2] + V.dist * sin(V.phi) * cos(V.theta);
}
static void camera_axes(double right[3], double up[3], double fwd[3]) {
  double e[3];
  eye(e);
  for (int k = 0; k < 3; k++) fwd[k] = V.target[k] - e[k];
  double fl = sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
  for (int k = 0; k < 3; k++) fwd[k] /= fl;
  right[0] = -fwd[2]; right[1] = 0; right[2] = fwd[0];  // fwd x (0,1,0)
  double rl = sqrt(right[0] * right[0] + right[2] * right[2]);
  if (rl < 1e-12) { right[0] = 1; right[2] = 0; rl = 1; }
  for (int k = 0; k < 3; k++) right[k] /= rl;
  up[0] = right[1] * fwd[2] - right[2] * fwd[1];
  up[1] = right[2] * fwd[0] - right[0] * fwd[2];
  up[2] = right[0] * fwd[1] - right[1] * fwd[0];
}

// ---- walk / fly (skinner.js startWalking, moveCamera, stopWalking): the eye moves and the orbit target goes with it,
// so leaving the walk orbits around the point the camera looks at, orbitDistance ahead ----
static void commit_field(int id, const std::string &s);
static void start_walk() {
  if (!V.loaded || V.walking || M.on) return;  // a map flies with the keys and drags to look, uncaptured, as its page
  if (V.focus >= F_FOV) commit_field(V.focus, V.edit);
  V.focus = 0;
  walk_start = snap();
  V.dist = std::max(V.dist, .01);
  V.o.turn = false;
  if (V.anim.playing) anim_toggle();  // walking hides the strip: the sequence pauses, its sound stops
  V.walking = true;
  V.keys.clear();
  V.keys[KEY_BACKQUOTE] = true;  // the toggle key's auto-repeat must not end the walk at once
  plat_walk(1, V.view.cx(), V.view.cy());
}
static void stop_walk() {
  V.keys.clear();
  if (!V.walking) return;
  V.walking = false;
  plat_walk(0, 0, 0);
  record("Walk / fly camera", walk_start);
}
static void look(int dx, int dy) {  // look.y -= movementX * .002; look.x -= movementY * .002, held inside +-(pi/2 - .001)
  double e[3];
  eye(e);
  double pitch = std::max(-M_PI / 2 + .001, std::min(M_PI / 2 - .001, V.phi - M_PI / 2 - dy * .002));
  V.theta -= dx * .002;
  V.phi = M_PI / 2 + pitch;  // the orbit offset points opposite the view: theta is the yaw, phi is pi/2 + the pitch
  V.target[0] = e[0] - V.dist * sin(V.phi) * sin(V.theta);
  V.target[1] = e[1] - V.dist * cos(V.phi);
  V.target[2] = e[2] - V.dist * sin(V.phi) * cos(V.theta);
}
static void move_camera(double dt) {
  auto down = [](int a, int b) { return (V.keys.count(a) || (b && V.keys.count(b))) ? 1.0 : 0.0; };
  double f[3], r[3] = {cos(V.theta), 0, -sin(V.theta)}, u[3], unused[3];
  if (V.o.fly) camera_axes(unused, u, f);  // fly follows the view direction
  else { f[0] = -sin(V.theta); f[1] = 0; f[2] = -cos(V.theta); }
  double fb = down('W', KEY_UP) - down('S', KEY_DOWN), lr = down('D', KEY_RIGHT) - down('A', KEY_LEFT), mv[3];
  for (int k = 0; k < 3; k++) mv[k] = f[k] * fb + r[k] * lr;
  mv[1] += down('E', 0) - down('Q', 0);
  double len = sqrt(mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2]);
  if (!len) return;
  double speed = std::max(.01, std::min(100000.0, V.o.speed)), mult = V.keys.count(KEY_SHIFT) ? 4 : V.keys.count(KEY_ALT) ? .2 : 1;
  for (int k = 0; k < 3; k++) V.target[k] += mv[k] / len * speed * mult * dt;
}
static void walk_wheel(float notches) {  // the wheel sets the speed: x1.2 away from the user, /1.2 toward, 4 significant digits
  char s[32];
  snprintf(s, sizeof s, "%.4g", std::max(.01, std::min(100000.0, (V.o.speed ? V.o.speed : 5) * (notches > 0 ? 1.2 : 1 / 1.2))));
  V.o.speed = atof(s);
}
static void set_fullscreen(bool on) {  // the 3D view alone, over the whole monitor; leaving or entering ends a walk
  if (on == V.full) return;
  stop_walk();
  V.full = on;
  plat_fullscreen(on);
}

static void layout(int w, int h) { V.view = V.full ? Rect{0, 0, std::max(w, 1), std::max(h, 1)} : Rect{LP, 0, std::max(w - LP - RP, 1), std::max(h, 1)}; }

// r149 MeshLambertMaterial, DoubleSide, legacy lights: texel x colour x (ambient 0.6 + 0.8 max(N.L, 0)), the normal
// flipped on back faces, multiplied before any clamp; no fog, linear output. 0 if the driver lacks GLSL.
static unsigned lit_program(int *u_light) {
  static const char *vs =
      "varying vec3 n; varying vec2 uv;\n"
      "void main() { n = gl_NormalMatrix * gl_Normal; uv = gl_MultiTexCoord0.xy; gl_FrontColor = gl_Color; gl_Position = ftransform(); }\n";
  static const char *fs =
      "uniform sampler2D tex; uniform vec3 light; varying vec3 n; varying vec2 uv;\n"
      "void main() {\n"
      "  vec3 N = normalize(n) * (gl_FrontFacing ? 1.0 : -1.0);\n"
      "  vec4 c = texture2D(tex, uv) * gl_Color;\n"
      "  gl_FragColor = vec4(c.rgb * (0.6 + 0.8 * max(dot(N, light), 0.0)), c.a);\n"
      "}\n";
  if (!gl2_load()) return 0;
  unsigned p = glCreateProgram();
  for (int k = 0; k < 2; k++) {
    unsigned s = glCreateShader(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
    const char *src = k ? fs : vs;
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    int ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512] = ""; glGetShaderInfoLog(s, sizeof log, nullptr, log); fprintf(stderr, "shader: %s\n", log); return 0; }
    glAttachShader(p, s);
  }
  glLinkProgram(p);
  int linked = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &linked);
  if (!linked) return 0;
  glUseProgram(p);
  glUniform1i(glGetUniformLocation(p, "tex"), 0);
  *u_light = glGetUniformLocation(p, "light");
  glUseProgram(0);
  return p;
}

// The map's shader (GL 2.0): three r149's materials as the page draws them, its point lights and its DarkStar haze.
// mode 0: texel x colour, unlit. 1: the terrain, texel x min(colour (the bake) + lights, 1). 2: a lightmapped building,
// texel x colour x min(lightmap + lights, 1) (withPointLights). 3: shapes, MeshLambert lit per vertex: texel x
// colour x (ambient + sun + every point light, linear to its range), each face its own side's. Terrain and buildings
// take only the lights that are not static (those are in their bakes). Haze: GridRender::getHaze by distance from the
// eye, t = (d - start) / (1.02 (end - start)), mixed by t (2 - t). Point lights are compiled in, as the page does.
// ponytail: every light is summed for every terrain and building pixel, as on the page; cull by distance if one stutters.
// The software renderer (softgl.c) compiles no GLSL: it knows this shader by its tag and draws it in C (map_vertex_light,
// map_fragment), so a change here needs the same change there.
struct MapGL {
  unsigned prog = 0, white = 0;
  int lights = 0, u_mode = -1, u_cut = -1, u_fog = -1, u_haze = -1, u_hazecol = -1, u_sun = -1, u_suncol = -1, u_amb = -1, u_lp = -1, u_lc = -1;
} MG;
static unsigned map_program(int lights) {
  std::string head = "// softgl: map shader\n#define LIGHTS " + std::to_string(lights) + "\n"
      "uniform int mode;\n"
      "#if LIGHTS > 0\nuniform vec4 lp[LIGHTS], lc[LIGHTS];\n#endif\n"  // eye position + range; colour + 1 when static
      "varying vec3 pos, front, back; varying vec2 uv0, uv1; varying vec4 col;\n";
  std::string vs = head +
      "uniform vec3 sun, suncol, amb;\n"
      "void main() {\n"
      "  vec4 p = gl_ModelViewMatrix * gl_Vertex;\n"
      "  pos = p.xyz; uv0 = gl_MultiTexCoord0.xy; uv1 = gl_MultiTexCoord1.xy; col = gl_Color;\n"
      "  front = back = vec3(0.0);\n"
      "  if (mode == 3) {\n"
      "    vec3 n = normalize(gl_NormalMatrix * gl_Normal);\n"
      "    float d = dot(n, sun);\n"
      "    front = amb + suncol * max(d, 0.0); back = amb + suncol * max(-d, 0.0);\n"
      "#if LIGHTS > 0\n"
      "    for (int i = 0; i < LIGHTS; i++) {\n"
      "      vec3 l = lp[i].xyz - pos; float r = length(l);\n"
      "      vec3 c = lc[i].rgb * clamp(1.0 - r / lp[i].w, 0.0, 1.0); float k = dot(n, l) / max(r, 1e-4);\n"
      "      front += c * max(k, 0.0); back += c * max(-k, 0.0);\n"
      "    }\n"
      "#endif\n"
      "  }\n"
      "  gl_Position = gl_ProjectionMatrix * p;\n"
      "}\n";
  std::string fs = head +
      "uniform sampler2D tex, lmap; uniform float cut; uniform bool fog; uniform vec2 haze; uniform vec3 hazecol;\n"
      "vec3 dynamic() {\n"
      "  vec3 s = vec3(0.0);\n"
      "#if LIGHTS > 0\n"
      "  for (int i = 0; i < LIGHTS; i++) if (lc[i].a < 0.5) s += lc[i].rgb * max(0.0, 1.0 - distance(pos, lp[i].xyz) / lp[i].w);\n"
      "#endif\n"
      "  return s;\n"
      "}\n"
      "void main() {\n"
      "  vec4 t = texture2D(tex, uv0), c = mode == 1 ? t : t * col;\n"
      "  if (c.a < cut) discard;\n"
      "  if (mode == 1) c.rgb *= min(col.rgb + dynamic(), 1.0);\n"
      "  else if (mode == 2) c.rgb *= min(texture2D(lmap, uv1).rgb + dynamic(), 1.0);\n"
      "  else if (mode == 3) c.rgb *= gl_FrontFacing ? front : back;\n"
      "  if (fog) { float h = clamp((length(pos) - haze.x) / (1.02 * (haze.y - haze.x)), 0.0, 1.0); c.rgb = mix(c.rgb, hazecol, h * (2.0 - h)); }\n"
      "  gl_FragColor = c;\n"
      "}\n";
  if (!gl2_load()) return 0;
  unsigned p = glCreateProgram(), sh[2];
  for (int k = 0; k < 2; k++) {
    sh[k] = glCreateShader(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
    const char *src = k ? fs.c_str() : vs.c_str();
    glShaderSource(sh[k], 1, &src, nullptr);
    glCompileShader(sh[k]);
    int ok = 0;
    glGetShaderiv(sh[k], GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512] = ""; glGetShaderInfoLog(sh[k], sizeof log, nullptr, log); fprintf(stderr, "map shader: %s\n", log); }
    glAttachShader(p, sh[k]);
  }
  glLinkProgram(p);
  int linked = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &linked);
  glDeleteShader(sh[0]);
  glDeleteShader(sh[1]);
  if (!linked) { glDeleteProgram(p); return 0; }
  glUseProgram(p);
  glUniform1i(glGetUniformLocation(p, "tex"), 0);
  glUniform1i(glGetUniformLocation(p, "lmap"), 1);
  glUseProgram(0);
  return p;
}

// ---- maps: GL side. Each part's vertices as loaded (not centred), one index run per material, its textures. ----
static void free_map() {
  for (auto &p : M.parts) for (auto &t : p.tex) if (t.id) glDeleteTextures(1, &t.id);
  for (auto &[slot, id] : M.terrain.tex) if (id) glDeleteTextures(1, &id);
  for (auto &o : M.objects) if (o.light_tex) glDeleteTextures(1, &o.light_tex);
  if (M.terrain.list) glDeleteLists(M.terrain.list, 1);
  for (auto &im : M.sky.images) if (im.id) glDeleteTextures(1, &im.id);
  for (auto &im : M.own_sky.images) if (im.id) glDeleteTextures(1, &im.id);  // the map's own, while another sky shows
  for (auto &p : M.planets) if (p.image.id) glDeleteTextures(1, &p.image.id);
  for (auto &im : M.flare) if (im.id) glDeleteTextures(1, &im.id);
  if (MG.white) glDeleteTextures(1, &MG.white);
  if (MG.prog) glDeleteProgram(MG.prog);
  MG = MapGL();
  M = MapScene();
  // Volumes read whole from zips ("pack.zip|missions/X.ted") were this map's; the next map reads its own. Only the
  // main thread touches `zips` here: the texture-size threads run inside ensure_meta and are joined before it returns.
  for (auto it = zips.begin(); it != zips.end();) it = it->first.find('|') != std::string::npos ? zips.erase(it) : std::next(it);
}
// viewer.js buildTerrain: one tile's squares (holes left out) sorted by slot, each with its own four corners (the
// slot's texture turned by the square's orientation, the lightmap as vertex colour) and the checkerboard diagonal.
// Compiled into a display list: the driver keeps it, and every tile of the repeat calls it.
static void upload_terrain(MapScene &s) {
  MapTerrain &t = s.terrain;
  const TBlock &b = t.block;
  int size = b.size, unit = t.index.unit, light_step = (b.light_width - 1) / size;
  float corners[8][4][2];  // lower-left, lower-right, upper-right, upper-left for the 3-bit orientation
  for (int o = 0; o < 8; o++) {
    float uv[8][2] = {};
    uv[0][0] = 0; uv[0][1] = 1; uv[2][0] = 0; uv[2][1] = 0; uv[4][0] = 1; uv[4][1] = 0; uv[6][0] = 1; uv[6][1] = 1;
    auto swap = [&](int a, int c) { std::swap(uv[a][0], uv[c][0]); std::swap(uv[a][1], uv[c][1]); };
    if (o & 2) { swap(0, 6); swap(2, 4); }
    if (o & 4) { swap(0, 2); swap(4, 6); }
    if (o & 1) { swap(2, 4); swap(2, 6); swap(2, 0); }
    int order[4] = {0, 6, 4, 2};
    for (int k = 0; k < 4; k++) { corners[o][k][0] = uv[order[k]][0]; corners[o][k][1] = uv[order[k]][1]; }
  }
  std::vector<int> order;
  for (int sq = 0; sq < size * size; sq++) if (!(b.pairs[sq * 2] >> 3 & 7)) order.push_back(sq);
  std::stable_sort(order.begin(), order.end(), [&](int a, int c) { return b.pairs[a * 2 + 1] < b.pairs[c * 2 + 1]; });
  std::vector<float> pos(order.size() * 12), uv(order.size() * 8);
  std::vector<uint8_t> col(order.size() * 16);
  std::vector<uint32_t> idx(order.size() * 6);
  std::vector<std::pair<int, int>> runs;  // (slot, first square in `order`)
  for (size_t n = 0; n < order.size(); n++) {
    int sq = order[n], x = sq % size, y = sq / size, slot = b.pairs[sq * 2 + 1];
    int px[4] = {x, x + 1, x + 1, x}, py[4] = {y, y, y + 1, y + 1};
    for (int k = 0; k < 4; k++) {
      pos[n * 12 + k * 3] = (float)(px[k] * unit);
      pos[n * 12 + k * 3 + 1] = b.heights[(size_t)py[k] * (size + 1) + px[k]];
      pos[n * 12 + k * 3 + 2] = (float)(-py[k] * unit);
      uv[n * 8 + k * 2] = corners[b.pairs[sq * 2] & 7][k][0];
      uv[n * 8 + k * 2 + 1] = corners[b.pairs[sq * 2] & 7][k][1];
      uint16_t packed = b.light[(size_t)py[k] * light_step * b.light_width + px[k] * light_step];
      col[n * 16 + k * 4] = (uint8_t)((packed >> 8 & 15) * 17);
      col[n * 16 + k * 4 + 1] = (uint8_t)((packed >> 4 & 15) * 17);
      col[n * 16 + k * 4 + 2] = (uint8_t)((packed & 15) * 17);
      col[n * 16 + k * 4 + 3] = 255;
    }
    static const int split[2][6] = {{0, 1, 2, 0, 2, 3}, {0, 1, 3, 1, 2, 3}};  // ponytail: no Starsiege splitBit (T1 packs lack it)
    for (int k = 0; k < 6; k++) idx[n * 6 + k] = (uint32_t)(n * 4 + split[(x ^ y) & 1][k]);
    if (runs.empty() || runs.back().first != slot) runs.push_back({slot, (int)n});
  }
  for (auto &[slot, px] : s.terrain_px) t.tex[slot] = terrain_upload(px.px.data(), px.w, px.h);
  s.terrain_px.clear();
  glEnableClientState(GL_VERTEX_ARRAY);
  glEnableClientState(GL_TEXTURE_COORD_ARRAY);
  glVertexPointer(3, GL_FLOAT, 0, pos.data());
  glTexCoordPointer(2, GL_FLOAT, 0, uv.data());
  glColorPointer(4, GL_UNSIGNED_BYTE, 0, col.data());
  t.list = glGenLists(1);
  glNewList(t.list, GL_COMPILE);
  for (size_t r = 0; r < runs.size(); r++) {
    int first = runs[r].second, count = (r + 1 < runs.size() ? runs[r + 1].second : (int)order.size()) - first;
    auto it = t.tex.find(runs[r].first);
    if (it != t.tex.end()) {  // texture x baked light
      glEnableClientState(GL_COLOR_ARRAY);  // client state acts now, while the draw is compiled
      glEnable(GL_TEXTURE_2D);
      glBindTexture(GL_TEXTURE_2D, it->second);
    } else {  // viewer.js: a slot without a texture is plain magenta, unlit (a white texel under it, for the shader)
      glDisableClientState(GL_COLOR_ARRAY);
      glEnable(GL_TEXTURE_2D);
      glBindTexture(GL_TEXTURE_2D, MG.white);
      glColor4ub(0xcc, 0, 0xcc, 255);
    }
    glDrawElements(GL_TRIANGLES, count * 6, GL_UNSIGNED_INT, idx.data() + first * 6);
  }
  glEndList();
  glDisableClientState(GL_COLOR_ARRAY);
  glDisableClientState(GL_VERTEX_ARRAY);
  glDisableClientState(GL_TEXTURE_COORD_ARRAY);
  glDisable(GL_TEXTURE_2D);
}
static void upload_sky(MapSky &sky) {  // its textures as the page loads them: mipmapped, clamped to the edge
  for (auto &im : sky.images) {
    if (!im.w) continue;
    im.id = upload_mip(im.px.data(), im.w, im.h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    im.px = {};
  }
}
static void upload_map(MapScene &s) {
  static const unsigned char white[4] = {255, 255, 255, 255};  // under untextured draws, so texel x colour holds
  MG.white = upload(white, 1, 1);
  if (!getenv("SKINNER_NO_SHADERS")) {  // the variable tests the fixed-function fallback (linear fog, no point lights)
    int n = (int)std::min<size_t>(s.lights.size(), 64);
    if (n < (int)s.lights.size()) s.warnings.push_back("Point lights after the first 64 not drawn (" + std::to_string(s.lights.size()) + " in the mission)");
    MG.prog = map_program(n);
    if (!MG.prog && n) {
      MG.prog = map_program(n = 0);
      s.warnings.push_back("Point lights not drawn: the driver's shader limits");
    }
    MG.lights = n;
    if (MG.prog) {
      auto at = [](const char *name) { return glGetUniformLocation(MG.prog, name); };
      MG.u_mode = at("mode"); MG.u_cut = at("cut"); MG.u_fog = at("fog"); MG.u_haze = at("haze"); MG.u_hazecol = at("hazecol");
      MG.u_sun = at("sun"); MG.u_suncol = at("suncol"); MG.u_amb = at("amb"); MG.u_lp = at("lp"); MG.u_lc = at("lc");
    }
  }
  if (s.terrain.ok) upload_terrain(s);
  for (auto &p : s.parts) {
    busy("Loading " + s.name + " textures", &p - s.parts.data(), s.parts.size());
    if (!p.ok) continue;
    const dts::Model &m = p.model;
    p.v.assign(m.vertices.begin(), m.vertices.end());
    p.uv.assign(m.uvs.begin(), m.uvs.end());
    std::vector<std::vector<uint32_t>> by(m.material_textures.size());  // viewer.js loadModel: merge to one draw per material
    for (auto &g : m.groups)
      if (g.material >= 0 && g.material < (int)by.size()) by[g.material].insert(by[g.material].end(), m.indices.begin() + g.start, m.indices.begin() + g.start + g.count);
    for (size_t k = 0; k < by.size(); k++) {
      if (by[k].empty()) continue;
      p.runs.push_back({(int)p.idx.size(), (int)by[k].size(), (int)k});
      p.idx.insert(p.idx.end(), by[k].begin(), by[k].end());
    }
    p.tex.assign(m.material_textures.size(), MapTex());
    for (size_t k = 0; k < p.tex.size(); k++) {
      const std::string &name = m.material_textures[k];
      MapTex &t = p.tex[k];
      // viewer.js: a shape's TS flags draw transparent (0x1000) colour-keyed with depth and translucent (0x2000)
      // blended without; a model without flags (the interiors) is blended when its texture has alpha.
      uint32_t flags = k < m.material_flags.size() ? m.material_flags[k] : 0;
      bool flagged = !m.material_flags.empty();
      t.mode = flagged ? (flags & 0x2000 ? 2 : flags & 0x1000 ? 1 : 0) : 0;
      t.cut = flagged && (flags & 0x1000) ? .5f : 0;
      t.unlit = flagged && (flags & 0x3100);
      t.nofog = flagged && (flags & 0x2000);  // translucent: no haze
      std::vector<uint8_t> bmp;  // import_mission marks an additive bitmap (BMA_ADDITIVE) 0x10000
      t.add = (flags & 0x2000) && !name.empty() && s.files.read(path_stem(name) + ".bmp", bmp) && (pbmp_attributes(bmp) & 16);
      if (name.empty() || name[0] == '[') { t.blank = true; continue; }
      int w, h;
      unsigned char *px = map_texture(s, name, !p.interior, &w, &h);  // shapes keep their colour key; buildings stay as baked
      if (!px) { t.missing = true; continue; }
      bool alpha = false;
      for (int i = 0; i < w * h && !alpha; i++) alpha = px[i * 4 + 3] < 255;
      if (!flagged && alpha) { t.mode = 2; t.cut = .02f; }
      t.id = upload_mip(px, w, h);
      free(px);
    }
    p.n = vertex_normals(p.v, p.idx);
  }
  // Building lightmaps: linear, no mip levels (they would bleed between atlas cells), as the page loads them. The
  // atlas is padded to a power-of-two height for GL 1.x, its coordinates scaled to match.
  for (auto &o : s.objects) {
    if (!o.lm.w || !gl13_load()) continue;
    int h2 = 1;
    while (h2 < o.lm.h) h2 *= 2;
    std::vector<unsigned char> rgba((size_t)o.lm.w * h2 * 4, 0);
    for (size_t i = 0; i < (size_t)o.lm.w * o.lm.h; i++) { memcpy(&rgba[i * 4], &o.lm.rgb[i * 3], 3); rgba[i * 4 + 3] = 255; }
    if (!o.lm.anim.empty()) {  // its animated lights at time 0 (viewer.js step(0)), kept to step on
      auto a = std::make_shared<LightAnim>();
      if (parse_light_anim(o.lm.anim, *a)) {
        a->base = o.lm.rgb;
        a->width = o.lm.w;
        step_light_anim(*a, 0, rgba);
        o.anim = a;
      } else s.warnings.push_back("Animated lights of " + o.name + " not drawn: bad animation");
    }
    o.light_tex = upload(rgba.data(), o.lm.w, h2);
    if (o.anim) o.lm_px = rgba;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    for (size_t i = 1; i < o.lm.uv.size(); i += 2) o.lm.uv[i] = (float)(o.lm.uv[i] * o.lm.h / h2);
    o.lm.rgb = {};
  }
  upload_sky(s.sky);  // planets magnified unfiltered
  for (auto &p : s.planets) {
    p.image.id = upload_mip(p.image.px.data(), p.image.w, p.image.h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p.image.px = {};
  }
  for (auto &im : s.flare) {  // as the sky's (the page's default texture: mipmapped, clamped); w and h stay for sizing
    im.id = upload_mip(im.px.data(), im.w, im.h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    im.px = {};
  }
  for (auto &c : s.clips) {  // the first frame, until the clock moves it
    c.v.assign(c.c.frames[0].begin(), c.c.frames[0].end());
    c.n = vertex_normals(c.v, c.idx);
    c.slot.clear();
    for (auto &g : c.groups) c.slot.push_back(g.material);
  }
}
// ---- the Sky, Weather and Terrain lists (viewer.js; Tribes 1 only, from the library's own files) ----
// Sky and Weather: one entry per distinct textured sky or weather among the library's loose missions (the page lists
// its imported packs, which come from loose missions too), labelled as viewer.js listText. Scanned when a map opens
// and the library has changed since.
struct SkyEntry { std::string id, section, path; std::vector<std::string> maps; double visible = 0; };
struct WeatherEntry { std::string id, section, name; std::vector<std::string> maps; MapScene::Weather w; };
struct MapLists { std::string stamp; std::vector<SkyEntry> skies; std::vector<WeatherEntry> weathers; double took = 0; } ML;
static std::string list_text(const std::string &section, const std::string &name, const std::vector<std::string> &maps) {
  std::string s;
  for (const std::string &p : {section, name, maps[0] + (maps.size() > 1 ? " +" + std::to_string(maps.size() - 1) : "")})
    if (!p.empty()) s += (s.empty() ? "" : " \xc2\xb7 ") + p;
  return s;
}
static std::string short_id(const std::vector<uint8_t> &b) { char s[16]; snprintf(s, sizeof s, "%08x", crc32_of(b)); return s; }
static std::string short_id(const std::string &k) { return short_id(std::vector<uint8_t>(k.begin(), k.end())); }
static void scan_lists() {
  std::string stamp = L.dir + "|" + std::to_string(L.maps.size());
  if (ML.stamp == stamp) return;
  double t0 = plat_time();
  ML = MapLists();
  ML.stamp = stamp;
  std::map<std::string, size_t> skies, weathers;
  ScanCache cache;
  SCAN = &cache;
  // Missions inside zips are listed too (the page imports loose missions only). The volumes such a mission reads into
  // memory are dropped after it, as free_map drops a map's; the open map's own stay.
  std::set<std::string> open_map_volumes;
  for (auto &kv : zips) if (kv.first.find('|') != std::string::npos) open_map_volumes.insert(kv.first);
  auto drop_volumes = [&] {
    for (auto it = zips.begin(); it != zips.end();)
      it = it->first.find('|') != std::string::npos && !open_map_volumes.count(it->first) ? zips.erase(it) : std::next(it);
  };
  size_t done = 0;
  for (auto &e : L.maps) {
    drop_volumes();
    busy("Reading the maps' skies and weather", done++, L.maps.size());
    MapScene t;
    try { load_mission(t, e.path, "", 1); } catch (const std::exception &) { continue; }
    std::string section = lower(e.family) == "base" ? "" : e.family;
    auto note = [&](auto &list, std::map<std::string, size_t> &seen, const std::string &key, auto fill) {
      auto [it, fresh] = seen.emplace(key, list.size());
      if (fresh) { list.emplace_back(); list.back().id = short_id(key); list.back().section = section; fill(list.back()); }
      else if (list[it->second].section != section) list[it->second].section.clear();  // noted while every map with it shares it
      list[it->second].maps.push_back(e.name);
    };
    if (t.sky.textured) note(ML.skies, skies, t.sky.key, [&](SkyEntry &s) { s.path = e.path; s.visible = t.terrain.visible; });
    if (const auto &w = t.weather; w.on) {
      char key[160];
      snprintf(key, sizeof key, "%d %.17g %.17g %.17g %.17g", w.rain, w.intensity, w.wind[0], w.wind[1], w.wind[2]);
      note(ML.weathers, weathers, key, [&](WeatherEntry &x) {  // app.py scene_weather's name
        char n[96];
        int at = snprintf(n, sizeof n, "%s %d%%", w.rain ? "Rain" : "Snow", (int)std::nearbyint(100 * w.intensity));
        if (w.wind[0] || w.wind[1]) snprintf(n + at, sizeof n - at, " \xc2\xb7 wind %g %g", std::nearbyint(w.wind[0] * 100) / 100, std::nearbyint(w.wind[1] * 100) / 100);
        x.name = n;
        x.w = w;
        x.w.drops.clear();
      });
    }
  }
  drop_volumes();
  SCAN = nullptr;
  std::stable_sort(ML.skies.begin(), ML.skies.end(), [](const SkyEntry &a, const SkyEntry &b) { return natural_less(list_text(a.section, "", a.maps), list_text(b.section, "", b.maps)); });
  std::stable_sort(ML.weathers.begin(), ML.weathers.end(), [](const WeatherEntry &a, const WeatherEntry &b) { return natural_less(list_text(a.section, a.name, a.maps), list_text(b.section, b.name, b.maps)); });
  ML.took = plat_time() - t0;
}
// viewer.js showSky: another mission's sky on its own dome (shaped by that mission's visible distance), without the
// map's stars, planets and flare; its haze measured from it (probe_haze). -1: the map's own back.
static void show_sky(int i) {
  if (M.sky_pick >= 0) {
    for (auto &im : M.sky.images) if (im.id) glDeleteTextures(1, &im.id);
    M.sky = std::move(M.own_sky);
    M.own_sky = MapSky();
    std::copy(M.own_haze, M.own_haze + 3, M.haze);
    M.sky_pick = -1;
  }
  if (i < 0 || i >= (int)ML.skies.size()) return;
  MapScene t;
  try { load_mission(t, ML.skies[i].path, "", 2); } catch (const std::exception &) {}
  if (!t.sky.textured) { V.status = "Could not read the sky of " + ML.skies[i].maps[0] + "."; return; }
  upload_sky(t.sky);
  M.own_sky = std::move(M.sky);
  std::copy(M.haze, M.haze + 3, M.own_haze);
  M.sky = std::move(t.sky);
  M.sky.visible = ML.skies[i].visible;
  M.sky_pick = i;
  M.probe = true;
}
// viewer.js showWeather: another map's rain or snow (-1 the map's own, -2 none), its drops seeded afresh.
static void show_weather(int i) {
  M.weather_pick = i >= 0 && i < (int)ML.weathers.size() ? i : i == -2 ? -2 : -1;
  M.weather = M.weather_pick >= 0 ? ML.weathers[i].w : M.weather_pick == -2 ? MapScene::Weather() : M.own_weather;
  seed_drops(M.weather);
}
// The Terrain list (tools/t1_terrain_sets.py, its T1 worlds): <world>.terrain.dat lists each tile's file and corner
// types (top left, top right, bottom right, bottom left). A terrain slot is a stock tile when its file's bytes are a
// listed tile's (the first such, world by world: the pack's 'stock'). A world chosen puts on each square that world's
// tile whose corners have the same roles, turned or mirrored when only that fits, else a blend of its ground.
static const char *const T1_WORLDS[6] = {"lush", "desert", "ice", "mars", "mud", "alien"};
static const std::vector<std::string> T1_ROLES[6] = {  // each world's types in Terrain.dat order, by role
    {"ground3", "ground2", "ground", "rock", "ground4", "path", "pad", "road", "rockmix"},
    {"ground", "ground2", "rock", "ground3", "rockmix", "road", "pad", "pad"},
    {"ground", "ground2", "ground3", "rock", "rockmix", "path"},
    {"ground", "ground2", "rockmix", "rock", "ground3", "ground4"},
    {"ground", "ground2", "rock", "ground3", "rockmix"},
    {"ground", "ground2", "ground4", "moss", "pathmoss", "path"}};  // alien's moss is its own, not other worlds' grass
static int wanted_type(int target, int type, int source) {  // role_type of the target type's role: -1 the map keeps its own
  static const std::map<std::string, std::string> fallback = {{"ground4", "ground3"}, {"ground3", "ground2"}, {"ground2", "ground"},
      {"rockmix", "rock"}, {"rock", "ground3"}, {"path", "ground2"}, {"moss", "ground3"}, {"pathmoss", "path"}};
  std::string role = type < (int)T1_ROLES[target].size() ? T1_ROLES[target][type] : "";
  if (role == "pad" || role == "road") return -1;  // man-made
  const auto &roles = T1_ROLES[source];
  while (!role.empty() && std::find(roles.begin(), roles.end(), role) == roles.end()) {
    auto f = fallback.find(role);
    role = f == fallback.end() ? "" : f->second;
  }
  return role.empty() ? -1 : (int)(std::find(roles.begin(), roles.end(), role) - roles.begin());
}
static std::array<int, 4> turn_corners(std::array<int, 4> c, int k) {  // turned(): k >= 4 mirrors, then k % 4 quarter turns clockwise
  if (k >= 4) c = {c[1], c[0], c[3], c[2]};
  for (int i = 0; i < k % 4; i++) c = {c[3], c[0], c[1], c[2]};
  return c;
}
static std::vector<std::pair<int, int>> match_tiles(int target, int source) {  // match_t1: per target tile (source tile, turn) or (-1, 0)
  const auto &T = M.tiles;
  std::map<std::array<int, 4>, std::vector<std::pair<int, int>>> found;  // corners -> tiles, from the first turn that makes them only
  for (int k = 0; k < 8; k++)
    for (int i = 0; i < (int)T.corners[source].size(); i++) {
      auto &f = found[turn_corners(T.corners[source][i], k)];
      if (f.empty() || f[0].second == k) f.push_back({i, k});
    }
  std::vector<std::pair<int, int>> out;
  std::map<std::array<int, 4>, int> seen;  // variants(): the tile's ordinal among those with its corners
  for (auto &c : T.corners[target]) {
    int ordinal = seen[c]++;
    std::array<int, 4> want;
    bool own = false;
    for (int k = 0; k < 4; k++) own = (want[k] = wanted_type(target, c[k], source)) < 0 || own;
    auto it = own ? found.end() : found.find(want);
    out.push_back(it == found.end() ? std::make_pair(-1, 0) : it->second[ordinal % it->second.size()]);
  }
  return out;
}
static bool tile_bytes(const std::string &name, std::vector<uint8_t> &b) {  // its .png, else its .bmp (tile_png)
  return M.files.read(path_stem(name) + ".png", b) || M.files.read(path_stem(name) + ".bmp", b);
}
static void build_tiles() {
  auto &T = M.tiles;
  if (T.built) return;
  T.built = true;
  std::map<std::string, std::pair<int, int>> stock;  // a tile file's bytes -> the first (world, tile) with them
  auto key = [](const std::vector<uint8_t> &b) { return std::to_string(b.size()) + ":" + short_id(b); };
  for (int w = 0; w < 6; w++) {
    std::vector<uint8_t> d;
    if (!M.files.read(std::string(T1_WORLDS[w]) + ".terrain.dat", d) || d.size() < 8) continue;
    int32_t types = (int32_t)le32(&d[0]), tiles = (int32_t)le32(&d[4]);
    size_t at = 8 + (size_t)std::max(types, 0) * 32;
    if (types < 0 || tiles < 0 || d.size() < at + (size_t)tiles * 276) continue;  // read_tile_table: a short table
    for (int i = 0; i < tiles; i++) {
      const uint8_t *r = &d[at + (size_t)i * 276];
      T.file[w].push_back(std::string((const char *)r, strnlen((const char *)r, 256)));
      T.corners[w].push_back({r[256], r[257], r[258], r[259]});
      std::vector<uint8_t> b;
      if (tile_bytes(T.file[w].back(), b)) stock.emplace(key(b), std::make_pair(w, i));
    }
  }
  for (int slot = 0; slot < (int)M.terrain.names.size(); slot++) {  // each slot with a texture (uploaded, or decoded headless)
    std::vector<uint8_t> b;
    if ((M.terrain.tex.count(slot) || M.terrain_px.count(slot)) && tile_bytes(M.terrain.names[slot], b))
      if (auto it = stock.find(key(b)); it != stock.end()) T.stock[slot] = it->second;
  }
}
// Another world's tile: a classic bitmap in that world's own palette (day or night, as the map's), as the game colours
// a world's bitmaps; with the map's palette it came out speckled. A PNG install has no palettes: as the map's.
// ponytail: the Python tool decodes no PBMP tile without a mission palette, so classic installs have no oracle.
static unsigned char *world_texture(int world, const std::string &name, int *w, int *h) {
  auto &T = M.tiles;
  if (!T.pal_read[world]) {
    T.pal_read[world] = true;
    std::vector<uint8_t> b;
    MisPal &p = T.pal[world];
    if (M.files.read(std::string(T1_WORLDS[world]) + (M.night ? ".night.ppl" : ".day.ppl"), b) && read_pl98(b, p.by_id) && b.size() >= 52 + 1028)
      p.first = le32(&b[52 + 1024]);
    else p.by_id.clear();
  }
  if (T.pal[world].by_id.empty() || M.pal.by_id.empty()) return map_texture(M, name, false, w, h);
  std::swap(M.pal, T.pal[world]);
  unsigned char *px = map_texture(M, name, false, w, h);
  std::swap(M.pal, T.pal[world]);
  return px;
}
struct Rgb { int w = 0, h = 0; std::vector<float> px; };  // float RGB, as the tools' numpy arrays
static Rgb tile_rgb(const std::string &name, int world = -1) {  // world: another world's tile (world_texture)
  Rgb im;
  unsigned char *p = world < 0 ? map_texture(M, name, false, &im.w, &im.h) : world_texture(world, name, &im.w, &im.h);
  if (!p) return Rgb();
  im.px.resize((size_t)im.w * im.h * 3);
  for (size_t i = 0; i < (size_t)im.w * im.h; i++) for (int c = 0; c < 3; c++) im.px[i * 3 + c] = p[i * 4 + c];
  free(p);
  return im;
}
// PIL's GaussianBlur(radius), as a true gaussian of that deviation with the edge pixels repeated.
static std::vector<float> blur(const std::vector<float> &in, int w, int h, double sigma) {
  int r = (int)std::ceil(sigma * 3);
  std::vector<float> k(2 * r + 1), tmp(in.size()), out(in.size());
  double sum = 0;
  for (int i = -r; i <= r; i++) sum += (k[i + r] = (float)std::exp(-i * i / (2 * sigma * sigma)));
  for (auto &v : k) v = (float)(v / sum);
  for (int pass = 0; pass < 2; pass++) {
    const std::vector<float> &a = pass ? tmp : in;
    std::vector<float> &b = pass ? out : tmp;
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        for (int c = 0; c < 3; c++) {
          float s = 0;
          for (int i = -r; i <= r; i++) {
            int xx = pass ? x : std::max(0, std::min(w - 1, x + i)), yy = pass ? std::max(0, std::min(h - 1, y + i)) : y;
            s += k[i + r] * a[((size_t)yy * w + xx) * 3 + c];
          }
          b[((size_t)y * w + x) * 3 + c] = s;
        }
  }
  return out;
}
// type_palettes: per type, four colours of the world's blurred solid tiles (PIL's quantize(4): median cut, here the
// fullest box split at the median of its widest channel, each box's mean).
static void tile_palettes(int world) {
  auto &T = M.tiles;
  if (T.paletted[world]) return;
  T.paletted[world] = true;
  std::map<int, std::vector<std::array<float, 3>>> solid;
  for (size_t i = 0; i < T.corners[world].size(); i++) {
    const auto &c = T.corners[world][i];
    if (c[0] != c[1] || c[0] != c[2] || c[0] != c[3]) continue;
    Rgb im = tile_rgb(T.file[world][i]);
    if (!im.w) continue;
    std::vector<float> b = blur(im.px, im.w, im.h, im.w / 16.0);
    auto &px = solid[c[0]];
    for (size_t p = 0; p < b.size(); p += 3) px.push_back({std::nearbyint(b[p]), std::nearbyint(b[p + 1]), std::nearbyint(b[p + 2])});
  }
  for (auto &[type, px] : solid) {
    std::vector<std::pair<size_t, size_t>> boxes = {{0, px.size()}};
    while (boxes.size() < 4) {
      auto big = std::max_element(boxes.begin(), boxes.end(), [](auto &a, auto &b) { return a.second - a.first < b.second - b.first; });
      auto [lo, hi] = *big;
      if (hi - lo < 2) break;
      int axis = 0;
      float widest = -1;
      for (int c = 0; c < 3; c++) {
        auto [mn, mx] = std::minmax_element(px.begin() + lo, px.begin() + hi, [c](auto &a, auto &b) { return a[c] < b[c]; });
        if ((*mx)[c] - (*mn)[c] > widest) { widest = (*mx)[c] - (*mn)[c]; axis = c; }
      }
      size_t mid = (lo + hi) / 2;
      std::nth_element(px.begin() + lo, px.begin() + mid, px.begin() + hi, [axis](auto &a, auto &b) { return a[axis] < b[axis]; });
      *big = {lo, mid};
      boxes.push_back({mid, hi});
    }
    for (auto [lo, hi] : boxes) {
      std::array<double, 3> s = {0, 0, 0};
      for (size_t i = lo; i < hi; i++) for (int c = 0; c < 3; c++) s[c] += px[i][c];
      T.palette[world][type].push_back({(float)std::nearbyint(s[0] / (hi - lo)), (float)std::nearbyint(s[1] / (hi - lo)), (float)std::nearbyint(s[2] / (hi - lo))});
    }
  }
}
// blend_tile: a transition tile from its corners' grounds (materials: the source's type, -1 the map's own tile).
// Inside, each pixel leans to the type whose colours are nearest the blurred own tile there, so paths keep the stock
// shapes; toward the edges the corners' bilinear weights take over, so neighbours meet.
static std::vector<unsigned char> blend_tile(const std::array<int, 4> &types, const std::array<int, 4> &materials,
                                             const std::map<int, Rgb> &images, const Rgb &own, int world) {
  const int size = own.w;
  const auto &pal = M.tiles.palette[world];
  bool shaped = std::all_of(types.begin(), types.end(), [&](int t) { return pal.count(t); });
  std::vector<float> blurred = shaped ? blur(own.px, size, size, size / 16.0) : std::vector<float>();
  std::map<int, int> material;  // dict(zip(types, materials)): a later corner of a type wins
  for (int k = 0; k < 4; k++) material[types[k]] = materials[k];
  std::vector<unsigned char> out((size_t)size * size * 4, 255);
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      double u = x / (size - 1.0), v = y / (size - 1.0), corner[4] = {(1 - u) * (1 - v), u * (1 - v), u * v, (1 - u) * v};
      double edge = std::max(0.0, std::min(1.0, std::min(std::min(u, 1 - u), std::min(v, 1 - v)) * 16));
      std::map<int, double> weight;
      for (int k = 0; k < 4; k++) weight[types[k]] += corner[k];
      size_t at = (size_t)y * size + x;
      if (shaped) {
        std::map<int, double> distance, near;
        double nearest = 1e30, total = 0;
        for (auto &[type, w] : weight) {
          double d = 1e30;
          for (auto &c : pal.at(type)) d = std::min(d, std::sqrt(std::pow(blurred[at * 3] - c[0], 2) + std::pow(blurred[at * 3 + 1] - c[1], 2) + std::pow(blurred[at * 3 + 2] - c[2], 2)));
          nearest = std::min(nearest, distance[type] = d);
        }
        for (auto &[type, w] : weight) total += (near[type] = std::exp((nearest - distance[type]) / 8) * (w + .05) * (w + .05));
        for (auto &[type, w] : weight) w = (1 - edge) * w + edge * near[type] / total;
      }
      std::map<int, double> by;
      for (auto &[type, m] : material) by[m] += weight[type];
      double total = 0, rgb[3] = {0, 0, 0};
      for (auto &[m, w] : by) total += (w = w * w);
      for (auto &[m, w] : by) {
        const Rgb &im = m < 0 ? own : images.at(m);
        for (int c = 0; c < 3; c++) rgb[c] += w * im.px[at * 3 + c];
      }
      for (int c = 0; c < 3; c++) out[at * 4 + c] = (unsigned char)std::nearbyint(std::max(0.0, std::min(255.0, rgb[c] / total)));
    }
  return out;
}
// One T1 set (a world chosen): per target world its match_tiles row, and the world's first solid tile of each type.
struct TileSet { int world; std::map<int, std::vector<std::pair<int, int>>> rows; std::map<int, Rgb> solids; };
static TileSet tile_set(int world) {
  TileSet s{world, {}, {}};
  const auto &T = M.tiles;
  for (size_t i = 0; i < T.corners[world].size(); i++) {
    const auto &c = T.corners[world][i];
    if (c[0] == c[1] && c[0] == c[2] && c[0] == c[3] && !s.solids.count(c[0]))
      if (Rgb im = tile_rgb(T.file[world][i], world); im.w) s.solids[c[0]] = std::move(im);
  }
  return s;
}
// The set's tile for the target world's tile `index`, RGBA: the world's tile turned (kind 'm') or a blend ('b');
// empty (kind 'o') where the map keeps its own. The own tile is the stock tile (a slot's file has its bytes).
static std::vector<unsigned char> set_tile(TileSet &s, int target, int index, int &w, int &h, char &kind) {
  const auto &T = M.tiles;
  const int world = s.world;
  if (!s.rows.count(target)) s.rows[target] = match_tiles(target, world);
  auto [j, k] = s.rows[target][index];
  std::vector<unsigned char> out;
  kind = 'o';
  if (j >= 0) {  // mirrored left-right when k >= 4, then k % 4 quarter turns clockwise
    unsigned char *p = world_texture(world, T.file[world][j], &w, &h);
    if (!p) return out;
    out.assign(p, p + (size_t)w * h * 4);
    free(p);
    if (k >= 4)
      for (int y = 0; y < h; y++) for (int x = 0; x < w / 2; x++) for (int c = 0; c < 4; c++) std::swap(out[((size_t)y * w + x) * 4 + c], out[((size_t)y * w + w - 1 - x) * 4 + c]);
    for (int q = 0; q < k % 4; q++) {  // np.rot90(image, -1): out(x, y) = in(y, h - 1 - x)
      std::vector<unsigned char> r(out.size());
      for (int y = 0; y < w; y++) for (int x = 0; x < h; x++) memcpy(&r[((size_t)y * h + x) * 4], &out[((size_t)(h - 1 - x) * w + y) * 4], 4);
      out.swap(r);
      std::swap(w, h);
    }
    kind = 'm';
    return out;
  }
  // build_sets blended(): none when it would be all the map's own, or a ground lacks a tile
  const auto &corners = T.corners[target][index];
  std::array<int, 4> want;
  bool any = false, missing = false;
  for (int c = 0; c < 4; c++) {
    want[c] = wanted_type(target, corners[c], world);
    any = any || want[c] >= 0;
    missing = missing || (want[c] >= 0 && !s.solids.count(want[c]));
  }
  if (!any || missing) return out;
  Rgb own = tile_rgb(T.file[target][index]);
  if (!own.w || own.w != own.h || own.w != s.solids.begin()->second.w) return out;  // ponytail: no bicubic resize (stock tiles share one size)
  tile_palettes(target);
  w = h = own.w;
  kind = 'b';
  return blend_tile(corners, want, s.solids, own, target);
}
// viewer.js showTerrain with a T1 set: each stock slot of another world takes the chosen world's tile (-1: own back).
static void show_terrain(int world) {
  auto &T = M.tiles;
  for (int slot : T.swapped) {  // the own tile back into the same texture
    int w, h;
    if (unsigned char *px = map_texture(M, M.terrain.names[slot], false, &w, &h)) { terrain_upload(px, w, h, M.terrain.tex[slot]); free(px); }
  }
  T.swapped.clear();
  M.terrain_pick = -1;
  build_tiles();
  // Offered as the page offers a set: the map has tiles of another world (a world's own set is not offered on its maps).
  if (world < 0 || world >= 6 || T.corners[world].empty() ||
      std::none_of(T.stock.begin(), T.stock.end(), [&](auto &s) { return s.second.first != world; })) return;
  M.terrain_pick = world;
  TileSet set = tile_set(world);
  for (auto &[slot, at] : T.stock) {
    if (at.first == world) continue;
    int w = 0, h = 0;
    char kind;
    std::vector<unsigned char> out = set_tile(set, at.first, at.second, w, h, kind);
    if (out.empty()) continue;
    terrain_upload(out.data(), w, h, M.terrain.tex[slot]);
    T.swapped.insert(slot);
  }
}
// viewer.js horizonHaze: a swapped sky's haze is the mean colour of its band from the horizon to 10 degrees up all
// the way round, from four 96 x 8 renders of the sky alone (10 degrees tall, 93 wide, tipped up 5).
template <class Load> static void draw_map_sky(const double *e, const double *rt, const double *up, Load load);
static void probe_haze(int x0) {
  glViewport(x0, 0, 96, 8);
  glScissor(x0, 0, 96, 8);
  glEnable(GL_SCISSOR_TEST);
  glClearColor(0, 0, 0, 1);
  const double f = 1 / tan(5 * M_PI / 180), n = .01, fa = 100, pitch = 5 * M_PI / 180, e[3] = {0, 0, 0};
  float proj[16] = {(float)(f / 12), 0, 0, 0, 0, (float)f, 0, 0, 0, 0, (float)((fa + n) / (n - fa)), -1, 0, 0, (float)(2 * fa * n / (n - fa)), 0};
  glMatrixMode(GL_PROJECTION);
  glLoadMatrixf(proj);
  glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  double sum[3] = {0, 0, 0};
  std::vector<unsigned char> px(96 * 8 * 4);
  for (int q = 0; q < 4; q++) {
    double yaw = q * M_PI / 2, fw[3] = {-sin(yaw) * cos(pitch), sin(pitch), -cos(yaw) * cos(pitch)}, rt[3] = {cos(yaw), 0, -sin(yaw)};
    double up[3] = {rt[1] * fw[2] - rt[2] * fw[1], rt[2] * fw[0] - rt[0] * fw[2], rt[0] * fw[1] - rt[1] * fw[0]};
    auto load = [&](const double *md) {  // view (rows right, up, back; the eye at 0) x model
      const double vd[3][3] = {{rt[0], rt[1], rt[2]}, {up[0], up[1], up[2]}, {-fw[0], -fw[1], -fw[2]}};
      float mv[16] = {};
      for (int c = 0; c < 4; c++) {
        for (int row = 0; row < 3; row++) mv[c * 4 + row] = (float)(vd[row][0] * md[c * 4] + vd[row][1] * md[c * 4 + 1] + vd[row][2] * md[c * 4 + 2]);
        mv[c * 4 + 3] = (float)md[c * 4 + 3];
      }
      glMatrixMode(GL_MODELVIEW);
      glLoadMatrixf(mv);
    };
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    draw_map_sky(e, rt, up, load);
    glReadPixels(x0, 0, 96, 8, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    for (size_t i = 0; i < px.size(); i++) if (i % 4 < 3) sum[i % 4] += px[i];
  }
  glDisable(GL_SCISSOR_TEST);
  for (int k = 0; k < 3; k++) M.haze[k] = (int)std::nearbyint(sum[k] / (4 * 96 * 8));
}
static void map_view(int i) {  // viewer.js showViewpoint: the camera at the view, its yaw and pitch (Euler YXZ), no roll
  if (M.views.empty()) return;
  M.view = (i % (int)M.views.size() + (int)M.views.size()) % (int)M.views.size();
  const auto &m = M.views[M.view];
  double pitch = asin(std::max(-1.0, std::min(1.0, -m[9]))), yaw = atan2(m[8], m[10]);
  V.theta = yaw;
  V.phi = M_PI / 2 + std::max(-M_PI / 2 + .001, std::min(M_PI / 2 - .001, pitch));
  V.dist = 1;  // the orbit target sits just ahead of the eye: dragging turns the view in place
  V.target[0] = m[12] - V.dist * sin(V.phi) * sin(V.theta);
  V.target[1] = m[13] - V.dist * cos(V.phi);
  V.target[2] = m[14] - V.dist * sin(V.phi) * cos(V.theta);
}
// An RPG zone (not on the web page): the eye two units above where players land there, level, facing as it was.
static void zone_view(int i) {
  if (M.zones.empty()) return;
  M.zone = (i % (int)M.zones.size() + (int)M.zones.size()) % (int)M.zones.size();
  const double *p = M.zones[M.zone].pos;
  V.phi = M_PI / 2;
  V.dist = 1;
  V.target[0] = p[0] - V.dist * sin(V.phi) * sin(V.theta);
  V.target[1] = p[1] + 2 - V.dist * cos(V.phi);
  V.target[2] = p[2] - V.dist * sin(V.phi) * cos(V.theta);
}
static void map_look(int dx, int dy) {  // viewer.js: 0.0025 rad per pixel, pitch held inside +-1.55
  double e[3];
  eye(e);
  double pitch = std::max(-1.55, std::min(1.55, V.phi - M_PI / 2 - dy * .0025 * (M.invert_y ? -1 : 1)));
  V.theta -= dx * .0025 * (M.invert_x ? -1 : 1);
  V.phi = M_PI / 2 + pitch;
  V.target[0] = e[0] - V.dist * sin(V.phi) * sin(V.theta);
  V.target[1] = e[1] - V.dist * cos(V.phi);
  V.target[2] = e[2] - V.dist * sin(V.phi) * cos(V.theta);
}
static bool map_moving() { for (int k : {(int)'W', (int)'A', (int)'S', (int)'D', (int)' ', (int)KEY_SHIFT}) if (V.keys.count(k)) return true; return false; }
static void map_move(double dt) {  // viewer.js: W/S along the view, A/D across it, Space up, Shift down, at `speed` per second
  double r[3], u[3], f[3], mv[3];
  camera_axes(r, u, f);
  auto held = [](int k) { return V.keys.count(k) ? 1.0 : 0.0; };
  for (int k = 0; k < 3; k++) mv[k] = f[k] * (held('W') - held('S')) + r[k] * (held('D') - held('A'));
  mv[1] += held(' ') - held(KEY_SHIFT);
  double len = sqrt(mv[0] * mv[0] + mv[1] * mv[1] + mv[2] * mv[2]);
  if (len) for (int k = 0; k < 3; k++) V.target[k] += mv[k] / len * M.speed * dt;
}
static void stop_walk();
static bool open_map(const std::string &path) {
  stop_walk();
  V.anim.playing = false;  // the model's sequence and its sound stop under the map
  sound_stop();
  free_map();
  busy_start();
  double t0 = plat_time();
  try {
    load_mission(M, path, "");  // the install is the mission's own (missions/..), never the model library
  } catch (const std::exception &e) {
    busy_end();
    free_map();
    V.status = "Could not open " + base_of(path) + ": " + e.what();
    return false;
  }
  upload_map(M);
  M.own_weather = M.weather;
  M.own_weather.drops.clear();
  bool scanned = ML.stamp != L.dir + "|" + std::to_string(L.maps.size());
  scan_lists();
  // The lists' choices are kept across maps (the page's settings): a saved one this library still has.
  for (size_t i = 0; i < ML.skies.size(); i++) if (ML.skies[i].id == setting("map_sky", "")) show_sky((int)i);
  std::string weather = setting("map_weather", ""), terrain = setting("map_terrain", "");
  if (weather == "none") show_weather(-2);
  for (size_t i = 0; i < ML.weathers.size(); i++) if (ML.weathers[i].id == weather) show_weather((int)i);
  for (int w = 0; w < 6; w++) if (terrain == T1_WORLDS[w]) show_terrain(w);
  // So are the page's FOV, Fog, Lights and Invert switches.
  double fov = atof(setting("map_fov", "90").c_str());  // the page: Number(value) || 90, held to 30-110
  M.fov = fov ? std::max(30.0, std::min(110.0, fov)) : 90.0;
  M.fog = setting("map_fog", "1") != "0";
  M.animate = setting("map_lights", "1") != "0";
  M.invert_x = setting("map_invert_x", "0") == "1";
  M.invert_y = setting("map_invert_y", "0") == "1";
  busy_end();
  M.on = true;
  V.focus = 0;
  map_view(0);
  int shown = 0;
  for (auto &o : M.objects) shown += o.part >= 0;
  char took[80];
  snprintf(took, sizeof took, scanned ? " (opened in %.1f s, %.1f of it listing skies)" : " (opened in %.1f s)", plat_time() - t0, ML.took);
  V.status = M.name + ": " + std::to_string(shown) + " of " + std::to_string(M.objects.size()) + " objects drawn" + took + ".";
  if (!ends_with_ci(M.files.base, "/base")) V.status += " No base/ folder above it, so only its own folders were searched.";
  plat_title(("DTS Skinner - " + base_of(path)).c_str());
  return true;
}
static void close_map() {
  stop_walk();
  free_map();
  if (V.loaded) { frame_model(); plat_title(("DTS Skinner - " + base_of(V.doc.path)).c_str()); }
  else plat_title("DTS Skinner");
  V.status = "Map closed.";
}
// The building the camera is closed inside, or -1. DarkStar draws the outside (terrain, sky and every object not in
// the building) only when the camera's BSP leaf sees a face of the building's box (SimInteriorShape::renderLinks,
// ITRGeometry::getOutsideBits); from a closed room it draws the building and its contents alone. Only an empty
// leaf inside the box counts, so a free camera inside a rock or a wall still sees everything.
static int closed_in(const double *eye) {
  int best = -1;
  double best_volume = 0;
  for (size_t i = 0; i < M.objects.size(); i++) {
    const MapObject &o = M.objects[i];
    if (!o.shell || !o.container || o.part < 0) continue;
    if (eye[0] < o.lo[0] || eye[0] > o.hi[0] || eye[1] < o.lo[1] || eye[1] > o.hi[1] || eye[2] < o.lo[2] || eye[2] > o.hi[2]) continue;
    // Into the building's own axes: the inverse of the drawn matrix (rotation columns, then translation), z up.
    double d[3] = {eye[0] - o.m[12], eye[1] - o.m[13], eye[2] - o.m[14]}, l[3];
    for (int c = 0; c < 3; c++) {
      double len2 = o.m[c * 4] * o.m[c * 4] + o.m[c * 4 + 1] * o.m[c * 4 + 1] + o.m[c * 4 + 2] * o.m[c * 4 + 2];
      l[c] = len2 ? (d[0] * o.m[c * 4] + d[1] * o.m[c * 4 + 1] + d[2] * o.m[c * 4 + 2]) / len2 : 0;
    }
    const double p[3] = {l[0], -l[2], l[1]};
    const Shell &s = *o.shell;
    if (p[0] < s.box[0] || p[0] > s.box[3] || p[1] < s.box[1] || p[1] > s.box[4] || p[2] < s.box[2] || p[2] > s.box[5]) continue;
    int node = 0;
    for (size_t visits = s.nodes.size(); node >= 0 && visits; visits--) {  // ITRGeometry::findLeaf
      if (node >= (int)s.nodes.size() || s.nodes[node].plane < 0 || s.nodes[node].plane >= (int)s.planes.size()) { node = 0; break; }
      const auto &pl = s.planes[s.nodes[node].plane];
      node = pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] > -pl[3] ? s.nodes[node].front : s.nodes[node].back;
    }
    if (node >= 0) continue;
    int leaf = -node - 1, empty = leaf - s.solid;
    if (leaf < 43 + s.solid || empty < 0 || empty >= (int)s.outside.size() || s.outside[empty]) continue;  // reserved, solid, or sees out
    double v = (o.hi[0] - o.lo[0]) * (o.hi[1] - o.lo[1]) * (o.hi[2] - o.lo[2]);
    if (best < 0 || v < best_volume) { best = (int)i; best_volume = v; }
  }
  return best;
}
// Whether anything on the map moves by itself (power clips, spinning items, pulsing lights, building lights): the
// page draws every frame; here the window redraws only then.
static bool map_alive() {
  if (!M.on) return false;
  for (auto &c : M.clips) if (c.c.loop || M.clock < c.c.duration) return true;  // a clip held at its end is still
  for (auto &o : M.objects) if (o.spin || (o.anim && M.animate)) return true;
  for (int i = 0; i < MG.lights; i++) if (M.lights[i].pulse) return true;
  return !M.weather.drops.empty();  // rain and snow fall
}
// viewer.js loadAnimation's animator: the frames blended over the clip's times, looping or held at the end, normals
// rebuilt; each IFL track's key at or before the time remaps its slot (a later track wins).
// ponytail: frames blended and normals rebuilt on the CPU, as the page does; move to a vertex shader if many stutter.
static void step_clips(double seconds) {
  for (auto &c : M.clips) {
    const dts::Clip &k = c.c;
    double time = k.loop && k.duration ? fmod(seconds, k.duration) : std::min(seconds, k.duration);
    int last = (int)k.times.size() - 1, i = 0;
    while (i < last - 1 && k.times[i + 1] <= time) i++;
    if (last > 0) {
      double span = k.times[i + 1] - k.times[i], mix = span > 0 ? std::min(1.0, std::max(0.0, (time - k.times[i]) / span)) : 0;
      const auto &a = k.frames[i], &b = k.frames[i + 1];
      bool moved = false;
      for (size_t n = 0; n < c.v.size() && n < a.size(); n++) {
        float v = (float)((float)a[n] + ((float)b[n] - (float)a[n]) * mix);
        moved = moved || v != c.v[n];
        c.v[n] = v;
      }
      if (moved) c.n = vertex_normals(c.v, c.idx);  // a clip held at its end stops here
    }
    std::map<int, int> remap;
    for (auto &track : k.ifl) {
      const auto *found = &track[0];
      for (auto &key : track) if (key[0] <= time) found = &key;
      remap[(int)track[0][1]] = (int)(*found)[2];
    }
    for (size_t g = 0; g < c.groups.size(); g++) {
      auto it = remap.find(c.groups[g].material);
      c.slot[g] = it != remap.end() ? it->second : c.groups[g].material;
    }
  }
}
// Sleep to the next 1/60 s mark of a fixed schedule, so a late wake (about 1 ms at a 1 ms timer) does not push back
// the frames after it; more than a frame behind (idle, a slow frame), the schedule starts again from now.
static void pace_60(double &deadline) {
  double now = plat_time();
  deadline += 1 / 60.0;
  if (deadline < now - 1 / 60.0) deadline = now;
  if (deadline > now) usleep((useconds_t)((deadline - now) * 1e6));
}
static void weather_step(const MapScene::Weather &w, double out[3]);
static void map_tick(double dt) {
  M.clock += dt;
  step_clips(M.clock);
  if (!M.weather.drops.empty()) {  // the fall and its wind; draw_map_weather wraps them around the eye
    double move[3];
    weather_step(M.weather, move);
    for (size_t i = 0; i + 2 < M.weather.drops.size(); i += 3)
      for (int k = 0; k < 3; k++) M.weather.drops[i + k] += (float)(move[k] * dt);
  }
  if (M.animate)  // the game steps building lights 67 ms at a time (InteriorShape::sm_minLightUpdateMS)
    for (M.light_time += dt; M.light_time >= .067; M.light_time -= .067)
      for (auto &o : M.objects) if (o.anim && step_light_anim(*o.anim, .067, o.lm_px)) o.lm_dirty = true;
  for (auto &o : M.objects)
    if (o.lm_dirty) {  // each changed cell and its gutter
      // ponytail: one call per cell, 4-6 ms per 67 ms tick on CAMPAIGN's 72 buildings (window not in front); merge a
      // building's cells into one rectangle, or spread buildings over frames, if a foreground look shows a hitch.
      glBindTexture(GL_TEXTURE_2D, o.light_tex);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, o.lm.w);
      for (auto &c : o.anim->cells)
        if (c.dirty) {
          glTexSubImage2D(GL_TEXTURE_2D, 0, c.x - 1, c.y - 1, c.w + 2, c.h + 2, GL_RGBA, GL_UNSIGNED_BYTE,
                          &o.lm_px[((size_t)(c.y - 1) * o.lm.w + c.x - 1) * 4]);
          c.dirty = false;
        }
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      o.lm_dirty = false;
    }
}
// viewer.js buildSky and buildSkyObjects: sixteen panels and two caps, then the stars, then the planets, centred on
// the eye and scaled into the clip range (10 / max(1.05 x visible, size)), drawn first without depth, haze or light.
// A plain sky is the clear colour alone; another map's sky (show_sky) has its own visible distance and none of the
// map's stars or planets (the flare is draw_map_flare).
template <class Load> static void draw_map_sky(const double *e, const double *rt, const double *up, Load load) {
  const MapSky &sk = M.sky;
  double radius = (sk.visible > 0 ? sk.visible : M.terrain.visible) * 1.05, scale = 10 / std::max(radius, sk.textured ? sk.size : 0.0);
  double m[16] = {scale, 0, 0, 0, 0, scale, 0, 0, 0, 0, scale, 0, e[0], e[1], e[2], 1};
  load(m);
  glDisable(GL_DEPTH_TEST);
  glDepthMask(0);
  glDisable(GL_LIGHTING);
  glDisable(GL_BLEND);
  if (sk.textured) {
    auto point = [&](int index, bool upper) {
      double a = (67.5 + sk.feature - 22.5 * index) * M_PI / 180;
      glVertex3f((float)(cos(a) * radius), (float)((upper ? .75 : -.125) * sk.size), (float)(-sin(a) * radius));
    };
    glEnable(GL_TEXTURE_2D);
    glColor4f(1, 1, 1, 1);
    for (int slot = 0; slot < 16; slot++) {
      if (sk.slot[slot] < 0 || !sk.images[sk.slot[slot]].id) continue;  // no texture: a gap
      glBindTexture(GL_TEXTURE_2D, sk.images[sk.slot[slot]].id);
      glBegin(GL_QUADS);
      glTexCoord2f(0, 1); point(slot, false);
      glTexCoord2f(1, 1); point(slot + 1, false);
      glTexCoord2f(1, 0); point(slot + 1, true);
      glTexCoord2f(0, 0); point(slot, true);
      glEnd();
    }
    glDisable(GL_TEXTURE_2D);
    for (int upper = 1; upper >= 0; upper--) {
      const int *c = upper ? sk.top : sk.bottom;
      glColor4ub((GLubyte)c[0], (GLubyte)c[1], (GLubyte)c[2], 255);
      glBegin(GL_TRIANGLE_FAN);
      glVertex3f(0, (float)(upper ? sk.size : -sk.size), 0);
      for (int slot = 0; slot <= 16; slot++) point(slot % 16, upper);
      glEnd();
    }
  }
  if (M.stars && M.sky_pick < 0) {  // the game's generator: 3000 points in a ball from a linear congruential sequence, those above the horizon
    uint32_t state = 1;
    auto next = [&] { state = state * 214013u + 2531011u; return (int)(state >> 16 & 32767); };
    for (int wide = 0; wide < 2; wide++) {  // 9 in 30 take the first colour, 14 the second, 7 the third; 1 in 30 is two pixels
      state = 1;
      glPointSize((float)(wide + 1));
      glBegin(GL_POINTS);
      for (int star = 0; star < 3000; star++) {
        int x, y, z;
        double length;
        do { x = next() % 2000 - 1000; y = next() % 2000 - 1000; z = next() % 2000 - 1000; length = std::hypot(x, y, z); } while ((!x && !y) || length > 1000);
        int brightness = next() % 30;
        if (z < 0 || (brightness == 0) != (wide == 1)) continue;
        const double *c = M.star_colors[brightness < 9 ? 0 : brightness < 23 ? 1 : 2];
        glColor4f((float)c[0], (float)c[1], (float)c[2], 1);
        glVertex3f((float)(x / length * radius), (float)(z / length * radius), (float)(-y / length * radius));
      }
      glEnd();
    }
    glPointSize(1);
  }
  glEnable(GL_TEXTURE_2D);
  glEnable(GL_ALPHA_TEST);
  glAlphaFunc(GL_GEQUAL, .65f);  // the game keys planet bitmaps at 0.65
  glColor4f(1, 1, 1, 1);
  for (auto &p : M.planets) {  // a sprite facing the eye, upright on screen
    if (M.sky_pick >= 0) break;
    double turn = p.azimuth * M_PI / 180, climb = std::max(-89.0, std::min(89.0, p.incidence)) * M_PI / 180, half = p.size * radius / p.distance;
    double c[3] = {-sin(turn) * cos(climb) * radius, sin(climb) * radius, -cos(turn) * cos(climb) * radius};
    auto corner = [&](double a, double b) { glVertex3f((float)(c[0] + rt[0] * a + up[0] * b), (float)(c[1] + rt[1] * a + up[1] * b), (float)(c[2] + rt[2] * a + up[2] * b)); };
    glBindTexture(GL_TEXTURE_2D, p.image.id);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 1); corner(-half, -half);
    glTexCoord2f(1, 1); corner(half, -half);
    glTexCoord2f(1, 0); corner(half, half);
    glTexCoord2f(0, 0); corner(-half, half);
    glEnd();
  }
  glDisable(GL_ALPHA_TEST);
  glDisable(GL_TEXTURE_2D);
  glDepthMask(1);
}
// A placed object's matrix inverted: its rotation and scale (columns 0-2) as rows of `inv`. False when singular.
static bool object_inverse(const double *m, double inv[9]) {
  const double a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
  double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  if (!det) return false;
  const double r[9] = {e * i - f * h, c * h - b * i, b * f - c * e, f * g - d * i, a * i - c * g, c * d - a * f, d * h - e * g, b * g - a * h, a * e - b * d};
  for (int k = 0; k < 9; k++) inv[k] = r[k] / det;
  return true;
}
static void to_object(const double inv[9], const double *m, const double *w, bool point, double out[3]) {
  double d[3] = {w[0] - (point ? m[12] : 0), w[1] - (point ? m[13] : 0), w[2] - (point ? m[14] : 0)};
  for (int k = 0; k < 3; k++) out[k] = inv[k * 3] * d[0] + inv[k * 3 + 1] * d[1] + inv[k * 3 + 2] * d[2];
}
// viewer.js ground(): the terrain's height under (x, z), bilinear over its squares; the terrain repeats without end.
static double map_ground(double x, double z) {
  const MapTerrain &t = M.terrain;
  const int size = t.block.size;
  const double unit = t.index.unit;
  double column = fmod((x - t.pos[0]) / unit, size), row = fmod((-z - t.pos[1]) / unit, size);
  if (column < 0) column += size;
  if (row < 0) row += size;
  int i = std::min((int)column, size - 1), j = std::min((int)row, size - 1);
  double u = column - i, v = row - j;
  auto at = [&](int a, int b) { return (double)t.block.heights[(size_t)b * (size + 1) + a]; };
  return t.pos[2] + (at(i, j) * (1 - u) + at(i + 1, j) * u) * (1 - v) + (at(i, j + 1) * (1 - u) + at(i + 1, j + 1) * u) * v;
}
// Whether a ray from p along unit d enters the box lo-hi (the slab test).
static bool ray_box(const double *p, const double *d, const double *lo, const double *hi) {
  double near = 0, far = INFINITY;
  for (int k = 0; k < 3; k++) {
    if (!d[k]) { if (p[k] < lo[k] || p[k] > hi[k]) return false; continue; }
    double a = (lo[k] - p[k]) / d[k], b = (hi[k] - p[k]) / d[k];
    near = std::max(near, std::min(a, b));
    far = std::min(far, std::max(a, b));
  }
  return near <= far;
}
// The page's Raycaster over the placed objects (its occluders): anything in front along the ray, either face of a
// triangle, the magenta boxes included. ponytail: every triangle of each object whose world box the ray enters,
// on the CPU; a spinning item tested at its placed turn.
static bool map_ray_blocked(const double *e, const double *d) {
  for (auto &o : M.objects) {
    if (o.part >= 0 && !ray_box(e, d, o.lo, o.hi)) continue;
    double inv[9], p[3], q[3];
    if (!object_inverse(o.m, inv)) continue;
    to_object(inv, o.m, e, true, p);
    to_object(inv, o.m, d, false, q);
    if (o.part < 0) {
      const double lo[3] = {-2, 0, -2}, hi[3] = {2, 4, 2};
      if (ray_box(p, q, lo, hi)) return true;
      continue;
    }
    const MapPart &part = M.parts[o.part];
    const float *v = part.v.data();
    for (size_t t = 0; t + 2 < part.idx.size(); t += 3) {  // Moller-Trumbore
      const float *a = v + part.idx[t] * 3, *b = v + part.idx[t + 1] * 3, *c = v + part.idx[t + 2] * 3;
      double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
      double s[3] = {q[1] * e2[2] - q[2] * e2[1], q[2] * e2[0] - q[0] * e2[2], q[0] * e2[1] - q[1] * e2[0]};
      double det = e1[0] * s[0] + e1[1] * s[1] + e1[2] * s[2];
      if (fabs(det) < 1e-12) continue;
      double w[3] = {p[0] - a[0], p[1] - a[1], p[2] - a[2]}, f = 1 / det;
      double bu = f * (w[0] * s[0] + w[1] * s[1] + w[2] * s[2]);
      if (bu < 0 || bu > 1) continue;
      double r[3] = {w[1] * e1[2] - w[2] * e1[1], w[2] * e1[0] - w[0] * e1[2], w[0] * e1[1] - w[1] * e1[0]};
      double bv = f * (q[0] * r[0] + q[1] * r[1] + q[2] * r[2]);
      if (bv < 0 || bu + bv > 1) continue;
      if (f * (e2[0] * r[0] + e2[1] * r[1] + e2[2] * r[2]) > 0) return true;
    }
  }
  return false;
}
// The flare's line of sight: a placed object in the way, else the terrain, walked 4 units a step until past its peak.
static bool sun_hidden(const double *e, const double *dir) {
  if (map_ray_blocked(e, dir)) return true;
  if (!M.terrain.ok) return false;
  double peak = M.terrain.pos[2] + *std::max_element(M.terrain.block.heights.begin(), M.terrain.block.heights.end());
  for (double reach = 4; reach < 9000; reach += 4) {
    double p[3] = {e[0] + dir[0] * reach, e[1] + dir[1] * reach, e[2] + dir[2] * reach};
    if (dir[1] > 0 && p[1] >= peak) break;
    if (map_ground(p[0], p[2]) > p[1]) return true;
  }
  return false;
}
// viewer.js buildFlare (after ArenaPrototype's TribesPlanetFlare): eleven bitmaps strung from the sun through the
// view's centre and a wash of the sun's colour, both fading as the sun leaves the centre, gone when anything stands
// in front. sx, aspect: the projection's x scale and the view's width / height. The line of sight is tested again
// whenever the eye moves (the page tests every 15th frame; here a still frame is not redrawn).
static void draw_map_flare(const double *e, const double *rt, const double *up, const double *fw, double sx, double aspect, int width, int height) {
  const MapPlanet *planet = nullptr;
  for (auto &p : M.planets) if (p.flare) { planet = &p; break; }
  if (!planet || M.flare.size() < 6) return;
  double turn = planet->azimuth * M_PI / 180, climb = std::max(-89.0, std::min(89.0, planet->incidence)) * M_PI / 180;
  const double dir[3] = {-sin(turn) * cos(climb), sin(climb), -cos(turn) * cos(climb)};
  double ahead = dir[0] * fw[0] + dir[1] * fw[1] + dir[2] * fw[2];
  if (ahead <= 0) return;
  double ex = (dir[0] * rt[0] + dir[1] * rt[1] + dir[2] * rt[2]) / ahead, ey = (dir[0] * up[0] + dir[1] * up[1] + dir[2] * up[2]) / ahead;
  double sunX = (sx * ex + 1) / 2 * width, sunY = (sx * aspect * ey + 1) / 2 * height, dx = width - 2 * sunX, dy = height - 2 * sunY;
  double fraction = 2 * std::hypot(dx, dy) / std::min(width, height);
  if (fraction >= 1) return;
  if (memcmp(M.flare_eye, e, sizeof M.flare_eye)) {
    std::copy(e, e + 3, M.flare_eye);
    M.flare_blocked = sun_hidden(e, dir);
  }
  if (M.flare_blocked) return;
  glMatrixMode(GL_PROJECTION);
  glLoadIdentity();
  glOrtho(0, width, 0, height, -1, 1);
  glMatrixMode(GL_MODELVIEW);
  glLoadIdentity();
  glDisable(GL_DEPTH_TEST);
  glDepthMask(0);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glEnable(GL_TEXTURE_2D);
  glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  // Bitmap, place along the line (0 the sun, 1 its mirror through the centre), smallest and largest size, turns with the line.
  static const double parts[11][5] = {{1, -.15, .9, .9, 1}, {0, 0, .001, .8, 0}, {1, .136, 1.2, 1.2, 1}, {2, .182, 1, 1, 1}, {4, .304, 1, 1, 1}, {4, .405, 1, 1, 1},
                                      {3, .606, 1, 1, 1}, {3, .682, .7, .7, 1}, {5, .841, .7, .7, 1}, {1, .932, .7, .7, 1}, {1, 1, 1, 1, 1}};
  const double angle = atan2(-dy, dx) - M_PI / 2;
  auto quad = [](double a, double b, double c, double d, double x, double y) {  // the page's plane, -1..1, under (a b; c d) + (x, y)
    glBegin(GL_QUADS);
    for (int k = 0; k < 4; k++) {
      double px = k == 1 || k == 2 ? 1 : -1, py = k >= 2 ? 1 : -1;
      glTexCoord2f((float)((px + 1) / 2), (float)((1 - py) / 2));
      glVertex2f((float)(a * px + b * py + x), (float)(c * px + d * py + y));
    }
    glEnd();
  };
  glColor4f(1, 1, 1, (float)(.5 * (1 - fraction)));
  for (auto &part : parts) {
    const MapImage &im = M.flare[(int)part[0]];
    double half = .5 * (part[2] + (1 - fraction) * (part[3] - part[2])), across = im.w * width / 640.0 * half, tall = im.h * height / 480.0 * half;
    double c = part[4] ? cos(angle) : 1, s = part[4] ? sin(angle) : 0;
    glBindTexture(GL_TEXTURE_2D, im.id);
    quad(across * c, across * s, -tall * s, tall * c, sunX + dx * part[1], sunY + dy * part[1]);
  }
  glDisable(GL_TEXTURE_2D);
  glColor4f((float)planet->intensity[0], (float)planet->intensity[1], (float)planet->intensity[2], (float)std::max(0.0, 3.3 * (.3 - fraction)));
  quad(width / 2.0, 0, 0, height / 2.0, width / 2.0, height / 2.0);
  glDisable(GL_BLEND);
  glDepthMask(1);
}
// viewer.js shelterNear: buildings keep rain and snow out as in the game (Snowfall::processQuery and
// InteriorShape::getWeatherDistance). With the eye inside a building's box nothing falls unless its BSP leaf sees a
// face of the box, and then only from `near` ahead, the way out the eye looks toward. The game's own arithmetic,
// slips included: it measures from the box's minimum x on every axis, and toward a maximum face from the minimum.
static double shelter_near(const double *e, const double *fw) {
  double near = 2;
  for (auto &o : M.objects) {
    if (!o.shelter) continue;
    const Shell &s = *o.shelter;
    double inv[9], l[3], t[3];
    if (!object_inverse(o.m, inv)) continue;
    to_object(inv, o.m, e, true, l);
    const double p[3] = {l[0], -l[2], l[1]};  // the building's own axes, z up
    if (p[0] < s.box[0] || p[0] > s.box[3] || p[1] < s.box[1] || p[1] > s.box[4] || p[2] < s.box[2] || p[2] > s.box[5]) continue;
    int node = s.nodes.empty() ? 1 : 0;
    for (size_t visits = s.nodes.size(); node >= 0 && visits; visits--) {
      if (node >= (int)s.nodes.size()) return INFINITY;  // the page reads past its nodes: nothing found, nothing falls
      unsigned plane = (uint16_t)s.nodes[node].plane;
      bool front = plane < s.planes.size() && s.planes[plane][0] * p[0] + s.planes[plane][1] * p[1] + s.planes[plane][2] * p[2] > -s.planes[plane][3];
      node = front ? s.nodes[node].front : s.nodes[node].back;
    }
    // pack_shelter's byte per leaf: leaves under 43 take the empty leaves' in order, the solid ones none.
    int leaf = node < 0 ? -node - 1 : -1, empty = leaf < 43 ? leaf : leaf - s.solid;
    int faces = leaf >= 0 && !(leaf >= 43 && leaf < 43 + s.solid) && empty < (int)s.outside.size() ? s.outside[empty] : 0;
    if (!faces) return INFINITY;
    to_object(inv, o.m, fw, false, t);
    const double facing[3] = {t[0], -t[2], t[1]};
    double reach = -1;
    for (int axis = 0; axis < 3; axis++) {
      if (faces & 0x80 >> axis && facing[axis] <= 0 && p[axis] - s.box[axis] > reach) reach = p[axis] - s.box[0];
      if (faces & 0x10 >> axis && facing[axis] >= 0 && s.box[axis] - p[axis] > reach) reach = s.box[axis + 3] - p[axis];
    }
    if (reach > 0) near = std::max(near, reach);
  }
  return near;
}
// viewer.js t1Box and buildBox: drops in a box around the eye that wrap as they or the eye leave it, with
// ArenaPrototype's counts, box sizes and fall speeds: rain 2048 x intensity, a grey streak 0.03 s of its fall long,
// in 110 units; snow 1024 x intensity white flakes in 200. A drop nearer than shelter_near along the view is not drawn.
// Both take three's linear fog (smoothstep over depth), here per vertex. ponytail: the Weather list has Tribes 1's
// own (show_weather); the page's layers and settings panel (other games' weather, storms, live intensity and wind) are not here.
static void weather_step(const MapScene::Weather &w, double out[3]) {
  double k = w.rain ? 2 : 1;
  out[0] = w.wind[0] * k; out[1] = w.rain ? -150 : -35; out[2] = -w.wind[1] * k;
}
static void draw_map_weather(const double *e, const double *rt, const double *up, const double *fw, double sx, double aspect, int height) {
  MapScene::Weather &w = M.weather;
  if (!w.on || w.drops.empty()) return;
  const double radius = w.rain ? 110 : 200, size = radius * 2, near = shelter_near(e, fw);
  if (near >= radius) return;
  double move[3];
  weather_step(w, move);
  const bool fogged = M.fog && M.terrain.ok;
  const double visible = M.terrain.visible, start = std::min(M.terrain.haze * M.terrain.haze / visible, visible * .75);
  const float base = w.rain ? 0xaa / 255.f : 1.f, alpha = w.rain ? .55f : 1.f;
  auto colour = [&](const double *p) {
    double depth = (p[0] - e[0]) * fw[0] + (p[1] - e[1]) * fw[1] + (p[2] - e[2]) * fw[2], f = 0;
    if (fogged) { double x = std::max(0.0, std::min(1.0, (depth - start) / (visible - start))); f = x * x * (3 - 2 * x); }
    glColor4f((float)(base * (1 - f) + M.haze[0] / 255.0 * f), (float)(base * (1 - f) + M.haze[1] / 255.0 * f), (float)(base * (1 - f) + M.haze[2] / 255.0 * f), alpha);
  };
  glDisable(GL_TEXTURE_2D);
  glEnable(GL_DEPTH_TEST);
  if (w.rain) {  // see-through: no depth writes
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(0);
  }
  const double tan_v = 1 / (sx * aspect);  // three's points: .5 x height / 2 / depth pixels, at least one
  glBegin(w.rain ? GL_LINES : GL_QUADS);
  for (size_t i = 0; i + 2 < w.drops.size(); i += 3) {
    double p[3], depth = 0;
    for (int k = 0; k < 3; k++) {
      double offset = w.drops[i + k] - e[k] + radius;
      p[k] = e[k] + fmod(fmod(offset, size) + size, size) - radius;
      w.drops[i + k] = (float)p[k];
      depth += (p[k] - e[k]) * fw[k];
    }
    if (depth < near) continue;
    colour(p);
    if (w.rain) {
      glVertex3f((float)p[0], (float)p[1], (float)p[2]);
      glVertex3f((float)(p[0] - move[0] * .03), (float)(p[1] - move[1] * .03), (float)(p[2] - move[2] * .03));
    } else {
      double half = tan_v * std::max(.5, 2 * depth / height) / 2;
      for (int k = 0; k < 4; k++) {
        double a = k == 1 || k == 2 ? half : -half, b = k >= 2 ? half : -half;
        glVertex3f((float)(p[0] + rt[0] * a + up[0] * b), (float)(p[1] + rt[1] * a + up[1] * b), (float)(p[2] + rt[2] * a + up[2] * b));
      }
    }
  }
  glEnd();
  glDisable(GL_BLEND);
  glDepthMask(1);
}
static void draw_map(int h) {
  const Rect &r = V.view;
  // viewer.js: settings.fov (90) is horizontal; near .2, far the visible distance with fog on, else 9000
  double aspect = (double)r.w / h, sx = 1 / tan(M.fov * M_PI / 360), n = .2, fa = M.fog && M.terrain.ok ? M.terrain.visible : 9000;
  float proj[16] = {(float)sx, 0, 0, 0, 0, (float)(sx * aspect), 0, 0, 0, 0, (float)((fa + n) / (n - fa)), -1, 0, 0, (float)(2 * fa * n / (n - fa)), 0};
  glMatrixMode(GL_PROJECTION);
  glLoadMatrixf(proj);
  double e[3], rt[3], u[3], fw[3];
  eye(e);
  camera_axes(rt, u, fw);
  double vd[16] = {rt[0], u[0], -fw[0], 0, rt[1], u[1], -fw[1], 0, rt[2], u[2], -fw[2], 0,
                   -(rt[0] * e[0] + rt[1] * e[1] + rt[2] * e[2]), -(u[0] * e[0] + u[1] * e[1] + u[2] * e[2]),
                   fw[0] * e[0] + fw[1] * e[1] + fw[2] * e[2], 1};
  auto load = [&](const double *md) {  // view x model on the CPU (GL 1.1 here has no MultMatrix)
    float mv[16];
    for (int c = 0; c < 4; c++)
      for (int row = 0; row < 4; row++) mv[c * 4 + row] = (float)(vd[row] * md[c * 4] + vd[4 + row] * md[c * 4 + 1] + vd[8 + row] * md[c * 4 + 2] + vd[12 + row] * md[c * 4 + 3]);
    glMatrixMode(GL_MODELVIEW);
    glLoadMatrixf(mv);
  };
  glDisable(GL_CULL_FACE);  // DoubleSide
  glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  const int closed = closed_in(e);  // the building the camera is shut inside: then nothing outside it draws
  M.closed = closed;
  if (closed < 0) draw_map_sky(e, rt, u, load);
  const double eye_dir_rows[3][3] = {{vd[0], vd[4], vd[8]}, {vd[1], vd[5], vd[9]}, {vd[2], vd[6], vd[10]}};
  auto to_eye = [&](const double *w, bool point, float *out) {  // a world point or direction into the view
    for (int k = 0; k < 3; k++) out[k] = (float)(eye_dir_rows[k][0] * w[0] + eye_dir_rows[k][1] * w[1] + eye_dir_rows[k][2] * w[2] + (point ? vd[12 + k] : 0));
  };
  double turn = M.sun.azimuth * M_PI / 180, climb = std::max(-89.0, std::min(89.0, M.sun.incidence)) * M_PI / 180;
  const double toward[3] = {-sin(turn) * cos(climb), sin(climb), -cos(turn) * cos(climb)};  // viewer.js toward()
  const double visible = M.terrain.visible, haze_at = M.terrain.haze;
  const float haze_start = (float)std::min(haze_at * haze_at / visible, visible * .75), hz[3] = {M.haze[0] / 255.f, M.haze[1] / 255.f, M.haze[2] / 255.f};
  const bool fogged = M.fog && M.terrain.ok, sh = MG.prog != 0;
  auto set_mode = [&](int mode, float cut, bool fog) {  // the shader's material, or GL 1.x's nearest
    if (sh) { glUniform1i(MG.u_mode, mode); glUniform1f(MG.u_cut, cut); glUniform1i(MG.u_fog, fog && fogged); return; }
    if (mode == 3) glEnable(GL_LIGHTING); else glDisable(GL_LIGHTING);
    if (fog && fogged) glEnable(GL_FOG); else glDisable(GL_FOG);
    if (cut > 0) { glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GEQUAL, cut); } else glDisable(GL_ALPHA_TEST);  // three: discard when alpha < alphaTest
  };
  if (sh) {
    glUseProgram(MG.prog);
    float sun[3];
    to_eye(toward, false, sun);
    glUniform3f(MG.u_sun, sun[0], sun[1], sun[2]);
    glUniform3f(MG.u_suncol, (float)M.sun.intensity[0], (float)M.sun.intensity[1], (float)M.sun.intensity[2]);
    glUniform3f(MG.u_amb, (float)M.sun.ambient[0], (float)M.sun.ambient[1], (float)M.sun.ambient[2]);
    glUniform2f(MG.u_haze, haze_start, (float)visible);
    glUniform3f(MG.u_hazecol, hz[0], hz[1], hz[2]);
    if (MG.lights) {  // eye positions and ranges; colours x Item::getLight's pulse, 0.15 + 0.85 (0.5 + 0.5 sin(pi t / period))
      std::vector<float> lp(MG.lights * 4), lc(MG.lights * 4);
      for (int i = 0; i < MG.lights; i++) {
        const MapLight &l = M.lights[i];
        double level = l.pulse ? .15 + .85 * (.5 + .5 * sin(M_PI * M.clock / l.pulse)) : 1;
        to_eye(l.pos, true, &lp[i * 4]);
        lp[i * 4 + 3] = (float)l.range;
        for (int k = 0; k < 3; k++) lc[i * 4 + k] = (float)(l.color[k] * level);
        lc[i * 4 + 3] = l.fixed ? 1.f : 0.f;
      }
      glUniform4fv(MG.u_lp, MG.lights, lp.data());
      glUniform4fv(MG.u_lc, MG.lights, lc.data());
    }
  } else {  // GL 1.x: linear fog by depth (the page's haze is by distance, t (2 - t)); no point lights
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, haze_start);
    glFogf(GL_FOG_END, (float)visible);
    float c[4] = {hz[0], hz[1], hz[2], 1};
    glFogfv(GL_FOG_COLOR, c);
  }
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LEQUAL);
  if (M.terrain.ok && closed < 0) {  // viewer.js: rows x columns tiles of the one block (the game repeats it without end)
    const MapTerrain &t = M.terrain;
    double width = (double)t.block.size * t.index.unit;
    set_mode(1, 0, true);
    for (int row = 0; row < t.index.rows; row++)
      for (int column = 0; column < t.index.columns; column++) {
        double m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, t.pos[0] + column * width, t.pos[2], -(t.pos[1] + row * width), 1};
        load(m);
        glCallList(t.list);
      }
    glDisable(GL_TEXTURE_2D);
    glColor4f(1, 1, 1, 1);
  }
  // A grid at the lowest object, over the objects' extent: the ground when the terrain cannot be read.
  if (!M.objects.empty() && !M.terrain.ok && closed < 0) {
    double id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    load(id);
    set_mode(0, 0, false);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, MG.white);
    double step = 64, x0 = floor((M.lo[0] - 512) / step) * step, x1 = ceil((M.hi[0] + 512) / step) * step;
    double z0 = floor((M.lo[1] - 512) / step) * step, z1 = ceil((M.hi[1] + 512) / step) * step;
    glColor4ub(0x2a, 0x4a, 0x3a, 255);
    glBegin(GL_LINES);
    for (double x = x0; x <= x1; x += step) { glVertex3f((float)x, (float)M.ground, (float)z0); glVertex3f((float)x, (float)M.ground, (float)z1); }
    for (double z = z0; z <= z1; z += step) { glVertex3f((float)x0, (float)M.ground, (float)z); glVertex3f((float)x1, (float)M.ground, (float)z); }
    glEnd();
  }
  glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  // The sun, as the page's AmbientLight and DirectionalLight (three r149's legacy lights: texture x colour x (ambient +
  // sun x n.l)), on what has no lightmap: per vertex here, both faces lit (DoubleSide). GL_POSITION goes through the
  // modelview, so the view alone is loaded for it.
  // GL 1.x only (the shader lights per vertex as three's MeshLambert does, and does not clamp at 1).
  // ponytail: GL clamps ambient + sun at 1 before the texture, three does not; texture combine x2 if a map passes 1.
  if (!sh) {
    double id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    load(id);
    float dir[4] = {(float)toward[0], (float)toward[1], (float)toward[2], 0}, none[4] = {0, 0, 0, 1}, two[1] = {1};
    float dif[4] = {(float)M.sun.intensity[0], (float)M.sun.intensity[1], (float)M.sun.intensity[2], 1};
    float amb[4] = {(float)M.sun.ambient[0], (float)M.sun.ambient[1], (float)M.sun.ambient[2], 1};
    glLightfv(GL_LIGHT0, GL_POSITION, dir);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
    glLightfv(GL_LIGHT0, GL_AMBIENT, none);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    glLightModelfv(GL_LIGHT_MODEL_TWO_SIDE, two);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glEnable(GL_COLOR_MATERIAL);
    glEnable(GL_LIGHT0);
  }
  auto unit = [](unsigned u) { glActiveTexture(u); glClientActiveTexture(u); };
  glEnableClientState(GL_VERTEX_ARRAY);
  glEnableClientState(GL_TEXTURE_COORD_ARRAY);
  glEnableClientState(GL_NORMAL_ARRAY);
  for (int pass = 0; pass < 2; pass++) {  // opaque and colour-keyed, then blended without depth writes
    if (pass) {
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      glDepthMask(0);
    }
    for (auto &o : M.objects) {
      if (closed >= 0 && &o - M.objects.data() != closed && o.inside != closed) continue;  // the outside, from a closed room
      if (o.npc && !M.npcs) continue;  // the NPCs switch (hidden NPCs still stand in the flare's way, as on the page)
      if (o.part < 0) {
        if (pass) continue;
        load(o.m);  // viewer.js: a 4 x 4 x 4 magenta box standing on the object's origin, unlit
        set_mode(0, 0, true);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, MG.white);
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glColor4ub(0xcc, 0, 0xcc, 255);
        static const float c[8][3] = {{-2, 0, -2}, {2, 0, -2}, {2, 4, -2}, {-2, 4, -2}, {-2, 0, 2}, {2, 0, 2}, {2, 4, 2}, {-2, 4, 2}};
        static const int q[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4}, {3, 2, 6, 7}, {0, 3, 7, 4}, {1, 2, 6, 5}};
        glBegin(GL_QUADS);
        for (auto &face : q) for (int k : face) glVertex3f(c[k][0], c[k][1], c[k][2]);
        glEnd();
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        continue;
      }
      MapPart &p = M.parts[o.part];
      // A powered shape draws its power clip's geometry, its slots as the IFL tracks remap them.
      const MapScene::Clip *clip = o.clip >= 0 ? &M.clips[o.clip] : nullptr;
      std::vector<dts::Group> clip_runs;
      if (clip) for (size_t g = 0; g < clip->groups.size(); g++) clip_runs.push_back({clip->groups[g].start, clip->groups[g].count, clip->slot[g]});
      const std::vector<dts::Group> &runs = clip ? clip_runs : p.runs;
      const uint32_t *idx = clip ? clip->idx.data() : p.idx.data();
      bool any = false;
      for (auto &run : runs) any = any || (p.tex[run.material].mode == 2) == (pass == 1);
      if (!any) continue;
      if (o.spin) {  // Item::clientProcess: 3 rad/s about up, on top of its own rotation
        double a = 3 * M.clock, c = cos(a), s = sin(a), m[16];
        std::copy(o.m, o.m + 16, m);
        for (int col = 0; col < 3; col++) {
          m[col * 4] = c * o.m[col * 4] + s * o.m[col * 4 + 2];
          m[col * 4 + 2] = -s * o.m[col * 4] + c * o.m[col * 4 + 2];
        }
        load(m);
      } else load(o.m);
      glVertexPointer(3, GL_FLOAT, 0, clip ? clip->v.data() : p.v.data());
      glTexCoordPointer(2, GL_FLOAT, 0, clip ? clip->uv.data() : p.uv.data());
      glNormalPointer(GL_FLOAT, 0, clip ? clip->n.data() : p.n.data());
      bool lightmap = o.light_tex != 0;  // viewer.js: texture x lightmap, which already holds the sun; no scene lights
      if (lightmap) {
        unit(GL_TEXTURE1);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, o.light_tex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glTexCoordPointer(2, GL_FLOAT, 0, o.lm.uv.data());
        unit(GL_TEXTURE0);
      }
      for (auto &run : runs) {
        const MapTex &t = p.tex[run.material];
        if ((t.mode == 2) != (pass == 1)) continue;
        set_mode(lightmap ? 2 : t.unlit ? 0 : 3, t.cut, !t.nofog);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, t.id ? t.id : MG.white);
        if (t.id) glColor4f(1, 1, 1, 1);
        else if (t.missing) glColor4ub(0xcc, 0, 0xcc, 255);
        else glColor4ub(0x99, 0x99, 0x99, 255);
        if (t.add) glBlendFunc(GL_ONE, GL_ONE);
        glDrawElements(GL_TRIANGLES, run.count, GL_UNSIGNED_INT, idx + run.start);
        if (t.add) glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      }
      if (lightmap) {  // the terrain, the panels and the model view all run on unit 0 alone
        unit(GL_TEXTURE1);
        glDisable(GL_TEXTURE_2D);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        unit(GL_TEXTURE0);
      }
    }
  }
  if (sh) glUseProgram(0);
  glDisable(GL_FOG);
  glDisable(GL_ALPHA_TEST);
  glDisable(GL_LIGHTING);
  glDisable(GL_COLOR_MATERIAL);
  glDisable(GL_BLEND);
  glDepthMask(1);
  glDisable(GL_TEXTURE_2D);
  glDisableClientState(GL_VERTEX_ARRAY);
  glDisableClientState(GL_TEXTURE_COORD_ARRAY);
  glDisableClientState(GL_NORMAL_ARRAY);
  {
    double id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    load(id);
    draw_map_weather(e, rt, u, fw, sx, aspect, h);
  }
  if (closed < 0 && M.sky_pick < 0) draw_map_flare(e, rt, u, fw, sx, aspect, r.w, h);  // over everything, as the page's overlay
  glDisable(GL_DEPTH_TEST);
}

static void draw_scene(int h) {
  const Rect &r = V.view;
  if (M.on && M.probe) { M.probe = false; probe_haze(r.x); }  // in the view's corner, cleared next
  glViewport(r.x, 0, r.w, h);
  glScissor(r.x, 0, r.w, h);
  glEnable(GL_SCISSOR_TEST);
  glClearColor((V.o.bg >> 16) / 255.f, (V.o.bg >> 8 & 255) / 255.f, (V.o.bg & 255) / 255.f, 1);  // default #182229
  if (M.on) {  // viewer.js: the haze behind everything; a plain sky shows its own colour
    const int *c = M.sky.textured ? M.haze : M.sky.color;
    glClearColor(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1);
  }
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  glDisable(GL_SCISSOR_TEST);
  if (M.on) { draw_map(h); return; }
  if (!V.loaded) return;
  double f = 1 / tan(V.o.fov * M_PI / 360), aspect = (double)r.w / h, n = V.near_, fa = V.far_;
  float proj[16] = {(float)(f / aspect), 0, 0, 0, 0, (float)f, 0, 0, 0, 0, (float)((fa + n) / (n - fa)), -1, 0, 0, (float)(2 * fa * n / (n - fa)), 0};
  glMatrixMode(GL_PROJECTION);
  glLoadMatrixf(proj);
  double e[3], rt[3], u[3], fw[3];
  eye(e);
  camera_axes(rt, u, fw);
  double vd[16] = {rt[0], u[0], -fw[0], 0, rt[1], u[1], -fw[1], 0, rt[2], u[2], -fw[2], 0,
                   -(rt[0] * e[0] + rt[1] * e[1] + rt[2] * e[2]), -(u[0] * e[0] + u[1] * e[1] + u[2] * e[2]),
                   fw[0] * e[0] + fw[1] * e[1] + fw[2] * e[2], 1};
  // The model group's matrix (position x rotation), composed with the view on the CPU: GL 1.1 here has no MultMatrix.
  double rm[9], md[16] = {0}, mv[16];
  euler_matrix(V.o.rot, rm);
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++) md[j * 4 + i] = rm[i * 3 + j];
  for (int k = 0; k < 3; k++) md[12 + k] = V.o.pos[k];
  md[15] = 1;
  for (int c = 0; c < 4; c++)
    for (int row = 0; row < 4; row++) mv[c * 4 + row] = vd[row] * md[c * 4] + vd[4 + row] * md[c * 4 + 1] + vd[8 + row] * md[c * 4 + 2] + vd[12 + row] * md[c * 4 + 3];
  float view[16], modelview[16];
  for (int i = 0; i < 16; i++) { view[i] = (float)vd[i]; modelview[i] = (float)mv[i]; }
  glMatrixMode(GL_MODELVIEW);
  glLoadMatrixf(view);
  // three.js multiplies texel x light before clamping, so a lit face reaches 1.4x; GL 1.1 clamps the light to 1 first.
  // Texture combine (GL 1.3) with RGB_SCALE 2 on half-strength light gives three's product; untextured slots use a white
  // texel so they go through the same stage. Without combine, lighting falls back to clamped GL 1.1 (never brighter).
  // Preferred over both: a GLSL program lighting per pixel, as r149's MeshLambertMaterial does.
  static int combine = -1;
  static unsigned white = 0, program = 0;
  static int u_light = -1;
  bool doubled = false, per_pixel = false;
  if (V.o.light) {
    if (combine < 0) {
      unsigned char px[4] = {255, 255, 255, 255};
      white = upload(px, 1, 1);
      program = getenv("SKINNER_NO_SHADERS") ? 0 : lit_program(&u_light);
      while (glGetError()) {}
      glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
      combine = glGetError() == 0 && !getenv("SKINNER_NO_COMBINE");  // the variable tests the GL 1.1 fallback
      glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
      printf("lighting: %s\n", program ? "per-pixel GLSL" : combine ? "texture combine x2 (per vertex)" : "clamped GL 1.1 fallback (per vertex)");
    }
    per_pixel = program != 0;
    doubled = !per_pixel && combine == 1;
  }
  if (per_pixel) {  // the same light in eye space: the view's rotation applied to (2, 4, 3)
    double l[3] = {2, 4, 3}, le[3];
    for (int k = 0; k < 3; k++) le[k] = vd[k] * l[0] + vd[4 + k] * l[1] + vd[8 + k] * l[2];
    double len = sqrt(le[0] * le[0] + le[1] * le[1] + le[2] * le[2]);
    glUseProgram(program);
    glUniform3f(u_light, (float)(le[0] / len), (float)(le[1] / len), (float)(le[2] / len));
    glEnableClientState(GL_NORMAL_ARRAY);
    glNormalPointer(GL_FLOAT, 0, V.norms.data());
  } else if (V.o.light) {  // skinner.js: ambient 0.6 + directional 0.8 from (2, 4, 3), fixed in the world; DoubleSide lights both faces
    float k = doubled ? .5f : 1, dir[4] = {2, 4, 3, 0}, amb[4] = {.6f * k, .6f * k, .6f * k, 1}, dif[4] = {.8f * k, .8f * k, .8f * k, 1},
          none[4] = {0, 0, 0, 1}, two[1] = {1};
    glLightfv(GL_LIGHT0, GL_POSITION, dir);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
    glLightfv(GL_LIGHT0, GL_AMBIENT, none);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    glLightModelfv(GL_LIGHT_MODEL_TWO_SIDE, two);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glEnable(GL_COLOR_MATERIAL);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_NORMALIZE);
    glEnableClientState(GL_NORMAL_ARRAY);
    glNormalPointer(GL_FLOAT, 0, V.norms.data());
  }
  glLoadMatrixf(modelview);
  if (V.o.wire) glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(GL_LEQUAL);
  glDisable(GL_CULL_FACE);  // DoubleSide
  if (doubled) {
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);    // texture x lit colour (default sources)
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 2);
  } else glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  glEnableClientState(GL_VERTEX_ARRAY);
  glEnableClientState(GL_TEXTURE_COORD_ARRAY);
  glVertexPointer(3, GL_FLOAT, 0, V.verts.data());
  glTexCoordPointer(2, GL_FLOAT, 0, V.uvs.data());
  for (int pass = 0; pass < 2; pass++) {  // three.js: opaque list, then transparent list without depth writes
    if (pass) {
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      glDepthMask(0);
      glEnable(GL_ALPHA_TEST);
      glAlphaFunc(GL_GREATER, .02f);
    }
    const dts::Model &m = shown();  // the pose, or the playing sequence's own triangles
    for (const auto &g : m.groups) {
      if (g.material < 0 || g.material >= (int)V.tex.size()) continue;
      const Tex &t = V.tex[g.material];
      if (t.alpha != (pass == 1)) continue;
      if (t.id) { glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, t.id); glColor4f(1, 1, 1, 1); }
      else {
        if (doubled || per_pixel) { glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, white); }  // the shader always samples
        else glDisable(GL_TEXTURE_2D);
        if (t.missing) glColor4ub(0xcc, 0, 0xcc, 255); else glColor4ub(0x99, 0x99, 0x99, 255);
      }
      if (!pass) { glDrawElements(GL_TRIANGLES, g.count, GL_UNSIGNED_INT, m.indices.data() + g.start); continue; }
      // three.js r149 renderObject: a transparent DoubleSide material draws its back faces, then its front faces
      glEnable(GL_CULL_FACE);
      for (GLenum cull : {GL_FRONT, GL_BACK}) {
        glCullFace(cull);
        glDrawElements(GL_TRIANGLES, g.count, GL_UNSIGNED_INT, m.indices.data() + g.start);
      }
      glDisable(GL_CULL_FACE);
    }
  }
  glCullFace(GL_BACK);
  glDisable(GL_BLEND);
  glDisable(GL_ALPHA_TEST);
  glDepthMask(1);
  glDisable(GL_TEXTURE_2D);
  glDisable(GL_DEPTH_TEST);
  glDisableClientState(GL_VERTEX_ARRAY);
  glDisableClientState(GL_TEXTURE_COORD_ARRAY);
  glDisableClientState(GL_NORMAL_ARRAY);
  glDisable(GL_LIGHTING);
  glDisable(GL_COLOR_MATERIAL);
  glDisable(GL_NORMALIZE);
  glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);  // the panels draw filled
  if (doubled) { glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 1); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); }
  if (per_pixel) glUseProgram(0);
}

// ---- UI: immediate mode, the VGA font at 1x ----
static void rect(int x, int y, int w, int h, unsigned rgb) {
  glDisable(GL_TEXTURE_2D);
  glColor4ub(rgb >> 16, rgb >> 8 & 255, rgb & 255, 255);
  glBegin(GL_QUADS);
  glVertex2f(x, y); glVertex2f(x + w, y); glVertex2f(x + w, y + h); glVertex2f(x, y + h);
  glEnd();
}
// Characters outside ASCII: drawn once by the system (plat_glyph) at the cell size, then kept as textures.
static std::map<uint64_t, unsigned> glyphs;
static unsigned glyph_texture(unsigned cp, int g) {
  uint64_t key = (uint64_t)cp << 8 | g;
  auto it = glyphs.find(key);
  if (it != glyphs.end()) return it->second;
  std::vector<unsigned char> a((size_t)g * g), rgba((size_t)g * g * 4, 255);
  unsigned id = 0;
  if (plat_glyph(cp, g, a.data())) {
    for (size_t i = 0; i < a.size(); i++) rgba[i * 4 + 3] = a[i];
    id = upload(rgba.data(), g, g);
  }
  return glyphs[key] = id;  // 0: drawn as '?' from the VGA font
}
static int cells_of(unsigned c) {  // East Asian wide characters and emoji take two cells
  return c >= 0x1100 && (c <= 0x115f || (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) || (c >= 0xac00 && c <= 0xd7a3) || (c >= 0xf900 && c <= 0xfaff) ||
                         (c >= 0xfe30 && c <= 0xfe4f) || (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) || (c >= 0x1f300 && c <= 0x1faff) ||
                         c >= 0x20000) ? 2 : 1;
}
static size_t cells_of(const std::vector<unsigned> &t) { size_t n = 0; for (unsigned c : t) n += cells_of(c); return n; }
// g is the cell width: the VGA glyph is g wide and 13/8 g tall, capitals centred on a g x g square at (x, y).
static void text(int x, int y, const std::string &s, unsigned rgb, int width = 1 << 20, bool keep_end = false, int g = GLYPH) {
  size_t max = std::max(width / g, 1);
  std::vector<unsigned> t = codepoints(s);
  if (cells_of(t) > max) {  // cut by characters, marking the cut with ~
    while (!t.empty() && cells_of(t) > max - 1) { if (keep_end) t.erase(t.begin()); else t.pop_back(); }
    if (keep_end) t.insert(t.begin(), '~'); else t.push_back('~');
  }
  glEnable(GL_TEXTURE_2D);
  glEnable(GL_ALPHA_TEST);
  glAlphaFunc(GL_GREATER, .5f);
  glColor4ub(rgb >> 16, rgb >> 8 & 255, rgb & 255, 255);
  int gh = g * GLYPH_H / 8;  // other characters: drawn by the system in a gh x gh square
  std::vector<unsigned> ids(t.size());  // first, outside any glBegin: a texture upload inside one fails
  for (size_t i = 0; i < t.size(); i++) ids[i] = t[i] < 128 ? 0 : glyph_texture(t[i], gh);
  unsigned bound = ~0u;
  float cx = x;
  for (size_t i = 0; i < t.size(); i++) {
    unsigned c = t[i], id = ids[i];
    int n = id ? cells_of(c) : 1;
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1, x0 = cx + (n * g - gh) / 2.f, y0 = y - g / 4, y1 = y0 + gh, x1 = x0 + gh;
    cx += n * g;
    if (!id) {
      if (c >= 127 || c < 32) c = '?';
      u0 = (c % 16) / 16.f; v0 = (c / 16) / 8.f; u1 = u0 + 1 / 16.f; v1 = v0 + 13 / 128.f;
      x0 = cx - g; x1 = cx;
    } else if (n == 1) { x0 = cx - g; x1 = x0 + gh; }  // a narrow glyph sits at the left of its square
    unsigned want = id ? id : V.font;
    if (want != bound) {  // a texture can only change outside glBegin/glEnd
      if (bound != ~0u) glEnd();
      glBindTexture(GL_TEXTURE_2D, want);
      glBegin(GL_QUADS);
      bound = want;
    }
    glTexCoord2f(u0, v0); glVertex2f(x0, y0);
    glTexCoord2f(u1, v0); glVertex2f(x1, y0);
    glTexCoord2f(u1, v1); glVertex2f(x1, y1);
    glTexCoord2f(u0, v1); glVertex2f(x0, y1);
  }
  if (bound != ~0u) glEnd();
  glDisable(GL_ALPHA_TEST);
  glDisable(GL_TEXTURE_2D);
}
// Lines of at most `max` cells, broken at spaces where it can; a word longer than a line is cut across lines.
static std::vector<std::string> wrap(const std::string &s, size_t max) {
  std::vector<unsigned> t = codepoints(s);
  std::vector<std::string> out;
  max = std::max(max, (size_t)1);
  for (size_t i = 0; i < t.size();) {
    size_t end = i, used = 0, space = 0;  // space: one past the last space that still fits
    while (end < t.size() && used + cells_of(t[end]) <= max) { if (t[end] == ' ') space = end; used += cells_of(t[end++]); }
    if (end == i) end = i + 1;                                   // a wide character in a one-cell line
    if (end < t.size() && t[end] != ' ' && space > i) end = space;  // break at the last space
    std::string line;
    for (size_t k = i; k < end; k++) line += utf8(t[k]);
    out.push_back(line);
    for (i = end; i < t.size() && t[i] == ' '; i++) {}
  }
  return out;
}
// Wrapped text from y down, at most `lines` lines and not past `bottom`; returns the y below it.
static int text_wrapped(int x, int y, int w, const std::string &s, unsigned rgb, int bottom, size_t lines = 1000) {
  for (const std::string &l : wrap(s, w / GLYPH)) {
    if (!lines-- || y + LINE > bottom) break;
    text(x, y, l, rgb, w);
    y += LINE;
  }
  return y;
}
static bool inside(int px, int py, int x, int y, int w, int h) { return px >= x && py >= y && px < x + w && py < y + h; }
static bool take_click(int x, int y, int w, int h) {  // a click belongs to one widget only
  if (!inside(V.click_x, V.click_y, x, y, w, h)) return false;
  V.click_x = V.click_y = -1;
  return true;
}
// tip: shown while the pointer is over the button. caret: a drop-down's arrow, 1 closed, 2 open.
static bool button(int x, int y, int w, int h, const std::string &label, bool enabled = true, const char *tip = nullptr, int caret = 0) {
  bool over = inside(V.mouse_x, V.mouse_y, x, y, w, h), hot = enabled && over;
  if (over && tip) V.tip = tip;
  V.buttons[label] = {x, y, w, h};
  rect(x, y, w, h, !enabled ? 0x2a3238 : hot ? 0x3d5a6c : 0x2f4655);
  int tw = w - 10 - (caret ? 20 : 0);
  if (cells_of(codepoints(label)) > (size_t)std::max(tw / GLYPH, 1)) V.cut_labels.insert(label);
  text(x + 8, y + (h - GLYPH) / 2, label, enabled ? 0xe8eef2 : 0x6b7880, tw);
  if (caret) {
    int cx = x + w - 16, cy = y + h / 2, d = caret == 2 ? -1 : 1;
    glColor4ub(0xe8, 0xee, 0xf2, 255);
    glBegin(GL_TRIANGLES);
    glVertex2f(cx - 6, cy - 3 * d); glVertex2f(cx + 6, cy - 3 * d); glVertex2f(cx, cy + 4 * d);
    glEnd();
  }
  return enabled && take_click(x, y, w, h);
}
// Focus moves at mouse-down (from V.boxes); drawing only consumes the click. A number box shows V.edit while focused.
static void textbox(int id, int x, int y, int w, const std::string &value, const char *placeholder, Rect *out = nullptr) {
  int h = 28;
  if (out) *out = {x, y, w, h};
  V.boxes[id] = {x, y, w, h};
  take_click(x, y, w, h);
  bool focused = V.focus == id;
  rect(x, y, w, h, focused ? 0x4a7088 : 0x2a3a44);
  rect(x + 1, y + 1, w - 2, h - 2, 0x0c1216);
  if (cells_of(codepoints(placeholder)) > (size_t)((w - 12) / GLYPH)) V.cut_labels.insert(placeholder);
  if (value.empty() && !focused) text(x + 6, y + (h - GLYPH) / 2, placeholder, 0x5d6b74, w - 12);
  else text(x + 6, y + (h - GLYPH) / 2, value + (focused ? "_" : ""), 0xe8eef2, w - 12, true);
}
// A scrolling list of `count` rows; returns the clicked row or -1. The wheel scrolls it while the pointer is over it.
static int list(int x, int y, int w, int h, int count, int &scroll, int row_h, const std::function<void(int, int, int)> &draw_row) {
  int rows = std::max(h / row_h, 1), most = std::max(count - rows, 0);
  if (V.wheel && inside(V.mouse_x, V.mouse_y, x, y, w, h)) { scroll -= (int)lround(V.wheel * 3); V.wheel = 0; }
  int bar = count > rows ? 10 : 0;
  if (bar && take_click(x + w - bar, y, bar, h)) scroll = (V.mouse_y - y) * count / h - rows / 2;
  scroll = std::min(std::max(scroll, 0), most);
  rect(x, y, w, h, 0x0c1216);
  int hit = -1;
  for (int r = 0; r < rows && scroll + r < count; r++) {
    int ry = y + r * row_h;
    if (take_click(x, ry, w - bar, row_h)) hit = scroll + r;
    draw_row(scroll + r, x, ry);
  }
  if (bar) {
    int th = std::max(h * rows / count, 20), ty = y + (h - th) * scroll / std::max(most, 1);
    rect(x + w - bar, y, bar, h, 0x1a252c);
    rect(x + w - bar + 2, ty, bar - 4, th, 0x3d5a6c);
  }
  return hit;
}
static void row_text(int x, int y, int w, const std::string &s, unsigned color, bool selected, int row_h = ROW) {
  if (selected) rect(x, y, w, row_h, 0x24404f);
  text(x + 6, y + (row_h - GLYPH) / 2, s, color, w - 18);
}

static void open_dialog() {
  char path[1024] = "";
  if (plat_open_file(path, sizeof path, "Open a Tribes 1 model or mission",
                     "Tribes 1 shapes, interiors and missions (*.dts;*.dis;*.mis)\0*.dts;*.dis;*.mis\0All files\0*.*\0\0")) select_model(path);
}
static void replace_dialog() {
  char path[1024] = "";
  if (plat_open_file(path, sizeof path, "Replace slot texture", "Images (*.png;*.bmp;*.tga;*.jpg;*.dds)\0*.png;*.bmp;*.tga;*.jpg;*.jpeg;*.dds\0All files\0*.*\0\0"))
    apply_texture(V.slot, path);
}
static void export_dialog() {
  char path[1024];
  snprintf(path, sizeof path, "%s.glb", stem_of(V.doc.path).c_str());
  if (plat_save_file(path, sizeof path, "Export GLB", "glTF binary (*.glb)\0*.glb\0\0", "glb")) save_glb(path);
}
static bool save_obj(const std::string &out) {  // skinner.js exportObjBtn: <model>_export.zip
  int copied = 0;
  std::vector<uint8_t> zip;
  try { zip = export_obj_zip(V.doc, stem_of(V.doc.path), &copied); }
  catch (const std::exception &e) { V.status = std::string("Could not export: ") + e.what(); return false; }
  if (!write_file(out, zip)) { V.status = "Could not write " + out; return false; }
  V.status = "Exported " + base_of(out) + " (OBJ, MTL and " + std::to_string(copied) + " texture" + (copied == 1 ? "" : "s") + ").";
  return true;
}
static void obj_dialog() {
  char path[1024];
  snprintf(path, sizeof path, "%s_export.zip", stem_of(V.doc.path).c_str());
  if (plat_save_file(path, sizeof path, "Export OBJ + textures ZIP", "ZIP archive (*.zip)\0*.zip\0\0", "zip")) save_obj(path);
}
static void library_dialog() {
  char path[1024];
  snprintf(path, sizeof path, "%s", L.dir.c_str());
  if (plat_pick_folder(path, sizeof path, "Choose your Tribes folder (or any folder of .dts, .zip and textures)")) { set_library(path); save_settings(); }
}

static void draw_left(int h) {  // library: folder, search, family, models, previous/next
  rect(0, 0, LP, h, 0x10171c);
  int x = 10, w = LP - 20, y = 10;
  text(x, y, "DTS Skinner", 0x8fd3ff, w, false, 2 * GLYPH);
  y += 28;
  if (button(x, y, w, 30, "Choose library", true, "Pick your Tribes folder, or any folder of .dts, .dis, .vol, .zip and textures.")) library_dialog();
  y += 34;
  text(x, y, L.dir.empty() ? "(no library)" : L.dir, 0x7d8a92, w, true);
  y += 20;
  int half = (w - 6) / 2;
  V.r_models = {x, y, half, 28};
  V.r_maps = {x + half + 6, y, half, 28};
  rect(x + (V.maps ? half + 6 : 0) - 2, y - 2, half + 4, 32, 0x8fd3ff);  // the list shown, outlined as the tabs are
  if (button(x, y, half, 28, "Models", true, "List the library's shapes and interiors.")) show_maps(false);
  if (button(x + half + 6, y, half, 28, "Maps", true, "List the library's missions (.mis); picking one opens it as a map.")) show_maps(true);
  y += 34;
  textbox(1, x, y, w, V.model_query, V.maps ? "Search maps (name, type, folder)" : "Search models (name or family)", &V.r_msearch);
  y += 34;
  const std::vector<std::string> &groups = V.maps ? L.map_folders : L.families;
  if (button(x, y, w, 28, (V.maps ? "Folder: " : "Family: ") + (V.family.empty() ? std::string("All") : V.family), true,
             V.maps ? "Show only one folder's maps (base, or a mod)." : "Show only one family's models.", V.family_open ? 2 : 1))
    V.family_open = !V.family_open;
  y += 30;
  if (V.family_open) {  // the list drops down from its button, over the controls below; a click anywhere else closes it
    int list_h = h - y - 10;
    rect(x - 1, y - 1, w + 2, list_h + 2, 0x4a7088);
    static int fam_scroll = 0;
    int pick = list(x, y, w, list_h, (int)groups.size() + 1, fam_scroll, ROW, [&](int i, int rx, int ry) {
      std::string f = i ? groups[i - 1] : "";
      if (inside(V.mouse_x, V.mouse_y, rx, ry, w - 10, ROW)) rect(rx, ry, w - 10, ROW, 0x2f4655);
      row_text(rx, ry, w, i ? f : V.maps ? "All folders" : "All families", 0xe8eef2, f == V.family);
    });
    if (pick >= 0) { V.family = pick ? groups[pick - 1] : ""; V.family_open = false; }
    else if (V.click_x >= 0) V.family_open = false;  // left for the widget under it, if any
    return;
  }
  y += 4;
  refilter();
  if (!V.maps) {  // families are for models; the maps list has none to edit
    // Your own families: type a name, then move the open model or every listed model into it; Rename and Delete act on
    // the family chosen above. An empty name puts models back in the family their import gave them.
    text(x, y, "Your families", 0x8fd3ff, w);
    y += 18;
    textbox(F_FAMILY, x, y, w, V.family_name, "Family name (new or existing)");
    y += 32;
    bool in_library = false;
    for (auto &m : L.models) in_library = in_library || (V.loaded && !M.on && m.path == V.doc.path);
    V.r_move_sel = {x, y, half, 28};
    if (button(x, y, half, 28, "Move open model", in_library,
               "Put the open model in the family named above. With the name empty, it goes back to its imported family.")) {
      for (auto &m : L.models) if (m.path == V.doc.path) { move_to_family({m.name}); break; }
    }
    if (button(x + half + 6, y, half, 28, "Move all listed", !V.shown_models.empty(),
               "Put every model in the list below in the family named above (asks first). With the name empty, they go back to their imported families.")) {
      std::vector<std::string> names;
      for (int i : V.shown_models) names.push_back(L.models[i].name);
      move_to_family(names);
    }
    y += 32;
    if (button(x, y, half, 28, "Rename family", !V.family.empty(), "Rename the family chosen in Family to the name typed above (your own families only)."))
      rename_family(false);
    if (button(x + half + 6, y, half, 28, "Delete family", !V.family.empty(), "Delete the family chosen in Family (asks first); its models go back to their imported families."))
      rename_family(true);
    y += 34;
  }
  refilter();  // a family edit above may have changed the list
  text(x, y, std::to_string(V.shown_models.size()) + " of " + std::to_string(listed().size()) + (V.maps ? " maps" : " models"), 0x9fb0bb, w);
  y += 18;
  int list_h = h - y - 46;
  V.model_rows = std::max(list_h / ROW, 1);
  {
    V.r_mrow0 = {x, y, w - 10, ROW};
    int pick = list(x, y, w, list_h, (int)V.shown_models.size(), V.model_scroll, ROW, [&](int i, int rx, int ry) {
      const Entry &e = listed()[V.shown_models[i]];
      row_text(rx, ry, w, e.label, 0xe8eef2, V.maps ? M.on && e.path == M.path : V.loaded && e.path == V.doc.path);
    });
    if (pick >= 0) { V.chosen = listed()[V.shown_models[pick]].path; select_model(V.chosen); }
  }
  y = h - 38;
  if (button(x, y, half, 30, "< Prev", !V.shown_models.empty())) step_model(-1);
  if (button(x + half + 6, y, half, 30, "Next >", !V.shown_models.empty())) step_model(1);
}

static void field(int id, int x, int y, int w) { textbox(id, x, y, w, V.focus == id ? V.edit : field_value(id), ""); }
static void draw_status(int x, int y, int w, int h) {
  text_wrapped(x, y, w, V.status, 0xd8e2e8, h - 4);
}
static bool check_button(int x, int y, int w, const char *label, bool on, Rect *out) {
  *out = {x, y, w, 28};
  return button(x, y, w, 28, std::string(on ? "[x] " : "[ ] ") + label, V.loaded);
}
static void save_view_dialog() {  // skinner.js saveViewport: <game>_<model>_view.png
  std::string name = stem_of(V.doc.path);
  for (char &c : name) if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '-') c = '_';
  char path[1024];
  snprintf(path, sizeof path, "t1_%s_view.png", name.c_str());
  if (plat_save_file(path, sizeof path, "Save view PNG", "PNG image (*.png)\0*.png\0\0", "png")) V.png_request = path;
}
static void save_copy_dialog() {  // skinner.js saveTextureCopy: the selected texture with its draft transform, as PNG
  TexXform t = draft_of(V.tex_sel);
  int w, h, tw, th;
  unsigned char *px = load_image(V.tex_sel, &w, &h);
  if (!px) { V.status = "Could not read " + base_of(V.tex_sel); return; }
  std::vector<unsigned char> turned = transform_rgba(px, w, h, t, &tw, &th);
  stbi_image_free(px);
  // texture_workshop.transformed_name: <stem>_r90_flipx_flipy.png
  std::string suffix = (t.rotation ? "_r" + std::to_string(t.rotation) : "") + (t.flip_x ? "_flipx" : "") + (t.flip_y ? "_flipy" : "");
  char path[1024];
  snprintf(path, sizeof path, "%s%s.png", stem_of(V.tex_sel).c_str(), suffix.empty() ? "_copy" : suffix.c_str());
  if (!plat_save_file(path, sizeof path, "Save texture copy", "PNG image (*.png)\0*.png\0\0", "png")) return;
  V.status = stbi_write_png(path, tw, th, 4, turned.data(), tw * 4) ? "Saved " + base_of(path) + "." : "Could not write " + std::string(path);
}

// View and model tab: skinner.js view options, camera views, field of view, background, model rotate and position.
static void draw_view_panel(int x, int y, int w, int h) {
  int half = (w - 6) / 2, third = (w - 12) / 3;
  Opts o = V.o;
  if (check_button(x, y, half, "Light", o.light, &V.r_light)) { o.light = !o.light; set_opts("Lighting", o); }
  if (check_button(x + half + 6, y, half, "Wire", o.wire, &V.r_wire)) { o.wire = !o.wire; set_opts("Wireframe", o); }
  y += 32;
  Rect turn;
  if (check_button(x, y, half, "Turntable", o.turn, &turn)) { o.turn = !o.turn; set_opts("Preview settings", o); }
  V.r_full = {x + half + 6, y, half, 28};
  if (button(x + half + 6, y, half, 28, "Fullscreen")) set_fullscreen(true);
  y += 32;
  V.r_walk = {x, y, third, 28};
  if (button(x, y, third, 28, "Walk", V.loaded)) start_walk();
  if (button(x + third + 6, y, third, 28, o.fly ? "Fly" : "Level")) { o.fly = !o.fly; set_opts("Preview settings", o); }
  field(F_SPEED, x + 2 * (third + 6), y, third);
  y += 32;
  V.r_preset = {x, y, w - 106, 28};
  if (button(x, y, w - 106, 28, PRESETS[V.o.preset], V.loaded, "Camera view", V.preset_open ? 2 : 1)) V.preset_open = !V.preset_open;
  if (button(x + w - 100, y, 100, 28, "Frame", V.loaded)) frame_model();
  y += 32;
  // The open list drops over the controls below, as the page's <select>: they are drawn, but get no click or hover
  // inside it (and, at mousedown, no focus or slider drag: V.r_drop). A mousedown anywhere else closes it.
  Rect drop = {x, y, w, 7 * ROW};
  bool open = V.preset_open;
  int click_x = V.click_x, click_y = V.click_y, mouse_x = V.mouse_x;
  bool click_on = open && inside(click_x, click_y, drop.x, drop.y, drop.w, drop.h);
  if (open) {
    V.r_drop = drop;
    if (click_on) V.click_x = V.click_y = -1;
    if (inside(V.mouse_x, V.mouse_y, drop.x, drop.y, drop.w, drop.h)) V.mouse_x = -1;
  }
  auto draw_drop = [&] {
    if (!open) return;
    V.mouse_x = mouse_x;
    if (click_on) { V.click_x = click_x; V.click_y = click_y; }
    rect(drop.x - 1, drop.y - 1, drop.w + 2, drop.h + 2, 0x4a7088);
    static int scroll = 0;
    int pick = list(drop.x, drop.y, drop.w, drop.h, 7, scroll, ROW, [&](int i, int rx, int ry) {
      if (inside(V.mouse_x, V.mouse_y, rx, ry, w, ROW)) rect(rx, ry, w, ROW, 0x2f4655);
      row_text(rx, ry, w, PRESETS[i], 0xe8eef2, i == V.o.preset);
    });
    if (pick >= 0) { Opts p = V.o; p.preset = pick; set_opts("Camera view", p); V.preset_open = false; }
  };
  text(x, y + 10, "FOV", 0x9fb0bb);
  field(F_FOV, x + 56, y, 60);
  V.r_fov = {x + 126, y, w - 126, 28};  // the web app's range input, 20-110: live while dragged, one undo step
  rect(V.r_fov.x, y + 12, V.r_fov.w, 4, 0x2a3a44);
  int knob = V.r_fov.x + (int)lround((V.o.fov - 20) / 90.0 * (V.r_fov.w - 12));
  rect(knob, y + 4, 12, 20, V.fov_drag ? 0x6fa8c8 : 0x4a90b8);
  y += 32;
  text(x, y + 10, "Bg", 0x9fb0bb);
  field(F_BG, x + 56, y, 150);
  V.r_pick = {x + 212, y, w - 212, 28};
  if (button(x + 212, y, w - 212, 28, "Pick...")) {  // the web app's <input type=color>
    unsigned rgb = V.o.bg;
    char hex[16];
    if (plat_pick_color(&rgb)) { snprintf(hex, sizeof hex, "#%06x", rgb); commit_field(F_BG, hex); }
  }
  y += 34;
  text(x, y, "Rotate model 90", 0x9fb0bb);
  y += 22;
  for (int s = 1; s >= -1; s -= 2, y += 32)
    for (int a = 0; a < 3; a++) {
      std::string label = std::string(1, "XYZ"[a]) + (s > 0 ? "+90" : "-90");
      if (a == 0 && s > 0) V.r_rotx = {x, y, third, 28};
      if (button(x + a * (third + 6), y, third, 28, label, V.loaded)) rotate_model(a, s);
    }
  text(x, y + 10, "Position step", 0x9fb0bb);
  field(F_STEP, x + w - 100, y, 100);
  y += 32;
  for (int a = 0; a < 3; a++, y += 32) {
    text(x, y + 10, std::string(1, "XYZ"[a]), 0x9fb0bb);
    field(F_POSX + a, x + 24, y, w - 24 - 92);
    if (button(x + w - 86, y, 40, 28, "-", V.loaded)) move_model(a, -1);
    if (button(x + w - 40, y, 40, 28, "+", V.loaded)) move_model(a, 1);
  }
  if (button(x, y, half, 28, "Reset rot", V.loaded)) reset_orientation();
  if (button(x + half + 6, y, half, 28, "Reset pos", V.loaded)) reset_position();
  y += 32;
  if (button(x, y, half, 28, "Save PNG", V.loaded)) save_view_dialog();
  if (button(x + half + 6, y, half, 28, "Reset all", V.loaded)) reset_all();
  y += 36;
  draw_status(x, y, w, h);
  draw_drop();
}

// Find tab: the search, size bounds, similar size and hue (skinner.js "Size & hue search"), and the selection's tags.
static void draw_find_panel(int x, int y, int w, int h) {
  textbox(F_TEX, x, y, w, V.f.query, "Find textures (name, tag)");
  y += 34;
  int lab = 104, box = (w - lab) / 2;
  text(x + lab, y, "min px", 0x6b7880, box);
  text(x + lab + box, y, "max px", 0x6b7880, box);
  y += 20;
  const char *rows[2] = {"Width", "Height"};
  for (int r = 0; r < 2; r++, y += 32) {
    text(x, y + 10, rows[r], 0x9fb0bb);
    textbox(r ? F_HMIN : F_WMIN, x + lab, y, box - 4, r ? V.f.hmin : V.f.wmin, "Any");
    textbox(r ? F_HMAX : F_WMAX, x + lab + box, y, box, r ? V.f.hmax : V.f.wmax, "Any");
  }
  y += 4;
  bool sel = selected_texture() != nullptr;
  int tol_w = 80, btn = w - tol_w - 6;  // tolerance (+- px per side, +- degrees 0-180), then its search
  textbox(F_STOL, x, y, tol_w, V.f.stol, "16");
  V.r_similar_size = {x + tol_w + 6, y, btn, 28};
  if (button(x + tol_w + 6, y, btn, 28, "Similar size", sel)) find_similar(false);
  y += 32;
  textbox(F_HTOL, x, y, tol_w, V.f.htol, "20");
  V.r_similar_hue = {x + tol_w + 6, y, btn, 28};
  if (button(x + tol_w + 6, y, btn, 28, "Similar hue", sel)) find_similar(true);
  y += 32;
  if (button(x, y, w, 28, "Clear search filters")) clear_filters();
  y += 34;
  refilter();
  text(x, y, std::to_string(V.shown_tex.size()) + " of " + std::to_string(L.textures.size()) + " textures", 0x9fb0bb, w);
  y += 20;
  std::string st = similarity_status();
  y = text_wrapped(x, y, w, st, 0xd8e2e8, h, 3);
  y += 8;
  // The selection: size, hue and tags (skinner.js candidateDetails, textureTags).
  TexItem *t = selected_texture();
  text(x, y, t ? t->name : "No texture selected", 0xe8eef2, w);
  y += 20;
  if (t) {
    texture_meta(*t);
    std::string d = t->meta != 1 ? "unreadable" : std::to_string(t->w) + " x " + std::to_string(t->h) + ", hue " + (t->hue < 0 ? std::string("neutral") : std::to_string((int)lround(t->hue)) + " deg");
    text(x, y, d, 0x9fb0bb, w);
  }
  y += 24;
  if (t && V.tags_for != t->path && V.focus != F_TAGS) {  // the box shows the selection's saved tags
    V.tags_edit.clear();
    for (size_t i = 0; i < t->tags.size(); i++) V.tags_edit += (i ? ", " : "") + t->tags[i];
    V.tags_for = t->path;
  }
  text(x, y, "Tags (comma separated)", 0x9fb0bb, w);
  y += 20;
  if (t) {
    textbox(F_TAGS, x, y, w, V.tags_edit, "walls, metal, concrete");
    y += 32;
    V.r_save_tags = {x, y, w, 28};
    if (button(x, y, w, 28, "Save tags")) save_tags_action();
    y += 34;
  }
  draw_status(x, y, w, h);
}
// Info tab: geometry, and the texture inventory (skinner.js loadedTexturesList: each texture once, missing ones marked).
static void draw_info_panel(int x, int y, int w, int h) {
  if (!V.loaded) { text(x, y, "No model open.", 0x9fb0bb, w); draw_status(x, y + 30, w, h); return; }
  const auto &m = V.doc.pose;
  text(x, y, base_of(V.doc.path), 0xe8eef2, w);
  y += 20;
  text(x, y, std::to_string(m.vertices.size() / 3) + " vertices, " + std::to_string(m.indices.size() / 3) + " triangles", 0x9fb0bb, w);
  y += 20;
  text(x, y, std::to_string(V.doc.names.size()) + " slots, " + std::to_string(V.doc.shape.sequences.size()) + " sequences", 0x9fb0bb, w);
  y += 20;
  const size_t shown_seqs = V.doc.shape.sequences.size() > 9 ? 8 : V.doc.shape.sequences.size();  // an armor has dozens
  for (size_t i = 0; i < shown_seqs && !V.doc.interior; i++, y += 18) {  // each with its sound
    const SeqSound *s = seq_sound(seq_name((int)i));
    char d[32];
    snprintf(d, sizeof d, " %.3f s%s", V.doc.shape.sequences[i].duration, V.doc.shape.sequences[i].cyclic ? " loop" : "");
    text(x + 8, y, seq_name((int)i) + d + (s ? " - " + base_of(s->path) + (s->loop ? " (looping)" : "") : ""), 0x9fb0bb, w - 8);
  }
  if (shown_seqs < V.doc.shape.sequences.size() && !V.doc.interior) {
    text(x + 8, y, "+" + std::to_string(V.doc.shape.sequences.size() - shown_seqs) + " more (the playback list has all)", 0x6b7880, w - 8);
    y += 18;
  }
  y += 8;
  text(x, y, "Texture inventory", 0x8fd3ff, w);
  y += 22;
  std::vector<std::pair<std::string, bool>> inv;
  for (size_t i = 0; i < V.doc.names.size(); i++) {
    std::string id = "t1/" + V.doc.names[i];
    bool missing = V.tex[i].missing;
    auto it = std::find_if(inv.begin(), inv.end(), [&](auto &p) { return p.first == id; });
    if (it == inv.end()) inv.push_back({id, missing});
    else it->second = it->second || missing;
  }
  std::sort(inv.begin(), inv.end(), [](auto &a, auto &b) { return natural_less(a.first, b.first); });
  static int scroll = 0;
  int list_h = std::min((int)inv.size(), 12) * 22;
  list(x, y, w, std::max(list_h, 22), (int)inv.size(), scroll, 22, [&](int i, int rx, int ry) {
    row_text(rx, ry, w, inv[i].first + (inv[i].second ? " - MISSING" : ""), inv[i].second ? 0xefb987 : 0xe8eef2, false, 22);
  });
  y += std::max(list_h, 22) + 10;
  draw_status(x, y, w, h);
}

// A map open: what it holds, its views, the speed, and what could not be drawn. Model-only controls are hidden.
static void draw_map_panel(int x, int y, int w, int h) {
  int half = (w - 6) / 2, shown = 0;
  for (auto &o : M.objects) shown += o.part >= 0;
  text(x, y, M.name, 0x8fd3ff, w);
  y += 20;
  text(x, y, std::to_string(shown) + " of " + std::to_string(M.objects.size()) + " objects drawn", 0x9fb0bb, w);
  y += 18;
  text(x, y, std::to_string(M.parts.size()) + " shapes, " + std::to_string(M.triangles) + " triangles", 0x9fb0bb, w);
  y += 18;
  if (M.terrain.ok)
    text(x, y, "Terrain " + std::to_string(M.terrain.index.columns) + " x " + std::to_string(M.terrain.index.rows) + " tiles of " +
         std::to_string(M.terrain.block.size) + " x " + std::to_string(M.terrain.block.size) + " squares", 0x9fb0bb, w);
  else text(x, y, "No terrain", 0x9fb0bb, w);
  y += 24;
  std::string where = "View " + std::to_string(M.view + 1) + " of " + std::to_string(M.views.size()) + (M.view_fallback ? " (above the objects)" : "");
  text(x, y, where, 0xe8eef2, w);
  y += 20;
  if (button(x, y, half, 28, "< View", M.views.size() > 1, "The previous observer view (keys 1-9 pick one).")) map_view(M.view - 1);
  if (button(x + half + 6, y, half, 28, "View >", M.views.size() > 1, "The next observer view (keys 1-9 pick one).")) map_view(M.view + 1);
  y += 34;
  if (!M.zones.empty()) {  // an RPG mission's zones: where players land in each town and dungeon
    const auto &z = M.zones[std::max(M.zone, 0)];
    text(x, y, M.zone < 0 ? std::to_string(M.zones.size()) + " zones" : "Zone " + std::to_string(M.zone + 1) + " of " + std::to_string(M.zones.size()) + ": " + z.kind + " " + z.name,
         0xe8eef2, w);
    y += 20;
    if (button(x, y, half, 28, "< Zone", true, "Fly to the previous RPG zone (where players land there).")) zone_view(M.zone < 0 ? (int)M.zones.size() - 1 : M.zone - 1);
    if (button(x + half + 6, y, half, 28, "Zone >", true, "Fly to the next RPG zone (where players land there).")) zone_view(M.zone + 1);
    y += 34;
  }
  int npcs = 0;  // as the page counts them: NPCs with a model drawn
  for (auto &o : M.objects) npcs += o.npc && o.part >= 0;
  if (button(x, y, w, 28, npcs ? std::string(M.npcs ? "NPCs: on (" : "NPCs: off (") + std::to_string(npcs) + ")" : "NPCs (none)", npcs > 0,
             npcs ? "Show or hide NPCs: RPG town bots, players and AI players." : "No NPCs on this map."))
    M.npcs = !M.npcs;
  y += 34;
  // The Sky, Weather and Terrain lists (viewer.js, Tribes 1's own): each button drops its list down over what follows;
  // a pick is kept for the next maps too. Row 0 is the map's own (weather: row 1 none).
  std::vector<int> worlds;  // the T1 worlds offered: any but the one all this map's stock tiles come from
  if (M.list_open == 3) {
    build_tiles();
    for (int wd = 0; wd < 6; wd++)
      if (!M.tiles.corners[wd].empty() && std::any_of(M.tiles.stock.begin(), M.tiles.stock.end(), [&](auto &s) { return s.second.first != wd; })) worlds.push_back(wd);
  }
  const char *own_weather = M.own_weather.on ? M.own_weather.rain ? "rain" : "snow" : "none";
  auto sky_text = [&](int i) { return i < 0 ? M.name + "'s own" : list_text(ML.skies[i].section, "", ML.skies[i].maps); };
  auto weather_text = [&](int i) {
    return i == -1 ? M.name + "'s own (" + own_weather + ")" : i == -2 ? std::string("None") : list_text(ML.weathers[i].section, ML.weathers[i].name, ML.weathers[i].maps);
  };
  auto world_name = [](int wd) { std::string n = T1_WORLDS[wd]; n[0] = (char)toupper(n[0]); return n; };
  struct Row { std::string label; const char *tip; bool on; };
  const Row rows[3] = {
      {"Sky: " + sky_text(M.sky_pick), "Show another Tribes map's sky over this map.", !ML.skies.empty()},
      {"Weather: " + weather_text(M.weather_pick), "Show another Tribes map's rain or snow, or none.", true},
      {"Terrain: " + (M.terrain_pick < 0 ? M.name + "'s own" : world_name(M.terrain_pick)), "Show another Tribes world's terrain textures on this map.", M.terrain.ok}};
  for (int which = 1; which <= 3; which++) {
    const Row &row = rows[which - 1];
    if (button(x, y, w, 28, row.label, row.on, row.tip, M.list_open == which ? 2 : 1)) M.list_open = M.list_open == which ? 0 : which;
    y += 30;
    if (M.list_open != which) continue;
    int count = which == 1 ? (int)ML.skies.size() + 1 : which == 2 ? (int)ML.weathers.size() + 2 : (int)worlds.size() + 1;
    int current = which == 1 ? M.sky_pick + 1 : which == 2 ? (M.weather_pick == -2 ? 1 : M.weather_pick + (M.weather_pick < 0 ? 1 : 2)) : 0;
    if (which == 3) for (size_t k = 0; k < worlds.size(); k++) if (worlds[k] == M.terrain_pick) current = (int)k + 1;
    auto label = [&](int i) {
      return which == 1 ? sky_text(i - 1) + (i ? "" : " (default)") : which == 2 ? weather_text(i == 0 ? -1 : i == 1 ? -2 : i - 2)
                                                                                 : i ? world_name(worlds[i - 1]) : M.name + "'s own (default)";
    };
    int list_h = h - y - 10;
    rect(x - 1, y - 1, w + 2, list_h + 2, 0x4a7088);
    static int scroll[4];
    int pick = list(x, y, w, list_h, count, scroll[which], ROW, [&](int i, int rx, int ry) {
      if (inside(V.mouse_x, V.mouse_y, rx, ry, w - 10, ROW)) rect(rx, ry, w - 10, ROW, 0x2f4655);
      row_text(rx, ry, w, label(i), 0xe8eef2, i == current);
      V.buttons["row: " + label(i)] = {rx, ry, w - 10, ROW};  // for the self-test's clicks
    });
    if (pick >= 0) {
      M.list_open = 0;
      if (which == 1) { show_sky(pick - 1); CFG.kv["map_sky"] = M.sky_pick < 0 ? "" : ML.skies[M.sky_pick].id; }
      if (which == 2) {
        show_weather(pick == 0 ? -1 : pick == 1 ? -2 : pick - 2);
        CFG.kv["map_weather"] = M.weather_pick == -2 ? "none" : M.weather_pick < 0 ? "" : ML.weathers[M.weather_pick].id;
      }
      if (which == 3) { show_terrain(pick ? worlds[pick - 1] : -1); CFG.kv["map_terrain"] = M.terrain_pick < 0 ? "" : T1_WORLDS[M.terrain_pick]; }
      save_settings();
    } else if (V.click_x >= 0) M.list_open = 0;  // left for the widget under it, if any
    return;
  }
  y += 4;
  bool lit = false;
  for (auto &o : M.objects) lit = lit || o.anim;
  auto keep = [](const char *k, const std::string &v) { CFG.kv[k] = v; save_settings(); };  // as the page's settings
  if (button(x, y, half, 28, M.fog ? "Fog: on" : "Fog: off", M.terrain.ok, "The mission's haze, and the far edge at its visible distance.")) {
    M.fog = !M.fog;
    keep("map_fog", M.fog ? "1" : "0");
  }
  if (button(x + half + 6, y, half, 28, M.animate ? "Lights: on" : "Lights: off", lit, "Building lights that change, as the game runs them; off holds them.")) {
    M.animate = !M.animate;
    keep("map_lights", M.animate ? "1" : "0");
  }
  y += 34;
  if (button(x, y, half, 28, M.invert_x ? "Invert X: on" : "Invert X: off", true, "Invert horizontal: dragging right looks left.")) {
    M.invert_x = !M.invert_x;
    keep("map_invert_x", M.invert_x ? "1" : "0");
  }
  if (button(x + half + 6, y, half, 28, M.invert_y ? "Invert Y: on" : "Invert Y: off", true, "Invert vertical: dragging up looks down.")) {
    M.invert_y = !M.invert_y;
    keep("map_invert_y", M.invert_y ? "1" : "0");
  }
  y += 34;
  text(x, y + 7, "FOV", 0xd8e2e8, 30);  // the page's FOV box (30-110, horizontal degrees), typed or stepped by 5
  field(F_MAPFOV, x + 32, y, half - 102);
  for (int s : {-1, 1}) {
    int bx = x + half - (s < 0 ? 64 : 30);
    if (button(bx, y, 30, 28, s < 0 ? "-" : "+", s < 0 ? M.fov > 30 : M.fov < 110, "Horizontal field of view, 30 to 110 degrees.")) {
      M.fov = std::max(30.0, std::min(110.0, M.fov + 5 * s));
      keep("map_fov", number(M.fov));
    }
    V.buttons[s < 0 ? "FOV -" : "FOV +"] = {bx, y, 30, 28};  // the thumbnail size has a - and + too: for the self-test's clicks
  }
  if (button(x + half + 6, y, half, 28, "Reset view", true, "Back to the first observer view at speed 40.")) {
    M.speed = 40;  // viewer.js reset: speed 40, viewpoint 0
    map_view(0);
  }
  y += 34;
  char sp[64];
  snprintf(sp, sizeof sp, "Speed %.4g (wheel over the view)", M.speed);
  text(x, y, sp, 0x9fb0bb, w);
  y += 22;
  if (button(x, y, w, 28, "Close map", true, "Leave the map; the model open before comes back.")) { close_map(); return; }
  y += 36;
  y = text_wrapped(x, y, w, "Drag in the view to look. W/S/A/D move, Space up, Shift down.", 0x7d8a92, h - 40) + 8;
  if (!M.warnings.empty()) {
    text(x, y, std::to_string(M.warnings.size()) + " warning" + (M.warnings.size() == 1 ? "" : "s"), 0xefb987, w);
    y += 20;
    for (auto &wn : M.warnings) y = text_wrapped(x, y, w, wn, 0xd8e2e8, h - 40);
    y += 8;
  }
  draw_status(x, y, w, h);
}

static void draw_right(int w_total, int h) {  // model: export, history, slots; textures: search, grid, apply
  int x0 = w_total - RP;
  rect(x0, 0, RP, h, 0x10171c);
  int x = x0 + 10, w = RP - 20, half = (w - 6) / 2, third = (w - 12) / 3, quarter = (w - 18) / 4, y = 10;
  if (button(x, y, third, 30, "Open", true, "Open a .dts or .dis model, or a .mis mission as a map.")) open_dialog();
  if (button(x + third + 6, y, third, 30, "GLB", V.loaded && !M.on, "Export the model, with its textures, as glTF binary (.glb).")) export_dialog();
  V.r_obj = {x + 2 * (third + 6), y, third, 30};
  if (button(x + 2 * (third + 6), y, third, 30, "OBJ", V.loaded && !M.on, "Export the model as OBJ + MTL + textures, in a ZIP.")) obj_dialog();
  y += 34;
  if (button(x, y, half, 30, "Undo", !history.empty() && !M.on)) undo(false);
  if (button(x + half + 6, y, half, 30, "Redo", !future.empty() && !M.on)) undo(true);
  y += 36;
  if (M.on) { draw_map_panel(x, y, w, h); return; }
  const char *tabs[4] = {"Textures", "Find", "View", "Info"};
  const char *tips[4] = {"The open model's texture slots, and the library's textures to put in them.",
                         "Find textures by size or hue, and tag them.", "Lighting, camera, walk/fly, background, model rotation and position.",
                         "The open model's geometry and the textures it uses."};
  for (int i = 0; i < 4; i++) {
    V.r_tab[i] = {x + i * (quarter + 6), y, quarter, 28};
    if (V.tab == i) rect(x + i * (quarter + 6) - 2, y - 2, quarter + 4, 32, 0x8fd3ff);
    if (button(x + i * (quarter + 6), y, quarter, 28, tabs[i], true, tips[i])) { V.tab = i; V.preset_open = false; }
  }
  y += 36;
  if (V.tab == 1) { draw_find_panel(x, y, w, h); return; }
  if (V.tab == 2) { draw_view_panel(x, y, w, h); return; }
  if (V.tab == 3) { draw_info_panel(x, y, w, h); return; }
  if (V.loaded && !V.doc.names.empty()) {
    const auto &m = V.doc.pose;
    text(x, y, std::to_string(m.vertices.size() / 3) + "v " + std::to_string(m.indices.size() / 3) + "t " + std::to_string(V.doc.shape.sequences.size()) + " seq", 0x9fb0bb, w);
    y += 22;
    int n = (int)V.doc.names.size(), rows = std::min(n, 5);
    int pick = list(x, y, w, rows * 24, n, V.slot_scroll, 24, [&](int i, int rx, int ry) {
      unsigned color = V.tex[i].missing ? 0xefb987 : V.doc.files[i].empty() ? 0x7d8a92 : V.doc.names[i] != V.doc.base[i] ? 0x9fe0a0 : 0xe8eef2;
      row_text(rx, ry, w, std::to_string(i) + " " + V.doc.names[i] + xf_label(V.doc.xf[i]), color, i == V.slot, 24);
    });
    if (pick >= 0) V.slot = pick;
    y += rows * 24 + 6;
    if (button(x, y, half, 28, "Image...", true, "Put an image file in the chosen slot.")) replace_dialog();
    if (button(x + half + 6, y, half, 28, "Reset slot", V.doc.names[V.slot] != V.doc.base[V.slot] || !V.doc.xf[V.slot].identity(),
               "Give the chosen slot its original texture back.")) reset_slot_action(V.slot);
    y += 34;
  }
  textbox(F_TEX, x, y, w, V.f.query, "Find textures (name, tag)", &V.r_tsearch);
  y += 32;
  refilter();
  text(x, y, std::to_string(V.shown_tex.size()) + " of " + std::to_string(L.textures.size()), 0x9fb0bb, w - 80);
  if (button(x + w - 70, y - 4, 32, 24, "-", V.thumb > 80)) V.thumb -= 10;
  if (button(x + w - 34, y - 4, 32, 24, "+", V.thumb < 220)) V.thumb += 10;
  y += 24;
  // Thumbnail grid: cells of V.thumb pixels (the web app's thumbnail size), drawn at the image's aspect.
  int grid_h = h - y - 166, cell = std::min(V.thumb, w - 10), cols = std::max((w - 10) / cell, 1);
  int rows_total = ((int)V.shown_tex.size() + cols - 1) / cols, rows = std::max(grid_h / cell, 1);
  rect(x, y, w, grid_h, 0x0c1216);
  if (V.wheel && inside(V.mouse_x, V.mouse_y, x, y, w, grid_h)) { V.tex_scroll -= (int)lround(V.wheel); V.wheel = 0; }
  if (rows_total > rows && take_click(x + w - 10, y, 10, grid_h)) V.tex_scroll = (V.mouse_y - y) * rows_total / grid_h - rows / 2;
  V.tex_scroll = std::min(std::max(V.tex_scroll, 0), std::max(rows_total - rows, 0));
  V.hover_tex.clear();
  V.r_thumb0 = {x + 2, y + 2, cell - 4, cell - 4};
  for (int r = 0; r < rows + 1; r++)
    for (int c = 0; c < cols; c++) {
      int i = (V.tex_scroll + r) * cols + c, cx = x + c * cell, cy = y + r * cell;
      if (i >= (int)V.shown_tex.size() || cy >= y + grid_h) continue;
      const TexItem &t = L.textures[V.shown_tex[i]];
      int ch = std::min(cell, y + grid_h - cy);
      if (t.path == V.tex_sel) rect(cx, cy, cell, ch, 0x4a90b8);
      if (inside(V.mouse_x, V.mouse_y, cx, cy, cell, ch)) V.hover_tex = t.name;
      if (take_click(cx, cy, cell, ch)) V.tex_sel = t.path;
      Thumb &th = V.thumbs[t.path];
      if (!th.state) { th.state = 1; V.thumb_queue.push_back(t.path); }
      if (th.state == 2 && ch == cell) {
        // The selected texture shows its copy transform (skinner.js candidatePreview): corners mapped back to the source.
        TexXform xf = t.path == V.tex_sel ? draft_of(t.path) : TexXform();
        int iw = xf.rotation % 180 ? th.h : th.w, ih = xf.rotation % 180 ? th.w : th.h;
        float s = (float)(cell - 8) / std::max(iw, ih);
        float tw = iw * s, tt = ih * s, tx = cx + (cell - tw) / 2, ty = cy + (cell - tt) / 2;
        auto corner = [&](float u, float v, float px, float py) {
          if (xf.flip_x) u = 1 - u;
          if (xf.flip_y) v = 1 - v;
          float su = u, sv = v;  // inverse of a clockwise turn, as transform_rgba samples
          if (xf.rotation == 90) { su = v; sv = 1 - u; }
          else if (xf.rotation == 180) { su = 1 - u; sv = 1 - v; }
          else if (xf.rotation == 270) { su = 1 - v; sv = u; }
          glTexCoord2f(su, sv); glVertex2f(px, py);
        };
        glEnable(GL_TEXTURE_2D);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glBindTexture(GL_TEXTURE_2D, th.id);
        glColor4f(1, 1, 1, 1);
        glBegin(GL_QUADS);
        corner(0, 0, tx, ty); corner(1, 0, tx + tw, ty); corner(1, 1, tx + tw, ty + tt); corner(0, 1, tx, ty + tt);
        glEnd();
        glDisable(GL_BLEND);
        glDisable(GL_TEXTURE_2D);
      } else if (th.state == 3 && ch == cell) text(cx + 4, cy + cell / 2 - 8, "?", 0xefb987);
    }
  if (rows_total > rows) {
    int th = std::max(grid_h * rows / rows_total, 20), ty = y + (grid_h - th) * V.tex_scroll / std::max(rows_total - rows, 1);
    rect(x + w - 10, y, 10, grid_h, 0x1a252c);
    rect(x + w - 8, ty, 6, th, 0x3d5a6c);
  }
  y += grid_h + 6;
  TexXform draft = draft_of(V.tex_sel);
  std::string shown = !V.hover_tex.empty() ? V.hover_tex : V.tex_sel.empty() ? "" : base_of(V.tex_sel), details;
  if (!V.tex_sel.empty() && V.thumbs.count(V.tex_sel) && V.thumbs[V.tex_sel].state == 2 && V.hover_tex.empty()) {
    const Thumb &th = V.thumbs[V.tex_sel];  // skinner.js candidateDetails: size after the turn, then the transform
    bool swapped = draft.rotation % 180;
    details = std::to_string(swapped ? th.h : th.w) + "x" + std::to_string(swapped ? th.w : th.h) + xf_label(draft);
  }
  text(x, y, shown, 0xd8e2e8, w);
  text(x, y + 18, details, 0x9fb0bb, w);  // size after the turn, and the turn and flips
  y += 18;
  y += 22;
  // Texture copy: turn left/right, flip horizontally/vertically, clear (skinner.js rotateTextureLeft ... resetTextureCopy).
  bool sel = !V.tex_sel.empty();
  int b5 = (w - 16) / 5;
  const char *ops[5] = {"Left", "Right", "Flip H", "Flip V", "Clear"};
  const char *op_tips[5] = {"Turn the selected texture 90 degrees left", "Turn the selected texture 90 degrees right",
                            "Flip the selected texture horizontally", "Flip the selected texture vertically", "Undo the turns and flips"};
  const int codes[5] = {-90, 90, 1, 2, 0};
  for (int i = 0; i < 5; i++)
    if (button(x + i * (b5 + 4), y, b5, 28, ops[i], sel && (codes[i] || !draft.identity()), op_tips[i])) transform_draft(codes[i]);
  y += 32;
  int apply_w = w - 106;
  V.r_apply = {x, y, apply_w, 30};
  if (button(x, y, apply_w, 30, "Apply to slot " + std::to_string(V.slot), V.loaded && sel, "Put the selected texture, turned and flipped as shown, in the chosen slot."))
    apply_texture(V.slot, V.tex_sel, draft);
  if (button(x + apply_w + 6, y, 100, 30, "Save copy", sel && !draft.identity(), "Save the turned or flipped texture as a PNG.")) save_copy_dialog();
  y += 36;
  draw_status(x, y, w, h);
}

// static/notes.js: a Notes button at the view's lower right, above the hint line, and the note box over the view.
static void draw_notes(int h) {
  V.r_notes = V.r_note_panel = Rect();
  note_sync();
  if ((V.full || V.walking) && V.focus == F_NOTE) V.focus = 0;  // a hidden box takes no keys
  if (V.note_was_focused && V.focus != F_NOTE) note_save();  // the textarea's blur
  V.note_was_focused = V.focus == F_NOTE;
  if (V.full || V.walking) return;
  int bw = 90, bx = V.view.x + V.view.w - 12 - bw, by = h - 20 - 8 - 28;
  bool any = V.note_saved.find_first_not_of(" \t\r\n\f\v") != std::string::npos;
  V.r_notes = {bx, by, bw, 28};
  if (button(bx, by, bw, 28, any ? "Notes \xe2\x80\xa2" : "Notes", true, "Notes on this model or map, saved to notes.json for agents to read later.")) {
    V.notes_open = !V.notes_open;
    if (V.notes_open) { V.focus = F_NOTE; V.note_was_focused = true; }
  }
  if (!V.notes_open) return;
  int pw = std::min(360, V.view.w - 24), bh = 160, ph = 10 + 20 + bh + 6 + LINE + 10, px = V.view.x + V.view.w - 12 - pw, py = by - 8 - ph;
  V.r_note_panel = {px, py, pw, ph};
  take_click(px, py, pw, ph);  // clicks on the panel go no further
  rect(px, py, pw, ph, 0x555566);
  rect(px + 1, py + 1, pw - 2, ph - 2, 0x1b1d26);
  text(px + 10, py + 10, "Note: " + (V.note_subject.empty() ? std::string("this page") : V.note_subject), 0xdddde8, pw - 20);
  int tx = px + 10, ty = py + 30, tw = pw - 20;
  V.boxes[F_NOTE] = {tx, ty, tw, bh};
  bool focused = V.focus == F_NOTE;
  rect(tx, ty, tw, bh, focused ? 0x4a7088 : 0x444455);
  rect(tx + 1, ty + 1, tw - 2, bh - 2, 0x10121a);
  std::vector<std::string> lines;  // each typed line wrapped to the box; the caret's end stays in sight
  std::string all = V.note + (focused ? "_" : "");
  for (size_t a = 0;;) {
    size_t b = all.find('\n', a);
    std::string par = all.substr(a, b == std::string::npos ? std::string::npos : b - a);
    std::vector<std::string> w = wrap(par, (tw - 12) / GLYPH);
    if (w.empty()) lines.push_back("");
    lines.insert(lines.end(), w.begin(), w.end());
    if (b == std::string::npos) break;
    a = b + 1;
  }
  size_t fit = (bh - 8) / LINE, first = lines.size() > fit ? lines.size() - fit : 0;
  if (V.note.empty() && !focused) text_wrapped(tx + 6, ty + 6, tw - 12, "A texture issue, a wrong piece, anything worth checking later...", 0x5d6b74, ty + bh);
  else for (size_t i = first; i < lines.size(); i++) text(tx + 6, ty + 6 + (int)(i - first) * LINE, lines[i], 0xeeeef8, tw - 12);
  text(tx, ty + bh + 6, V.note_status, 0x9fa0aa, tw);
}
// The playback strip over the bottom of the 3D view, above the hint: the sequence (a list that opens upward), play or
// pause, restart, speed, the timeline, sound on or off and its volume. Shown for a shape with sequences.
static const double ANIM_SPEEDS[4] = {.25, .5, 1, 2};
static void anim_scrub_to(int mx) {
  if (V.anim.seq < 0) return;
  const Rect &r = V.r_scrub;
  V.anim.t = std::max(0.0, std::min(1.0, (mx - r.x - 6) / std::max(1.0, r.w - 12.0))) * V.anim.m.clips[0].duration;
  anim_pose();
}
static void volume_to(int mx) {
  std::lock_guard<std::mutex> g(AU.lock);
  AU.gain = (float)std::max(0.0, std::min(1.0, (mx - V.r_vol.x - 6) / std::max(1.0, V.r_vol.w - 12.0)));
}
static void draw_anim_bar(int h) {
  if (!V.loaded || M.on || V.walking || V.doc.interior || V.doc.shape.sequences.empty()) { V.anim.list_open = false; return; }
  // two rows left of the Notes button: the controls, then the timeline under them
  const int bh = 60, x0 = V.view.x + 6, y = h - 20 - bh - 6, bw = std::min(V.view.w - 12 - 90 - 12, 760);
  if (bw < 490) return;
  V.r_anim = {x0, y, bw, bh};
  rect(x0, y, bw, bh, 0x0c1216);
  int x = x0 + 2, by = y + 2, b = 28;
  const int n = (int)V.doc.shape.sequences.size(), rows = std::min(n + 1, 9);
  Rect drop = {x, y - rows * ROW - 2, 170, rows * ROW};
  std::string label = V.anim.seq < 0 ? "Still pose" : seq_name(V.anim.seq);
  if (button(x, by, 170, b, label, true, "Animation sequence. A weapon's activation and fire carry on as in the game (reload, then spin); other picks play alone",
             V.anim.list_open ? 2 : 1)) V.anim.list_open = !V.anim.list_open;
  bool open = V.anim.list_open;  // drawn (and its rect kept for the mousedown test) the frame it opens
  if (open) V.r_anim_drop = drop;
  x += 174;
  bool has = V.anim.seq >= 0;
  if (button(x, by, 56, b, V.anim.playing ? "Pause" : "Play", has)) anim_toggle();
  x += 60;
  if (button(x, by, 72, b, "Restart", has)) { V.anim.t = 0; V.anim.playing = true; anim_pose(); anim_sound_start(); }
  x += 76;
  char sp[16];
  snprintf(sp, sizeof sp, "%gx", V.anim.speed);
  if (button(x, by, 52, b, sp, true, "Playback speed")) {
    int i = 0;
    while (i < 3 && ANIM_SPEEDS[i] != V.anim.speed) i++;
    V.anim.speed = ANIM_SPEEDS[(i + 1) % 4];
  }
  // Sound: on or off, and the volume; the right end of the first row
  int vx = x0 + bw - 2 - 64, sx = vx - 4 - 60;
  bool muted;
  float gain;
  { std::lock_guard<std::mutex> g(AU.lock); muted = AU.muted; gain = AU.gain; }
  const SeqSound *snd = has ? seq_sound(seq_name(V.anim.seq)) : nullptr;
  static std::string tip_text;  // V.tip keeps the pointer past this frame
  tip_text = snd ? "This sequence plays " + snd->block + " (" + base_of(snd->path) + (snd->loop ? ", looping)" : ")") : "No sound for this sequence in the game's scripts";
  if (button(sx, by, 60, b, muted ? "Muted" : "Sound", true, tip_text.c_str())) { std::lock_guard<std::mutex> g(AU.lock); AU.muted = !AU.muted; }
  V.r_vol = {vx, by, 64, b};
  rect(vx, by + b / 2 - 2, 64, 4, 0x2a3a44);
  rect(vx + (int)lround(gain * 52), by + 4, 12, b - 8, V.anim.vol_drag ? 0x6fa8c8 : 0x4a90b8);
  if (inside(V.mouse_x, V.mouse_y, vx, by, 64, b)) V.tip = "Volume";
  // the timeline and its time, the second row
  int ty = by + b + 2, tw = 136, rx = x0 + 2, rw = bw - 4 - tw;
  if (has) {
    const dts::Clip &c = V.anim.m.clips[0];
    V.r_scrub = {rx, ty, rw, b};
    rect(rx + 6, ty + b / 2 - 2, rw - 12, 4, 0x2a3a44);
    double f = c.duration > 0 ? V.anim.t / c.duration : 0;
    rect(rx + (int)lround(f * (rw - 12)), ty + 4, 12, b - 8, V.anim.scrub ? 0x6fa8c8 : 0x4a90b8);
    char tt[48];
    snprintf(tt, sizeof tt, "%.3f / %.3f s", V.anim.t, c.duration);
    text(rx + rw + 4, ty + (b - GLYPH) / 2, tt, 0x9fb0bb, tw);
  } else text(rx + 6, ty + (b - GLYPH) / 2, std::to_string(n) + " sequences: pick one to play it", 0x9fb0bb, bw - 12);
  if (!open) return;
  rect(drop.x - 1, drop.y - 1, drop.w + 2, drop.h + 2, 0x4a7088);
  int pick = list(drop.x, drop.y, drop.w, drop.h, n + 1, V.anim.list_scroll, ROW, [&](int i, int rx2, int ry) {
    if (inside(V.mouse_x, V.mouse_y, rx2, ry, drop.w, ROW)) rect(rx2, ry, drop.w, ROW, 0x2f4655);
    std::string s = i ? seq_name(i - 1) : "Still pose";
    if (i && V.doc.shape.sequences[i - 1].cyclic) s += " (loop)";
    row_text(rx2, ry, drop.w, s, 0xe8eef2, i - 1 == V.anim.seq);
  });
  if (pick >= 0) { V.anim.list_open = false; anim_select(pick - 1); }
}

static void draw_ui(int w, int h) {
  V.buttons.clear();  // only the buttons this frame draws
  glViewport(0, 0, w, h);
  glMatrixMode(GL_PROJECTION);
  glLoadIdentity();
  glOrtho(0, w, h, 0, -1, 1);
  glMatrixMode(GL_MODELVIEW);
  glLoadIdentity();
  V.boxes.clear();  // a hidden tab's boxes take no focus
  V.r_fov = Rect();  // nor does its slider
  V.r_drop = Rect();
  V.r_anim = V.r_anim_drop = V.r_scrub = V.r_vol = Rect();
  V.tip = nullptr;
  if (!V.full) { draw_left(h); draw_right(w, h); }
  draw_notes(h);
  draw_anim_bar(h);
  // skinner.js navigationHint, over the 3D view
  char speed[32];
  snprintf(speed, sizeof speed, "%.2f", V.o.speed);
  std::string hint = V.walking ? std::string(V.o.fly ? "Fly" : "Walk") + " - WASD: move - E/Q: up/down - Shift/Alt: speed - Wheel: speed (" + speed + ") - Esc: exit"
                     : M.on    ? "Drag: look - WASD: move - Space/Shift: up/down - Wheel: speed - 1-9: views"
                               : "Drag: orbit - Wheel: zoom - Right-drag: pan - Shift + `: walk/fly";
  if (V.full) hint += " - F11/Esc: leave fullscreen";
  if (V.loaded || V.full || M.on) {
    int hw = std::min((int)hint.size() * 8 + 12, V.view.w);
    rect(V.view.x, h - 20, hw, 20, 0x0c1216);
    text(V.view.x + 6, h - 14, hint, 0xb8c6cf, hw - 6, false, 8);
  }
  if (V.tip != V.tip_last) { V.tip_last = V.tip; V.tip_since = plat_time(); }
  if (V.tip && !V.walking && plat_time() - V.tip_since >= .5) {  // below and beside the pointer, kept inside the window
    std::vector<std::string> lines = wrap(V.tip, 36);
    int tw = 0;
    for (auto &l : lines) tw = std::max(tw, (int)cells_of(codepoints(l)) * GLYPH);
    int bw = tw + 12, bh = (int)lines.size() * LINE + 8;
    int tx = std::min(V.mouse_x + 12, w - bw - 2), ty = V.mouse_y + 20 + bh > h ? V.mouse_y - bh - 4 : V.mouse_y + 20;
    rect(tx, ty, bw, bh, 0x4a7088);
    rect(tx + 1, ty + 1, bw - 2, bh - 2, 0x0c1216);
    for (size_t i = 0; i < lines.size(); i++) text(tx + 6, ty + 6 + (int)i * LINE, lines[i], 0xe8eef2);
  }
  V.click_x = V.click_y = -1;
  V.wheel = 0;
}

static void save_view_png(const std::string &path, int w, int h, bool whole = false) {  // 3D view, or the whole window
  int x = whole ? 0 : V.view.x, vw = whole ? w : V.view.w;
  std::vector<unsigned char> px(vw * h * 4), flip(vw * h * 4);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(x, 0, vw, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
  for (int row = 0; row < h; row++) memcpy(&flip[row * vw * 4], &px[(h - 1 - row) * vw * 4], vw * 4);
  for (int i = 0; i < vw * h; i++) flip[i * 4 + 3] = 255;
  stbi_write_png(path.c_str(), vw, h, 4, flip.data(), vw * 4);
}

// Progress screen: a step still running after busy_after seconds (a big library scan, the first size/hue search on
// a cold disk) draws its progress every 50 ms and keeps the window responding. Input meanwhile is dropped, except a
// close, which is replayed when the step ends. Self-tests don't pump (their posted input must survive); they save
// the first progress screen as busy.png.
static bool window_open, quit_pending, redraw_pending;
static double busy_since, busy_drawn, busy_after = .25;
static std::string busy_png;
static void busy_start() { busy_since = plat_time(); busy_drawn = 0; }
static void busy(const std::string &what, size_t done, size_t total) {
  double now = plat_time();
  if (!window_open || now - busy_since < busy_after || now - busy_drawn < .05) return;
  busy_drawn = now;
  PlatEvent e;
  if (!selftest_mode) while (plat_poll(&e, 0)) if (e.type == EV_QUIT) quit_pending = true;
  int w, h;
  plat_size(&w, &h);
  glViewport(0, 0, w, h);
  glMatrixMode(GL_PROJECTION);
  glLoadIdentity();
  glOrtho(0, w, h, 0, -1, 1);
  glMatrixMode(GL_MODELVIEW);
  glLoadIdentity();
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_LIGHTING);
  glClearColor(0x18 / 255.f, 0x22 / 255.f, 0x29 / 255.f, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  int bw = std::max(std::min(w - 80, 560), 100), x = (w - bw) / 2, y = h / 2;
  text(x, y - 34, what, 0xe8eef2, bw, true);
  if (total) {
    rect(x, y, bw, 18, 0x2a3a44);
    rect(x, y, (int)(bw * (double)std::min(done, total) / total), 18, 0x4a90b8);
    text(x, y + 30, std::to_string(done) + " / " + std::to_string(total), 0xb8c6cf, bw);
  } else {
    text(x, y, std::to_string(done) + " files found", 0xb8c6cf, bw);
  }
  if (!busy_png.empty()) { save_view_png(busy_png, w, h, true); busy_png.clear(); }
  plat_swap();
  redraw_pending = true;
}
static void busy_end() {
  if (quit_pending) { quit_pending = false; plat_post_close(); }
}

static void apply_view_settings() {
  commit_field(F_FOV, setting("fov", "45"));  // validated like typed values; history is cleared below
  commit_field(F_BG, setting("background", "#182229"));
  history.clear();
  V.status = "Choose library: pick your Tribes folder. Or open a .dts.";
  V.thumb = std::min(std::max(atoi(setting("thumbnail", "120").c_str()), 80), 220) / 10 * 10;
}

static int run(int argc, char **argv) {
  std::string model, texdir, export_out, selftest, library, list_dir, settings_file, map_dump, lists_dir, tiles_out, extract_from, extract_to;
  bool settings_given = false, list_meta = false;
  std::string obj_out;
  int view_w = 704, view_h = 700;
  std::vector<std::pair<int, std::string>> slots;
  std::map<int, TexXform> xforms;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    const char *eq = a == "--slot" && i + 1 < argc ? strchr(argv[i + 1], '=') : nullptr;
    if (a == "--export-glb" && i + 1 < argc) export_out = argv[++i];
    else if (a == "--selftest" && i + 1 < argc) selftest = argv[++i];
    else if (a == "--textures" && i + 1 < argc) texdir = argv[++i];
    else if (a == "--library" && i + 1 < argc) library = argv[++i];
    else if (a == "--video" && i + 1 < argc) setenv("SKINNER_VIDEO", argv[++i], 1);  // Linux: x11 or fb (plat_linux.c)
    else if (a == "--list" && i + 1 < argc) list_dir = argv[++i];
    else if (a == "--map-dump" && i + 1 < argc) map_dump = argv[++i];
    else if (a == "--lists" && i + 1 < argc) lists_dir = argv[++i];  // --map-dump: that library's Sky and Weather lists
    else if (a == "--tiles" && i + 1 < argc) tiles_out = argv[++i];  // --map-dump: every T1 set's tiles into that folder
    else if (a == "--meta") list_meta = true;  // --list: each texture's size and hue too
    else if (a == "--extract" && i + 2 < argc) { extract_from = argv[++i]; extract_to = argv[++i]; }
    else if (a == "--export-obj" && i + 1 < argc) obj_out = argv[++i];
    else if (a == "--settings" && i + 1 < argc) { settings_file = argv[++i]; settings_given = true; }
    else if (a == "--view" && i + 1 < argc && sscanf(argv[++i], "%dx%d", &view_w, &view_h) == 2) {}  // 3D viewport size
    else if (eq) { slots.push_back({atoi(argv[i + 1]), eq + 1}); i++; }
    else if (a == "--xform" && i + 1 < argc && strchr(argv[i + 1], '=')) {  // N=<0|90|180|270>[x][y]: slot N's texture copy transform
      const char *v = strchr(argv[++i], '=') + 1;
      char *end;
      TexXform t;
      t.rotation = (int)strtol(v, &end, 10);
      for (; *end == 'x' || *end == 'y'; end++) (*end == 'x' ? t.flip_x : t.flip_y) = true;
      if (*end || t.rotation % 90 || t.rotation < 0 || t.rotation > 270) { fprintf(stderr, "bad --xform %s\n", argv[i]); return 2; }
      xforms[atoi(argv[i])] = t;
    }
    else if (!a.empty() && a[0] != '-') model = a;
    else {
      fprintf(stderr, "usage: skinner [model.dts | mission.mis] [--library DIR] [--textures DIR] [--slot N=image]... [--view WxH] [--settings FILE]\n"
                      "       [--export-glb OUT.glb | --export-obj OUT.zip] [--xform N=90xy]... | --selftest OUTDIR | --list DIR [--meta]]\n"
                      "       skinner --map-dump mission.mis [--library BASE] [--lists LIBRARY] [--tiles OUTDIR]\n"
                      "       skinner --extract VOLUME-OR-ZIP OUTDIR\n");
      return 2;
    }
  }
  if (!extract_from.empty()) {  // headless: every member as read, for comparing with the Python importer's open_volume
    const Zip &z = zip_index(extract_from);
    if (!z.ok) { fprintf(stderr, "not a volume or zip: %s\n", extract_from.c_str()); return 1; }
    mkdir(extract_to.c_str(), 0755);
    int done = 0, failed = 0;
    for (size_t i = 0; i < z.entries.size(); i++) {
      std::vector<uint8_t> b;
      std::string name = z.entries[i].name;
      for (char &c : name) if (c == '/' || c == '\\') c = '_';
      if (read_zip_at(extract_from, (int)i, b) && write_file(extract_to + "/" + name, b)) done++;
      else { failed++; printf("FAILED %s\n", z.entries[i].name.c_str()); }
    }
    printf("%d members written, %d failed\n", done, failed);
    return failed != 0;
  }
  if (!map_dump.empty()) {  // headless: what a mission places, for comparing with the Python importer
    try {
      load_mission(M, map_dump, library);
    } catch (const std::exception &e) {
      printf("E\t%s\n", e.what());
      return 1;
    }
    for (auto &v : M.volumes) printf("U\t%s\n", v.c_str());
    auto mat = [](const double *m) { std::string s; char b[32]; for (int k = 0; k < 16; k++) { snprintf(b, sizeof b, "\t%.6f", m[k]); s += b; } return s; };
    for (auto &o : M.objects)
      printf("O\t%d\t%s\t%s\t%c\t%d%s\n", o.entity, o.cls.c_str(), lower(o.shape).c_str(), o.interior ? 'i' : 's', o.part >= 0, mat(o.m).c_str());
    for (auto &v : M.views) printf("V%s\n", mat(v.data()).c_str());
    for (auto &w : M.warnings) printf("W\t%s\n", w.c_str());
    if (M.terrain.ok) {  // the block's arrays as CRCs (heights float32, pairs and light as u16), for the comparison
      const MapTerrain &t = M.terrain;
      auto crc = [](const void *p, size_t n) { const uint8_t *b = (const uint8_t *)p; return crc32_of(std::vector<uint8_t>(b, b + n)); };
      printf("R\t%d\t%d\t%d\t%d\t%d\t%d\t%.6f\t%.6f\t%.6f\t%08x\t%08x\t%08x\t%s\n", t.block.size, t.index.unit, t.index.rows, t.index.columns,
             t.block.light_width, (int)t.block.wide, t.pos[0], t.pos[1], t.pos[2], crc(t.block.heights.data(), t.block.heights.size() * 4),
             crc(t.block.pairs.data(), t.block.pairs.size() * 2), crc(t.block.light.data(), t.block.light.size() * 2), t.index.material_list.c_str());
      std::set<int> slots;
      for (size_t i = 1; i < t.block.pairs.size(); i += 2) if (t.block.pairs[i] != 0xffff) slots.insert(t.block.pairs[i]);
      for (int slot : slots)
        printf("S\t%d\t%s\t%d\n", slot, slot < (int)t.names.size() ? t.names[slot].c_str() : "", (int)M.terrain_px.count(slot));
    }
    const MapSun &sun = M.sun;
    printf("G\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\n", sun.azimuth, sun.incidence, sun.intensity[0], sun.intensity[1], sun.intensity[2],
           sun.ambient[0], sun.ambient[1], sun.ambient[2]);
    for (auto &o : M.objects)  // building lightmaps: the importer's atlas (before animated lights) and coordinates as CRCs
      if (o.interior && o.part >= 0) {
        if (!o.lm.w) printf("L\t%d\t-\n", o.entity);
        else printf("L\t%d\t%s\t%c\t%d\t%d\t%08x\t%08x\n", o.entity, o.light_from.c_str(), o.light_mode, o.lm.w, o.lm.h, o.lm.crc_rgb, o.lm.crc_uv);
      }
    // Step 4: haze, sky (image pixels as CRCs: RGB for panels, RGBA for planets), stars, planets, point lights,
    // spinning items, power clips (frames, times and uvs as float32, indices as u32)
    auto pixels = [](const MapImage &im, bool alpha) {
      std::vector<uint8_t> v;
      for (size_t i = 0; i < im.px.size(); i += 4) v.insert(v.end(), im.px.begin() + i, im.px.begin() + i + (alpha ? 4 : 3));
      return crc32_of(v);
    };
    auto f32crc = [](const auto &values) {
      std::vector<uint8_t> v(values.size() * 4);
      for (size_t i = 0; i < values.size(); i++) { float f = (float)values[i]; memcpy(&v[i * 4], &f, 4); }
      return crc32_of(v);
    };
    for (auto &o : M.objects)  // a building's animated lights, the importer's .anim bytes as a CRC
      if (o.lm.w) {
        if (o.lm.anim.empty()) printf("M\t%d\t-\n", o.entity);
        else printf("M\t%d\t%08x\n", o.entity, crc32_of(o.lm.anim));
      }
    printf("H\t%d\t%d\t%d\n", M.haze[0], M.haze[1], M.haze[2]);
    const MapSky &sk = M.sky;
    if (!sk.textured) printf("K\t0\t%d\t%d\t%d\n", sk.color[0], sk.color[1], sk.color[2]);
    else {
      printf("K\t1\t%.6f\t%.6f\t%d\t%d\t%d\t%d\t%d\t%d\n", sk.size, sk.feature, sk.top[0], sk.top[1], sk.top[2], sk.bottom[0], sk.bottom[1], sk.bottom[2]);
      for (int k = 0; k < 16; k++) {
        const MapImage *im = sk.slot[k] >= 0 && sk.images[sk.slot[k]].w ? &sk.images[sk.slot[k]] : nullptr;
        if (!im) printf("P\t%d\t-\n", k);
        else printf("P\t%d\t%d\t%d\t%08x\n", k, im->w, im->h, pixels(*im, false));
      }
    }
    if (M.stars) {
      printf("*");
      for (auto &c : M.star_colors) for (double v : c) printf("\t%.6f", v);
      printf("\n");
    }
    for (auto &p : M.planets)
      printf("N\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%d\t%d\t%d\t%08x\n", p.azimuth, p.incidence, p.size, p.distance, p.intensity[0], p.intensity[1],
             p.intensity[2], p.flare, p.image.w, p.image.h, pixels(p.image, true));
    for (auto &im : M.flare) printf("F\t%d\t%d\t%08x\n", im.w, im.h, pixels(im, true));
    if (M.weather.on)
      printf("Z\t%d\t%.6f\t%.6f\t%.6f\t%.6f\t%zu\n", M.weather.rain, M.weather.intensity, M.weather.wind[0], M.weather.wind[1], M.weather.wind[2], M.weather.drops.size() / 3);
    for (auto &o : M.objects) {  // each shelter as the importer's pack_shelter bytes
      if (!o.shelter) continue;
      const Shell &s = *o.shelter;
      std::vector<uint8_t> b;
      auto put = [&](const void *p, size_t n) { b.insert(b.end(), (const uint8_t *)p, (const uint8_t *)p + n); };
      put(s.box, 24);
      int32_t counts[2] = {(int32_t)s.planes.size(), (int32_t)s.nodes.size()};
      put(counts, 8);
      for (auto &pl : s.planes) put(pl.data(), 16);
      for (auto &nd : s.nodes) { put(&nd.plane, 2); put(&nd.front, 2); put(&nd.back, 2); }
      for (int n = 0; n < s.solid + (int)s.outside.size(); n++) b.push_back(n >= 43 && n < 43 + s.solid ? 0 : s.outside[n < 43 ? n : n - s.solid]);
      printf("B\t%d\t%08x\n", o.entity, crc32_of(b));
    }
    for (auto &z : M.zones) printf("Y\t%s\t%s\t%.6f\t%.6f\t%.6f\n", z.kind.c_str(), z.name.c_str(), z.pos[0], z.pos[1], z.pos[2]);
    for (auto &o : M.objects) if (o.npc) printf("X\t%d\t%s\n", o.entity, o.name.c_str());
    for (auto &l : M.lights)
      printf("Q\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%d\t%.6f\n", l.pos[0], l.pos[1], l.pos[2], l.range, l.color[0], l.color[1], l.color[2], l.fixed, l.pulse);
    for (auto &o : M.objects)
      if (o.spin || o.clip >= 0) printf("A\t%d\t%d\t%d\n", o.entity, o.spin, o.clip);
    for (auto &c : M.clips) {
      std::vector<double> frames;
      for (auto &f : c.c.frames) frames.insert(frames.end(), f.begin(), f.end());
      std::vector<uint8_t> idx(c.idx.size() * 4);
      if (!idx.empty()) memcpy(idx.data(), c.idx.data(), idx.size());
      std::string groups, ifl;
      for (auto &g : c.groups) groups += std::to_string(g.start) + ":" + std::to_string(g.count) + ":" + std::to_string(g.material) + ",";
      for (auto &track : c.c.ifl) {
        for (auto &k : track) { char b[64]; snprintf(b, sizeof b, "%.5f/%d/%d ", k[0], (int)k[1], (int)k[2]); ifl += b; }
        ifl += "|";
      }
      printf("C\t%s\t%zu\t%.6f\t%d\t%08x\t%08x\t%08x\t%08x\t%s\t%s\n", M.parts[c.part].shape.c_str(), c.c.frames.size(), c.c.duration, c.c.loop,
             f32crc(frames), f32crc(c.c.times), f32crc(c.uv), crc32_of(idx), groups.c_str(), ifl.c_str());
    }
    printf("T\t%zu objects\t%zu parts\t%zu triangles\n", M.objects.size(), M.parts.size(), M.triangles);
    if (!lists_dir.empty()) {  // the Sky and Weather lists of that library, and this map's slots as stock tiles
      scan_library(lists_dir);
      scan_lists();
      for (auto &e : ML.skies) {
        std::string maps;
        for (auto &m : e.maps) maps += (maps.empty() ? "" : ",") + m;
        printf("D\t%s\t%s\t%g\t%s\n", e.id.c_str(), list_text(e.section, "", e.maps).c_str(), e.visible, maps.c_str());
      }
      for (auto &e : ML.weathers) {
        std::string maps;
        for (auto &m : e.maps) maps += (maps.empty() ? "" : ",") + m;
        printf("I\t%s\t%s\t%s\n", e.id.c_str(), list_text(e.section, e.name, e.maps).c_str(), maps.c_str());
      }
      fprintf(stderr, "lists scanned in %.2f s\n", ML.took);    }
    if (M.terrain.ok) {
      double t0 = plat_time();
      build_tiles();
      for (auto &[slot, at] : M.tiles.stock) printf("J\t%d\t%s\t%d\n", slot, T1_WORLDS[at.first], at.second);
      fprintf(stderr, "tiles read in %.2f s\n", plat_time() - t0);
    }
    if (!tiles_out.empty() && M.terrain.ok) {  // every T1 set's every tile: tiles.tsv, and each blend as a PNG
      double t0 = plat_time();
      std::string tsv;
      for (int source = 0; source < 6; source++) {
        if (M.tiles.corners[source].empty()) continue;
        TileSet set = tile_set(source);
        for (int target = 0; target < 6; target++)
          for (int i = 0; target != source && i < (int)M.tiles.corners[target].size(); i++) {
            int w = 0, h = 0;
            char kind;
            std::vector<unsigned char> px = set_tile(set, target, i, w, h, kind);
            auto [j, k] = set.rows[target][i];
            char line[160];
            snprintf(line, sizeof line, "%s\t%s\t%d\t%c\t%d\t%d\t%08x\n", T1_WORLDS[source], T1_WORLDS[target], i, kind, j, k, px.empty() ? 0u : crc32_of(std::vector<uint8_t>(px.begin(), px.end())));
            tsv += line;
            if (kind == 'b') stbi_write_png((tiles_out + "/" + T1_WORLDS[source] + "_" + T1_WORLDS[target] + "_" + std::to_string(i) + ".png").c_str(), w, h, 4, px.data(), w * 4);
          }
      }
      write_file(tiles_out + "/tiles.tsv", std::vector<uint8_t>(tsv.begin(), tsv.end()));
      fprintf(stderr, "sets built in %.2f s\n", plat_time() - t0);
    }
    return 0;
  }
  if (!list_dir.empty()) {  // headless library scan, for checking the sort, families and search inputs
    scan_library(list_dir);
    for (auto &m : L.models) printf("M\t%s\t%s\t%s\n", m.label.c_str(), m.family.c_str(), m.path.c_str());
    for (auto &m : L.maps)  // missions: name, folder, file, type
      printf("MIS\t%s\t%s\t%s\t%s\n", m.name.c_str(), m.family.c_str(), m.path.c_str(), m.type.c_str());
    double t0 = plat_time();
    if (list_meta) ensure_meta();
    for (auto &t : L.textures) {
      if (!list_meta) { printf("T\t%s\n", t.name.c_str()); continue; }
      if (t.meta == 1) printf("T\t%s\t%s\t%d\t%d\t%s\n", t.name.c_str(), t.path.c_str(), t.w, t.h, t.hue < 0 ? "None" : number(t.hue).c_str());
      else printf("T\t%s\t%s\tunreadable\n", t.name.c_str(), t.path.c_str());
    }
    if (list_meta) fprintf(stderr, "metadata for %zu textures in %.2f s\n", L.textures.size(), plat_time() - t0);
    if (!L.note.empty()) fprintf(stderr, "%s\n", L.note.c_str());
    return 0;
  }
  if (!export_out.empty() || !obj_out.empty()) {  // headless export
    try {
      if (!library.empty()) scan_library(library);  // textures, and a DIS's DML/DIG, found anywhere in it
      Doc d;
      load_doc(d, model, texdir);
      for (auto &[slot, file] : slots) {
        if (slot < 0 || slot >= (int)d.names.size()) throw std::runtime_error("no slot " + std::to_string(slot));
        set_slot(d, slot, file);
      }
      for (auto &[slot, t] : xforms) {
        if (slot < 0 || slot >= (int)d.names.size()) throw std::runtime_error("no slot " + std::to_string(slot));
        d.xf[slot] = t;
      }
      if (!obj_out.empty()) {
        int copied = 0;
        std::vector<uint8_t> zip = export_obj_zip(d, stem_of(model), &copied);
        if (!write_file(obj_out, zip)) throw std::runtime_error("cannot write " + obj_out);
        printf("%s: OBJ ZIP with %d texture(s), %zu bytes\n", base_of(model).c_str(), copied, zip.size());
        if (export_out.empty()) return 0;
      }
      std::string note;
      int clips = 0;
      std::vector<uint8_t> glb = export_glb(d, note, &clips);
      if (!write_file(export_out, glb)) throw std::runtime_error("cannot write " + export_out);
      printf("%s: %zu verts, %zu triangles, %zu slots, %d clips, %zu bytes%s%s\n", base_of(model).c_str(), d.pose.vertices.size() / 3,
             d.pose.indices.size() / 3, d.names.size(), clips, glb.size(), note.empty() ? "" : "; ", note.c_str());
      return 0;
    } catch (const std::exception &e) {
      fprintf(stderr, "export failed: %s\n", e.what());
      return 1;
    }
  }

  // Settings persist only for a normal run (or a self-test given --settings), beside the shared data folder.
  if (!settings_given && selftest.empty() && !app_dir().empty()) settings_file = app_dir() + "/native-settings.ini";
  selftest_mode = !selftest.empty();
  if (selftest_mode) setvbuf(stdout, nullptr, _IOLBF, 0);  // a crash keeps every check printed before it
  // The device is opened, but nothing is heard; SKINNER_AUDIO_TEST=loud plays it, to capture or listen to.
  if (selftest_mode && getenv("SKINNER_AUDIO_TEST")) AU.muted = strcmp(getenv("SKINNER_AUDIO_TEST"), "loud") != 0;
  load_settings(settings_file);
  apply_view_settings();
  if (!selftest.empty()) printf("view settings: fov %d, background %s\n", V.o.fov, field_value(F_BG).c_str());

  char err[256];
  if (!selftest.empty() && !getenv("SKINNER_FRAMETIME")) plat_quiet(1);  // a frame timing needs the window in front
  if (plat_open("DTS Skinner", LP + view_w + RP, view_h, err, sizeof err)) { fprintf(stderr, "window: %s\n", err); return 2; }
  if (gl_load(err, sizeof err)) { fprintf(stderr, "missing GL entry point: %s\n", err); return 2; }
  if (!selftest.empty()) printf("msaa: %d samples\n", plat_msaa());
  {
    std::vector<unsigned char> atlas(128 * 128 * 4, 255);  // 16 x 8 cells of 8 x 16 (13 rows used), indexed by code
    for (int c = 32; c < 127; c++)
      for (int py = 0; py < 13; py++)
        for (int px = 0; px < 8; px++)
          atlas[((c / 16 * 16 + py) * 128 + c % 16 * 8 + px) * 4 + 3] = (_vga_font_default_direct[c - 32][py] << px & 0x80) ? 255 : 0;
    V.font = upload(atlas.data(), 128, 128);
  }
  int w, h;
  plat_size(&w, &h);
  layout(w, h);
  window_open = true;  // busy() can draw from here on
  if (!library.empty()) set_library(library);
  else if (!setting("library", "").empty()) set_library(setting("library", ""));
  bool map_test = !selftest.empty() && ends_with_ci(model, ".mis");
  if (ends_with_ci(model, ".mis")) {
    open_map(model);
    if (!selftest.empty() && getenv("SKINNER_TEST_VIEW")) map_view(atoi(getenv("SKINNER_TEST_VIEW")) - 1);  // self-test from view N
    if (map_test && getenv("SKINNER_FRAMETIME")) {  // foreground timing: each view runs the live frame (tick, draw, UI, swap)
      double secs = atof(getenv("SKINNER_FRAMETIME"));
      if (secs <= 0) secs = 3;
      plat_front(1);
      auto pct = [](std::vector<double> v, double q) { std::sort(v.begin(), v.end()); return v.empty() ? 0.0 : v[(size_t)(q * (v.size() - 1))]; };
      PlatEvent e;
      printf("window %dx%d, MSAA %d; frame = start to start with the app's 60 fps cap and the driver's swap; work = tick + draw + UI + glFinish\n",
             w, h, plat_msaa());
      if (!M.on) { printf("FAIL the map did not open: %s\n", V.status.c_str()); plat_exit(1); }
      for (size_t i = 0; i < M.views.size(); i++) {
        map_view((int)i);
        std::vector<double> frame_ms, work_ms, slept_ms;
        bool front = true;
        for (int pass = 0; pass < 2; pass++) {  // pass 0 as the live loop runs; pass 1 waits for the GPU on each frame
          double warm = plat_time() + .5, end = warm + secs, prev = plat_time(), pace = 0;
          while (plat_time() < end) {
            while (plat_poll(&e, 0)) {}
            if (!pass) {
              bool asleep = pace + 1 / 60.0 > plat_time();
              pace_60(pace);
              if (asleep && plat_time() > warm) slept_ms.push_back((plat_time() - pace) * 1000);  // how late the sleep wakes
            }
            double t0 = plat_time();
            if (!pass && t0 > warm) frame_ms.push_back((t0 - prev) * 1000);
            map_tick(std::min(t0 - prev, .1));
            prev = t0;
            plat_size(&w, &h);  // as the live frame: layout, clear, the 3D view, then the panels
            layout(w, h);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            draw_scene(h);
            draw_ui(w, h);
            if (pass) { glFinish(); if (t0 > warm) work_ms.push_back((plat_time() - t0) * 1000); }
            plat_swap();
            front = front && plat_front(0);
          }
        }
        draw_scene(h);
        save_view_png(selftest + "/frametime-view" + std::to_string(i + 1) + ".png", w, h);
        printf("view %zu: frame median %.2f p95 %.2f max %.2f ms (%zu frames, sleep overshoot median %.2f ms); work median %.2f p95 %.2f ms; %s\n",
               i + 1, pct(frame_ms, .5), pct(frame_ms, .95), pct(frame_ms, 1), frame_ms.size(), pct(slept_ms, .5), pct(work_ms, .5), pct(work_ms, .95),
               front ? "in front throughout" : "NOT in front");
      }
      plat_exit(0);
    }
  }
  else if (!model.empty()) {
    open_model(model, texdir);
    if (selftest.empty()) for (auto &[slot, file] : slots) apply_texture(slot, file);
  } else if (selftest.empty() && !setting("model", "").empty() && exists_any(setting("model", ""))) {
    open_model(setting("model", ""), "");
  }

  int frame = 0, fails = 0, moves = 0, wheels = 0;
  double theta0 = 0, dist0 = 0, eye0[3] = {0, 0, 0};  auto check = [&](bool ok, const std::string &what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str()); fails += !ok; };
  auto click = [](const Rect &r) { plat_post_mouse(-1, r.cx(), r.cy(), -1); plat_post_mouse(0, r.cx(), r.cy(), 1); plat_post_mouse(0, r.cx(), r.cy(), 0); };
  auto type = [](const char *s) { for (unsigned cp : codepoints(s)) plat_post_char((int)cp); };  // UTF-8, as typed
  Snap applied;
  double walk_eye[3] = {0, 0, 0}, walk_target[3] = {0, 0, 0}, walk_theta = 0, walk_t0 = 0;
  std::vector<uint8_t> tags_before, families_before;
  std::string tag_texture;
  std::string walk_from;
  double note_eye[3] = {0, 0, 0}, note_angles[2] = {0, 0};  // the map camera before typing a note
  int walk_left = -1, fov_start = 0, map_step = 0, map_phase = 0, rpg_npcs = 0;
  size_t steps_before = 0;
  bool light_before = false;
  int anim_probe = -1;              // the sequence under test
  std::vector<float> anim_verts;    // the view's vertices a few frames before
  std::vector<unsigned char> npc_view;  // the view with NPCs shown, against the view with them hidden
  auto view_pixels = [&] {              // the 3D view just drawn, RGBA
    std::vector<unsigned char> px((size_t)V.view.w * V.view.h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    return px;
  };
  auto click_label = [&](const std::string &label) {  // a click on the middle of the button last drawn with this label
    auto it = V.buttons.find(label);
    check(it != V.buttons.end(), "a button reads \"" + label + "\"");
    if (it == V.buttons.end()) return;
    int cx = it->second[0] + it->second[2] / 2, cy = it->second[1] + it->second[3] / 2;
    plat_post_mouse(-1, cx, cy, -1);
    plat_post_mouse(0, cx, cy, 1);
    plat_post_mouse(0, cx, cy, 0);
  };
  std::vector<std::string> walk_failed;
  double last_frame = plat_time(), pace = 0;
  for (bool run = true; run;) {
    PlatEvent e;
    bool any = false, spinning = V.o.turn && V.loaded && !M.on, tip_due = V.tip && plat_time() - V.tip_since < .6;  // keep drawing until the tip shows
    bool flying = M.on && !V.focus && map_moving(), alive = map_alive();
    bool playing = V.anim.playing && V.loaded && !M.on;
    bool animating = spinning || V.walking || tip_due || flying || alive || playing;
    if (animating && selftest.empty()) pace_60(pace);  // turntable and walking redraw continuously: 60 fps on a shared PC
    double now = plat_time(), dt = std::min(std::max(now - last_frame, 0.0), .1);
    if (spinning) V.o.rot[1] += dt * .4;  // skinner.js: rotation.y += delta * .4
    if (playing) anim_tick(selftest.empty() ? dt : 1 / 60.0);  // a self-test steps 1/60 s a frame, so its checks repeat
    if (V.walking) { move_camera(dt); plat_walk(1, V.view.cx(), V.view.cy()); }  // the hold point follows a resize
    if (flying) map_move(dt);
    if (M.on) {  // a self-test holds the clock at 30 s (clips that stop are at their end), so its captures repeat
      if (!selftest.empty() && !M.clock) M.clock = 30;
      map_tick(selftest.empty() ? dt : 0);
    }
    last_frame = now;
    bool redraw = redraw_pending;  // a progress screen replaced the last frame
    redraw_pending = false;
    while (plat_poll(&e, !any && !redraw && selftest.empty() && frame > 0 && V.thumb_queue.empty() && !animating)) {  // idle: block until input
      any = true;
      plat_size(&w, &h);
      layout(w, h);
      auto over = [&](const Rect &r) { return inside(e.x, e.y, r.x, r.y, r.w, r.h); };
      bool in_view = over(V.view) && !over(V.r_notes) && !over(V.r_note_panel)  // the Notes button and box sit over the view,
                     && !over(V.r_anim) && !over(V.r_anim_drop);                 // and so do the playback strip and its list
      bool typing = V.focus != 0;
      switch (e.type) {
        case EV_QUIT: run = false; break;
        case EV_BLUR: stop_walk(); break;  // window blur ends a walk (skinner.js) and drops held keys
        case EV_MOUSEDOWN:
          if (V.walking) break;  // the pointer is captured: clicks reach no panel
          V.mouse_x = e.x; V.mouse_y = e.y;
          if (V.preset_open && !over(V.r_drop) && !over(V.r_preset)) V.preset_open = false;  // as a <select>: the click goes on
          if (V.anim.list_open && !over(V.r_anim_drop) && !over({V.r_anim.x, V.r_anim.y, 204, V.r_anim.h})) V.anim.list_open = false;
          // Focus moves at the click itself, so text typed before the next frame lands in the box clicked.
          {
            int nf = 0;
            if (!over(V.r_drop))  // an open drop-down covers the boxes under it
              for (auto &[id, r] : V.boxes) if (inside(e.x, e.y, r.x, r.y, r.w, r.h)) nf = id;
            if (nf != V.focus) {  // leaving a number box commits it, as a browser input's change event does
              if (V.focus >= F_FOV) commit_field(V.focus, V.edit);
              V.focus = nf;
              if (nf >= F_FOV) V.edit = field_value(nf);
              if (nf == F_NOTE) V.note_was_focused = true;  // a blur before the next draw still saves
            }
          }
          if (e.button == 0 && !over(V.r_drop) && inside(e.x, e.y, V.r_fov.x, V.r_fov.y, V.r_fov.w, V.r_fov.h)) {
            V.fov_drag = true;
            V.fov_before = V.o.fov;
            fov_from_slider(e.x);
          } else if (e.button == 0 && over(V.r_scrub) && !over(V.r_anim_drop)) {  // scrubbing pauses, silently
            V.anim.scrub = true;
            V.anim.playing = false;
            sound_stop();
            anim_scrub_to(e.x);
          } else if (e.button == 0 && over(V.r_vol)) {
            V.anim.vol_drag = true;
            volume_to(e.x);
          } else if (!in_view) { if (e.button == 0) { V.click_x = e.x; V.click_y = e.y; } }
          else { V.drag = e.button; V.last_x = e.x; V.last_y = e.y; }
          break;
        case EV_MOUSEUP:
          V.drag = -1;
          V.anim.scrub = V.anim.vol_drag = false;
          if (V.fov_drag) {  // the range input's change event: one "Field of view" step from the drag's start
            V.fov_drag = false;
            Opts o = V.o;
            V.o.fov = V.fov_before;
            if (o.fov != V.fov_before) set_opts("Field of view", o);
          }
          break;
        case EV_MOUSEMOVE: {
          moves++;
          if (V.walking) { look(e.x - V.view.cx(), e.y - V.view.cy()); break; }  // a delta from the hold point
          if (V.fov_drag) fov_from_slider(e.x);  // the range input's input event: live, not recorded
          if (V.anim.scrub) anim_scrub_to(e.x);
          if (V.anim.vol_drag) volume_to(e.x);
          int dx = e.x - V.last_x, dy = e.y - V.last_y;
          V.mouse_x = V.last_x = e.x; V.mouse_y = V.last_y = e.y;
          if (M.on) { if (V.drag >= 0) map_look(dx, dy); break; }  // the map page: any drag looks
          if (V.drag == 0) {  // OrbitControls rotate: a full turn per viewport height
            V.theta -= 2 * M_PI * dx / h;
            V.phi = std::min(std::max(V.phi - 2 * M_PI * dy / h, 1e-6), M_PI - 1e-6);
          } else if (V.drag == 1 || V.drag == 2) {  // OrbitControls screen-space pan
            double r[3], u[3], fw[3], scale = 2 * V.dist * tan(V.o.fov * M_PI / 360) / h;
            camera_axes(r, u, fw);
            for (int k = 0; k < 3; k++) V.target[k] += -r[k] * dx * scale + u[k] * dy * scale;
          }
          break;
        }
        case EV_WHEEL:
          wheels++;
          if (V.walking) { walk_wheel(e.wheel); break; }
          V.mouse_x = e.x; V.mouse_y = e.y;
          if (in_view && M.on) M.speed = std::max(2.0, std::min(2000.0, M.speed * (e.wheel > 0 ? 1.2 : 1 / 1.2)));  // the map page's speed
          else if (in_view) V.dist *= pow(0.95, e.wheel);  // OrbitControls zoom: 0.95 per wheel step
          else V.wheel += e.wheel;                    // the list under the pointer scrolls
          break;
        case EV_CHAR:
          if (typing) {
            std::string *live = live_text(V.focus), &s = live ? *live : V.edit;
            if (e.ch == 8) { while (!s.empty() && ((unsigned char)s.back() & 0xc0) == 0x80) s.pop_back(); if (!s.empty()) s.pop_back(); }  // one code point
            else if (V.focus == F_NOTE && e.ch == 13) s += '\n';  // the note is a textarea: Enter starts a line, paste keeps them
            else if (V.focus == F_NOTE && e.ch == 22) { char buf[65536]; if (plat_clipboard(buf, sizeof buf)) for (char *p = buf; *p; p++) if (*p != '\r') s += *p; }
            else if (e.ch == 13) { if (V.focus >= F_FOV) commit_field(V.focus, V.edit); V.focus = 0; }
            else if (e.ch == 27) V.focus = 0;  // Esc leaves a number box unchanged
            else if (e.ch == 22) paste_text(s);  // Ctrl+V arrives as ^V
            else if (e.ch >= 32 && e.ch != 127) s += utf8(e.ch);
          }
          break;
        case EV_KEYUP: V.keys.erase(e.key); break;
        case EV_KEYDOWN: {
          bool repeat = V.keys.count(e.key), shift = (e.mods & MOD_SHIFT) || V.keys.count(KEY_SHIFT);
          V.keys[e.key] = true;
          bool toggle = e.key == KEY_BACKQUOTE && shift && !repeat;  // Shift + `: walk / fly
          if (V.walking) {  // every key moves or ends the walk
            if (e.key == KEY_ESCAPE || e.key == KEY_ENTER || toggle) stop_walk();
          } else if (M.on && !typing && !(e.mods & MOD_CTRL) && e.key != KEY_ESCAPE && e.key != KEY_F11) {
            if (e.key >= '1' && e.key <= '9' && !repeat) map_view(e.key - '1');  // the map page's digit keys; others move
          } else if (M.on && (e.mods & MOD_CTRL)) {
            if (e.key == 'O') open_dialog();  // nothing else: undo and export act on a model
          } else if (e.mods & MOD_CTRL) {
            if (e.key == 'O') open_dialog();
            else if (e.key == 'E' && V.loaded) export_dialog();
            else if (e.key == 'Z') undo(e.mods & MOD_SHIFT);
            else if (e.key == 'Y') undo(true);
          } else if (e.key == KEY_ESCAPE) { V.focus = 0; V.family_open = V.preset_open = false; M.list_open = 0; if (!typing) set_fullscreen(false); }
          else if (e.key == KEY_F11) set_fullscreen(!V.full);
          else if (typing) {}
          else if (toggle) start_walk();
          else if (e.key == 'F' && V.loaded) frame_model();
          else if (e.key == KEY_UP) step_model(-1);
          else if (e.key == KEY_DOWN) step_model(1);
          break;
        }
        case EV_DROP: {
          std::string p = plat_dropped();
          if (is_model(p) || ends_with_ci(p, ".mis")) select_model(p);
          else if (V.loaded && !M.on) apply_texture(V.slot, p);
          break;
        }
      }
    }
    plat_size(&w, &h);
    layout(w, h);
    load_thumbs(selftest.empty() ? 0.012 : 0.2);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_scene(h);
    if (!V.png_request.empty()) {  // straight after the 3D draw, before the panels
      save_view_png(V.png_request, w, h);
      V.status = "View PNG saved: " + base_of(V.png_request);
      V.png_request.clear();
    }
    if (map_test) {  // map mode: loads, draws, looks, flies, changes view
      if (frame == 1) {
        int shown = 0;
        for (auto &o : M.objects) shown += o.part >= 0;
        check(M.on && shown > 0, "map opened: " + V.status);
        if (std::string sky = setting("map_sky", ""), weather = setting("map_weather", ""), terrain = setting("map_terrain", ""); !(sky + weather + terrain).empty()) {
          check((sky.empty() || (M.sky_pick >= 0 && ML.skies[M.sky_pick].id == sky)) && (weather != "none" || M.weather_pick == -2) &&
                    (terrain.empty() || (M.terrain_pick >= 0 && T1_WORLDS[M.terrain_pick] == terrain && !M.tiles.swapped.empty())),
                "the saved Sky, Weather and Terrain picks come back as the map opens (" + sky + ", " + weather + ", " + terrain + ")");
          show_sky(-1);  // the rest of the test starts from the map's own
          show_weather(-1);
          show_terrain(-1);
        }
        printf("map %s: %zu objects (%d drawn), %zu parts, %zu triangles, %zu views, %zu warnings\n", M.name.c_str(), M.objects.size(), shown,
               M.parts.size(), M.triangles, M.views.size(), M.warnings.size());
        save_view_png(selftest + "/map.png", w, h);
        if (M.weather.on) {
          double e[3], rt[3], u[3], fw[3];
          eye(e);
          camera_axes(rt, u, fw);
          int sheltered = 0;
          for (auto &o : M.objects) sheltered += o.shelter != nullptr;
          printf("weather: %s, %zu drops, %d buildings keep it out; from view 1 it falls from %.2f units ahead\n", M.weather.rain ? "rain" : "snow",
                 M.weather.drops.size() / 3, sheltered, shelter_near(e, fw));
          // 4 x 4 x 4 points inside each sheltering building's box: some are dry (a room that sees no face of the
          // box); 1000 units above everything nothing keeps it out.
          int dry = 0, tried = 0;
          for (auto &o : M.objects) {
            if (!o.shelter) continue;
            for (int i = 0; i < 64; i++, tried++) {
              double p[3] = {o.lo[0] + (o.hi[0] - o.lo[0]) * (i % 4 + .5) / 4, o.lo[1] + (o.hi[1] - o.lo[1]) * (i / 4 % 4 + .5) / 4, o.lo[2] + (o.hi[2] - o.lo[2]) * (i / 16 + .5) / 4};
              dry += std::isinf(shelter_near(p, fw));
            }
          }
          double high[3] = {e[0], 0, e[2]};
          for (auto &o : M.objects) high[1] = std::max(high[1], o.hi[1] + 1000);
          printf("weather: %d of %d points inside sheltering buildings are dry\n", dry, tried);
          check((!sheltered || dry > 0) && shelter_near(high, fw) == 2, "rain and snow keep out of some rooms and fall in the open");
        }
        {  // the terrain is built and drawn: the view's bottom differs from the background at its top
          unsigned char top[4], bottom[4];
          glReadPixels(V.view.cx(), h - 1 - (V.view.y + 4), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, top);
          glReadPixels(V.view.cx(), h - 1 - (V.view.y + V.view.h - 8), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bottom);
          int diff = abs(top[0] - bottom[0]) + abs(top[1] - bottom[1]) + abs(top[2] - bottom[2]);
          if (M.closed >= 0) {
            size_t own = M.parts[M.objects[M.closed].part].idx.size() / 3, held = 0, all = 0;
            int contents = 0;
            for (auto &o : M.objects) {
              if (o.part < 0) continue;
              all += M.parts[o.part].idx.size() / 3;
              if (o.inside == M.closed) { contents++; held += M.parts[o.part].idx.size() / 3; }
            }
            printf("camera shut inside %s: only it (%zu triangles) and its %d contents (%zu) drawn, of %zu object triangles\n",
                   M.objects[M.closed].name.c_str(), own, contents, held, all);
          }
          else {  // the view drawn again without the terrain's display list: snow under a white haze (IceRidge) differs
                  // from the sky by less than a top/bottom pixel pair shows
            std::vector<unsigned char> a((size_t)V.view.w * V.view.h * 4), b(a.size());
            size_t pixels = a.size() / 4, changed = 0;
            unsigned list = M.terrain.list;
            auto share = [&] {
              glPixelStorei(GL_PACK_ALIGNMENT, 1);
              draw_scene(h);
              glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, a.data());
              M.terrain.list = 0;  // glCallList(0) draws nothing
              draw_scene(h);
              glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, b.data());
              M.terrain.list = list;
              changed = 0;
              for (size_t i = 0; i < a.size(); i += 4) changed += a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2];
            };
            share();
            std::string from = "the first view";
            if (changed * 10 <= pixels && M.terrain.ok) {  // a view shut in an arena (FunBall): look straight down from above it all
              double keep[6] = {V.theta, V.phi, V.dist, V.target[0], V.target[1], V.target[2]}, e[3];
              eye(e);
              double top = M.terrain.pos[2];
              for (float z : M.terrain.block.heights) top = std::max(top, M.terrain.pos[2] + z);
              for (auto &o : M.objects) top = std::max(top, o.hi[1]);
              V.phi = M_PI / 2 - 1.5;
              V.dist = 1;
              V.target[0] = e[0] - sin(V.phi) * sin(V.theta);
              V.target[1] = top + 100 - cos(V.phi);
              V.target[2] = e[2] - sin(V.phi) * cos(V.theta);
              share();
              from = "above the first view";
              V.theta = keep[0]; V.phi = keep[1]; V.dist = keep[2];
              for (int k = 0; k < 3; k++) V.target[k] = keep[3 + k];
            }
            check(M.terrain.ok && list && changed * 10 > pixels, "terrain built and drawn: " + std::to_string(changed * 100 / pixels) + "% of the view from " +
                                                                     from + " is terrain (top/bottom pixels differ by " + std::to_string(diff) + ")");
          }
        }
        int interiors = 0, lit = 0, baked = 0;
        for (auto &o : M.objects) if (o.interior && o.part >= 0) { interiors++; baked += o.lm.w > 0; lit += o.light_tex != 0; }
        if (gl13_load()) check(lit == baked && (!interiors || lit > 0), "buildings lightmapped: " + std::to_string(lit) + " of " + std::to_string(interiors));
        else check(lit == 0, "no multitexture: buildings sun-lit (" + std::to_string(baked) + " lightmaps baked, none drawn)");
        int unlit = 0, additive = 0;
        for (auto &p : M.parts)
          for (size_t k = 0; k < p.tex.size(); k++) {
            unlit += p.tex[k].unlit;
            additive += p.tex[k].add;
            if (p.tex[k].add) printf("additive: %s slot %zu %s\n", p.shape.c_str(), k, p.model.material_textures[k].c_str());
          }
        printf("material slots: %d unlit, %d additive\n", unlit, additive);
        // Step 4 (the clock is held at 30 s in a self-test): fog off for the same-camera comparison, then what moves.
        M.fog = false;
        draw_scene(h);
        save_view_png(selftest + "/map-nofog.png", w, h);
        M.fog = true;
        if (!M.planets.empty()) {  // look at the first planet from view 1's eye, then put the camera back
          double e[3], keep[6] = {V.theta, V.phi, V.dist, V.target[0], V.target[1], V.target[2]};
          eye(e);
          double t = M.planets[0].azimuth * M_PI / 180, c = M.planets[0].incidence * M_PI / 180;
          double d[3] = {-sin(t) * cos(c), sin(c), -cos(t) * cos(c)};
          V.theta = atan2(-d[0], -d[2]);
          V.phi = acos(-d[1]);
          V.dist = 1;
          for (int k = 0; k < 3; k++) V.target[k] = e[k] + d[k];
          draw_scene(h);
          save_view_png(selftest + "/map-planet.png", w, h);
          if (!M.flare.empty()) {  // the line of sight the capture used, and its cost from this eye (objects, then terrain)
            double t0 = plat_time();
            for (int k = 0; k < 10; k++) { M.flare_eye[0] = NAN; draw_scene(h); glFinish(); }
            double t1 = plat_time();
            for (int k = 0; k < 10; k++) { draw_scene(h); glFinish(); }
            printf("flare: %zu bitmaps, the sun %s from view 1; a frame %.2f ms with the line of sight tested, %.2f ms without\n", M.flare.size(),
                   M.flare_blocked ? "hidden" : "in sight", (t1 - t0) * 100, (plat_time() - t1) * 100);
            {  // the line of sight: hidden behind the biggest building and under the terrain, clear high above everything
              const MapPlanet *fp = nullptr;
              for (auto &p : M.planets) if (p.flare) { fp = &p; break; }
              double ft = fp->azimuth * M_PI / 180, fc = std::max(-89.0, std::min(89.0, fp->incidence)) * M_PI / 180;
              const double fd[3] = {-sin(ft) * cos(fc), sin(fc), -cos(ft) * cos(fc)};
              const MapObject *big = nullptr;
              auto vol = [](const MapObject &o) { return (o.hi[0] - o.lo[0]) * (o.hi[1] - o.lo[1]) * (o.hi[2] - o.lo[2]); };
              for (auto &o : M.objects) if (o.interior && o.part >= 0 && (!big || vol(o) > vol(*big))) big = &o;
              if (big) {
                double half = std::hypot(big->hi[0] - big->lo[0], big->hi[1] - big->lo[1], big->hi[2] - big->lo[2]) / 2 + 2, behind[3];
                for (int k = 0; k < 3; k++) behind[k] = (big->lo[k] + big->hi[k]) / 2 - fd[k] * half;
                check(map_ray_blocked(behind, fd), "the sun is hidden from behind " + big->name);
              }
              if (M.terrain.ok && fd[1] > 0) {
                double under[3] = {e[0], map_ground(e[0], e[2]) - 5, e[2]}, above[3] = {e[0], 0, e[2]};
                double top = M.terrain.pos[2] + *std::max_element(M.terrain.block.heights.begin(), M.terrain.block.heights.end());
                for (auto &o : M.objects) top = std::max(top, o.hi[1]);
                above[1] = top + 50;
                check(sun_hidden(under, fd) && !sun_hidden(above, fd), "the sun is hidden under the terrain and in sight above everything");
              }
            }
            V.theta += .17;  // the sun about 10 degrees right of the centre: the string of bitmaps, a faint wash
            draw_scene(h);
            save_view_png(selftest + "/map-flare.png", w, h);
          }
          V.theta = keep[0]; V.phi = keep[1]; V.dist = keep[2];
          for (int k = 0; k < 3; k++) V.target[k] = keep[3 + k];
        }
        int animated = 0, moved = 0;
        double stepping = plat_time();
        size_t atlas = 0;
        for (auto &o : M.objects)
          if (o.anim) {
            atlas += (size_t)o.lm.w * o.lm.h;
            animated++;
            LightAnim copy = *o.anim;
            std::vector<uint8_t> px = o.lm_px;
            bool any = false;
            for (int i = 0; i < 150; i++) any = step_light_anim(copy, .067, px) || any;  // 10 s
            moved += any && px != o.lm_px;
          }
        printf("light stepping alone %.2f ms per 67 ms step; animated atlases %zu texels\n", (plat_time() - stepping) * 1000 / 150, atlas);
        check(animated == 0 || moved > 0, "building lights change: " + std::to_string(moved) + " of " + std::to_string(animated) + " animated buildings in 10 s");
        size_t clipped = 0, posed = 0;
        for (auto &o : M.objects) clipped += o.clip >= 0;
        std::vector<std::vector<float>> before;
        std::vector<std::vector<int>> slots;  // a clip may swap textures only (TheRedSands' antennas: IFL tracks, no vertex moves)
        for (auto &c : M.clips) before.push_back(c.v), slots.push_back(c.slot);
        step_clips(0);
        for (size_t i = 0; i < M.clips.size(); i++) posed += M.clips[i].v != before[i] || M.clips[i].slot != slots[i];
        step_clips(M.clock);
        check(M.clips.empty() || posed > 0, "power clips pose: " + std::to_string(posed) + " of " + std::to_string(M.clips.size()) + " shapes differ at 0 s and 30 s (" +
              std::to_string(clipped) + " placed)");
        {  // the live path: one second of the clock as the frame loop runs it (light steps, atlas uploads, spin, pulse)
          std::vector<unsigned char> a((size_t)V.view.w * V.view.h * 4), b(a.size());
          glPixelStorei(GL_PACK_ALIGNMENT, 1);
          draw_scene(h);
          glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, a.data());
          bool alive = map_alive();
          const std::vector<float> drops_before = M.weather.drops;
          map_tick(.067);  // the first tick also sends the cells step(0) set at load
          glFinish();
          double t0 = plat_time();
          for (int i = 0; i < 14; i++) map_tick(.067);
          glFinish();
          double step = (plat_time() - t0) * 1000 / 14;
          draw_scene(h);
          glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, b.data());
          size_t changed = 0;
          for (size_t i = 0; i < a.size(); i += 4) changed += a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2];
          save_view_png(selftest + "/map-ticked.png", w, h);
          double we[3], wr[3], wu[3], wf[3];
          eye(we);
          camera_axes(wr, wu, wf);
          if (!M.weather.drops.empty() && shelter_near(we, wf) < (M.weather.rain ? 110 : 200)) {  // they fell, and the draw wrapped each back around the eye
            double radius = M.weather.rain ? 110 : 200;
            const double *e = we;
            bool inside = true;
            for (size_t i = 0; i < M.weather.drops.size(); i++) inside = inside && fabs(M.weather.drops[i] - e[i % 3]) <= radius + .01;
            check(inside && M.weather.drops != drops_before, "a second of rain or snow falls and stays in the box around the camera");
          }
          std::string moved = std::string("a second of the clock moves the view: ") + std::to_string(changed) + " pixels changed (" +
                              (alive ? "something moves" : "nothing moves") + ")";
          if (getenv("SKINNER_TEST_VIEW")) printf("%s\n", moved.c_str());  // another view may show nothing that moves
          else check(!alive || changed > 0, moved);
          int same = 0, animated = 0;  // the cell uploads leave each light texture equal to its stepped atlas
          for (auto &o : M.objects)
            if (o.anim && o.light_tex) {
              animated++;
              std::vector<uint8_t> got(o.lm_px.size());
              glBindTexture(GL_TEXTURE_2D, o.light_tex);
              glPixelStorei(GL_PACK_ALIGNMENT, 1);
              glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
              same += got == o.lm_px;
            }
          check(same == animated, "light textures match their stepped atlases: " + std::to_string(same) + " of " + std::to_string(animated));
          M.animate = false;
          t0 = plat_time();
          for (int i = 0; i < 14; i++) map_tick(.067);
          double clips_only = (plat_time() - t0) * 1000 / 14;
          M.animate = true;
          printf("one 67 ms tick (clips, building lights, uploads) %.2f ms, clips alone %.2f ms (window not in front: indicative only)\n", step, clips_only);
        }
        int spin = 0, dynamic = 0;
        for (auto &o : M.objects) spin += o.spin;
        for (auto &l : M.lights) dynamic += !l.fixed;
        printf("sky %s, %zu planets, stars %d; %zu point lights (%d not static, %d drawn by the shader: %s); %d spinning items\n",
               M.sky.textured ? "textured" : "plain", M.planets.size(), (int)M.stars, M.lights.size(), dynamic, MG.lights, MG.prog ? "on" : "off", spin);
        std::vector<double> t;  // draw + glFinish; a self-test window is never in front, so this is not a measurement
        for (int i = 0; i < 21; i++) { double t0 = plat_time(); draw_scene(h); glFinish(); t.push_back((plat_time() - t0) * 1000); }
        std::sort(t.begin(), t.end());
        printf("map draw median %.2f ms (window not in front: indicative only)\n", t[10]);
        theta0 = V.theta;
        int cx = V.view.cx(), cy = h / 2;
        plat_post_mouse(-1, cx, cy, -1);
        plat_post_mouse(0, cx, cy, 1);
        plat_post_mouse(-1, cx + 140, cy, 0);
        plat_post_mouse(0, cx + 140, cy, 0);
        plat_post_wheel(1, cx, cy);
      } else if (frame == 3) {
        check(fabs(V.theta - (theta0 - 140 * .0025)) < 1e-9, "drag looks 0.0025 rad per pixel, as the map page");
        check(fabs(M.speed - 48) < 1e-9, "wheel raises the speed by 1.2");
        eye(eye0);
        plat_post_key('W', 1);
      } else if (frame == 8) {
        plat_post_key('W', 0);
      } else if (frame == 10) {
        double e[3], r[3], u[3], f[3];
        eye(e);
        camera_axes(r, u, f);
        double along = (e[0] - eye0[0]) * f[0] + (e[1] - eye0[1]) * f[1] + (e[2] - eye0[2]) * f[2];
        check(along > 0 && !map_moving(), "W flies forward and stops on release");
        if (M.views.size() > 1) {
          plat_post_key('2', 1);
          plat_post_key('2', 0);
        }
      } else if (frame == 12) {
        check(M.views.size() < 2 || M.view == 1, "key 2 picks the second view");
        save_view_png(selftest + "/map-view2.png", w, h);
        if (M.terrain.ok) {  // a close look at the ground under the first view: square edges, texture joins
          const MapTerrain &t = M.terrain;
          const auto &v = M.views[0];
          int size = t.block.size;
          double col = fmod((v[12] - t.pos[0]) / t.index.unit, size), row = fmod((-v[14] - t.pos[1]) / t.index.unit, size);
          if (col < 0) col += size;
          if (row < 0) row += size;
          double ground = t.pos[2] + t.block.heights[(size_t)row * (size + 1) + (size_t)col];
          V.theta = 0;
          V.phi = M_PI / 2 - 1.2;
          V.dist = 1;
          V.target[0] = v[12]; V.target[1] = ground + 30 - cos(V.phi); V.target[2] = v[14] - sin(V.phi);
        }
      } else if (frame == 13) {
        if (M.terrain.ok) save_view_png(selftest + "/terrain-close.png", w, h);
        rpg_npcs = 0;
        for (auto &o : M.objects) rpg_npcs += o.npc && o.part >= 0;
        printf("rpg: %zu zones, %d NPCs drawn (%zu NPC objects)\n", M.zones.size(), rpg_npcs,
               (size_t)std::count_if(M.objects.begin(), M.objects.end(), [](const MapObject &o) { return o.npc; }));
        for (auto &z : M.zones) printf("zone %s %s %.3f %.3f %.3f\n", z.kind.c_str(), z.name.c_str(), z.pos[0], z.pos[1], z.pos[2]);
        if (!M.zones.empty()) click_label("Zone >");  // the panel's real buttons: a click acts in the next frame's draw
      } else if (frame == 15) {
        if (!M.zones.empty()) {
          double e[3];
          eye(e);
          const double *p = M.zones[0].pos;
          check(M.zone == 0 && fabs(e[0] - p[0]) + fabs(e[1] - p[1] - 2) + fabs(e[2] - p[2]) < 1e-6,
                "Zone > flies to the first zone: " + M.zones[0].kind + " " + M.zones[0].name);
          save_view_png(selftest + "/map-zone1.png", w, h);
        }
        if (rpg_npcs) {  // three units in front of the first NPC drawn, then the NPCs button
          for (auto &o : M.objects)
            if (o.npc && o.part >= 0) {
              V.theta = atan2(-o.m[8], -o.m[10]);  // the eye where it faces: file +y, the matrix's -z column
              V.phi = M_PI / 2;
              V.dist = 3;
              V.target[0] = o.m[12]; V.target[1] = o.m[13] + 1.5; V.target[2] = o.m[14];
              printf("NPC in view: %s (%s)\n", o.name.c_str(), o.shape.c_str());
              break;
            }
          draw_scene(h);
          npc_view = view_pixels();
          save_view_png(selftest + "/map-npcs-on.png", w, h);
          click_label("NPCs: on (" + std::to_string(rpg_npcs) + ")");
        }
      } else if (frame == 17) {
        if (rpg_npcs) {
          draw_scene(h);  // the frame before drew the view ahead of the panel's click
          std::vector<unsigned char> off = view_pixels();
          int changed = 0;
          for (size_t i = 0; i + 2 < off.size() && off.size() == npc_view.size(); i += 4)
            changed += abs(off[i] - npc_view[i]) + abs(off[i + 1] - npc_view[i + 1]) + abs(off[i + 2] - npc_view[i + 2]) > 24;
          check(!M.npcs && changed > 200, "the NPCs button hides the NPCs (" + std::to_string(changed) + " pixels change)");
          save_view_png(selftest + "/map-npcs-off.png", w, h);
          M.npcs = true;
        }
        // The lists (as their rows call them): another map's sky, a T1 world's terrain, then each back to the map's own;
        // another weather, none, and own. From the first view, the same frame each time.
        printf("lists: %zu skies, %zu weathers (scanned in %.2f s)\n", ML.skies.size(), ML.weathers.size(), ML.took);
        map_view(0);
        V.phi = M_PI / 2 - .15;  // a little above level: sky and ground both
        auto diff = [](const std::vector<unsigned char> &a, const std::vector<unsigned char> &b) {
          int n = 0;
          for (size_t i = 0; i + 2 < a.size() && a.size() == b.size(); i += 4) n += abs(a[i] - b[i]) + abs(a[i + 1] - b[i + 1]) + abs(a[i + 2] - b[i + 2]) > 24;
          return n;
        };
        draw_scene(h);
        std::vector<unsigned char> own = view_pixels();
        int other = -1;
        for (size_t i = 0; i < ML.skies.size() && other < 0; i++)
          if (std::find(ML.skies[i].maps.begin(), ML.skies[i].maps.end(), M.name) == ML.skies[i].maps.end()) other = (int)i;
        if (other >= 0) {
          int haze[3] = {M.haze[0], M.haze[1], M.haze[2]};
          show_sky(other);
          draw_scene(h);  // measures the haze first
          int changed = diff(own, view_pixels());
          save_view_png(selftest + "/map-sky.png", w, h);
          check(M.sky_pick == other && changed > 200, "the Sky list shows " + list_text(ML.skies[other].section, "", ML.skies[other].maps) + "'s sky (" +
                                                          std::to_string(changed) + " pixels change, haze " + std::to_string(M.haze[0]) + " " + std::to_string(M.haze[1]) + " " + std::to_string(M.haze[2]) + ")");
          show_sky(-1);
          draw_scene(h);
          check(M.sky_pick < 0 && !memcmp(haze, M.haze, sizeof haze) && diff(own, view_pixels()) == 0, "the map's own sky and haze come back");
        }
        if (M.terrain.ok) {
          build_tiles();
          int world = -1;
          for (int wd = 0; wd < 6 && world < 0; wd++)
            if (std::any_of(M.tiles.stock.begin(), M.tiles.stock.end(), [&](auto &s) { return s.second.first != wd; }) && !M.tiles.corners[wd].empty()) world = wd;
          if (world >= 0) {
            int tw = 0, th = 0;  // the own tile's size (stock tiles share one)
            auto texels = [&](int slot) {  // a slot's texture as uploaded (level 0)
              glBindTexture(GL_TEXTURE_2D, M.terrain.tex[slot]);
              std::vector<uint8_t> got((size_t)tw * th * 4);
              glPixelStorei(GL_PACK_ALIGNMENT, 1);
              glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
              return got;
            };
            double t0 = plat_time();
            show_terrain(world);
            double took = plat_time() - t0;
            int first = M.tiles.swapped.empty() ? M.tiles.stock.begin()->first : *M.tiles.swapped.begin();
            std::vector<uint8_t> before;  // its own tile, as loaded
            if (unsigned char *p = map_texture(M, M.terrain.names[first], false, &tw, &th)) { before.assign(p, p + (size_t)tw * th * 4); free(p); }
            draw_scene(h);
            int changed = diff(own, view_pixels());  // none when no terrain is in view (FunBall's arena)
            save_view_png(selftest + "/map-terrain.png", w, h);
            check(M.terrain_pick == world && M.tiles.swapped.count(first) && texels(first) != before,
                  std::string("the Terrain list puts ") + T1_WORLDS[world] + " on " + std::to_string(M.tiles.swapped.size()) + " of " + std::to_string(M.tiles.stock.size()) +
                      " stock slots in " + std::to_string((int)(took * 1000)) + " ms (" + std::to_string(changed) + " pixels change)");
            show_terrain(-1);
            draw_scene(h);
            check(M.terrain_pick < 0 && M.tiles.swapped.empty() && diff(own, view_pixels()) == 0 && texels(first) == before, "the map's own terrain comes back");
          } else printf("no T1 stock terrain tiles on this map: Terrain list not checked\n");
        }
        if (!ML.weathers.empty()) {
          show_weather(0);
          check(M.weather.on && M.weather.drops.size() == (size_t)std::floor(M.weather.intensity * (M.weather.rain ? 2048 : 1024)) * 3,
                "the Weather list shows " + ML.weathers[0].name + " (" + std::to_string(M.weather.drops.size() / 3) + " drops)");
          show_weather(-2);
          check(!M.weather.on && M.weather.drops.empty(), "Weather None shows none");
          show_weather(-1);
          check(M.weather.on == M.own_weather.on && M.weather.rain == M.own_weather.rain && M.weather.intensity == M.own_weather.intensity, "the map's own weather comes back");
        }
        M.list_open = 1;  // drawn open in the next frame, for the capture
      } else if (frame == 19) {
        check(M.list_open == 1, "the Sky list drops down");
        click_label("row: " + (ML.skies.empty() ? M.name + "'s own (default)" : list_text(ML.skies[0].section, "", ML.skies[0].maps)));  // picked in the next draw
      } else if (frame == 21) {
        check(M.list_open == 0 && (ML.skies.empty() ? M.sky_pick < 0 && setting("map_sky", "x").empty() : M.sky_pick == 0 && setting("map_sky", "") == ML.skies[0].id),
              "a click on a Sky list row shows that sky, closes the list and keeps the pick");
        show_sky(-1);
      } else if (frame == 23) {  // the panel's lower half is drawn again once the list has closed
        click_label("Invert X: off");
      } else if (frame == 25) {
        check(M.invert_x && setting("map_invert_x", "") == "1", "Invert X turns on and is kept");
        theta0 = V.theta;
        int cx = V.view.cx(), cy = h / 2;
        plat_post_mouse(-1, cx, cy, -1);
        plat_post_mouse(0, cx, cy, 1);
        plat_post_mouse(-1, cx + 140, cy, 0);
        plat_post_mouse(0, cx + 140, cy, 0);
      } else if (frame == 27) {
        check(fabs(V.theta - (theta0 + 140 * .0025)) < 1e-9, "with Invert X a drag right looks left");
        click_label("FOV +");
      } else if (frame == 29) {
        check(M.fov == 95 && setting("map_fov", "") == "95", "FOV + widens the view by 5 degrees and is kept");
        M.speed = 300;
        V.theta += 1;
        click(V.boxes[F_MAPFOV]);  // a typed FOV: the box shows 95; two backspaces, 72.5 and Enter
        plat_post_char(8);
        plat_post_char(8);
        type("72.5\r");
        click_label("Reset view");
      } else if (frame == 31) {
        double e[3];
        eye(e);
        const auto &v = M.views.empty() ? std::array<double, 16>{} : M.views[0];
        check(M.views.empty() || (M.speed == 40 && M.view == 0 && fabs(e[0] - v[12]) + fabs(e[1] - v[13]) + fabs(e[2] - v[14]) < 1e-6),
              "Reset view goes back to the first view at speed 40");
        check(M.fov == 72.5 && setting("map_fov", "") == "72.5" && V.focus == 0, "a typed FOV of 72.5 is taken on Enter and kept");
        commit_field(F_MAPFOV, "500");
        double high = M.fov;
        commit_field(F_MAPFOV, "");
        check(high == 110 && M.fov == 90, "a typed FOV is held to 30-110, and an empty one is 90, as the page's");
        M.fov = 90;  // the rest as it was
        M.invert_x = false;
        CFG.kv.erase("map_fov");
        CFG.kv.erase("map_invert_x");
        std::string probe;  // one of the map's shapes, written out: a model to open once the map is closed
        for (auto &p : M.parts) {
          std::vector<uint8_t> b;
          if (p.ok && !p.interior && M.files.read(p.shape + ".dts", b)) {
            probe = selftest + "/probe.dts";
            if (FILE *f = fopen(probe.c_str(), "wb")) { fwrite(b.data(), 1, b.size(), f); fclose(f); }
            break;
          }
        }
        auto in_memory = [] { size_t n = 0, bytes = 0; for (auto &[k, z] : zips) if (k.find('|') != std::string::npos) n++, bytes += z.mem.size(); return std::make_pair(n, bytes); };
        auto held = in_memory();
        close_map();
        check(!M.on && M.parts.empty() && in_memory().first == 0, "Close map frees the map and its " + std::to_string(held.first) +
                                                                       " volumes read from zips (" + std::to_string(held.second) + " bytes)");
        if (probe.empty()) plat_post_close();
        else { select_model(probe); V.o.light = true; }  // lit: its own lights over what the map's left
      } else if (frame == 33) {  // the model view draws after the map's lighting and second texture unit
        std::vector<unsigned char> px((size_t)V.view.w * V.view.h * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(V.view.x, h - V.view.y - V.view.h, V.view.w, V.view.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        int drawn = 0;
        for (size_t i = 0; i < px.size(); i += 4)
          drawn += abs(px[i] - (int)(V.o.bg >> 16)) + abs(px[i + 1] - (int)(V.o.bg >> 8 & 255)) + abs(px[i + 2] - (int)(V.o.bg & 255)) > 24;
        save_view_png(selftest + "/model-after-map.png", w, h);
        check(V.loaded && !M.on && drawn > 200, "a model draws after the map is closed (" + std::to_string(drawn) + " pixels)");
        plat_post_close();
      }
    } else if (!selftest.empty() && !model.empty()) {  // model mode: each step reads back the 3D view just drawn
      if (frame == 1) {
        check(V.loaded, "model loaded: " + V.status);
        save_view_png(selftest + "/before.png", w, h);
        for (auto &[slot, file] : slots) {
          apply_texture(slot, file);
          check(slot < (int)V.tex.size() && V.tex[slot].id && V.doc.names[slot] == base_of(file), "slot replaced live: " + V.status);
        }
      } else if (frame == 2) {
        save_view_png(selftest + "/after.png", w, h);
        theta0 = V.theta; dist0 = V.dist;
        int cx = V.view.cx(), cy = h / 2;
        plat_post_mouse(-1, cx, cy, -1);      // hover
        plat_post_mouse(0, cx, cy, 1);        // left down
        plat_post_mouse(-1, cx + 70, cy, 0);  // drag
        plat_post_mouse(-1, cx + 140, cy, 0);
        plat_post_mouse(0, cx + 140, cy, 0);  // left up
        plat_post_wheel(3, cx, cy);
      } else if (frame == 4) {
        check(fabs(V.theta - (theta0 - 2 * M_PI * 140 / h)) < 1e-9, "left-drag orbit through the window's message queue");
        check(fabs(V.dist - dist0 * pow(0.95, 3)) < 1e-9 * dist0, "wheel zoom through the window's message queue");
        save_view_png(selftest + "/orbit.png", w, h);
        bool exported = save_glb(selftest + "/export.glb");
        check(exported, "GLB export: " + V.status);
        click(V.r_tab[2]);
      } else if (frame == 6) {  // Batch 2: the View tab, driven by clicks where it matters
        check(V.tab == 2, "click opens the View tab");
        click(V.r_light);
      } else if (frame == 8) {
        check(V.o.light, "click on Light turns lighting on");
        save_view_png(selftest + "/lit.png", w, h);
        click(V.r_wire);
      } else if (frame == 10) {
        check(V.o.wire && V.o.light, "click on Wire turns wireframe on");
        save_view_png(selftest + "/wire.png", w, h);
        click(V.r_rotx);
      } else if (frame == 12) {
        double m[9];
        euler_matrix(V.o.rot, m);  // where (0, 1, 0) goes: the matrix's middle column
        check(fabs(m[1]) < 1e-12 && fabs(m[4]) < 1e-12 && fabs(m[7] - 1) < 1e-12, "click on X+90 turns +Y to +Z");
        for (int i = 0; i < 3; i++) rotate_model(0, 1);
        check(fabs(V.o.rot[0]) < 1e-9 && fabs(V.o.rot[1]) < 1e-9 && fabs(V.o.rot[2]) < 1e-9, "four X+90 presses return the start orientation");
        bool views = true;
        for (int i : {1, 2, 3, 4, 5, 6, 0}) {  // Perspective last: choosing the view already chosen does not reframe
          Opts o = V.o;
          o.preset = i;
          set_opts("Camera view", o);
          double ex[3];
          eye(ex);
          const double *d = PRESET_DIRS[i];
          double l = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
          for (int k = 0; k < 3; k++) views = views && fabs((ex[k] - V.target[k]) / V.dist - d[k] / l) < 1e-9;
        }
        check(views, "each camera view looks from its direction");
        Opts o = V.o;
        o.preset = 0;
        set_opts("Camera view", o);
        commit_field(F_FOV, "500");
        int high = V.o.fov;
        commit_field(F_FOV, "abc");
        int bad = V.o.fov;
        commit_field(F_FOV, "60.4");
        check(high == 110 && bad == 45 && V.o.fov == 60, "FOV box: 500 -> 110, abc -> 45, 60.4 -> 60");
        commit_field(F_BG, "#zz0000");
        unsigned kept = V.o.bg;
        commit_field(F_BG, "#204060");
        check(kept == 0x182229 && V.o.bg == 0x204060, "background box rejects #zz0000, takes #204060");
        undo(false);
        check(V.o.bg == 0x182229, "undo restores the background");
        undo(true);
        move_model(0, 1);
        check(V.o.pos[0] == 1, "X + moves the model one step");
        save_glb(selftest + "/export2.glb");
        std::vector<uint8_t> a, b;
        check(read_plain(selftest + "/export.glb", a) && read_plain(selftest + "/export2.glb", b) && a == b, "rotating and moving the model leaves the GLB unchanged");
        V.png_request = selftest + "/saved-view.png";
        o = V.o;
        o.wire = o.light = false;
        o.turn = true;
        o.rot[1] = M_PI / 2 - 1e-5;
        set_opts("Preview settings", o);
      } else if (frame == 16) {
        std::vector<uint8_t> png;
        check(read_plain(selftest + "/saved-view.png", png) && png.size() > 1000, "Save view PNG writes the 3D view");
        check(V.o.rot[1] > M_PI / 2, "turntable turns past a quarter turn: " + std::to_string(V.o.rot[1]));
        reset_all();
        check(V.o == Opts() && V.doc.names == V.doc.base && V.drafts.empty(), "Reset all restores the defaults");
      } else if (frame == 18) {
        save_view_png(selftest + "/reset.png", w, h);
        click(V.boxes[F_FOV]);  // typing in a number box: it opens on "45"; two backspaces, 70, Enter
        for (int c : std::initializer_list<int>{8, 8, '7', '0', 13}) plat_post_char(c);
      } else if (frame == 20) {
        check(V.o.fov == 70 && V.focus == 0, "typed 70 + Enter in the FOV box: " + std::to_string(V.o.fov));
        click(V.boxes[F_BG]);  // the background box commits when a click elsewhere takes the focus
        for (int i = 0; i < 7; i++) plat_post_char(8);
        type("#102030");
        click(V.view);
      } else if (frame == 22) {
        check(V.o.bg == 0x102030 && V.focus == 0, "typed #102030 in the background box commits when focus leaves");
        reset_all();
        Opts o = V.o;
        o.light = true;
        o.preset = 5;  // lit and unlit captures from Top and Bottom: the light comes from above and stays in the world
        set_opts("Lighting", o);
      } else if (frame >= 24 && frame <= 34 && frame % 2 == 0) {
        const char *names[6] = {"lit-top", "unlit-top", "lit-bottom", "unlit-bottom", "lit-top-turned", "unlit-top-turned"};
        int k = (frame - 24) / 2;
        save_view_png(selftest + "/" + names[k] + ".png", w, h);
        Opts o = V.o;
        o.light = !o.light;
        if (k == 1) o.preset = 6;
        set_opts("Lighting", o);
        if (k == 3) { o.preset = 5; set_opts("Camera view", o); rotate_model(0, 1); rotate_model(0, 1); }
        if (k == 5) {
          reset_orientation();
          commit_field(F_FOV, "60");  // kept in --settings for the restart check
          commit_field(F_BG, "#204060");
          click(V.r_tab[3]);
        }
      } else if (frame == 36) {  // Batch 3: Info tab, OBJ export, walk/fly, fullscreen
        check(V.tab == 3, "click opens the Info tab");
        bool wrote = save_obj(selftest + "/export.zip");
        const Zip &z = zip_index(selftest + "/export.zip");
        std::string names;
        for (auto &en : z.entries) names += (names.empty() ? "" : ",") + en.name;
        std::vector<uint8_t> objtext;
        std::string model = stem_of(V.doc.path);
        check(wrote && z.ok && z.entries.size() >= 3 && z.entries[0].name == model + ".obj" && z.entries[1].name == model + ".mtl" &&
                  z.entries[2].name == "README.txt" && read_zip_entry(selftest + "/export.zip", model + ".obj", objtext) && objtext.size() > 1000,
              "OBJ export writes a ZIP our reader opens: " + names);
        click(V.r_tab[2]);
      } else if (frame == 38) {
        check(V.tab == 2, "click opens the View tab");
        click(V.r_walk);
      } else if (frame == 40) {
        check(V.walking, "click on Walk starts walking");
        eye(walk_eye);
        for (int k = 0; k < 3; k++) walk_target[k] = V.target[k];
        walk_theta = V.theta;
        plat_post_mouse(-1, V.view.cx() + 100, V.view.cy() - 50, -1);  // look: a delta from the hold point
      } else if (frame == 42) {
        double e2[3];
        eye(e2);
        double moved = fabs(e2[0] - walk_eye[0]) + fabs(e2[1] - walk_eye[1]) + fabs(e2[2] - walk_eye[2]);
        check(fabs(V.theta - (walk_theta - .2)) < 1e-9 && moved < 1e-9 * V.radius, "mouse look turns the view and leaves the eye where it was");
        eye(walk_eye);
        plat_post_key('W', 1);
        walk_t0 = plat_time();
      } else if (frame == 52) {
        plat_post_key('W', 0);
      } else if (frame == 54) {
        double e2[3];
        eye(e2);
        double d[3] = {e2[0] - walk_eye[0], e2[1] - walk_eye[1], e2[2] - walk_eye[2]}, len = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        double fw[3] = {-sin(V.theta), 0, -cos(V.theta)};
        check(len > 0 && fabs(d[1]) < 1e-9 && (d[0] * fw[0] + d[2] * fw[2]) / len > .999999 && len <= 5 * (plat_time() - walk_t0) + 1e-9,
              "W walks level along the view's heading at up to 5 units/s: " + std::to_string(len));
        eye(walk_eye);
        plat_post_key('E', 1);
      } else if (frame == 58) {
        plat_post_key('E', 0);
        plat_post_wheel(1, V.view.cx(), V.view.cy());
      } else if (frame == 60) {
        double e2[3];
        eye(e2);
        check(e2[1] > walk_eye[1] && fabs(e2[0] - walk_eye[0]) < 1e-9, "E rises straight up");
        check(fabs(V.o.speed - 6) < 1e-12, "wheel while walking: speed 5 -> 6");
        plat_post_key(KEY_ESCAPE, 1);
        plat_post_key(KEY_ESCAPE, 0);
      } else if (frame == 62) {
        check(!V.walking && !history.empty() && history.back().label == "Walk / fly camera", "Esc ends the walk as one undo step");
        undo(false);
        double e2[3];
        eye(e2);
        check(fabs(V.target[0] - walk_target[0]) + fabs(V.target[1] - walk_target[1]) + fabs(V.target[2] - walk_target[2]) < 1e-12 &&
                  fabs(V.theta - walk_theta) < 1e-12 && V.o.speed == 5,
              "undo puts the camera and speed back");
        plat_post_key(KEY_SHIFT, 1);
        plat_post_key(KEY_BACKQUOTE, 1);
        plat_post_key(KEY_BACKQUOTE, 1);  // auto-repeat: must not end the walk it started
      } else if (frame == 64) {
        check(V.walking, "Shift + ` starts walking (its auto-repeat does not stop it)");
        plat_post_key(KEY_BACKQUOTE, 0);
        plat_post_key(KEY_SHIFT, 0);
        plat_post_key(KEY_SHIFT, 1);
        plat_post_key(KEY_BACKQUOTE, 1);
      } else if (frame == 66) {
        check(!V.walking, "Shift + ` again stops it");
        plat_post_key(KEY_BACKQUOTE, 0);
        plat_post_key(KEY_SHIFT, 0);
        click(V.r_full);
      } else if (frame == 70) {  // the click landed mid-draw two frames ago; the last frame drew no panels
        check(V.full && V.view.x == 0 && V.view.w == w && V.boxes.empty(), "Fullscreen: the 3D view fills the window, no panels");
        plat_post_key(KEY_F11, 1);
        plat_post_key(KEY_F11, 0);
      } else if (frame == 72) {
        check(!V.full && V.view.x == LP, "F11 leaves fullscreen");
        click(V.r_tab[2]);
      } else if (frame == 74) {  // Batch 4: the FOV slider, dragged: live while held, one undo step on release
        fov_start = V.o.fov;
        steps_before = history.size();
        Rect r = V.r_fov;
        plat_post_mouse(-1, r.x + 6, r.cy(), -1);
        plat_post_mouse(0, r.x + 6, r.cy(), 1);                    // the left end: 20
        plat_post_mouse(-1, r.x + 6 + (r.w - 12) / 2, r.cy(), 0);  // dragged to the middle: 65
      } else if (frame == 76) {
        check(V.fov_drag && V.o.fov == 65 && history.size() == steps_before, "FOV slider: live while dragged (65), nothing recorded yet: " + std::to_string(V.o.fov));
        Rect r = V.r_fov;
        plat_post_mouse(-1, r.x + r.w + 40, r.cy(), 0);  // past the right end: 110
        plat_post_mouse(0, r.x + r.w + 40, r.cy(), 0);
      } else if (frame == 78) {
        check(!V.fov_drag && V.o.fov == 110 && history.size() == steps_before + 1, "FOV slider: released at 110, one undo step");
        undo(false);
        check(V.o.fov == fov_start, "undo puts the FOV back to " + std::to_string(fov_start));
        printf("pick button: %d,%d\n", V.r_pick.cx(), V.r_pick.cy());  // for the colour dialog test
        click_label(PRESETS[V.o.preset]);
      } else if (frame == 80) {  // the camera view list drops over the View tab, as the page's <select>, which stays
        check(V.preset_open && V.r_fov.w > 0 && V.boxes.count(F_FOV) && V.buttons.count("Reset all"),
              "the open camera view list leaves the View tab's controls in place");
        fov_start = V.o.fov;
        Rect f = V.boxes[F_FOV];
        check(V.r_drop.w > 0 && inside(f.cx(), V.r_drop.y + ROW + 4, V.r_drop.x, V.r_drop.y, V.r_drop.w, V.r_drop.h), "the list covers the FOV box");
        Rect row{f.x, V.r_drop.y + ROW, f.w, 8};  // "Front", over the FOV box
        click(row);
      } else if (frame == 82) {
        check(V.o.preset == 1 && !V.preset_open && V.focus != F_FOV && !V.fov_drag && V.o.fov == fov_start,
              "a click on the list over the FOV box picks Front, and the box under it takes no focus");
      } else if (frame == 84) {  // the button drawn last frame was labelled before the pick
        click_label(PRESETS[V.o.preset]);
      } else if (frame == 86) {
        check(V.preset_open, "the list opens again");
        light_before = V.o.light;
        click(V.r_light);
      } else if (frame == 88) {
        check(!V.preset_open && V.o.light != light_before, "a click outside the list closes it and reaches the widget there");
        read_weapon_sounds(mod_root(V.doc.path));  // prints which scripts it read (base's, then the model's mod's)
        if (V.doc.shape.sequences.empty() || V.doc.interior) plat_post_close();
        else {  // playback: the strip over the view, its list, play, pause, scrub, a one-shot to its end, back to still
          int undecoded = 0;
          for (auto &[shape, seqs] : weapon_sounds)
            for (auto &[seq, s] : seqs) {
              std::vector<uint8_t> b;
              auto snd = !s.path.empty() && read_any(s.path, b) ? decode_sound(b) : nullptr;
              if (!s.path.empty() && !snd) undecoded++;
              printf("sound: %s %s %s %s%s: %s\n", shape.c_str(), seq.c_str(), s.block.c_str(), s.path.empty() ? ("(no file: " + s.file + ")").c_str() : base_of(s.path).c_str(),
                     s.loop ? " loop" : "", snd ? (std::to_string(snd->s.size() / snd->ch) + " frames at " + std::to_string(snd->rate) + " Hz").c_str() : "not decoded");
            }
          check(!undecoded, "every wired sound file decodes (" + std::to_string(undecoded) + " do not)");
          check(V.r_anim.w > 0, "the playback strip shows for a shape with sequences");
          check(L.scripts.empty() || !weapon_sounds.empty(), "the library's scripts wire weapon sounds (" + std::to_string(weapon_sounds.size()) + " shapes)");
          click_label("Still pose");
        }
      } else if (frame == 90) {
        check(V.anim.list_open && V.r_anim_drop.h > 0, "the sequence list opens");
        anim_probe = -1;
        for (const char *want : {"run", "spin"})  // a weapon's spin, else an armor's run (its first, root, stands still)
          for (size_t i = 0; i < V.doc.shape.sequences.size(); i++) if (lower(seq_name((int)i)) == want) anim_probe = (int)i;
        if (anim_probe < 0) anim_probe = 0;
        V.anim.list_scroll = std::max(0, anim_probe + 1 - 8);  // the row in view; the list draws with it before the click
      } else if (frame == 91) {
        Rect row = {V.r_anim_drop.x, V.r_anim_drop.y + (anim_probe + 1 - V.anim.list_scroll) * ROW, V.r_anim_drop.w - 12, ROW};
        click(row);
      } else if (frame == 93) {
        check(!V.anim.list_open && V.anim.seq == anim_probe && V.anim.playing, "a row picks " + seq_name(anim_probe) + " and plays it");
        const SeqSound *s = seq_sound(seq_name(anim_probe));
        size_t voices;
        { std::lock_guard<std::mutex> g(AU.lock); voices = AU.voices.size(); }
        if (s && AU.muted) check(voices == 1, seq_name(anim_probe) + " plays " + s->block + " (muted)");
        else if (s) {
          std::vector<short> out(2 * 512);
          int mixed = audio_mix(out.data(), 512), loud = 0;
          for (short v : out) loud += abs(v) > 64;
          check(voices == 1 && mixed && loud > 100, seq_name(anim_probe) + " plays " + s->block + " (" + base_of(s->path) + (s->loop ? ", looping" : "") +
                                                        "), mixed into " + std::to_string(loud) + " loud samples of 1024");
        } else check(!weapon_sounds.count(lower(path_stem(base_of(V.doc.path)))), seq_name(anim_probe) + " has no sound, and the scripts wire none for this shape");
        anim_verts = V.verts;
        save_view_png(selftest + "/anim-a.png", w, h);
        {  // the CPU work playback adds each frame: sample the clip, recompute normals
          double t = V.anim.t, s0 = plat_time();
          for (int k = 0; k < 60; k++) { V.anim.t = k / 60.0 * V.anim.m.clips[0].duration; anim_pose(); }
          V.anim.t = t;
          anim_pose();
          printf("anim pose: %.3f ms a frame (%zu vertices, %zu frames baked)\n", (plat_time() - s0) * 1000 / 60, V.verts.size() / 3, V.anim.m.clips[0].frames.size());
        }
      } else if (frame == 96) {
        double moved = 0;
        for (size_t i = 0; i < V.verts.size() && i < anim_verts.size(); i++) moved = std::max(moved, (double)fabs(V.verts[i] - anim_verts[i]));
        {  // a clip may hold still at its start (the RPG crossbow's activation): also its middle, and the baked frames
          const dts::Clip &c = V.anim.m.clips[0];
          double t = V.anim.t, span = 0;
          for (auto &f : c.frames)
            for (size_t i = 0; i < f.size(); i++) span = std::max(span, fabs(f[i] - c.frames[0][i]));
          V.anim.t = c.duration / 2;
          anim_pose();
          for (size_t i = 0; i < V.verts.size() && i < anim_verts.size(); i++) moved = std::max(moved, (double)fabs(V.verts[i] - anim_verts[i]));
          V.anim.t = t;
          anim_pose();
          check(V.anim.t > 0 && (moved > 1e-4 || span < 1e-4), "the sequence plays: t " + std::to_string(V.anim.t) + ", largest move " +
                std::to_string(moved) + (span < 1e-4 ? " (its baked frames are all the same)" : ""));
        }
        save_view_png(selftest + "/anim-b.png", w, h);
        click_label("Pause");
      } else if (frame == 98) {
        size_t voices;
        { std::lock_guard<std::mutex> g(AU.lock); voices = AU.voices.size(); }
        check(!V.anim.playing && voices == 0, "Pause stops the sequence and its sound");
        check(V.r_scrub.w > 40, "the timeline shows (" + std::to_string(V.r_scrub.w) + " px)");
        Rect r = V.r_scrub;
        int sx = r.x + 6 + (r.w - 12) / 4;
        plat_post_mouse(-1, sx, r.cy(), -1); plat_post_mouse(0, sx, r.cy(), 1); plat_post_mouse(0, sx, r.cy(), 0);
      } else if (frame == 100) {
        double d = V.anim.m.clips.empty() ? -1 : V.anim.m.clips[0].duration;
        check(!V.anim.playing && fabs(V.anim.t - .25 * d) < d * .03 + 1e-6, "the timeline scrubs to 1/4: " + std::to_string(V.anim.t) + " of " + std::to_string(d));
        anim_probe = -1;  // a one-shot: fire
        for (size_t i = 0; i < V.doc.shape.sequences.size(); i++) if (lower(seq_name((int)i)) == "fire" && !V.doc.shape.sequences[i].cyclic) anim_probe = (int)i;
        if (anim_probe >= 0) anim_select(anim_probe);
      } else if (frame == 102 && anim_probe >= 0) {
        const SeqSound *s = seq_sound("fire");
        size_t voices;
        { std::lock_guard<std::mutex> g(AU.lock); voices = AU.voices.size(); }
        check(V.anim.playing && (!s || (!s->loop && voices == 1)), "fire plays once" + (s ? " with " + s->block + " (" + base_of(s->path) + ", " + std::to_string(voices) + " voice)" : std::string()));
      } else if (frame == 160) {
        if (anim_probe >= 0 && V.anim.chain) {  // a weapon's fire carries on as the game's states do: step it to where it rests
          std::string path = "fire";
          for (int k = 0, last = anim_probe; k < 600 && V.anim.seq >= 0; k++) {
            if (V.anim.seq != last) path += " > " + seq_name(last = V.anim.seq);
            if (!V.anim.playing || V.anim.m.clips[0].loop) break;
            anim_tick(1 / 60.0);
          }
          const SeqSound *s = V.anim.seq >= 0 ? seq_sound(seq_name(V.anim.seq)) : nullptr;
          bool looping = false;
          { std::lock_guard<std::mutex> g(AU.lock); for (auto &v : AU.voices) looping |= v.loop; }
          if (V.anim.seq >= 0 && V.anim.playing) path += " (loop" + (s ? std::string(", ") + base_of(s->path) + (looping ? " looping" : " NOT looping") : "") + ")";
          check(weapon_type() != 3 || path == "fire > reload > spin (loop, " + (s ? base_of(s->path) : "") + " looping)", "fire carries on as in the game: " + path);
          int reload = seq_index("reload");  // a sequence picked alone still plays alone
          if (reload >= 0) {
            anim_select(reload);
            for (int k = 0; k < 600 && V.anim.playing; k++) anim_tick(1 / 60.0);
            check(V.anim.seq == reload && !V.anim.playing && V.anim.t == V.anim.m.clips[0].duration, "reload picked alone stops on its last frame");
          }
        } else if (anim_probe >= 0) check(V.anim.seq == anim_probe && !V.anim.playing && V.anim.t == V.anim.m.clips[0].duration, "a one-shot stops on its last frame");
        click_label(seq_name(V.anim.seq < 0 ? 0 : V.anim.seq));
      } else if (frame == 162) {
        Rect row = {V.r_anim_drop.x, V.r_anim_drop.y, V.r_anim_drop.w - 12, ROW};
        click(row);
      } else if (frame == 164) {
        size_t voices;
        { std::lock_guard<std::mutex> g(AU.lock); voices = AU.voices.size(); }
        bool same = V.verts.size() == V.doc.pose.vertices.size();
        for (size_t i = 0; same && i < V.verts.size(); i++) same = V.verts[i] == (float)(V.doc.pose.vertices[i] - V.centre[i % 3]);
        check(V.anim.seq < 0 && same && voices == 0, "Still pose: back to the preview pose, silent");
        if (getenv("SKINNER_AUDIO_TEST")) {
          int filled, done, failed;
          { std::lock_guard<std::mutex> g(AU.lock); filled = AU.buffers; }
          plat_audio_stats(&done, &failed);
          // the device took every buffer and played some back (the thread then refilled them)
          check(AU.state == 1 && filled > 4 && done > 0 && !failed, "the sound device opened; its thread filled " + std::to_string(filled) +
                " buffers, the device played " + std::to_string(done) + " back, refused " + std::to_string(failed) + (AU.muted ? " (muted)" : " (loud)"));
          // half a second of a looping sound, by the clock: the device keeps playing (a buffer is 23 ms, so about 21),
          // and holds only a few buffers ahead (on Linux a sound server's player takes them through a pipe)
          if (const SeqSound *loop = seq_sound("spin"); loop && loop->loop) {
            int done0 = done;
            sound_play(loop->path, true);
            usleep(500000);
            plat_audio_stats(&done, &failed);
            sound_stop();
            check(done - done0 >= 15 && done - done0 <= 30 && !failed, "half a second of " + base_of(loop->path) + ": the device played " + std::to_string(done - done0) + " buffers back");
          }
        }
        plat_post_close();
      }
    } else if (!selftest.empty()) {  // library mode: search, pick a model, find and apply a texture, undo, redo
      if (frame == 1) {
        check(!L.models.empty() && !L.textures.empty(), "library scanned: " + L.dir + ": " + V.status);
        for (unsigned cp : {0xc9u, 0x65e5u, 0x1d538u}) {  // É, 日, 𝔸: the system draws them (pixels lit) or text shows '?'
          std::vector<unsigned char> a(GLYPH_H * GLYPH_H);
          int ok = plat_glyph(cp, GLYPH_H, a.data()), lit = 0;
          for (unsigned char v : a) lit += v != 0;
          printf("glyph U+%04X: ok %d, %d pixels lit\n", cp, ok, lit);
          if (cp == 0xc9) check(ok && lit > 10, "the system draws non-ASCII text (É)");
        }
        click(V.r_msearch);
      } else if (frame == 2) {
        check(V.focus == 1, "click focuses the model search");
        if (getenv("SKINNER_TEST_PASTE")) { type("fl"); plat_post_char(22); }  // the harness put "y\r\ner" on the clipboard
        else type("flyer");
      } else if (frame == 4) {
        bool all = !V.shown_models.empty();
        for (int i : V.shown_models) all = all && lower(L.models[i].name + " " + L.models[i].family).find("flyer") != std::string::npos;
        check(V.model_query == "flyer" && all, "typed search filters models: " + std::to_string(V.shown_models.size()) + " shown");
        click(V.r_mrow0);
      } else if (frame == 6) {
        check(V.loaded && !V.shown_models.empty() && V.doc.path == L.models[V.shown_models[0]].path, "click on a row opens that model: " + V.status);
        save_view_png(selftest + "/library-model.png", w, h);
        click(V.r_tsearch);
        type("base.flag");
      } else if (frame == 8) {
        check(V.f.query == "base.flag" && !V.shown_tex.empty(), "typed search filters textures: " + std::to_string(V.shown_tex.size()) + " shown");
        click(V.r_thumb0);
      } else if (frame == 10) {
        check(!V.tex_sel.empty(), "click on a thumbnail selects it: " + base_of(V.tex_sel));
        V.slot = std::min(1, (int)V.doc.names.size() - 1);
        click(V.r_apply);
      } else if (frame == 12) {
        check(V.doc.names[V.slot] == base_of(V.tex_sel) && V.tex[V.slot].id, "Apply puts it on the slot: " + V.status);
        applied = snap();
        undo(false);
        check(V.doc.names[V.slot] == V.doc.base[V.slot], "undo restores the slot: " + V.status);
        undo(true);
        check(same(snap(), applied), "redo re-applies it: " + V.status);
        undo(false);
        undo(false);
        check(!V.loaded, "undo again goes back to before the model was chosen");
        undo(true);
        undo(true);
        check(same(snap(), applied), "redo twice returns to the edited model");
        transform_draft(90);
        transform_draft(1);
        TexXform want;
        want.rotation = 90;
        want.flip_x = true;
        check(draft_of(V.tex_sel) == want, "texture copy: R90 then FlH gives r90 H");
        apply_texture(V.slot, V.tex_sel, draft_of(V.tex_sel));
        check(V.doc.xf[V.slot] == want && V.tex[V.slot].id, "Apply carries the copy's transform to the slot");
        save_glb(selftest + "/xform.glb");
        undo(false);
        check(V.doc.xf[V.slot].identity() && V.doc.names[V.slot] == base_of(V.tex_sel), "undo takes the transform off the slot");
        undo(false);
        check(draft_of(V.tex_sel).rotation == 90 && !draft_of(V.tex_sel).flip_x, "undo again takes the flip off the copy");
        undo(true);
        undo(true);
        check(V.doc.xf[V.slot] == want, "redo twice puts it back");
        V.model_query.clear();  // all models; the wheel over the list scrolls it
        plat_post_mouse(-1, V.r_mrow0.cx(), V.r_mrow0.cy() + 3 * ROW, -1);
        plat_post_wheel(-3, V.r_mrow0.cx(), V.r_mrow0.cy() + 3 * ROW);
      } else if (frame == 14) {
        check(V.model_scroll == 9, "wheel over the model list scrolls it 3 rows a notch: " + std::to_string(V.model_scroll));
        // Batch 3: size and hue search, tags and families, on scratch copies of the shared files (SKINNER_DATA_DIR)
        read_plain(data_dir() + "/texture-tags.json", tags_before);
        read_plain(data_dir() + "/model-families.json", families_before);
        printf("data folder: %s (tags %zu bytes, families %zu bytes)\n", data_dir().c_str(), tags_before.size(), families_before.size());
        click(V.r_tab[1]);
      } else if (frame == 16) {
        check(V.tab == 1 && selected_texture(), "click opens the Find tab, a texture selected");
        click(V.r_similar_size);
      } else if (frame == 18) {
        TexItem *t = selected_texture();
        bool near = !V.shown_tex.empty(), has = false;
        for (int i : V.shown_tex) {
          const TexItem &x = L.textures[i];
          near = near && abs(x.w - t->w) <= 16 && abs(x.h - t->h) <= 16;
          has = has || &x == t;
        }
        check(V.f.size.on && V.f.size.name == t->name && near && has,
              "Similar size: " + std::to_string(V.shown_tex.size()) + " textures within 16 px of " + std::to_string(t->w) + "x" + std::to_string(t->h));
        printf("status: %s\n", similarity_status().c_str());
        click(V.r_similar_hue);
      } else if (frame == 20) {
        TexItem *t = selected_texture();
        bool near = !V.shown_tex.empty();
        for (int i : V.shown_tex) {
          const TexItem &x = L.textures[i];
          double d = fabs(x.hue - t->hue);
          near = near && (t->hue < 0 ? x.hue < 0 : x.hue >= 0 && std::min(d, 360 - d) <= 20);
        }
        check(V.f.hue.on && !V.f.size.on && near, "Similar hue replaces the size search: " + std::to_string(V.shown_tex.size()) + " textures; " + similarity_status());
        undo(false);
        check(V.f.size.on && !V.f.hue.on, "undo brings the size search back");
        clear_filters();
        check(V.f == Filters(), "Clear search filters");
        click(V.boxes[F_WMIN]);
        type("64");
        click(V.boxes[F_WMAX]);
        type("32");
      } else if (frame == 22) {
        refilter();
        check(V.f.wmin == "64" && V.f.wmax == "32" && V.shown_tex.empty() && similarity_status().rfind("Enter positive", 0) == 0, "width 64..32 is refused: " + similarity_status());
        click(V.boxes[F_WMAX]);
        for (int c : std::initializer_list<int>{8, 8, '1', '2', '8'}) plat_post_char(c);
      } else if (frame == 24) {
        refilter();
        bool in = !V.shown_tex.empty();
        for (int i : V.shown_tex) in = in && L.textures[i].w >= 64 && L.textures[i].w <= 128;
        check(in && similarity_status().empty(), "width 64..128: " + std::to_string(V.shown_tex.size()) + " textures, all in range");
        clear_filters();
        tag_texture = selected_texture()->name;
        printf("tag texture: %s\n", tag_texture.c_str());
        click(V.boxes[F_TAGS]);
        for (size_t i = 0; i < V.tags_edit.size() + 2; i++) plat_post_char(8);
        type("Zztest, MÉTAL ,zztest, 日本, 𝔸X");  // non-ASCII: lowercased, kept, a surrogate pair
        click(V.r_save_tags);
      } else if (frame == 26) {
        TexItem *t = selected_texture();
        check(t->tags == std::vector<std::string>{"zztest", "métal", "日本", "𝔸x"} && V.status == "Tags saved locally.", "Save tags: trimmed, lowercased (Unicode too), no repeats: " + V.status);
        bool drawn = true;  // the typed text has been on screen: each non-ASCII character got a texture, none fell back to '?'
        for (unsigned cp : {0x65e5u, 0x672cu, 0x1d538u}) drawn = drawn && glyphs.count((uint64_t)cp << 8 | GLYPH_H) && glyphs[(uint64_t)cp << 8 | GLYPH_H];
        check(drawn, "typed non-ASCII characters (日, 本, 𝔸) are drawn as system glyphs");
        std::vector<uint8_t> b;
        read_plain(data_dir() + "/texture-tags.json", b);
        write_file(selftest + "/tags-after-save.json", b);
        V.f.query = "MÉTAL";  // the search lowercases non-ASCII as toLocaleLowerCase does
        refilter();
        bool named = !V.shown_tex.empty();
        for (int i : V.shown_tex) named = named && L.textures[i].name == tag_texture;
        check(named, "the new tag finds the texture: " + std::to_string(V.shown_tex.size()) + " shown");
        V.f.query.clear();
        undo(false);
        b.clear();
        read_plain(data_dir() + "/texture-tags.json", b);
        check(selected_texture()->tags.empty() || !tags_before.empty(), "undo takes the tags off");
        check(tags_before.empty() || b == tags_before, "after undo texture-tags.json is byte for byte what it was");
        undo(true);
        check(selected_texture()->tags == std::vector<std::string>{"zztest", "métal", "日本", "𝔸x"}, "redo writes them back");
        undo(false);
        V.family_name = "Zz Native Test";
        click(V.r_move_sel);
      } else if (frame == 28) {
        const Entry *e = nullptr;
        for (auto &m : L.models) if (m.path == V.doc.path) e = &m;
        check(e && e->family == "Zz Native Test" && std::find(L.families.begin(), L.families.end(), "Zz Native Test") != L.families.end(),
              "Move open: " + V.status);
        printf("family model: %s\n", e ? e->name.c_str() : "");
        std::vector<uint8_t> b;
        read_plain(data_dir() + "/model-families.json", b);
        write_file(selftest + "/families-after-move.json", b);
        V.family = "Zz Native Test";
        V.family_name = "Zz Renamed";
        rename_family(false);
        check(e && e->family == "Zz Renamed" && V.family == "Zz Renamed", "Rename: " + V.status);
        b.clear();
        read_plain(data_dir() + "/model-families.json", b);
        write_file(selftest + "/families-after-rename.json", b);
        rename_family(true, false);
        b.clear();
        read_plain(data_dir() + "/model-families.json", b);
        write_file(selftest + "/families-after-delete.json", b);  // checked against rename_family by the test script
        check(e && e->family == e->import_family && V.family.empty(), "Delete: " + V.status);
        V.family = "Imported family that is not mine";
        rename_family(false);
        check(V.status.find("is not one of your families") != std::string::npos, "an import's family cannot be renamed: " + V.status);
        {  // the bulk move that cleared a real families file: with an empty name it asks first, and Cancel writes nothing
          std::vector<uint8_t> f0, f1;
          read_plain(data_dir() + "/model-families.json", f0);
          V.family_name.clear();
          test_confirm = 0;
          size_t other = 1;  // two different names: the same model in two volumes (1caven) is one move, which does not ask
          while (other < L.models.size() && L.models[other].name == L.models[0].name) other++;
          check(other < L.models.size(), "the library has two differently named models for the bulk move");
          move_to_family({L.models[0].name, L.models[std::min(other, L.models.size() - 1)].name});
          test_confirm = -1;
          read_plain(data_dir() + "/model-families.json", f1);
          check(f0 == f1 && V.status == "Nothing moved.", "a bulk move asks first; Cancel leaves model-families.json as it was: " + V.status);
        }
        V.family.clear();
        V.tab = 0;
        walk_from = V.doc.path;
        walk_left = (int)V.shown_models.size();
      } else if (walk_left > 0) {  // Next through every model, one a frame, wrapping back to the start
        step_model(1);
        if (V.status.rfind("Could not open", 0) == 0) walk_failed.push_back(V.status);
        if (--walk_left == 0) {
          check(V.loaded && V.doc.path == walk_from, "Next visits all " + std::to_string(V.shown_models.size()) + " models and wraps back to " + base_of(walk_from));
          printf("models that do not open: %zu\n", walk_failed.size());
          for (auto &s : walk_failed) printf("  %s\n", s.c_str());
          // The progress screen, forced: rescan with no delay and save the first screen it draws.
          busy_after = 0;
          busy_png = selftest + "/busy.png";
          size_t models_before = L.models.size();
          set_library(L.dir);
          busy_after = .25;
          struct stat st;
          check(busy_png.empty() && stat((selftest + "/busy.png").c_str(), &st) == 0 && L.models.size() == models_before,
                "a rescan draws the progress screen (busy.png) and finds the same " + std::to_string(models_before) + " models");
          click(V.r_maps);  // then the Maps list, clicked as a user would
          map_step = frame + 2;
          map_phase = 1;
        }
      } else if (map_step > 0 && frame == map_step) {
        Rect corner = {V.view.x, V.view.y, V.view.w / 2, V.view.h / 2};  // the view's upper left, clear of the Notes box
        if (map_phase++ == 1) {  // the list is up: every loose .mis is in it, and a row click opens that map
          check(V.maps, "a click on Maps shows the maps list");
          std::vector<std::string> files;
          scan_dir(L.dir, 0, files);
          size_t loose = 0;  // loose missions, and those inside zips and volumes
          for (auto &f : files) {
            loose += ends_with_ci(f, ".mis");
            if (ends_with_ci(f, ".zip") || ends_with_ci(f, ".vol"))
              for (auto &e : zip_index(f).entries) loose += ends_with_ci(e.name, ".mis") && e.method != PVOL_PACKED;
          }
          refilter();
          check(L.maps.size() == loose && V.shown_models.size() == loose, "Maps lists every mission (loose or in a zip): " + std::to_string(L.maps.size()) + " of " +
                                                                               std::to_string(loose) + ", in " + std::to_string(L.map_folders.size()) + " folders");
          size_t typed = 0;
          for (auto &m : L.maps) typed += !m.type.empty();
          std::string kind;
          for (auto &m : L.maps) if (kind.empty()) kind = m.type;
          V.model_query = kind;  // the type is searched as the name and folder are
          refilter();
          bool only = !V.shown_models.empty();
          for (int i : V.shown_models) only = only && ulower(L.maps[i].name + " " + L.maps[i].family + " " + L.maps[i].type).find(ulower(kind)) != std::string::npos;
          check(typed > 0 && only && L.maps[V.shown_models[0]].label.find(kind) != std::string::npos,
                std::to_string(typed) + " maps have a .dsc type; a search for \"" + kind + "\" lists " + std::to_string(V.shown_models.size()));
          V.model_query.clear();
          refilter();
          if (loose < 2) plat_post_close();
          else { click(V.r_mrow0); map_step = frame + 3; }  // the click opens the map while the panel draws; the next frame shows it
        } else if (map_phase == 3) {
          std::string first = L.maps[V.shown_models[0]].path;
          check(M.on && M.path == first, "a click on the first row opens it: " + V.status);
          check(V.note_page == "/maps/t1/" && !V.note_subject.empty(), "the note is the map's: " + V.note_page + " " + V.note_subject + " (" + stem_of(first) + ")");
          click_label("Notes");
          map_step = frame + 2;
        } else if (map_phase == 4) {  // typing on a map: W held and a digit move nothing, the text arrives whole
          check(V.notes_open && V.focus == F_NOTE, "Notes opens the note box over the map, focused");
          memcpy(note_eye, V.target, sizeof note_eye);
          note_angles[0] = V.theta; note_angles[1] = V.phi;
          plat_post_key('W', 1);
          plat_post_key('2', 1);
          plat_post_key('2', 0);
          type("Was 1 ok");
          map_step = frame + 4;
        } else if (map_phase == 5) {  // still focused after frames with W held; then Esc blurs and saves
          // the posted W and 2 presses arrive as typed characters too: on Windows after the text (TranslateMessage
          // queues their WM_CHARs behind it), on Linux in order
          check((V.note == "Was 1 okw2" || V.note == "w2Was 1 ok") && !memcmp(note_eye, V.target, sizeof note_eye) && note_angles[0] == V.theta && note_angles[1] == V.phi,
                "typing on a map types (\"" + V.note + "\") and moves nothing");
          plat_post_key('W', 0);
          plat_post_key(KEY_ESCAPE, 1);
          plat_post_key(KEY_ESCAPE, 0);
          map_step = frame + 2;
        } else if (map_phase == 6) {
          J notes;
          std::string err, found;
          read_notes(notes, err);
          for (auto &n : notes.a) if (n.get("page")->s == "/maps/t1/" && n.get("subject")->s == V.note_subject) found = n.get("text")->s;
          check(V.focus == 0 && (found == "Was 1 okw2" || found == "w2Was 1 ok") && V.note_status == "Saved", "Esc saves the map's note (" + V.note_status + err + ")");
          click(V.boxes[F_NOTE]);  // emptied, then Esc: removed
          for (size_t i = u8len(found); i--;) plat_post_char(8);
          plat_post_key(KEY_ESCAPE, 1);
          plat_post_key(KEY_ESCAPE, 0);
          map_step = frame + 2;
        } else if (map_phase == 7) {
          J notes;
          std::string err;
          bool gone = read_notes(notes, err);
          for (auto &n : notes.a) gone = gone && !(n.get("page")->s == "/maps/t1/" && n.get("subject")->s == V.note_subject);
          check(gone && V.note_status == "Note removed", "the emptied map note is removed (" + V.note_status + err + ")");
          click_label("Notes");  // closed again for the rest
          map_step = frame + 2;
        } else if (map_phase == 8) {
          check(!V.notes_open, "Notes closes the box");
          step_model(1);
          check(M.on && M.path == L.maps[V.shown_models[1]].path, "Next opens the next map: " + V.status);
          close_map();
          check(!M.on && V.loaded, "Close map brings the model back");
          click(V.r_models);
          map_step = frame + 2;
        } else if (map_phase == 9) {
          refilter();
          check(V.shown_models.size() == L.models.size() && V.model_query.empty(), "Models lists the models again (" + std::to_string(V.shown_models.size()) + ")");
          const Entry *open = nullptr;
          for (auto &m : L.models) if (m.path == V.doc.path) open = &m;
          check(open && V.note_page == "models/t1" && V.note_subject == open->name, "the note is the open model's: " + V.note_page + " " + V.note_subject);
          click_label("Notes");  // opens the box, focused
          map_step = frame + 2;
        } else if (map_phase == 10) {  // typed lines, then a click on the view blurs the box and saves
          check(V.notes_open && V.focus == F_NOTE, "Notes opens the note box, focused");
          type("first line\rsecond \xc3\xa9");
          click(corner);
          map_step = frame + 2;
        } else if (map_phase == 11) {
          std::vector<uint8_t> b;
          read_plain(data_dir() + "/notes.json", b);
          write_file(selftest + "/notes-after-save.json", b);
          J notes;
          std::string err, found;
          read_notes(notes, err);
          for (auto &n : notes.a) if (n.get("page")->s == "models/t1" && n.get("subject")->s == V.note_subject) found = n.get("text")->s;
          check(V.notes_open && found == "first line\nsecond \xc3\xa9" && V.note_status == "Saved" && V.buttons.count("Notes \xe2\x80\xa2"),
                "a typed note is saved on blur to notes.json (" + V.note_status + err + ")");
          click(V.boxes[F_NOTE]);  // emptied, it is removed
          for (size_t i = u8len(found); i--;) plat_post_char(8);
          click(corner);
          map_step = frame + 2;
        } else if (map_phase == 12) {
          J notes;
          std::string err;
          bool gone = read_notes(notes, err);
          for (auto &n : notes.a) gone = gone && !(n.get("page")->s == "models/t1" && n.get("subject")->s == V.note_subject);
          check(gone && V.note_status == "Note removed" && V.buttons.count("Notes"), "an emptied note is removed (" + V.note_status + err + ")");
          plat_post_close();
        }
      }
    }
    draw_ui(w, h);
    if (!selftest.empty() && frame == (model.empty() ? 12 : 2)) save_view_png(selftest + "/window.png", w, h, true);
    if (!selftest.empty() && !model.empty() && frame == 10) save_view_png(selftest + "/view-window.png", w, h, true);
    if (!selftest.empty() && model.empty() && frame == 25) save_view_png(selftest + "/tags-window.png", w, h, true);  // typed non-ASCII tags
    if (!selftest.empty() && !M.on && frame == 80 && V.preset_open) save_view_png(selftest + "/preset-list-window.png", w, h, true);
    if (!selftest.empty() && !M.on && frame == 36 && V.tab == 3) save_view_png(selftest + "/info-window.png", w, h, true);  // sequences + sounds
    if (!selftest.empty() && !M.on && (frame == 89 || frame == 95) && V.r_anim.w)save_view_png(selftest + "/anim-window-" + std::to_string(frame) + ".png", w, h, true);  // list open, playing
    if (!selftest.empty() && map_phase == 2 && frame == map_step - 1) save_view_png(selftest + "/maps-window.png", w, h, true);  // a row opened
    if (!selftest.empty() && map_phase == 4 && frame == map_step - 1) save_view_png(selftest + "/notes-map-window.png", w, h, true);  // typed on a map
    if (!selftest.empty() && map_phase == 10 && frame == map_step - 1) save_view_png(selftest + "/notes-window.png", w, h, true);  // a note typed
    if (!selftest.empty() && M.on && M.list_open == 1 && frame == 18) save_view_png(selftest + "/map-sky-list.png", w, h, true);  // the Sky list, open
    if (!selftest.empty() && M.on && frame == 26) save_view_png(selftest + "/map-panel-window.png", w, h, true);  // the map panel, Invert X on
    if (!selftest.empty() && model.empty() && frame == 13) {  // the family drop-down, open (drawn again over this frame)
      V.family_open = true;
      draw_ui(w, h);
      save_view_png(selftest + "/family-open.png", w, h, true);
      V.family_open = false;
    }
    plat_swap();    frame++;
  }
  stop_walk();  // release the cursor before the window goes
  set_fullscreen(false);
  if (!selftest.empty()) {  // every tab this run drew: no fixed label was cut (a family name may be)
    std::string cut;
    for (auto &l : V.cut_labels)  // the names a family or list button shows may be long: cut, as the page's selects
      if (l.rfind("Family: ", 0) && l.rfind("Sky: ", 0) && l.rfind("Weather: ", 0) && l.rfind("Terrain: ", 0)) cut += " [" + l + "]";
    check(cut.empty(), "every fixed label fits its button or box" + cut);
  }
  if (!selftest.empty()) printf("frames %d mouse moves %d wheel %d; %s\n", frame, moves, wheels, fails ? "FAILED" : "all checks passed");
  note_save();  // notes.js pagehide: a note still being typed
  CFG.kv["thumbnail"] = std::to_string(V.thumb);
  CFG.kv["fov"] = field_value(F_FOV);
  CFG.kv["background"] = field_value(F_BG);
  save_settings();
  plat_close();
  return fails ? 1 : 0;
}

int main(int argc, char **argv) { plat_exit(run(argc, argv)); }
