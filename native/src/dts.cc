// See dts.h. Line-for-line ports keep the Python tools' ordering and edge cases (vertex dedupe per object and
// material, stray vertices from half-valid faces, clamped slices), because GLB parity depends on them.
#include "dts.h"
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>

namespace dts {
namespace {

struct Reader {
  const std::vector<uint8_t> &d;
  size_t at = 0;
  void need(size_t n) { if (at + n > d.size()) throw std::runtime_error("DTS file ends early"); }
  uint32_t u32() { need(4); uint32_t v; memcpy(&v, &d[at], 4); at += 4; return v; }
  int32_t s32() { return (int32_t)u32(); }
  uint16_t u16() { need(2); uint16_t v; memcpy(&v, &d[at], 2); at += 2; return v; }
  int16_t s16() { return (int16_t)u16(); }
  uint8_t u8() { need(1); return d[at++]; }
  float f32() { need(4); float v; memcpy(&v, &d[at], 4); at += 4; return v; }
  void f3(double *o) { for (int i = 0; i < 3; i++) o[i] = f32(); }
  bool tag(const char *s) { size_t n = strlen(s); return at + n <= d.size() && !memcmp(&d[at], s, n); }
  void skip(size_t n) { need(n); at += n; }
};

int64_t as_index(uint32_t v) { return (int64_t)v; }  // Python reads these as unsigned; -1 becomes huge, i.e. invalid

void mesh_read(Reader &r, Mesh &m) {
  r.skip(4);  // PERS
  r.u32();    // chunk size
  r.skip(2);  // class name length
  if (!r.tag("TS::CelAnimMesh")) return;
  r.skip(16);
  uint32_t version = r.u32();
  uint32_t num_verts = r.u32();
  m.verts_per_frame = (int)r.u32();
  uint32_t num_tverts = r.u32(), num_faces = r.u32(), num_frames = r.u32();
  if (version >= 2) r.u32();
  double v2_scale[3] = {0}, v2_origin[3] = {0};
  if (version < 3) { r.f3(v2_scale); r.f3(v2_origin); }
  r.f32();  // radius
  r.need((size_t)num_verts * 4);
  m.packed.assign(r.d.begin() + r.at, r.d.begin() + r.at + (size_t)num_verts * 4);
  r.at += (size_t)num_verts * 4;
  m.uvs.resize((size_t)num_tverts * 2);
  for (auto &v : m.uvs) v = r.f32();
  m.faces.resize(num_faces);
  for (auto &f : m.faces) {
    for (int i = 0; i < 3; i++) { f.v[i] = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX); f.t[i] = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX); }
    f.material = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
  }
  m.frames.resize(num_frames);
  for (auto &fr : m.frames) {
    fr.first_vert = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
    if (version >= 3) { r.f3(fr.scale); r.f3(fr.origin); }
    else { memcpy(fr.scale, v2_scale, sizeof v2_scale); memcpy(fr.origin, v2_origin, sizeof v2_origin); }
  }
  m.ok = true;
}

std::string cstr(const uint8_t *p, size_t n) {
  size_t len = 0;
  while (len < n && p[len]) len++;
  return std::string((const char *)p, len);
}

typedef std::array<std::array<double, 4>, 4> M4;

M4 identity() { M4 m{}; for (int i = 0; i < 4; i++) m[i][i] = 1; return m; }
M4 mul(const M4 &a, const M4 &b) {
  M4 c{};
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) {
      double s = 0;
      for (int k = 0; k < 4; k++) s += a[i][k] * b[k][j];
      c[i][j] = s;
    }
  return c;
}
// tools/export_model.get_matrix_from_quat_trans: raw Quat16 / 32767, normalised, scale per column.
M4 quat_matrix(double rx, double ry, double rz, double rw, const double *t, const double *s) {
  double qx = rx / 32767.0, qy = ry / 32767.0, qz = rz / 32767.0, qw = rw / 32767.0;
  double nn = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  if (nn < 1e-6) { qx = qy = qz = 0; qw = 1; } else { qx /= nn; qy /= nn; qz /= nn; qw /= nn; }
  double x2 = qx + qx, y2 = qy + qy, z2 = qz + qz, xx = qx * x2, xy = qx * y2, xz = qx * z2;
  double yy = qy * y2, yz = qy * z2, zz = qz * z2, wx = qw * x2, wy = qw * y2, wz = qw * z2;
  double r[3][3] = {{1 - (yy + zz), xy - wz, xz + wy}, {xy + wz, 1 - (xx + zz), yz - wx}, {xz - wy, yz + wx, 1 - (xx + yy)}};
  M4 m{};
  for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) m[i][j] = r[i][j] * s[j]; m[i][3] = t[i]; }
  m[3][3] = 1;
  return m;
}
// DarkStar multiplies row vectors, so every shape rotation acts transposed (export_model.transpose_rotation_in_4x4).
M4 transpose_rotation(const M4 &m) {
  M4 o = m;
  for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i][j] = m[j][i];
  return o;
}
void apply(const M4 &m, const double *v, double *o) {
  for (int i = 0; i < 3; i++) o[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3];
}
std::string lower(std::string s) { for (auto &c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; }
std::string strip(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && strchr(" \t\n\r\x0b\x0c", s[a])) a++;
  while (b > a && strchr(" \t\n\r\x0b\x0c", s[b - 1])) b--;
  return s.substr(a, b - a);
}
// ntpath.splitext: the extension starts at the last dot after the last separator, unless only dots precede it.
std::string splitext_base(const std::string &p) {
  size_t sep = p.find_last_of("\\/");
  size_t start = sep == std::string::npos ? 0 : sep + 1;
  size_t dot = p.rfind('.');
  if (dot == std::string::npos || dot < start) return p;
  for (size_t i = start; i < dot; i++) if (p[i] != '.') return p.substr(0, dot);
  return p;
}
// Python's bytes.decode('utf-8', 'ignore'): drop bytes that are not valid UTF-8.
std::string utf8_ignore(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    bool ok = n && i + n <= s.size();
    for (int k = 1; ok && k < n; k++) ok = ((unsigned char)s[i + k] >> 6) == 2;
    if (ok) { o.append(s, i, n); i += n; } else i++;
  }
  return o;
}
}  // namespace

