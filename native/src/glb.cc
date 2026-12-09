// See glb.h. Follows tools/glb_exporter.py's T1 branch: unlit double-sided materials, nearest/repeat samplers,
// reversed (clockwise DTS) winding, smooth normals, and baked animation as one-hot sparse morph-target weights.
#include "glb.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb/stb_image.h"
#include "../third_party/stb/stb_image_write.h"

std::string json_string(const std::string &s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if (c < 0x20 || c == 0x7f) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += c;
  }
  return o + "\"";
}

namespace {
std::string num(double v) {
  char b[32];
  snprintf(b, sizeof b, "%.17g", v);
  return b;
}
void png_sink(void *context, void *data, int size) {
  auto *v = (std::vector<uint8_t> *)context;
  v->insert(v->end(), (uint8_t *)data, (uint8_t *)data + size);
}

struct Builder {
  std::vector<uint8_t> bin;
  std::vector<std::string> views, accessors;

  int view(const void *raw, size_t n, int target = 0) {
    bin.resize((bin.size() + 3) & ~(size_t)3, 0);
    std::string e = "{\"buffer\":0,\"byteOffset\":" + std::to_string(bin.size()) + ",\"byteLength\":" + std::to_string(n);
    if (target) e += ",\"target\":" + std::to_string(target);
    views.push_back(e + "}");
    bin.insert(bin.end(), (const uint8_t *)raw, (const uint8_t *)raw + n);
    return (int)views.size() - 1;
  }
  static const char *type(int width) { return width == 1 ? "SCALAR" : width == 2 ? "VEC2" : "VEC3"; }
  std::string sparse(const std::vector<std::pair<uint32_t, std::vector<float>>> &nonzero) {
    if (nonzero.empty()) return "";  // an accessor without a bufferView is all zeros
    std::vector<uint8_t> idx;
    bool small = nonzero.back().first < 65536;
    for (auto &[i, v] : nonzero) {
      if (small) { uint16_t s = (uint16_t)i; idx.insert(idx.end(), (uint8_t *)&s, (uint8_t *)&s + 2); }
      else idx.insert(idx.end(), (uint8_t *)&i, (uint8_t *)&i + 4);
    }
    std::vector<float> vals;
    for (auto &[i, v] : nonzero) vals.insert(vals.end(), v.begin(), v.end());
    int iv = view(idx.data(), idx.size()), vv = view(vals.data(), vals.size() * 4);
    return ",\"sparse\":{\"count\":" + std::to_string(nonzero.size()) + ",\"indices\":{\"bufferView\":" + std::to_string(iv) +
           ",\"componentType\":" + (small ? "5123" : "5125") + "},\"values\":{\"bufferView\":" + std::to_string(vv) + "}}";
  }
  // values are doubles (as in the Python exporter) packed as float32; bounds use the doubles.
  int floats(const std::vector<double> &values, int width, int target = 0, bool bounds = false, bool use_sparse = false) {
    size_t count = values.size() / width;
    std::string e = "{\"componentType\":5126,\"count\":" + std::to_string(count) + ",\"type\":\"" + type(width) + "\"";
    if (bounds) {
      std::string lo = "[", hi = "[";
      for (int a = 0; a < width; a++) {
        double mn = INFINITY, mx = -INFINITY;
        for (size_t i = a; i < values.size(); i += width) { mn = std::min(mn, values[i]); mx = std::max(mx, values[i]); }
        lo += (a ? "," : "") + num(mn); hi += (a ? "," : "") + num(mx);
      }
      e += ",\"min\":" + lo + "],\"max\":" + hi + "]";
    }
    std::vector<std::pair<uint32_t, std::vector<float>>> nonzero;
    if (use_sparse)
      for (size_t i = 0; i < values.size(); i += width) {
        bool any = false;
        for (int k = 0; k < width; k++) any |= values[i + k] != 0;
        if (any) { std::vector<float> v(width); for (int k = 0; k < width; k++) v[k] = (float)values[i + k]; nonzero.push_back({(uint32_t)(i / width), v}); }
      }
    if (use_sparse && nonzero.size() * (width * 4 + 4) < values.size() * 4) e += sparse(nonzero);
    else {
      std::vector<float> f(values.begin(), values.end());
      e += ",\"bufferView\":" + std::to_string(view(f.data(), f.size() * 4, target));
    }
    accessors.push_back(e + "}");
    return (int)accessors.size() - 1;
  }
  int uints(const std::vector<uint32_t> &values, int target) {
    std::string e = "{\"componentType\":5125,\"count\":" + std::to_string(values.size()) + ",\"type\":\"SCALAR\",\"bufferView\":" +
                    std::to_string(view(values.data(), values.size() * 4, target)) + "}";
    accessors.push_back(e);
    return (int)accessors.size() - 1;
  }
};

std::vector<double> smooth_normals(const std::vector<double> &v, const std::vector<uint32_t> &tris) {
  std::vector<double> acc(v.size(), 0.0);
  for (size_t i = 0; i < tris.size(); i += 3) {
    const double *a = &v[tris[i] * 3], *b = &v[tris[i + 1] * 3], *c = &v[tris[i + 2] * 3];
    double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    double n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    for (uint32_t idx : {tris[i], tris[i + 1], tris[i + 2]}) for (int k = 0; k < 3; k++) acc[idx * 3 + k] += n[k];
  }
  for (size_t i = 0; i < acc.size(); i += 3) {
    double len = std::sqrt(acc[i] * acc[i] + acc[i + 1] * acc[i + 1] + acc[i + 2] * acc[i + 2]);
    if (len < 1e-6) { acc[i] = 0; acc[i + 1] = 1; acc[i + 2] = 0; }
    else for (int k = 0; k < 3; k++) acc[i + k] /= len;
  }
  return acc;
}

std::string pose_key(const std::vector<double> &p, const std::vector<double> &n) {
  std::string k;
  k.reserve((p.size() + n.size()) * 4);
  for (auto *src : {&p, &n}) for (double x : *src) { float f = (float)x; k.append((const char *)&f, 4); }
  return k;
}
}  // namespace

