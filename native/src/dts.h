// Tribes 1 DTS (DarkStar TS::Shape) reading, posing and animation baking.
// Ports of dts_module/dts.py + dts_mesh.py, tools/export_model.py (preview pose) and
// tools/animate_t1.py (baked clips), keeping their conventions so exports match.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dts {

struct Quat { double x, y, z, w; };  // raw Quat16 components (V6 floats scaled by 32767)
struct Transform { Quat q; double t[3]; double s[3]; };
struct Node { int name, parent, num_sub, first_sub, transform; };
struct Sequence { int name, cyclic; double duration; int priority, first_trigger, num_triggers, num_ifl, first_ifl; };
struct SubSequence { int sequence, num_keys, first_key; };
struct Keyframe { double position; uint32_t key; int mat_index; int material_slot; };
struct Object { int name, flags, mesh, node; double offset[3]; int num_sub, first_sub; };
struct Detail { int root; double size; };
struct Frame { int first_vert; double scale[3], origin[3]; };
struct Face { int v[3], t[3], material; };
struct Mesh {
  bool ok = false;
  int verts_per_frame = 0;
  std::vector<uint8_t> packed;  // 4 bytes per vertex: x, y, z, normal index
  std::vector<float> uvs;       // 2 per texture vertex
  std::vector<Face> faces;
  std::vector<Frame> frames;
  int num_verts() const { return (int)packed.size() / 4; }
};
struct Material { uint32_t flags; std::string map_file; };

struct Shape {
  int version = 0;
  std::vector<Node> nodes;
  std::vector<Sequence> sequences;
  std::vector<SubSequence> subs;
  std::vector<Keyframe> keys;
  std::vector<Transform> transforms;
  std::vector<std::string> names;
  std::vector<Object> objects;
  std::vector<Detail> details;
  std::vector<Mesh> meshes;
  std::vector<Material> materials;
  int always_node = -1;
  std::string name(int i) const { return i >= 0 && i < (int)names.size() ? names[i] : std::string(); }
};

// Throws std::runtime_error on malformed input.
Shape parse(const std::vector<uint8_t> &data);

struct Group { int start, count, material; };
struct Clip {
  std::string name;
  std::vector<float> times;                 // seconds, float32-quantised
  std::vector<std::vector<double>> frames;  // flat xyz per frame, in the model's vertex order
  double duration;
  bool loop;
  // IFL subsequences, when the sequence has them: per track, its cel keys as (time s, material slot, slot drawn instead)
  std::vector<std::vector<std::array<double, 3>>> ifl;
};
struct Model {
  std::vector<double> vertices;   // flat xyz, Y-up
  std::vector<double> uvs;        // flat uv, upper-left texture origin (DTS: float32 values; DIS: computed, as Python)
  std::vector<uint32_t> indices;  // triangles in DTS (clockwise) order
  std::vector<Group> groups;
  std::vector<std::string> material_textures;  // slot names ("x.png" or "[Slot n: No Texture Specified]")
  std::vector<uint32_t> material_flags;
  std::vector<Clip> clips;
  std::vector<std::string> unsupported;        // sequences skipped as malformed, with reasons
};

Model preview(const Shape &shape);                       // tools/export_model.py
// tools/animate_t1.py (returns preview when no sequences); only: just the sequence of that name (case ignored)
Model animated(const Shape &shape, const Model &preview, const std::string &only = "");
// tools/export_interior.py: a DIS interior's best-detail DIG with its DML's textures. read_named fetches the DML/DIG
// the DIS names; texture_size gives a slot texture's size (false: 256 x 256). Throws std::runtime_error.
Model interior(const std::vector<uint8_t> &dis, const std::function<bool(const std::string &, std::vector<uint8_t> &)> &read_named,
               const std::function<bool(const std::string &, int *, int *)> &texture_size);

// interior_module's interiorshape and dig readers. Empty when the header is not ITRs / PERS ITRGeometry; throw when the
// file ends early.
struct Dis {
  struct Lod { uint32_t min_pixels, geometry, light_state; };  // geometry: a name-buffer offset
  std::vector<Lod> lods;
  std::vector<uint32_t> lod_lights;  // name-buffer offsets of each LOD light state's .dil
  std::string names;                 // the NUL-separated name buffer
  bool linked = false;
};
Dis read_dis(const std::vector<uint8_t> &dis);
struct DigSurface { int flags, mats, tsx, tsy, tox, toy, plane; int32_t vert_id; int num_verts; };
struct Dig {
  uint32_t build = 0;
  std::vector<DigSurface> surfaces;
  std::vector<std::pair<int, int>> verts;  // point index, texture point index
  std::vector<std::array<double, 3>> p3;
  std::vector<std::array<double, 2>> p2;   // float32 values
  std::vector<std::array<float, 4>> planes;
  int32_t mip = 0;
  float box[6] = {0, 0, 0, 0, 0, 0};           // min x y z, max x y z (z up)
  struct Node { int16_t plane, front, back; };  // a negative branch is -(leaf + 1)
  std::vector<Node> nodes;
  int32_t solid = 0;                           // leaves 43 .. 43 + solid - 1 are solid; under 43 the box's outside
  std::vector<std::pair<uint16_t, uint32_t>> empty;  // per empty leaf: PVS byte count, PVS index into bits
  std::vector<uint8_t> bits;
};
Dig read_dig(const std::vector<uint8_t> &dig);

}  // namespace dts