Shape parse(const std::vector<uint8_t> &data) {
  Reader r{data};
  Shape s;
  if (!r.tag("PERS")) throw std::runtime_error("Not a DTS file (no PERS header)");
  r.skip(4);
  r.u32();
  uint16_t cls = r.u16();
  r.need(cls);
  if (std::string((const char *)&data[r.at], cls) != "TS::Shape") throw std::runtime_error("Not a TS::Shape");
  r.skip((cls + 1) & ~1);
  int v = s.version = (int)r.u32();
  uint32_t num_nodes = r.u32(), num_seq = r.u32(), num_sub = r.u32(), num_keys = r.u32(), num_tf = r.u32(),
           num_names = r.u32(), num_objects = r.u32(), num_details = r.u32(), num_meshes = r.u32();
  uint32_t num_transitions = v >= 2 ? r.u32() : 0, num_triggers = v >= 4 ? r.u32() : 0;
  if (num_nodes > 1u << 20 || num_meshes > 1u << 20 || num_keys > 1u << 24 || num_tf > 1u << 24)
    throw std::runtime_error("DTS counts are implausible");
  r.f32();
  double tmp[3];
  r.f3(tmp);
  if (v >= 8) { r.f3(tmp); r.f3(tmp); }
  s.nodes.resize(num_nodes);
  for (auto &n : s.nodes) {
    if (v >= 8) { n.name = r.u16(); n.parent = r.s16(); n.num_sub = r.u16(); n.first_sub = r.u16(); n.transform = r.u16(); }
    else { n.name = r.s32(); n.parent = r.s32(); n.num_sub = r.s32(); n.first_sub = r.s32(); n.transform = r.s32(); }
    if (v == 7) n.name = (int)std::min<int64_t>(as_index((uint32_t)n.name), INT32_MAX);
  }
  s.sequences.resize(num_seq);
  for (auto &q : s.sequences) {
    q.name = r.s32(); q.cyclic = r.s32(); q.duration = r.f32(); q.priority = r.s32();
    q.first_trigger = q.num_triggers = q.num_ifl = q.first_ifl = 0;
    if (v >= 4) { q.first_trigger = r.s32(); q.num_triggers = r.s32(); }
    if (v >= 5) { q.num_ifl = r.s32(); q.first_ifl = r.s32(); }
  }
  s.subs.resize(num_sub);
  for (auto &q : s.subs) {
    if (v >= 8) { q.sequence = r.u16(); q.num_keys = r.u16(); q.first_key = r.u16(); }
    else { q.sequence = r.s32(); q.num_keys = r.s32(); q.first_key = r.s32(); }
  }
  s.keys.resize(num_keys);
  for (auto &k : s.keys) {
    k.position = r.f32();
    int mat = 0;
    if (v == 9) {
      k.key = r.u32();
      int material = r.u16(), flags = r.u8() & 15;
      r.u8();
      if (k.key > 1048575) throw std::runtime_error("DTS v9 keyframe value out of range");
      k.material_slot = material;
      k.mat_index = (material & 0xfff);
      for (int bit = 0; bit < 4; bit++) if (flags & (1 << bit)) k.mat_index |= 0x8000 >> bit;
      continue;
    }
    if (v == 7) { k.key = r.u32(); mat = (int)r.u32(); }
    else if (v >= 8) { k.key = r.u16(); mat = r.u16(); }
    else if (v < 3) { k.key = (uint32_t)r.s32(); mat = 0; }
    else { k.key = (uint32_t)r.s32(); mat = r.s32(); }
    // Versions 3-7 keep the visible, visibility, material and frame flags in bits 31-28; the engine moves them to
    // 0x8000-0x1000 on load (ts_shape.cpp, V7Keyframe into Keyframe). Without this a station's hulk shows at rest.
    k.mat_index = v >= 3 && v <= 7 ? (int)(((uint32_t)mat & 0xfff) | (((uint32_t)mat >> 16) & 0xf000)) : mat;
    k.material_slot = mat & 0xfff;
  }
  s.transforms.resize(num_tf);
  for (auto &t : s.transforms) {
    if (v < 7) { t.q.x = r.f32() * 32767.0; t.q.y = r.f32() * 32767.0; t.q.z = r.f32() * 32767.0; t.q.w = r.f32() * 32767.0; }
    else { t.q.x = r.s16(); t.q.y = r.s16(); t.q.z = r.s16(); t.q.w = r.s16(); }
    r.f3(t.t);
    if (v <= 7) r.f3(t.s); else t.s[0] = t.s[1] = t.s[2] = 1;
  }
  s.names.resize(num_names);
  for (auto &n : s.names) { r.need(24); n = cstr(&data[r.at], 24); r.at += 24; }
  s.objects.resize(num_objects);
  for (auto &o : s.objects) {
    if (v >= 8) {
      o.name = r.s16(); o.flags = r.s16(); o.mesh = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
      o.node = r.s16(); r.u16(); r.f3(o.offset); o.num_sub = r.s16(); o.first_sub = r.s16();
    } else {
      o.name = v == 7 ? r.u16() : r.s16(); o.flags = v == 7 ? r.u16() : r.s16();
      o.mesh = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
      o.node = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
      r.u32(); double rot[9]; for (auto &x : rot) x = r.f32();  // TMat3F flags and rotation (unused)
      r.f3(o.offset);                                           // TMat3F point: the object's offset
      o.num_sub = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
      o.first_sub = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX);
    }
  }
  s.details.resize(num_details);
  for (auto &d : s.details) { d.root = (int)std::min<int64_t>(as_index(r.u32()), INT32_MAX); d.size = r.f32(); }
  if (num_transitions) r.skip((size_t)num_transitions * (v == 7 ? 52 : v >= 8 ? 40 : 60));
  if (num_triggers && v >= 4) r.skip((size_t)num_triggers * 8);
  if (v >= 5) r.u32();
  s.always_node = v >= 6 ? r.s32() : -1;
  s.meshes.resize(num_meshes);
  for (auto &m : s.meshes)
    if (r.tag("PERS")) mesh_read(r, m);  // a missing header leaves this and every later mesh unread, like the Python reader
  if (r.at + 4 <= data.size() && r.u32() == 1 && r.tag("PERS")) {
    r.skip(4);
    r.u32();
    uint16_t n = r.u16();
    r.need(n);
    std::string name((const char *)&data[r.at], n);
    r.skip((n + 1) & ~1);
    if (name == "TS::MaterialList") {
      uint32_t mv = r.u32();
      r.u32();
      uint32_t count = r.u32();
      if (count > 1u << 16) throw std::runtime_error("DTS material count is implausible");
      for (uint32_t i = 0; i < count; i++) {
        Material m;
        m.flags = r.u32(); r.f32(); r.u32(); r.skip(4);
        size_t len = mv == 1 ? 16 : mv >= 2 ? 32 : 0;
        r.need(len);
        m.map_file = utf8_ignore(cstr(&data[r.at], len));
        r.at += len;
        if (mv >= 3) { r.u32(); r.f32(); r.f32(); }
        if (mv >= 4) r.u32();
        s.materials.push_back(m);
      }
    }
  }
  return s;
}

