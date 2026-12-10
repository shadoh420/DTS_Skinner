// Embedded glTF 2.0 (GLB) export: port of tools/glb_exporter.py for Tribes 1 models.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "dts.h"

// A texture copy's transform (tools/texture_workshop.py): clockwise quarter turns, then flips in image space.
struct TexXform {
  int rotation = 0;  // 0, 90, 180, 270
  bool flip_x = false, flip_y = false;
  bool identity() const { return !rotation && !flip_x && !flip_y; }
  bool operator==(const TexXform &o) const { return rotation == o.rotation && flip_x == o.flip_x && flip_y == o.flip_y; }
};
std::string xform_json(const TexXform &t);
std::vector<unsigned char> transform_rgba(const unsigned char *rgba, int w, int h, const TexXform &t, int *out_w, int *out_h);

// texture_files[slot]: the image file for each material slot ("" when the slot has none or it is missing).
// metadata_json: an object literal stored as extras.sourceMetadata. xforms[slot]: that slot's texture transform.
// keep_alpha: false for interiors, whose classic bitmaps are opaque (see decode_image).
std::vector<uint8_t> model_to_glb(const dts::Model &model, const std::vector<std::string> &texture_files,
                                  const std::string &metadata_json, const std::vector<TexXform> &xforms, bool keep_alpha = true);
std::string json_string(const std::string &s);
// Reads a file, or a zip entry named "archive.zip|entry" (defined in main.cc).
bool read_any(const std::string &path, std::vector<uint8_t> &out);
// PNG/JPG/DDS/BMP/PBMP to RGBA (free with free()); path picks a classic bitmap's palette, keep_alpha its colour key.
unsigned char *decode_image(const std::vector<uint8_t> &bytes, int *w, int *h, const std::string &path = "", bool keep_alpha = true);