std::string xform_json(const TexXform &t) {
  return std::string("{\"rotation\":") + std::to_string(t.rotation) + ",\"flip_x\":" + (t.flip_x ? "true" : "false") + ",\"flip_y\":" + (t.flip_y ? "true" : "false") + "}";
}

// tools/texture_workshop.py transform_image: clockwise quarter turns, then a horizontal flip, then a vertical flip.
std::vector<unsigned char> transform_rgba(const unsigned char *px, int w, int h, const TexXform &t, int *ow, int *oh) {
  int r = ((t.rotation % 360) + 360) % 360, nw = r % 180 ? h : w, nh = r % 180 ? w : h;
  std::vector<unsigned char> out((size_t)nw * nh * 4);
  for (int y = 0; y < nh; y++)
    for (int x = 0; x < nw; x++) {
      int fx = t.flip_x ? nw - 1 - x : x, fy = t.flip_y ? nh - 1 - y : y, sx, sy;  // undo the flips, then the turn
      if (r == 90) { sx = fy; sy = h - 1 - fx; }
      else if (r == 180) { sx = w - 1 - fx; sy = h - 1 - fy; }
      else if (r == 270) { sx = w - 1 - fy; sy = fx; }
      else { sx = fx; sy = fy; }
      memcpy(&out[((size_t)y * nw + x) * 4], &px[((size_t)sy * w + sx) * 4], 4);
    }
  *ow = nw; *oh = nh;
  return out;
}