namespace {
std::set<int> descendants(const Shape &s, int root) {
  std::set<int> out;
  if (root < 0 || root >= (int)s.nodes.size()) return out;
  std::vector<int> queue{root};
  out.insert(root);
  for (size_t head = 0; head < queue.size(); head++)
    for (int i = 0; i < (int)s.nodes.size(); i++)
      if (s.nodes[i].parent == queue[head] && i != queue[head] && out.insert(i).second) queue.push_back(i);
  return out;
}
template <class T> std::pair<int, int> clamp_slice(const std::vector<T> &v, int first, int count) {
  int n = (int)v.size();
  // Python v[first:first+count] for nonnegative values; negative starts count from the end.
  auto norm = [n](int i) { if (i < 0) i += n; return std::max(0, std::min(n, i)); };
  int a = norm(first), b = norm(first + count);
  return {a, std::max(a, b)};
}
bool initially_visible(const Shape &s, const Object &o) {
  bool shown = !(o.flags & 1);
  int vis = -1;
  for (int i = 0; i < (int)s.sequences.size(); i++)
    if (lower(s.name(s.sequences[i].name)) == "visibility") { vis = i; break; }
  if (vis < 0) return shown;
  auto [a, b] = clamp_slice(s.subs, o.first_sub, o.num_sub);
  for (int i = a; i < b; i++) {
    const SubSequence &sub = s.subs[i];
    if (sub.sequence == vis && sub.num_keys && sub.first_key >= 0 && sub.first_key < (int)s.keys.size()) {
      const Keyframe &k = s.keys[sub.first_key];
      if (k.mat_index & 0x4000) shown = k.mat_index & 0x8000;
    }
  }
  return shown;
}
void unpack(const Mesh &m, int index, const Frame &f, double *o) {
  const uint8_t *p = &m.packed[(size_t)index * 4];
  for (int i = 0; i < 3; i++) o[i] = p[i] * f.scale[i] + f.origin[i];
}
std::vector<std::string> slot_names(const Shape &s) {
  std::vector<std::string> out;
  for (size_t i = 0; i < s.materials.size(); i++) {
    std::string f = strip(s.materials[i].map_file);
    out.push_back(f.empty() ? "[Slot " + std::to_string(i) + ": No Texture Specified]" : splitext_base(f) + ".png");
  }
  return out;
}
}  // namespace

Model preview(const Shape &s) {
  Model out;
  // Deployed and powered as in play; each node takes its pose from the first of these that animates it.
  std::vector<std::pair<int, bool>> pose;
  static const std::pair<const char *, bool> preferred[] = {{"activation", true}, {"deploy", true}, {"power", true}, {"root", false}, {"ambient", false}, {"idle", false}};
  if (!s.sequences.empty()) {
    bool found = false;
    for (auto &[name, last] : preferred)
      for (int i = 0; i < (int)s.sequences.size(); i++) {
        int n = s.sequences[i].name;
        if (n < 0 || n >= (int)s.names.size()) continue;
        if (strip(lower(utf8_ignore(s.names[n]))) == name) { pose.push_back({i, last && !s.sequences[i].cyclic}); found = true; break; }
      }
    if (!found) pose.push_back({0, false});
  }
  std::map<int, M4> cache;
  std::function<M4(int)> world = [&](int index) -> M4 {
    if (index < 0 || index >= (int)s.nodes.size()) return identity();
    auto hit = cache.find(index);
    if (hit != cache.end()) return hit->second;
    const Node &n = s.nodes[index];
    double q[4] = {0, 0, 0, 32767}, t[3] = {0, 0, 0}, sc[3] = {1, 1, 1};
    bool animated = false;
    for (auto &[seq, last] : pose) {
      if (animated) break;
      if (seq < 0 || seq >= (int)s.sequences.size()) continue;
      for (int i = 0; i < n.num_sub; i++) {
        int abs = n.first_sub + i;
        if (abs < 0 || abs >= (int)s.subs.size()) continue;
        const SubSequence &sub = s.subs[abs];
        if (sub.sequence != seq || sub.num_keys <= 0) continue;
        int k = sub.first_key + (last ? sub.num_keys - 1 : 0);
        if (k < 0 || k >= (int)s.keys.size()) continue;
        if (s.keys[k].key >= s.transforms.size()) continue;
        const Transform &tf = s.transforms[s.keys[k].key];
        q[0] = std::trunc(tf.q.x); q[1] = std::trunc(tf.q.y); q[2] = std::trunc(tf.q.z); q[3] = std::trunc(tf.q.w);
        memcpy(t, tf.t, sizeof t); memcpy(sc, tf.s, sizeof sc);
        animated = true;
        break;
      }
    }
    if (!animated && n.transform >= 0 && n.transform < (int)s.transforms.size()) {
      const Transform &tf = s.transforms[n.transform];
      q[0] = std::trunc(tf.q.x); q[1] = std::trunc(tf.q.y); q[2] = std::trunc(tf.q.z); q[3] = std::trunc(tf.q.w);
      memcpy(t, tf.t, sizeof t); memcpy(sc, tf.s, sizeof sc);
    }
    M4 local = transpose_rotation(quat_matrix(q[0], q[1], q[2], q[3], t, sc));
    M4 result = (n.parent == -1 || n.parent == index) ? local : mul(world(n.parent), local);
    return cache[index] = result;
  };
  // Z-up to Y-up: int() of +-0.7071 * 32767, as the exporter computes it.
  double zero[3] = {0, 0, 0}, one[3] = {1, 1, 1};
  M4 root = quat_matrix(std::trunc(-0.70710678118 * 32767.0), 0, 0, std::trunc(0.70710678118 * 32767.0), zero, one);
  M4 inverse_bounds = identity();  // only the root's offset is removed; the engine draws its rotation
  if (!s.nodes.empty() && s.nodes[0].transform >= 0 && s.nodes[0].transform < (int)s.transforms.size())
    for (int i = 0; i < 3; i++) inverse_bounds[i][3] = -s.transforms[s.nodes[0].transform].t[i];
  std::set<int> selected;
  if (!s.details.empty()) {
    const Detail *target = &s.details[0];
    for (size_t i = 1; i < s.details.size(); i++) if (s.details[i].size > target->size) target = &s.details[i];
    if (target->root < (int)s.nodes.size()) selected = descendants(s, target->root);
    if (selected.empty()) for (int i = 0; i < (int)s.nodes.size(); i++) selected.insert(i);
  } else {
    for (int i = 0; i < (int)s.nodes.size(); i++) selected.insert(i);
  }
  if (s.nodes.empty()) throw std::runtime_error("No nodes in shape");
  out.material_textures = slot_names(s);
  for (auto &m : s.materials) out.material_flags.push_back(m.flags);
  for (const Object &o : s.objects) {
    if (!selected.count(o.node) || o.mesh < 0 || o.mesh >= (int)s.meshes.size()) continue;
    if (!initially_visible(s, o)) continue;  // muzzle flashes, destroyed hulks
    const Mesh &m = s.meshes[o.mesh];
    if (!m.ok || m.faces.empty() || m.packed.empty() || m.uvs.empty() || m.frames.empty()) continue;
    M4 effective = mul(mul(root, mul(inverse_bounds, world(o.node))), [&] { M4 t = identity(); for (int i = 0; i < 3; i++) t[i][3] = o.offset[i]; return t; }());
    std::vector<int> order;
    std::map<int, std::vector<const Face *>> by_material;
    for (const Face &f : m.faces) { if (!by_material.count(f.material)) order.push_back(f.material); by_material[f.material].push_back(&f); }
    for (int material : order) {
      int slot = material;
      if (out.material_textures.empty() && material > 0) continue;
      if (!out.material_textures.empty() && material >= (int)out.material_textures.size()) slot = 0;
      size_t start = out.indices.size(), base = out.vertices.size() / 3;
      std::vector<double> verts;
      std::vector<double> uvs;
      std::map<std::pair<int, int>, uint32_t> seen;
      int tris = 0;
      for (const Face *f : by_material[material]) {
        uint32_t corner[3];
        int n = 0;
        for (int c = 0; c < 3; c++) {
          int vi = f->v[c], ti = f->t[c];
          if (vi < 0 || vi >= m.num_verts() || ti < 0 || ti >= (int)m.uvs.size() / 2) break;  // earlier corners stay, as in the exporter
          auto it = seen.find({vi, ti});
          if (it == seen.end()) {
            double p[3], w[3];
            unpack(m, vi, m.frames[0], p);
            apply(effective, p, w);
            it = seen.emplace(std::make_pair(vi, ti), (uint32_t)(verts.size() / 3)).first;
            verts.insert(verts.end(), w, w + 3);
            uvs.push_back(m.uvs[ti * 2]); uvs.push_back(m.uvs[ti * 2 + 1]);
          }
          corner[n++] = (uint32_t)base + it->second;
        }
        if (n == 3) { out.indices.insert(out.indices.end(), corner, corner + 3); tris++; }
      }
      if (tris) {
        out.vertices.insert(out.vertices.end(), verts.begin(), verts.end());
        out.uvs.insert(out.uvs.end(), uvs.begin(), uvs.end());
        out.groups.push_back({(int)start, tris * 3, slot});
      }
    }
  }
  return out;
}