std::vector<uint8_t> model_to_glb(const dts::Model &m, const std::vector<std::string> &texture_files, const std::string &metadata_json,
                                  const std::vector<TexXform> &xforms, bool keep_alpha) {
  const std::vector<double> &vertices = m.vertices;
  size_t vcount = vertices.size() / 3;
  if (!vcount || vertices.size() % 3) throw std::runtime_error("Model must contain complete vertices");
  if (m.uvs.size() != vcount * 2) throw std::runtime_error("UVs must match vertices");
  for (double x : vertices) if (!std::isfinite(x) || std::fabs(x) > 3.402823466e38) throw std::runtime_error("Vertices must be finite float32 numbers");
  if (m.indices.empty() || m.indices.size() % 3) throw std::runtime_error("Model must contain complete triangles");
  for (uint32_t i : m.indices) if (i >= vcount) throw std::runtime_error("Triangle index outside vertex array");
  std::vector<std::string> names = m.material_textures;
  if (names.empty()) names.push_back("[Unassigned material]");
  std::vector<dts::Group> groups = m.groups;
  if (groups.empty()) groups.push_back({0, (int)m.indices.size(), 0});
  int end = 0;
  for (auto &g : groups) {
    if (g.start != end || g.count <= 0 || g.count % 3 || g.material < 0 || g.material >= (int)names.size()) throw std::runtime_error("Invalid material group");
    end += g.count;
  }
  if (end != (int)m.indices.size()) throw std::runtime_error("Material groups must cover all triangles exactly once");
  std::vector<uint32_t> flags = m.material_flags;
  if (flags.empty()) flags.assign(names.size(), 0);
  if (flags.size() != names.size()) throw std::runtime_error("Invalid material flags");
  // DTS triangles are clockwise; glTF wants counter-clockwise.
  std::vector<uint32_t> tris(m.indices.size());
  for (size_t i = 0; i < m.indices.size(); i += 3) { tris[i] = m.indices[i]; tris[i + 1] = m.indices[i + 2]; tris[i + 2] = m.indices[i + 1]; }

  Builder b;
  std::vector<double> normals = smooth_normals(vertices, tris);
  std::vector<double> uv(m.uvs.begin(), m.uvs.end());
  int position = b.floats(vertices, 3, 34962, true), normal = b.floats(normals, 3, 34962), texcoord = b.floats(uv, 2, 34962);
  std::string attributes = "{\"POSITION\":" + std::to_string(position) + ",\"NORMAL\":" + std::to_string(normal) + ",\"TEXCOORD_0\":" + std::to_string(texcoord) + "}";

  std::vector<std::string> materials, textures, images, samplers, missing, warnings;
  std::map<std::string, int> embedded;
  std::vector<std::string> transforms;
  for (size_t slot = 0; slot < names.size(); slot++) transforms.push_back(xform_json(slot < xforms.size() ? xforms[slot] : TexXform()));
  for (size_t slot = 0; slot < names.size(); slot++) {
    const std::string &name = names[slot];
    TexXform xf = slot < xforms.size() ? xforms[slot] : TexXform();
    std::string mat = "{\"name\":" + json_string(name) + ",\"doubleSided\":true,\"pbrMetallicRoughness\":{\"metallicFactor\":0,\"roughnessFactor\":1";
    std::string extras = ",\"extras\":{\"sourceTexture\":" + json_string(name) + ",\"sourceGame\":\"t1\",\"sourceFlags\":" + std::to_string(flags[slot]) + ",\"textureTransform\":" + transforms[slot];
    std::string file = slot < texture_files.size() ? texture_files[slot] : "";
    std::vector<uint8_t> bytes;
    if (!name.empty() && name[0] != '[' && !file.empty() && read_any(file, bytes)) {
      std::string key = name + "\n" + transforms[slot];  // glb_exporter.py keys images by name and transform
      auto hit = embedded.find(key);
      if (hit == embedded.end()) {
        static const uint8_t png[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        if (bytes.size() < 8 || memcmp(bytes.data(), png, 8) || !xf.identity()) {  // not a PNG, or turned: decode and re-encode
          int w, h;
          unsigned char *pixels = decode_image(bytes, &w, &h, file, keep_alpha);
          if (!pixels) throw std::runtime_error("Unreadable texture: " + file);
          int ow, oh;
          std::vector<unsigned char> turned = transform_rgba(pixels, w, h, xf, &ow, &oh);
          stbi_image_free(pixels);
          std::vector<uint8_t> out;
          stbi_write_png_to_func(png_sink, &out, ow, oh, 4, turned.data(), ow * 4);
          bytes = out;
        }
        int v = b.view(bytes.data(), bytes.size());
        hit = embedded.emplace(key, (int)images.size()).first;
        images.push_back("{\"name\":" + json_string(name) + ",\"mimeType\":\"image/png\",\"bufferView\":" + std::to_string(v) + "}");
      }
      const std::string sampler = "{\"magFilter\":9728,\"minFilter\":9728,\"wrapS\":10497,\"wrapT\":10497}";
      if (samplers.empty()) samplers.push_back(sampler);
      textures.push_back("{\"source\":" + std::to_string(hit->second) + ",\"sampler\":0}");
      mat += ",\"baseColorTexture\":{\"index\":" + std::to_string(textures.size() - 1) + "}";
    } else {
      extras += ",\"missingTexture\":true";
      bool listed = false;
      for (auto &x : missing) listed |= x == json_string(name);
      if (!listed) missing.push_back(json_string(name));
    }
    mat += "},\"extensions\":{\"KHR_materials_unlit\":{}}" + extras + "}}";
    materials.push_back(mat);
  }

  std::vector<std::string> targets;
  std::map<std::string, int> pose_targets;
  pose_targets[pose_key(vertices, normals)] = -1;
  struct ClipOut { const dts::Clip *clip; std::vector<float> times; std::vector<int> frames; };
  std::vector<ClipOut> clips;
  for (const dts::Clip &c : m.clips) {
    if (c.frames.empty()) throw std::runtime_error("Animation clips must contain frames");
    ClipOut o{&c, c.times, {}};
    for (size_t i = 1; i < o.times.size(); i++) if (!(o.times[i] > o.times[i - 1])) throw std::runtime_error("Animation times must be strictly increasing");
    for (const auto &frame : c.frames) {
      if (frame.size() != vertices.size()) throw std::runtime_error("Animation vertices must match the model");
      std::vector<double> fn = smooth_normals(frame, tris);
      std::string key = pose_key(frame, fn);
      auto hit = pose_targets.find(key);
      if (hit == pose_targets.end()) {
        std::vector<double> d(vertices.size()), nd(vertices.size());
        bool any_normal = false;
        for (size_t i = 0; i < d.size(); i++) { d[i] = frame[i] - vertices[i]; nd[i] = fn[i] - normals[i]; any_normal |= nd[i] != 0; }
        std::string t = "{\"POSITION\":" + std::to_string(b.floats(d, 3, 34962, true, true));
        if (any_normal) t += ",\"NORMAL\":" + std::to_string(b.floats(nd, 3, 34962, false, true));
        hit = pose_targets.emplace(key, (int)targets.size()).first;
        targets.push_back(t + "}");
      }
      o.frames.push_back(hit->second);
    }
    float duration = (float)c.duration;
    if (duration < o.times.back()) throw std::runtime_error("Animation duration cannot end before its final frame");
    if (duration > o.times.back()) { o.times.push_back(duration); o.frames.push_back(c.loop ? o.frames.front() : o.frames.back()); }
    clips.push_back(o);
  }
  if (!clips.empty() && targets.empty())  // a constant animation still gets a playable clip with a zero target
    targets.push_back("{\"POSITION\":" + std::to_string(b.floats(std::vector<double>(vertices.size(), 0.0), 3, 0, true, true)) + "}");
  bool separate = targets.size() > 1024;
  if (separate) warnings.push_back("Large animation set uses one mesh per clip. Play one clip at a time; cross-fading independent clip meshes is not supported.");
  std::string target_list;
  for (size_t i = 0; i < targets.size(); i++) target_list += (i ? "," : "") + targets[i];
  std::vector<std::string> primitives;
  std::vector<int> primitive_indices;
  for (auto &g : groups) {
    std::vector<uint32_t> part(tris.begin() + g.start, tris.begin() + g.start + g.count);
    int idx = b.uints(part, 34963);
    primitive_indices.push_back(idx);
    std::string p = "{\"attributes\":" + attributes + ",\"indices\":" + std::to_string(idx) + ",\"material\":" + std::to_string(g.material) + ",\"mode\":4";
    if (!targets.empty() && !separate) p += ",\"targets\":[" + target_list + "]";
    primitives.push_back(p + "}");
  }
  auto zeros = [](size_t n) { std::string s = "["; for (size_t i = 0; i < n; i++) s += i ? ",0.0" : "0.0"; return s + "]"; };
  std::string prims;
  for (size_t i = 0; i < primitives.size(); i++) prims += (i ? "," : "") + primitives[i];
  std::vector<std::string> meshes{"{\"primitives\":[" + prims + "]" + (!targets.empty() && !separate ? ",\"weights\":" + zeros(targets.size()) : "") + "}"};
  std::vector<std::string> nodes{"{\"mesh\":0}"};
  std::string scene_nodes = "0";
  std::vector<std::string> animations;
  int scale_time = -1, hidden_scale = -1, shown_scale = -1;
  if (separate) { scale_time = b.floats({0.0}, 1, 0, true); hidden_scale = b.floats({0, 0, 0}, 3); shown_scale = b.floats({1, 1, 1}, 3); }
  for (auto &o : clips) {
    int node = 0;
    size_t target_count = targets.size();
    std::vector<int> frames = o.frames;
    if (separate) {
      std::vector<int> selected;
      std::map<int, int> remap;
      for (int t : frames) if (t >= 0 && !remap.count(t)) { remap[t] = (int)selected.size(); selected.push_back(t); }
      if (selected.empty()) { selected.push_back(0); remap[0] = 0; }
      for (int &t : frames) t = t >= 0 ? remap[t] : -1;
      target_count = selected.size();
      std::string clip_targets;
      for (size_t i = 0; i < selected.size(); i++) clip_targets += (i ? "," : "") + targets[selected[i]];
      node = (int)nodes.size();
      nodes.push_back("{\"name\":" + json_string(o.clip->name) + ",\"mesh\":" + std::to_string(meshes.size()) + ",\"scale\":[0.0,0.0,0.0]}");
      scene_nodes += "," + std::to_string(node);
      std::string cp;
      for (size_t i = 0; i < groups.size(); i++) {
        b.accessors.push_back(b.accessors[primitive_indices[i]]);  // alias: some loaders cache geometry by accessor id
        cp += (i ? "," : "") + std::string("{\"attributes\":") + attributes + ",\"indices\":" + std::to_string(b.accessors.size() - 1) +
              ",\"material\":" + std::to_string(groups[i].material) + ",\"mode\":4,\"targets\":[" + clip_targets + "]}";
      }
      meshes.push_back("{\"primitives\":[" + cp + "],\"weights\":" + zeros(target_count) + "}");
    }
    std::vector<double> times(o.times.begin(), o.times.end());
    int time_accessor = b.floats(times, 1, 0, true);
    std::vector<std::pair<uint32_t, std::vector<float>>> nonzero;
    for (size_t f = 0; f < frames.size(); f++) if (frames[f] >= 0) nonzero.push_back({(uint32_t)(f * target_count + frames[f]), {1.0f}});
    b.accessors.push_back("{\"componentType\":5126,\"count\":" + std::to_string(times.size() * target_count) + ",\"type\":\"SCALAR\"" + b.sparse(nonzero) + "}");
    int weights = (int)b.accessors.size() - 1;
    std::string samplers_json = "{\"input\":" + std::to_string(time_accessor) + ",\"output\":" + std::to_string(weights) + ",\"interpolation\":\"LINEAR\"}";
    std::string channels = "{\"sampler\":0,\"target\":{\"node\":" + std::to_string(node) + ",\"path\":\"weights\"}}";
    if (separate) {
      samplers_json += ",{\"input\":" + std::to_string(scale_time) + ",\"output\":" + std::to_string(hidden_scale) + ",\"interpolation\":\"STEP\"}"
                       ",{\"input\":" + std::to_string(scale_time) + ",\"output\":" + std::to_string(shown_scale) + ",\"interpolation\":\"STEP\"}";
      channels += ",{\"sampler\":1,\"target\":{\"node\":0,\"path\":\"scale\"}},{\"sampler\":2,\"target\":{\"node\":" + std::to_string(node) + ",\"path\":\"scale\"}}";
    }
    animations.push_back("{\"name\":" + json_string(o.clip->name) + ",\"samplers\":[" + samplers_json + "],\"channels\":[" + channels +
                         "],\"extras\":{\"loop\":" + (o.clip->loop ? "true" : "false") + ",\"sourceFps\":30.0}}");
  }

  auto list = [](const std::vector<std::string> &v) { std::string s = "["; for (size_t i = 0; i < v.size(); i++) s += (i ? "," : "") + v[i]; return s + "]"; };
  std::vector<std::string> games(names.size(), "\"t1\"");
  std::string json = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Skinner\"},\"scene\":0,\"scenes\":[{\"nodes\":[" + scene_nodes + "]}],\"nodes\":" + list(nodes) +
                     ",\"meshes\":" + list(meshes) + ",\"bufferViews\":" + list(b.views) + ",\"accessors\":" + list(b.accessors) +
                     ",\"materials\":" + list(materials);
  if (!textures.empty()) json += ",\"textures\":" + list(textures) + ",\"images\":" + list(images) + ",\"samplers\":" + list(samplers);
  json += ",\"extensionsUsed\":[\"KHR_materials_unlit\"],\"extras\":{\"sourceMetadata\":" + metadata_json +
          ",\"animationRepresentation\":\"Baked vertex motion; no skeleton or rig.\",\"materialTextureGames\":" + list(games) +
          ",\"materialTextureTransforms\":" + list(transforms) + ",\"missingTextures\":" + list(missing);
  std::vector<std::string> w;
  for (auto &s : warnings) w.push_back(json_string(s));
  json += ",\"warnings\":" + list(w) + "}";
  if (!animations.empty()) json += ",\"animations\":" + list(animations);
  b.bin.resize((b.bin.size() + 3) & ~(size_t)3, 0);
  json += ",\"buffers\":[{\"byteLength\":" + std::to_string(b.bin.size()) + "}]}";
  while (json.size() % 4) json += ' ';
  std::vector<uint8_t> out;
  auto u32 = [&](uint32_t v) { out.insert(out.end(), (uint8_t *)&v, (uint8_t *)&v + 4); };
  out.insert(out.end(), {'g', 'l', 'T', 'F'});
  u32(2);
  u32((uint32_t)(12 + 8 + json.size() + 8 + b.bin.size()));
  u32((uint32_t)json.size());
  out.insert(out.end(), {'J', 'S', 'O', 'N'});
  out.insert(out.end(), json.begin(), json.end());
  u32((uint32_t)b.bin.size());
  out.insert(out.end(), {'B', 'I', 'N', 0});
  out.insert(out.end(), b.bin.begin(), b.bin.end());
  return out;
}