namespace {
typedef std::vector<const Keyframe *> Track;
Track track(const Shape &s, int first_sub, int num_sub, int sequence) {
  auto [a, b] = clamp_slice(s.subs, first_sub, num_sub);
  for (int i = a; i < b; i++)
    if (s.subs[i].sequence == sequence) {
      auto [ka, kb] = clamp_slice(s.keys, s.subs[i].first_key, s.subs[i].num_keys);
      Track keys;
      for (int k = ka; k < kb; k++) {
        double p = s.keys[k].position;
        if (!std::isfinite(p) || p < 0 || p > 1) throw std::runtime_error("Invalid DTS animation key time");
        keys.push_back(&s.keys[k]);
      }
      std::stable_sort(keys.begin(), keys.end(), [](const Keyframe *x, const Keyframe *y) { return x->position < y->position; });
      return keys;
    }
  return {};
}
// Previous/next keys with native cyclic wrap and clamping (animate_t1._keys).
void bracket(const Track &keys, double position, bool loop, const Keyframe *&a, const Keyframe *&b, double &weight) {
  const Keyframe *before = nullptr, *after = nullptr;
  for (auto *k : keys) { if (k->position <= position) before = k; else if (!after) after = k; }
  a = before ? before : (loop ? keys.back() : keys.front());
  b = after ? after : (loop ? keys.front() : keys.back());
  double ta = a->position, tb = b->position;
  if (loop && !before) ta -= 1;
  if (loop && !after) tb += 1;
  weight = tb > ta ? (position - ta) / (tb - ta) : 0;
  weight = std::min(1.0, std::max(0.0, weight));
}
void unit_quat(const Transform &t, double *q) {
  double v[4] = {t.q.x, t.q.y, t.q.z, t.q.w}, n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
  if (n > 1e-8) for (int i = 0; i < 4; i++) q[i] = v[i] / n;
  else { q[0] = q[1] = q[2] = 0; q[3] = 1; }
}
M4 blend(const Transform &a, const Transform &b, double w) {
  double qa[4], qb[4], q[4];
  unit_quat(a, qa); unit_quat(b, qb);
  double dot = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
  if (dot < 0) { for (auto &x : qb) x = -x; dot = -dot; }
  if (dot > .9995) for (int i = 0; i < 4; i++) q[i] = qa[i] + w * (qb[i] - qa[i]);
  else {
    double angle = std::acos(std::min(1.0, dot)), sa = std::sin(angle);
    for (int i = 0; i < 4; i++) q[i] = (std::sin((1 - w) * angle) * qa[i] + std::sin(w * angle) * qb[i]) / sa;
  }
  double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
  double t[3], sc[3];
  for (int i = 0; i < 3; i++) { t[i] = a.t[i] * (1 - w) + b.t[i] * w; sc[i] = a.s[i] * (1 - w) + b.s[i] * w; }
  return transpose_rotation(quat_matrix(q[0] / n * 32767, q[1] / n * 32767, q[2] / n * 32767, q[3] / n * 32767, t, sc));
}
std::string cp1252(const std::string &s) {  // ponytail: Latin-1 for 0x80-0x9F too; T1 sequence names are ASCII
  std::string o;
  for (unsigned char c : s) { if (c < 0x80) o += c; else { o += (char)(0xc0 | c >> 6); o += (char)(0x80 | (c & 63)); } }
  return o;
}
}  // namespace

Model animated(const Shape &s, const Model &pre, const std::string &only) {
  Model out = pre;
  if (s.nodes.empty() || s.meshes.empty()) throw std::runtime_error("Invalid T1 DTS animation source");
  if (s.sequences.empty()) return out;
  std::set<int> selected;
  for (int i = 0; i < (int)s.nodes.size(); i++) selected.insert(i);
  if (!s.details.empty()) {
    const Detail *d = &s.details[0];
    for (auto &x : s.details) if (x.size > d->size) d = &x;
    selected = descendants(s, d->root);
  }
  if (s.always_node >= 0) for (int i : descendants(s, s.always_node)) selected.insert(i);
  std::vector<const Object *> objects;
  for (auto &o : s.objects) if (selected.count(o.node) && o.mesh >= 0 && o.mesh < (int)s.meshes.size()) objects.push_back(&o);
  std::map<const Object *, bool> at_rest;
  for (auto *o : objects) at_rest[o] = initially_visible(s, *o);
  std::vector<std::pair<const Object *, int>> bindings;
  std::vector<double> uvs;
  std::vector<uint32_t> indices;
  std::vector<Group> groups;
  for (auto *o : objects) {
    const Mesh &m = s.meshes[o->mesh];
    std::vector<int> order;
    std::map<int, std::vector<const Face *>> by_material;
    for (const Face &f : m.faces) { if (!by_material.count(f.material)) order.push_back(f.material); by_material[f.material].push_back(&f); }
    for (int material : order) {
      std::map<std::pair<int, int>, uint32_t> pairs;
      size_t start = indices.size();
      for (const Face *f : by_material[material])
        for (int c = 0; c < 3; c++) {
          int vi = f->v[c], ti = f->t[c];
          if (vi < 0 || vi >= m.verts_per_frame || ti < 0 || ti >= (int)m.uvs.size() / 2)
            throw std::runtime_error("DTS animation mesh vertex/UV index outside frame");
          auto it = pairs.find({vi, ti});
          if (it == pairs.end()) {
            it = pairs.emplace(std::make_pair(vi, ti), (uint32_t)bindings.size()).first;
            bindings.push_back({o, vi});
            uvs.push_back(m.uvs[ti * 2]); uvs.push_back(m.uvs[ti * 2 + 1]);
          }
          indices.push_back(it->second);
        }
      if (indices.size() > start)
        groups.push_back({(int)start, (int)(indices.size() - start), material < (int)pre.material_textures.size() ? material : 0});
    }
  }
  if (bindings.empty()) throw std::runtime_error("T1 animation source has no selected render geometry");
  M4 conversion = identity();
  conversion[1][1] = 0; conversion[1][2] = 1; conversion[2][1] = -1; conversion[2][2] = 0;
  M4 recentre = identity();
  for (int i = 0; i < 3; i++) recentre[i][3] = -s.transforms.at(s.nodes[0].transform).t[i];
  conversion = mul(conversion, recentre);

  size_t total = 0;
  for (int si = 0; si < (int)s.sequences.size(); si++) {
    const Sequence &seq = s.sequences[si];
    std::string title = cp1252(s.name(seq.name));
    if (!only.empty() && lower(title) != lower(only)) continue;
    double duration = seq.duration;
    if (!std::isfinite(duration) || duration < 0 || duration > 600) { out.unsupported.push_back(title + ": Invalid DTS sequence duration"); continue; }
    std::vector<Track> node_tracks;
    std::map<const Object *, Track> object_tracks;
    try {
      for (auto &n : s.nodes) node_tracks.push_back(track(s, n.first_sub, n.num_sub, si));
      for (auto *o : objects) object_tracks[o] = track(s, o->first_sub, o->num_sub, si);
    } catch (const std::exception &e) {
      out.unsupported.push_back(title + ": " + e.what());
      continue;
    }
    int count = std::max(1, (int)std::ceil(duration * 30));
    std::set<double> positions;
    if (duration) for (int i = 0; i <= count; i++) positions.insert((double)i / count);
    else positions.insert(0.);
    for (auto &t : node_tracks) for (auto *k : t) positions.insert(k->position);
    for (auto &[o, t] : object_tracks) for (auto *k : t) positions.insert(k->position);
    // Keep discrete cel/visibility switches: a sample 0.1 ms before each object key.
    for (auto &[o, t] : object_tracks) for (auto *k : t) if (k->position) positions.insert(std::max(0.0, k->position - 1e-4 / std::max(duration, 1e-4)));
    Clip clip;
    clip.name = title; clip.duration = duration; clip.loop = seq.cyclic != 0;
    std::vector<double> pos;
    if (duration) {
      std::set<float> times;  // glTF inputs are float32: merge times that quantise together
      for (double p : positions) times.insert((float)(p * duration));
      for (float t : times) { clip.times.push_back(t); pos.push_back(t / duration); }
    } else { clip.times.push_back(0.f); pos.push_back(0.); }
    total += pos.size() * bindings.size();
    if (total > 12000000) throw std::runtime_error("T1 animation exceeds 12 million baked vertex samples");
    for (double p : pos) {
      std::map<int, M4> worlds;
      std::map<int, bool> visible;
      std::set<int> visiting;
      std::function<M4(int)> world = [&](int index) -> M4 {
        auto hit = worlds.find(index);
        if (hit != worlds.end()) return hit->second;
        if (visiting.count(index)) throw std::runtime_error("Cyclic DTS node hierarchy");
        visiting.insert(index);
        const Node &n = s.nodes.at(index);
        const Track &keys = node_tracks[index];
        bool shown = true;
        M4 local;
        if (!keys.empty()) {
          const Keyframe *a, *b;
          double w;
          bracket(keys, p, clip.loop, a, b, w);
          local = blend(s.transforms.at(a->key), s.transforms.at(b->key), w);
          shown = s.version >= 7 ? (a->mat_index & 0x8000) != 0 : true;
        } else {
          local = blend(s.transforms.at(n.transform), s.transforms.at(n.transform), 0);
        }
        if (n.parent >= 0 && n.parent != index) {
          local = mul(world(n.parent), local);
          shown = shown && visible[n.parent];
        }
        worlds[index] = local; visible[index] = shown;
        visiting.erase(index);
        return local;
      };
      std::map<const Object *, std::vector<double>> transformed;
      for (auto *o : objects) {
        M4 t = mul(conversion, world(o->node));
        for (int i = 0; i < 3; i++) t[i][3] += t[i][0] * o->offset[0] + t[i][1] * o->offset[1] + t[i][2] * o->offset[2];
        const Mesh &m = s.meshes[o->mesh];
        int frame = 0;
        bool shown = at_rest[o];
        const Track &keys = object_tracks[o];
        if (!keys.empty()) {
          const Keyframe *a, *b;
          double w;
          bracket(keys, p, clip.loop, a, b, w);
          if ((a->mat_index & 0x1000) || s.version < 7) frame = (int)a->key;
          if (a->mat_index & 0x4000) shown = (a->mat_index & 0x8000) != 0;
        }
        if (frame < 0 || frame >= (int)m.frames.size()) throw std::runtime_error("DTS cel animation frame outside mesh");
        const Frame &f = m.frames[frame];
        std::vector<double> points((size_t)m.verts_per_frame * 3);
        for (int i = 0; i < m.verts_per_frame; i++) {
          int vi = f.first_vert + i;
          if (vi < 0 || vi >= m.num_verts()) throw std::runtime_error("DTS animation frame vertex outside mesh");
          double v[3];
          unpack(m, vi, f, v);
          if (!shown || !visible[o->node]) for (int k = 0; k < 3; k++) points[i * 3 + k] = t[k][3];  // degenerate keeps visibility in a morph mesh
          else apply(t, v, &points[i * 3]);
        }
        transformed[o] = std::move(points);
      }
      std::vector<double> frame_vertices;
      frame_vertices.reserve(bindings.size() * 3);
      for (auto &[o, vi] : bindings) for (int k = 0; k < 3; k++) frame_vertices.push_back(transformed[o][(size_t)vi * 3 + k]);
      clip.frames.push_back(std::move(frame_vertices));
    }
    for (int sub = seq.first_ifl; sub < seq.first_ifl + seq.num_ifl; sub++) {  // shape.sub_sequences[first:first + n]
      if (sub < 0 || sub >= (int)s.subs.size()) continue;
      std::vector<std::array<double, 3>> keys;
      const SubSequence &q = s.subs[sub];
      for (int k = q.first_key; k < q.first_key + q.num_keys; k++)
        if (k >= 0 && k < (int)s.keys.size()) keys.push_back({(double)(float)s.keys[k].position * duration, (double)s.keys[k].material_slot, (double)s.keys[k].key});
      clip.ifl.push_back(std::move(keys));
    }
    out.clips.push_back(std::move(clip));
  }
  if (!out.clips.empty()) {
    out.vertices = out.clips[0].frames[0];
    out.uvs = uvs; out.indices = indices; out.groups = groups;
  }
  return out;
}

// interiorshape.load_bitstream: ITRs, states, LODs, LOD light states, light states, a NUL-separated name buffer, the
// material list offset and the linked flag (read when present).
Dis read_dis(const std::vector<uint8_t> &dis) {
  Reader r{dis};
  Dis out;
  if (!r.tag("ITRs")) return out;
  r.skip(12);  // ITRs, chunk size, version
  int32_t n = r.s32();
  for (int32_t i = 0; i < n; i++) r.skip(12);
  n = r.s32();
  for (int32_t i = 0; i < n; i++) { Dis::Lod l; l.min_pixels = r.u32(); l.geometry = r.u32(); l.light_state = r.u32(); r.skip(4); out.lods.push_back(l); }
  n = r.s32();
  for (int32_t i = 0; i < n; i++) out.lod_lights.push_back(r.u32());
  n = r.s32();
  for (int32_t i = 0; i < n; i++) r.skip(4);
  n = r.s32();
  r.need(n > 0 ? (size_t)n : 0);
  out.names.assign((const char *)&dis[r.at], n > 0 ? (size_t)n : 0);
  r.at += out.names.size();
  if (r.at + 5 <= dis.size()) { r.skip(4); out.linked = r.u8() != 0; }
  return out;
}

// dig.load_bitstream
Dig read_dig(const std::vector<uint8_t> &dig) {
  Dig out;
  Reader g{dig};
  if (!g.tag("PERS")) return out;
  g.skip(10);
  if (!g.tag("ITRGeometry")) return out;
  g.skip(11 + 1 + 4);  // name, NUL, chunk size
  out.build = g.u32();
  g.skip(4);  // texture scale
  for (auto &b : out.box) b = (float)g.f32();
  int32_t n[9];
  for (auto &x : n) x = g.s32();
  for (int32_t i = 0; i < n[0]; i++) {
    DigSurface s;
    s.flags = g.u8();
    s.mats = g.u8(); s.tsx = g.u8(); s.tsy = g.u8(); s.tox = g.u8(); s.toy = g.u8();
    s.plane = g.u16();
    s.vert_id = g.s32();
    g.skip(4);
    s.num_verts = g.u8();
    g.skip(3);
    out.surfaces.push_back(s);
  }
  for (int32_t i = 0; i < n[1]; i++) {  // BSP nodes: plane, front, back, fill
    Dig::Node node;
    node.plane = (int16_t)g.u16(); node.front = (int16_t)g.u16(); node.back = (int16_t)g.u16();
    g.skip(2);
    out.nodes.push_back(node);
  }
  out.solid = std::max(n[2], 0);
  g.skip((size_t)out.solid * 12);
  for (int32_t i = 0; i < n[3]; i++) {  // empty leaves: flags:1 + PVS count:15, surface count, PVS index, ...
    uint16_t head = g.u16();
    g.skip(2);
    uint32_t pvs = g.u32();
    g.skip(36);
    out.empty.emplace_back((uint16_t)(head >> 1), pvs);
  }
  for (int32_t i = 0; i < n[4]; i++) out.bits.push_back(g.u8());
  for (int32_t i = 0; i < n[5]; i++) { int a = g.u16(); out.verts.emplace_back(a, g.u16()); }
  for (int32_t i = 0; i < n[6]; i++) { std::array<double, 3> v; for (auto &x : v) x = g.f32(); out.p3.push_back(v); }
  for (int32_t i = 0; i < n[7]; i++) { std::array<double, 2> v; for (auto &x : v) x = g.f32(); out.p2.push_back(v); }
  for (int32_t i = 0; i < n[8]; i++) { std::array<float, 4> v; for (auto &x : v) x = g.f32(); out.planes.push_back(v); }
  out.mip = g.s32();
  return out;
}

// tools/export_interior.py main() with interior_module's DIS/DIG/DML readers.
Model interior(const std::vector<uint8_t> &dis, const std::function<bool(const std::string &, std::vector<uint8_t> &)> &read_named,
               const std::function<bool(const std::string &, int *, int *)> &texture_size) {
  auto fail = [](const std::string &s) { throw std::runtime_error(s); };
  Dis shape = read_dis(dis);
  const std::string &names = shape.names;
  std::vector<std::string> list;  // name_buffer.split(b'\0')
  for (size_t s = 0;;) {
    size_t e = names.find('\0', s);
    list.push_back(names.substr(s, e == std::string::npos ? std::string::npos : e - s));
    if (e == std::string::npos) break;
    s = e + 1;
  }
  auto ends3 = [](const std::string &s, const char *ext) {  // name[-3:].lower() == ext
    if (s.size() < 3) return false;
    for (int i = 0; i < 3; i++) if (tolower((unsigned char)s[s.size() - 3 + i]) != ext[i]) return false;
    return true;
  };
  std::string dml_name, first_dig;
  bool have_dml = false, have_dig = false;
  for (auto &s : list) {
    if (!have_dml && ends3(s, "dml")) { dml_name = s; have_dml = true; }
    if (!have_dig && ends3(s, "dig")) { first_dig = s; have_dig = true; }
  }
  if (!have_dml) fail("this DIS does not reference a DML file");
  std::vector<uint8_t> dml;
  if (!read_named(dml_name, dml)) fail("DML file '" + dml_name + "' not found");
  // dml.load_binary: PERS, size, version guess, TS::MaterialList, version, details, materials; 32-byte names
  std::vector<std::string> slots;
  std::map<std::string, std::pair<int, int>> sizes;
  if (dml.size() >= 26 && !memcmp(dml.data(), "PERS", 4) && !memcmp(&dml[10], "TS::MaterialList", 16)) {
    Reader m{dml};
    m.at = 26;
    int32_t version = m.s32(), details = m.s32(), mats = m.s32();
    for (int64_t i = 0; i < (int64_t)mats * details; i++) {
      if (version <= 1) break;  // ponytail: Python prints and leaves an empty record (name None, which then fails)
      m.skip(8);
      int32_t index = m.s32();
      m.skip(4);
      m.need(32);
      std::string name((const char *)&dml[m.at], strnlen((const char *)&dml[m.at], 32));
      m.at += 32;
      if (version > 2) m.skip(12);
      if (version > 3) m.skip(4);
      bool blank = name.find_first_not_of(" \t\n\r\v\f") == std::string::npos;
      if (blank) { slots.push_back("[Slot " + std::to_string(index) + ": No Texture Specified in DML]"); continue; }
      // os.path.splitext: the last dot that is not part of the name's leading dots
      size_t sep = name.find_last_of("/\\"), b = sep == std::string::npos ? 0 : sep + 1, lead = b;
      while (lead < name.size() && name[lead] == '.') lead++;
      size_t dot = name.rfind('.');
      std::string base = dot != std::string::npos && dot >= lead && dot > b ? name.substr(0, dot) : name;
      std::string png = base + ".png";
      slots.push_back(png);
      int w = 256, h = 256;
      if (!texture_size(png, &w, &h)) w = h = 256;
      sizes[png] = {w, h};
    }
  }
  // LOD: the largest min_pixels, if the name at its offset is a .dig; else the first DIG named
  std::string dig_name;
  bool chosen = false;
  int32_t best = -1;
  for (auto &lod : shape.lods) {
    int32_t min_pixels = (int32_t)lod.min_pixels, offset = (int32_t)lod.geometry;
    if (min_pixels <= best) continue;
    best = min_pixels;
    int64_t start = offset < 0 ? std::max<int64_t>(0, (int64_t)names.size() + offset) : offset;
    if (start > (int64_t)names.size()) continue;
    size_t end = names.find('\0', (size_t)start);
    if (end == std::string::npos) continue;
    std::string s = names.substr((size_t)start, end - (size_t)start);
    if (s.size() >= 4 && s[s.size() - 4] == '.' && ends3(s, "dig")) { dig_name = s; chosen = true; }
  }
  if (!chosen) {
    if (!have_dig) fail("no DIG file to process in this DIS");
    dig_name = first_dig;
  }
  std::vector<uint8_t> dig;
  if (!read_named(dig_name, dig)) fail("DIG file '" + dig_name + "' not found");
  Dig geometry = read_dig(dig);
  const auto &surfaces = geometry.surfaces;
  const auto &verts = geometry.verts;
  const auto &p3 = geometry.p3;
  const auto &p2 = geometry.p2;
  int32_t mip = geometry.mip;
  if (mip < 0 || mip > 24) fail("DIG highest mip level out of range");
  // export_interior: root rotation X -90, the matrix product in Python's order (so -0.0 and rounding match)
  double rad = -90.0 * (M_PI / 180.0), c = cos(rad), s = sin(rad);
  const double mtx[3][4] = {{1, 0, 0, 0}, {0, c, -s, 0}, {0, s, c, 0}};
  Model out;
  out.material_textures = slots;
  uint32_t offset = 0;
  for (auto &sf : surfaces) {
    int mat = sf.mats == 255 ? 0 : sf.mats;
    if (mat >= (int)slots.size()) mat = 0;
    if (slots.empty()) fail("DML has no materials");
    const std::string &tex = slots[mat];
    int w = 256, h = 256;
    if (tex.rfind("[Slot", 0) != 0 && sizes.count(tex)) { w = sizes[tex].first; h = sizes[tex].second; }
    if (sf.num_verts < 3) continue;
    if (sf.vert_id < 0 || (size_t)sf.vert_id + sf.num_verts > verts.size()) fail("DIG surface vertices out of range");
    int start = (int)out.indices.size();
    for (int i = 0; i < sf.num_verts; i++) {
      auto [pi, ti] = verts[sf.vert_id + i];
      if (pi >= (int)p3.size() || ti >= (int)p2.size()) fail("DIG vertex index out of range");
      const auto &v = p3[pi];
      for (int k = 0; k < 3; k++) out.vertices.push_back(mtx[k][0] * v[0] + mtx[k][1] * v[1] + mtx[k][2] * v[2] + mtx[k][3]);
      out.uvs.push_back((p2[ti][0] * (double)((sf.tsx + 1) << mip) + sf.tox) / w);
      out.uvs.push_back((p2[ti][1] * (double)((sf.tsy + 1) << mip) + sf.toy) / h);
    }
    for (int i = 1; i < sf.num_verts - 1; i++) { out.indices.push_back(offset); out.indices.push_back(offset + i); out.indices.push_back(offset + i + 1); }
    out.groups.push_back({start, (sf.num_verts - 2) * 3, mat});
    offset += sf.num_verts;
  }
  return out;
}

}  // namespace dts
