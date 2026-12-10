"""Import Tribes 1 missions into local map packs for the T1 map viewer; never modifies the install.

python tools/import_t1_map.py --game-base C:/Tribes/base                    # every mission in the install
python tools/import_t1_map.py --game-base C:/Tribes/base --mission My.mis   # a custom mission file or folder

Reads both zip volumes with PNG textures and classic PVOL volumes with palettised PBMP bitmaps.
Format reading follows the DarkStar layouts used by ArenaPrototype's Tribes map compatibility
layer (TribesLzh, TribesTerrainBlock, TribesMissionRotation, TribesResourceCatalog) and, for
PBMP, SurfaceLevel2's loader.
"""
import argparse
import contextlib
import functools
import hashlib
import io
import json
import math
from pathlib import Path
import re
import shutil
import struct
import sys
import tempfile
import zipfile

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import export_interior  # noqa: E402
import export_model  # noqa: E402
from interior_module import dml as interior_dml, interiorshape  # noqa: E402
from local_data import LOCAL_DATA  # noqa: E402
from tools.model_data import load_model_data, t1_building_names  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]

# LZH static position prefixes: code length -> (first code, last code, subtract for upper 6 bits).
POSITION_CODES = {3: (0, 0, 0), 4: (2, 4, 1), 5: (10, 17, 6), 6: (36, 47, 24), 7: (96, 119, 72), 8: (240, 255, 192)}


def lzh_expand(data, offset, length):
    """DarkStar LZH block (LZHUF: 4096 window, adaptive Huffman). Returns (bytes, bytes consumed)."""
    window_size, lookahead, threshold = 4096, 60, 2
    symbols = 256 - threshold + lookahead
    table = symbols * 2 - 1
    root = table - 1
    frequency = [1] * symbols + [0] * (table + 1 - symbols)
    child = [index + table for index in range(symbols)] + [0] * (table - symbols)
    parent = [0] * (table + symbols)
    for index in range(symbols):
        parent[index + table] = index
    leaf = 0
    for node in range(symbols, table):
        frequency[node] = frequency[leaf] + frequency[leaf + 1]
        child[node] = leaf
        parent[leaf] = parent[leaf + 1] = node
        leaf += 2
    frequency[table] = 0xffff
    parent[root] = 0
    position, buffer, bits = offset, 0, 0

    def bit():
        nonlocal position, buffer, bits
        while bits <= 8:
            buffer |= data[position] << (8 - bits)
            position += 1
            bits += 8
        value = buffer >> 15
        buffer = (buffer << 1) & 0xffff
        bits -= 1
        return value

    def rebuild():
        count = 0
        for index in range(table):
            if child[index] >= table:
                frequency[count] = (frequency[index] + 1) // 2
                child[count] = child[index]
                count += 1
        leaf = 0
        for node in range(symbols, table):
            total = frequency[leaf] + frequency[leaf + 1]
            insert = node
            while insert > 0 and total < frequency[insert - 1]:
                insert -= 1
            frequency[insert + 1:node + 1] = frequency[insert:node]
            child[insert + 1:node + 1] = child[insert:node]
            frequency[insert] = total
            child[insert] = leaf
            leaf += 2
        for node in range(table):
            parent[child[node]] = node
            if child[node] < table:
                parent[child[node] + 1] = node

    output = bytearray()
    window = bytearray(b' ' * window_size)
    write = window_size - lookahead
    try:
        while len(output) < length:
            node = child[root]
            while node < table:
                node = child[node + bit()]
            symbol = node - table
            if frequency[root] == 0x8000:
                rebuild()
            node = parent[symbol + table]
            while True:
                frequency[node] += 1
                value = frequency[node]
                swap = node + 1
                if value > frequency[swap]:
                    swap += 1
                    while value > frequency[swap]:
                        swap += 1
                    swap -= 1
                    frequency[node], frequency[swap] = frequency[swap], value
                    first, second = child[node], child[swap]
                    parent[first] = swap
                    if first < table:
                        parent[first + 1] = swap
                    child[swap] = first
                    parent[second] = node
                    if second < table:
                        parent[second + 1] = node
                    child[node] = second
                    node = swap
                node = parent[node]
                if not node:
                    break
            if symbol < 256:
                output.append(symbol)
                window[write] = symbol
                write = (write + 1) & (window_size - 1)
                continue
            code = 0
            for size in range(1, 9):
                code = (code << 1) | bit()
                low, high, base = POSITION_CODES.get(size, (1, 0, 0))
                if low <= code <= high:
                    upper = code - base
                    break
            else:
                raise ValueError('Invalid LZH position code')
            for _ in range(6):
                upper = (upper << 1) | bit()
            read = write - upper - 1
            for index in range(symbol - 255 + threshold):
                if len(output) == length:
                    break
                value = window[(read + index) & (window_size - 1)]
                output.append(value)
                window[write] = value
                write = (write + 1) & (window_size - 1)
    except IndexError:
        raise ValueError('Truncated LZH block') from None
    return bytes(output), position - offset


def open_volume(path):
    """Members of a zip, PVOL (Tribes) or ' VOL' (Starsiege) volume as {lowercase file name: function returning its bytes}."""
    if zipfile.is_zipfile(path):
        archive = zipfile.ZipFile(path)
        return {Path(entry.filename).name.lower(): (lambda entry=entry: archive.read(entry))
                for entry in archive.infolist() if not entry.is_dir()}
    data = path.read_bytes()
    try:
        if data[:4] not in (b'PVOL', b' VOL'):
            raise ValueError
        names_at = struct.unpack_from('<I', data, 4)[0]
        if data[:4] == b' VOL' and data[names_at:names_at + 16] == b'vols\0\0\0\0voli\0\0\0\0':
            names_at += 16  # Starsiege puts an empty name list and index before the real ones.
        if data[names_at:names_at + 4] != b'vols':
            raise ValueError
        names_size = struct.unpack_from('<I', data, names_at + 4)[0]
        names = data[names_at + 8:names_at + 8 + names_size].split(b'\0')[:-1]
        index_at = names_at + 8 + names_size + (names_size & 1)
        if data[index_at:index_at + 4] != b'voli' or struct.unpack_from('<I', data, index_at + 4)[0] != len(names) * 17:
            raise ValueError
        members = {}
        for number, name in enumerate(names):
            offset, size, compression = struct.unpack_from('<IIB', data, index_at + 8 + number * 17 + 8)
            if data[offset:offset + 4] != b'VBLK':
                raise ValueError
            members[name.decode('cp1252').lower()] = lambda entry=(offset + 8, size, compression): read_block(data, *entry)
        return members
    except (ValueError, struct.error):
        raise ValueError('Unsupported volume: ' + path.name) from None


def read_block(data, offset, size, compression):
    """One PVOL member: stored, run-length or LZH compressed."""
    if compression == 0:
        return data[offset:offset + size]
    if compression == 3:
        return lzh_expand(data, offset, size)[0]
    if compression != 1:
        raise ValueError('Unsupported volume compression %d' % compression)
    output = bytearray()
    while len(output) < size:
        control, count = data[offset], data[offset] & 0x7f
        if control & 0x80:
            output += data[offset + 1:offset + 2] * count
            offset += 2
        else:
            output += data[offset + 1:offset + 1 + count]
            offset += 1 + count
    return bytes(output)


def unpack_wide_materials(raw):
    # Disk cells have no padding. Map packs use equal-width flag/index pairs.
    cells = np.frombuffer(raw, dtype=[('flags', 'u1'), ('index', '<u2')])
    pairs = np.empty((len(cells), 2), dtype='<u2')
    pairs[:, 0], pairs[:, 1] = cells['flags'], cells['index']
    holes = cells['index'] >= 4096  # Includes Joe's 0xffff NoMaterial.
    pairs[holes, 0] |= 8
    pairs[holes, 1] = 0xffff
    return pairs


def read_terrain_block(data):
    """GBLK terrain block: heights, material (flags, index) pairs and 4-bit RGB lightmap.

    Version 5 is the game's own (LZH-compressed arrays); version 0, written by newer editors, stores them raw.
    Starsiege also ships version 4 (as 5 up to the arrays read here) and version 3: raw materials and lightmap, heights
    as raw top and bottom rows with the rows between delta-coded along the row (Terrain/Code/grdBlock.cpp GridBlock::read).
    """
    magic, _, version, _, _, light_scale, lowest, highest, size_x, size_y = struct.unpack_from('<4sIi16siiffii', data)
    if magic != b'GBLK' or version not in (0, 3, 4, 5, 6) or size_x != size_y or light_scale < 0:
        raise ValueError('Unsupported terrain block')
    offset = 52

    def compressed(expected):
        nonlocal offset
        if version in (0, 3):
            offset += expected
            if offset > len(data):
                raise ValueError('Truncated terrain block')
            return data[offset - expected:offset]
        if struct.unpack_from('<i', data, offset)[0] != expected:
            raise ValueError('Unexpected terrain block layout')
        expanded, consumed = lzh_expand(data, offset + 4, expected)
        offset += 4 + consumed
        return expanded

    if version == 3:
        row = size_x + 1
        values = list(struct.unpack_from('<%df' % row, data, offset))
        offset += row * 4
        for _ in range(1, size_x):  # Scale, leading height, a signed byte step per height, trailing height.
            scale, height = struct.unpack_from('<2f', data, offset)
            line = [height]
            for step in struct.unpack_from('<%db' % (size_x - 1), data, offset + 8):
                line.append(line[-1] + step * scale)
            values += line + list(struct.unpack_from('<f', data, offset + 8 + size_x - 1))
            offset += 8 + size_x - 1 + 4
        values += struct.unpack_from('<%df' % row, data, offset)
        offset += row * 4
        heights = struct.pack('<%df' % len(values), *values)
    else:
        heights = compressed((size_x + 1) ** 2 * 4)
    values = struct.unpack('<%df' % (len(heights) // 4), heights)
    tolerance = 1 if version == 3 else .01  # Byte steps lose a little height; the stored range is the source's.
    if abs(min(values) - lowest) > tolerance or abs(max(values) - highest) > tolerance:
        raise ValueError('Decoded terrain heights do not match the block height range')
    materials = compressed(size_x ** 2 * (3 if version == 6 else 2))
    if version == 6:
        materials = unpack_wide_materials(materials).tobytes()
    for _ in range(11 if version else 0):  # Pin maps: level-of-detail hints, unused here.
        offset += 2 + struct.unpack_from('<H', data, offset)[0]
    light_width = (size_x << light_scale) + 1
    light = compressed(light_width ** 2 * 2)
    if not version and offset != len(data):  # A raw block is exactly its three arrays.
        raise ValueError('Unexpected terrain block layout')
    if not version and not any(light[1::2]):  # Raw blocks light with one 8-bit level per word; widen it to 4:4:4:4 grey.
        light = b''.join(struct.pack('<H', (level >> 4) * 0x1111) for level in light[::2])
    return {'size': size_x, 'heights': heights, 'materials': materials, 'lightWidth': light_width, 'light': light,
            **({'wideMaterials': True} if version == 6 else {})}


def read_terrain_index(data):
    """GFIL terrain index (.dtf): material list name, square scale and block grid."""
    if data[:4] != b'GFIL':
        raise ValueError('Unsupported terrain index')
    version, length = struct.unpack_from('<ii', data, 8)
    name = data[16:16 + length].decode('ascii')
    _, detail_count, scale = struct.unpack_from('<iii', data, 16 + length)
    columns, rows = struct.unpack_from('<ii', data, 16 + length + 12 + 24 + 8 + 8)
    offset = 16 + length + 60 + (4 if version == 1 else 0)
    block_map = struct.unpack_from('<%di' % (columns * rows), data, offset)
    return {'materialList': name, 'squares': 1 << (detail_count - 1), 'unit': 1 << scale,
            'columns': columns, 'rows': rows, 'blockMap': block_map}


def read_palettes(data):
    """PL98 palette set: ({palette id: (flat RGB list, alpha list)}, haze RGB or None)."""
    if data[:4] != b'PL98':
        raise ValueError('Unsupported palette')
    count, _, _, haze = struct.unpack_from('<iiii', data, 4)
    palettes, colours = {}, b''
    for number in range(count):
        record = 52 + number * 1032
        rgba = data[record:record + 1024]
        colours = colours or rgba
        palettes[struct.unpack_from('<I', data, record + 1024)[0]] = ([value for index, value in enumerate(rgba) if index % 4 != 3], list(rgba[3::4]))
    return palettes, list(colours[haze * 4:haze * 4 + 3]) if 0 <= haze < 256 and colours else None


# The palettes every Tribes 1.11 world palette set shares (identical in all 12): 1136 is the shape palette, and mod
# skins name 503, 1135 and 1974-1977 too. Records of a little-endian id and 256 RGB triples.
SHARED_PALETTES = {struct.unpack_from('<I', data, at)[0]: (list(data[at + 4:at + 772]), [255] * 256)
                   for data in [(Path(__file__).parent / 't1_shared_palettes.bin').read_bytes()] for at in range(0, len(data), 772)}


def pbmp_chunks(data):
    """A DarkStar PBMP's chunks by tag (head, data, PiDX, ...)."""
    chunks, offset = {}, 8
    while offset + 8 <= len(data):
        size = struct.unpack_from('<I', data, offset + 4)[0]
        chunks[data[offset:offset + 4]] = data[offset + 8:offset + 8 + size]
        offset += 8 + size
    return chunks


def bitmap_attributes(data):
    """A PBMP's attribute flags (g_bitmap.h BMA_*: 1 transparent, 4 translucent, 16 additive); 0 for other formats."""
    return int.from_bytes(pbmp_chunks(data).get(b'head', b'')[16:20], 'little') if data[:4] == b'PBMP' else 0


def bitmap_png(data, palettes, alpha=False):
    """PNG bytes for a PNG, Windows bitmap or DarkStar PBMP; indexed PBMPs take colours from the mission palette.

    alpha keeps transparency, for sky sprites: a PNG's own; for a PBMP flagged colour-keyed (1) palette index 0 is
    clear, as in ArenaPrototype; for one flagged translucent (4) alpha is the fourth byte of its palette entries.
    Both reproduce the 1.40 PNG planets and lens flares from the classic ones.
    """
    mode = 'RGBA' if alpha else 'RGB'
    if data[:4] != b'PBMP':
        with Image.open(io.BytesIO(data)) as source:
            # An 8-bit Windows bitmap names its game palette in bfReserved2 and the engine colours it from that, not
            # from its own (often grey) palette (DarkStar g_bitmap.cpp readMSBitmap).
            index = struct.unpack_from('<H', data, 8)[0] if data[:2] == b'BM' and source.mode in ('P', 'L') else None
            palette = palettes.get(index) or SHARED_PALETTES.get(index)
            if palette:
                source = Image.frombytes('P', source.size, source.tobytes())
                source.putpalette(palette[0])
            image = source.convert(mode)
    else:
        chunks = pbmp_chunks(data)
        _, width, height, depth = struct.unpack_from('<4i', chunks[b'head'])
        palette = palettes.get(struct.unpack('<I', chunks[b'PiDX'])[0]) if b'PiDX' in chunks else None
        palette = palette or next(iter(palettes.values()), None)
        if depth != 8 or not palette:
            raise ValueError('Unsupported bitmap: %d-bit%s' % (depth, '' if palette else ', no palette'))
        # Top-down rows padded to four bytes; any further mip levels follow and are ignored.
        stride = (width + 3) & ~3
        pixels = chunks[b'data'][:stride * height]
        image = Image.frombytes('P', (width, height), pixels, 'raw', 'P', stride)
        image.putpalette(palette[0])
        image = image.convert(mode)
        flags = int.from_bytes(chunks[b'head'][16:20], 'little')
        if alpha and flags & 5:
            table = palette[1] if flags & 4 else [0] + [255] * 255
            image.putalpha(Image.frombytes('L', (width, height), pixels, 'raw', 'L', stride).point(table))
    output = io.BytesIO()
    image.save(output, 'PNG')
    return output.getvalue()


@functools.lru_cache(maxsize=64)
def read_lighting(data):
    """ITRLighting or ITRMissionLighting (.dil, version 6 or 7), after ArenaPrototype's TribesInteriorLighting."""
    try:
        size = struct.unpack_from('<H', data, 8)[0]
        kind, offset = data[10:10 + size], 10 + size + (size & 1)
        if data[:4] != b'PERS' or kind not in (b'ITRLighting', b'ITRMissionLighting') or struct.unpack_from('<i', data, offset)[0] not in (6, 7):
            raise ValueError
        build, shift, _, *counts = struct.unpack_from('<8i', data, offset + 4)
        offset += 36
        tables = []
        # Light states (colour, time, data range), state data (surface, slot, intensity map), lights, surfaces.
        for layout, count in zip(('<4Hf2h', '<2hi', '<4ifI', '<i2h4B'), counts):
            size = struct.calcsize(layout) * count
            tables.append(list(struct.iter_unpack(layout, data[offset:offset + size])))
            offset += size
        maps = data[offset:offset + counts[4]]
        offset += counts[4]
        offset += 4 + struct.unpack_from('<I', data, offset)[0]  # Light names.
        nodes, leaves = [], ()
        offset += 1
        if data[offset - 1]:  # Huffman tree for compressed maps: (branch on 1, branch on 0), negative = leaf.
            node_count, leaf_count = struct.unpack_from('<2i', data, offset)
            nodes = list(struct.iter_unpack('<2i', data[offset + 8:offset + 8 + node_count * 8]))
            leaves = struct.unpack_from('<%dI' % leaf_count, data, offset + 8 + node_count * 8)
            offset += 8 + node_count * 8 + leaf_count * 4
        replaced = None
        if kind == b'ITRMissionLighting':  # Base map offset -> this file's map offset, LZH-compressed pairs.
            count = struct.unpack_from('<i', data, offset)[0]
            pairs, consumed = lzh_expand(data, offset + 4, count * 8)
            offset += 4 + consumed + (not count)  # An empty LZH stream is still one byte.
            replaced = dict(struct.iter_unpack('<2i', pairs))
        if offset != len(data):
            raise ValueError
    except (ValueError, IndexError, struct.error):
        raise ValueError('Unsupported interior lighting') from None
    return {'build': build & 0xffffffff, 'shift': shift, 'states': tables[0], 'stateData': tables[1], 'lights': tables[2],
            'surfaces': tables[3], 'maps': maps, 'nodes': nodes, 'leaves': leaves, 'replaced': replaced}


def light_colours(lighting, index):
    """4:4:4:4 texels of one surface light map: a packed colour, raw words or Huffman-coded words."""
    value, _, _, width, height, _, _ = lighting['surfaces'][index]
    if value < 0:
        return [value & 0xffff] * (width * height)
    start = value & ~0x40000000
    if not value & 0x40000000:
        return list(struct.unpack_from('<%dH' % (width * height), lighting['maps'], start))
    maps, nodes, leaves, bit, colours = lighting['maps'], lighting['nodes'], lighting['leaves'], start * 8, []
    for _ in range(width * height):
        node = 0
        while node >= 0:
            node = nodes[node][not maps[bit >> 3] >> (bit & 7) & 1]
            bit += 1
        colours.append(leaves[-node - 1] & 0xffff)
    return colours


@functools.lru_cache(maxsize=64)
def read_geometry(data):
    geometry = interiorshape.dig()
    geometry.load_binary(data)
    return geometry


def add_light(colour, red, green, blue):
    """Saturating add of 4-bit channels to a 4:4:4 light map texel."""
    return min(15, (colour >> 8 & 15) + red) << 8 | min(15, (colour >> 4 & 15) + green) << 4 | min(15, (colour & 15) + blue)


def bake_lightmap(geometry, base, mission=None, sunlight=None):
    """(atlas PNG, float32 atlas coordinates per exported vertex, light animation or None) for one placed interior.

    As ArenaPrototype's TribesUnityInteriorLightmaps: the mission's replacement maps over the base
    lighting, state 0 of every authored light added, one-texel gutters, coordinates from the
    geometry's native UV * texture size + map offset. Vertex order matches export_interior.
    A building the mission was never relit with has no replacement maps; the game then adds the sun
    to the faces flagged as visible from outside: sunlight(face normal) gives those 4-bit channels.

    Unlike ArenaPrototype, lights the game animates are left out of the atlas and returned for the viewer
    to add as they change. DarkStar's InteriorShape runs every light flagged auto-start (1) and leaves the
    rest in state 0. The animation is little-endian: light and cell counts (2i); each cell's atlas rectangle
    (4H: x, y, width, height); per light flags, duration and state count (Ifi); per state its start time,
    16-bit colour and entry count (f3H2xi) and per entry a cell and the offset of its intensity map (2i) in
    the bytes that follow, one byte per texel.
    """
    if geometry.build_id != base['build'] or mission and mission['build'] != base['build'] or len(geometry.surfaces) != len(base['surfaces']):
        raise ValueError('Interior lighting does not match its geometry')
    targets, replaced = {}, mission['replaced'] if mission else {}
    for index, surface in enumerate(mission['surfaces'] if mission else ()):
        if surface[0] >= 0:
            targets.setdefault(surface[0] & ~0x40000000, index)
    slots, animated = {}, []  # Later state data replaces earlier in the same light-map slot.
    for _, _, count, first, duration, flags in base['lights']:
        states = base['states'][first:first + count]
        # A flicker light (4) redraws its state every states[1] time; the game cannot run one where that is zero.
        if flags & 1 and count > 1 and duration > 0 and (not flags & 4 or states[1][4] > 0):
            animated.append((flags, duration, states))
        elif count:
            *colour, _, _, data_count, data_index = states[0]
            for surface, slot, start in base['stateData'][data_index:data_index + data_count]:
                slots.setdefault(surface, {})[slot] = ([(value + 128) >> 8 & 255 for value in colour[:3]], start)
    cells = []
    for index, surface in enumerate(geometry.surfaces):
        if surface.num_verts < 3:
            continue  # Not exported.
        value, _, _, width, height, _, _ = base['surfaces'][index]
        if not width * height:  # Surfaces the game does not draw.
            cells.append((index, 1, 1, [0xfff]))
            continue
        source, at = base, index
        if value >= 0 and value & ~0x40000000 in replaced:
            source, at = mission, targets[replaced[value & ~0x40000000]]
            if mission['surfaces'][at][3:5] != (width, height):
                raise ValueError('Mission light map does not match its surface')
        colours = light_colours(source, at)
        for (red, green, blue), start in slots.get(index, {}).values():
            for pixel, intensity in enumerate(base['maps'][start:start + len(colours)] if start >= 0 else ()):
                if intensity >= 16:
                    colours[pixel] = add_light(colours[pixel], red * intensity >> 12, green * intensity >> 12, blue * intensity >> 12)
        if sunlight and surface.flags & 0x40:
            plane, side = geometry.planes[surface.plane_id], 1 if surface.flags & 0x80 else -1
            sun = sunlight((plane.x * side, plane.y * side, plane.z * side))
            colours = [add_light(colour, *sun) for colour in colours]
        cells.append((index, width, height, colours))
    if not cells:
        raise ValueError('Interior has no surfaces')
    # Shelf packing, tallest first, into the smallest power-of-two width that is not taller than wide.
    cells.sort(key=lambda cell: -cell[2])
    width = 1 << (max(max(cell[1] for cell in cells) + 2, math.isqrt(sum((cell[1] + 2) * (cell[2] + 2) for cell in cells))) - 1).bit_length()
    while True:
        x = y = row = 0
        placed = {}
        for index, cell_width, cell_height, _ in cells:
            if x + cell_width + 2 > width:
                x, y, row = 0, y + row, 0
            placed[index] = (x + 1, y + 1)
            x += cell_width + 2
            row = max(row, cell_height + 2)
        height = y + row
        if height <= width:
            break
        width *= 2
    atlas = Image.new('RGB', (width, height))
    for index, cell_width, cell_height, colours in cells:
        cell = Image.frombytes('RGB', (cell_width, cell_height), bytes(
            channel * 17 for colour in colours for channel in (colour >> 8 & 15, colour >> 4 & 15, colour & 15)))
        # Pasting at the eight neighbours first leaves a gutter of repeated edge texels around the map.
        for dx, dy in ((-1, -1), (1, -1), (-1, 1), (1, 1), (0, -1), (0, 1), (-1, 0), (1, 0), (0, 0)):
            atlas.paste(cell, (placed[index][0] + dx, placed[index][1] + dy))
    scale, coordinates = 1 << base['shift'], []
    for index, surface in enumerate(geometry.surfaces):
        if surface.num_verts >= 3:
            _, _, _, map_width, map_height, left, top = base['surfaces'][index]
            for _, texture in geometry.verts[surface.vert_id:surface.vert_id + surface.num_verts]:
                u, v = geometry.points2f[texture]
                if not map_width * map_height:
                    u = v = left = top = 0
                coordinates += [(placed[index][0] + (u * (surface.tsx + 1) + left) / scale + .5) / width,
                                (placed[index][1] + (v * (surface.tsy + 1) + top) / scale + .5) / height]
    output = io.BytesIO()
    atlas.save(output, 'PNG', optimize=True)
    sizes = {index: (cell_width, cell_height) for index, cell_width, cell_height, _ in cells if math.prod(base['surfaces'][index][3:5])}
    used, offsets, intensities, lights = {}, {}, bytearray(), []  # Cell number per surface, offset per distinct intensity map.
    for flags, duration, states in animated:
        packed = []
        for red, green, blue, _, time, data_count, data_index in states:
            entries = []
            for surface, _, start in base['stateData'][data_index:data_index + data_count]:
                texels = base['maps'][start:start + math.prod(sizes[surface])] if start >= 0 and surface in sizes else b''
                # The game adds nothing for an intensity under 16.
                if texels and len(texels) == math.prod(sizes[surface]) and max(texels) >= 16:
                    if texels not in offsets:
                        offsets[texels] = len(intensities)
                        intensities += texels
                    entries.append(struct.pack('<2i', used.setdefault(surface, len(used)), offsets[texels]))
            packed.append((struct.pack('<f3H2xi', time, red, green, blue, len(entries)), entries))
        if any(entries for _, entries in packed):
            lights.append(struct.pack('<Ifi', flags, duration, len(packed)) + b''.join(state + b''.join(entries) for state, entries in packed))
    animation = b''.join([struct.pack('<2i', len(lights), len(used)), *(struct.pack('<4H', *placed[surface], *sizes[surface]) for surface in used),
                          *lights, intensities]) if lights else None
    return output.getvalue(), struct.pack('<%df' % len(coordinates), *coordinates), animation


def pack_shelter(geometry, linked):
    """What keeps precipitation out of a building, for the test in DarkStar's InteriorShape::getWeatherDistance.

    Little-endian: bounding box (6f), plane and node counts (2i), planes (4f), BSP nodes (plane H, then front and back
    2h, where a negative number is -(leaf + 1)) and one byte per leaf: the faces of the box seen from it, 0x80 >> face
    for min x, y, z, max x, y, z. A linked interior has no nodes: the game draws no precipitation inside its box.
    """
    solid, planes, nodes = len(geometry.leaves_solid), [] if linked else geometry.planes, [] if linked else geometry.bsp_nodes
    # Leaf numbers under 43 are the reserved leaves outside the box, then come the solid leaves, then the other empty ones.
    leaves = [0 if 43 <= number < 43 + solid else (lambda leaf: geometry.pvs_bits[leaf.pvs_id] & 0xfc if leaf.flags >> 1 else 0)(
        geometry.leaves_empty[number if number < 43 else number - solid]) for number in range(solid + len(geometry.leaves_empty))]
    return b''.join([struct.pack('<6f2i', *geometry.min_point, *geometry.max_point, len(planes), len(nodes)),
                     *(struct.pack('<4f', plane.x, plane.y, plane.z, plane.d) for plane in planes),
                     *(struct.pack('<H2h', node.plane_id & 0xffff, node.front, node.back) for node in nodes), bytes(leaves)])


@functools.lru_cache(maxsize=None)
def vertex_count(model_path):
    return len(json.loads(model_path.read_text(encoding='utf-8'))['vertices']) // 3


def parse_mission(text):
    """Nested `instant Class "name" { key = "value"; };` objects up to the export end marker.

    DarkStar class and field names are case-insensitive, so both are stored lowercase.
    """
    root = {'class': 'root', 'name': '', 'fields': {}, 'children': []}
    stack = [root]
    for line in text.split('//--- export object end ---//')[0].splitlines():
        line = line.strip()
        opened = re.fullmatch(r'instant\s+(\w+)(?:\s+"([^"]*)")?\s*\{', line)
        field = re.fullmatch(r'([\w\[\]]+)\s*=\s*"(.*)";', line)
        empty = re.fullmatch(r'instant\s+(\w+)\s+"([^"]*)"\s*;', line)  # `instant SimGroup "RACE MaleHuman";` (RPG data)
        if empty:
            stack[-1]['children'].append({'class': empty[1].lower(), 'name': empty[2], 'fields': {}, 'children': []})
        elif opened:
            node = {'class': opened[1].lower(), 'name': opened[2] or '', 'fields': {}, 'children': []}
            stack[-1]['children'].append(node)
            stack.append(node)
        elif line == '};':
            if len(stack) == 1:
                raise ValueError('Unbalanced mission file')
            stack.pop()
        elif field:
            stack[-1]['fields'][field[1].lower()] = field[2]
    if len(stack) != 1:
        raise ValueError('Unbalanced mission file')
    return root


def rpg_places(nodes):
    """An RPG mission's named zones and town NPCs (Mods/RPG scripts/zone.cs InitZones, Ai.cs InitTownBots).
    zones: [{"name", "kind", "matrix"}] at the zone's drop points when they lie in the box its two markers span (a
    town: players appear there; a dungeon's drop the player back in a town), else at the box's centre.
    NPCs: (node, groups) StaticShapes of datablock RACE + "TownBot" at each TownBots group's marker, as the game spawns
    them at mission start."""
    zones, bots = [], []
    for node, groups in nodes:
        if node['class'] != 'simgroup' or not groups:
            continue
        markers = [item for item in node['children'] if item['class'] == 'marker' and 'position' in item['fields']]
        words = {item['name'].split(' ', 1)[0].upper(): item['name'].partition(' ')[2]
                 for item in node['children'] if item['class'] == 'simgroup'}
        if groups[-1] == 'zones' and ' ' in node['name'] and markers:
            kind, name = node['name'].split(' ', 1)
            if kind.upper() in ('WATER', 'MUSIC', 'ENTERSOUND', 'EXITSOUND', 'AMBIENTSOUND'):
                continue
            drops = [floats(item['fields']['position']) for group in node['children']
                     if group['class'] == 'simgroup' and group['name'].lower() == 'droppoints'
                     for item in group['children'] if item['class'] == 'marker' and 'position' in item['fields']]
            corners = [floats(item['fields']['position']) for item in markers[:2]]
            point = [sum(axis) / len(drops) for axis in zip(*drops)] if drops else None
            if not point or len(corners) == 2 and not all(min(a, b) <= v <= max(a, b) for v, a, b in zip(point[:2], *corners)):
                point = [sum(axis) / len(corners) for axis in zip(*corners)]
            zones.append({'name': name.strip(), 'kind': kind.upper(), 'matrix': placement(point, (0.0, 0.0, 0.0))})
        elif groups[-1] == 'townbots' and markers and words.get('RACE'):
            bots.append(({'class': 'staticshape', 'npc': True, 'name': words.get('NAME') or node['name'], 'children': [],
                          'fields': {'datablock': words['RACE'].strip() + 'TownBot', 'position': markers[0]['fields']['position'],
                                     'rotation': markers[0]['fields'].get('rotation', '0 0 0')}}, groups + (node['name'].lower(),)))
    return zones, bots


def walk(node, groups=()):
    yield node, groups
    for item in node['children']:
        yield from walk(item, groups + (node['name'].lower(),))


def floats(text, count=3):
    values = [float(value) for value in text.split()]
    if len(values) != count or not all(math.isfinite(value) for value in values):
        raise ValueError('Expected %d finite numbers: %s' % (count, text))
    return values


def rotation_rows(rotation):
    """DarkStar Euler matrix: row k is where the object's k axis points in file space."""
    sx, sy, sz = (math.sin(value) for value in rotation)
    cx, cy, cz = (math.cos(value) for value in rotation)
    return ((cy * cz - sy * sz * sx, cy * sz + sy * cz * sx, -cx * sy),
            (-cx * sz, cx * cz, sx),
            (sy * cz + cy * sz * sx, sy * sz - cy * cz * sx, cx * cy))


def placement(position, rotation):
    """Three.js column-major matrix for a mission position and DarkStar Euler rotation (radians).

    DarkStar multiplies row vectors by its Euler matrix, so the file-space axes are the matrix
    rows. File (x, y, z-up) maps to viewer (x, z, -y), the basis the model JSON already uses.
    """
    rows = rotation_rows(rotation)
    viewer = lambda v: (v[0], v[2], -v[1])  # noqa: E731
    x_axis, y_axis, z_axis = viewer(rows[0]), viewer(rows[2]), [-value for value in viewer(rows[1])]
    return [*x_axis, 0, *y_axis, 0, *z_axis, 0, *viewer(position), 1]


class Install:
    """Read-only view of a Tribes `base` folder: loose files, volumes and script datablocks."""

    def __init__(self, game_base, resources=()):
        game_base = Path(game_base)
        if (game_base / 'base').is_dir():
            game_base = game_base / 'base'
        if not game_base.is_dir():
            raise ValueError('Game folder not found: %s' % game_base)
        self.base = game_base
        self.resources = [Path(folder) for folder in resources]  # Other mods' folders a mission collection mounts from (dox, lt).
        self._folders, self._volumes, self._hashes, self._scripts, self._everything = {}, {}, {}, {}, None
        self.converted = {}  # (interior bytes hash, palette name) -> exported model file

    def files(self, folder):
        if folder not in self._folders:
            self._folders[folder] = {path.name.lower(): path for path in sorted(folder.iterdir()) if path.is_file()} if folder.is_dir() else {}
        return self._folders[folder]

    def find(self, name, folders):
        """A loose file by case-insensitive name; newer installs ship `.zip` where missions say `.vol`."""
        name = Path(name).name.lower()
        swapped = {'.vol': '.zip', '.zip': '.vol'}.get(Path(name).suffix)
        for folder in folders:
            for candidate in (name, Path(name).stem + swapped if swapped else name):
                if candidate in self.files(folder):
                    return self.files(folder)[candidate]
        return None

    def volume(self, path):
        if path not in self._volumes:
            self._volumes[path] = open_volume(path)
        return self._volumes[path]

    def sha256(self, path):
        if path not in self._hashes:
            with path.open('rb') as stream:
                self._hashes[path] = hashlib.file_digest(stream, 'sha256').hexdigest()
        return self._hashes[path]

    def everything(self):
        """Every member of every volume directly in the base folder, for resources a mission uses without mounting."""
        if self._everything is None:
            self._everything = {}
            for path in self.files(self.base).values():
                if path.suffix.lower() in ('.vol', '.zip'):
                    try:
                        for name, reader in self.volume(path).items():
                            self._everything.setdefault(name, reader)
                    except (ValueError, OSError, zipfile.BadZipFile):
                        pass
        return self._everything

    def shapes(self, mission_folder):
        """Datablock name -> shape file, read from every script the install and the mission folder carry."""
        return {name: block['shape'] for name, block in self.datablocks(mission_folder).items() if 'shape' in block}

    def datablocks(self, mission_folder):
        """Datablock name -> {'shape': file stem, 'light': ItemData light (type, radius, time, colour)}, as available."""
        def scan(text, found):
            # A block may end mid-line: the RPG mod writes whole datablocks on one line (rpgstaticshape.cs).
            for block in re.finditer(r'^[ \t]*\w+Data[ \t]+(\w+)\s*\{(.*?)\};', text, re.S | re.M):
                shape = re.search(r'shapeFile\s*=\s*"([^"]+)"', block[2])
                if shape:
                    found.setdefault(block[1].lower(), {})['shape'] = Path(shape[1]).stem
                # Item::getLight: 1 constant, 2 pulsing (radius 3, period 1.5 s and white unless set).
                kind = re.search(r'lightType\s*=\s*(\d+)', block[2])
                if kind and kind[1] in ('1', '2'):
                    value = lambda key, default: (re.search(key + r'\s*=\s*\{?([^;}]+)', block[2]) or [None, default])[1]  # noqa: E731
                    found.setdefault(block[1].lower(), {})['light'] = {
                        'type': int(kind[1]), 'radius': float(value('lightRadius', '3')), 'time': float(value('lightTime', '1.5')),
                        'color': [float(part) for part in re.split(r'[\s,]+', value('lightColor', '1 1 1').strip())][:3]}

        if self.base not in self._scripts:
            found = {}
            for name, reader in self.everything().items():
                if name.endswith('.cs'):
                    scan(reader().decode('cp1252', 'replace'), found)
            for path in sorted(self.base.rglob('*.cs')):
                scan(path.read_text(encoding='cp1252', errors='replace'), found)
            self._scripts[self.base] = found
        if mission_folder not in self._scripts:
            found = {}
            if self.base not in mission_folder.parents and mission_folder != self.base:
                # A mod's missions folder (Mods/RPG/MISSIONS) has the mod's scripts beside it (Mods/RPG/scripts).
                mod = mission_folder.parent if mission_folder.name.lower() == 'missions' else None
                for path in sorted(mod.glob('scripts/*.cs') if mod else []) + sorted(mission_folder.glob('*.cs')):
                    scan(path.read_text(encoding='cp1252', errors='replace'), found)
            self._scripts[mission_folder] = found
        return {**self._scripts[self.base], **self._scripts[mission_folder]}


def map_id(name):
    return re.sub(r'[^a-z0-9_-]', '_', name.lower())


def mission_resources(install, mission_path, nodes):
    """Mount a mission's resources in game order; shared by map and catalog imports."""
    # A mod keeps its volumes beside its missions folder (opencall3/opencall3.zip, opencall3/missions/*.mis).
    folders = [mission_path.parent, mission_path.parent.parent, install.base / 'missions', install.base, *install.resources]
    resources, provenance, warnings = {}, [], []
    for node, _ in nodes:
        if node['class'] != 'simvolume' or not node['fields'].get('filename'):
            continue
        path = install.find(node['fields']['filename'], folders)
        if not path:
            warnings.append('Volume not found: ' + node['fields']['filename'])
            continue
        resources.update(install.volume(path))  # Later volumes win.
        provenance.append({'volume': path.name, 'sha256': install.sha256(path)})

    def read(name):
        name = Path(name).name.lower()
        reader = resources.get(name) or install.everything().get(name)
        if reader:
            return reader()
        path = install.find(name, folders)
        if not path:
            raise ValueError('Required map resource missing: ' + name)
        return path.read_bytes()

    return folders, resources, provenance, warnings, read


def export_mounted_interior(stem, source, read, texture_png):
    """Export mounted DIS/DML/DIG bytes with decoded PNG sizes, without writing a catalog.

    texture_png(name) returns PNG bytes or None. Map imports tolerate absent textures;
    catalog callers can reject them. All exporter writes stay in a temporary directory.
    """
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / (stem + '.dis')).write_bytes(source)
        shape = interiorshape.interiorshape()
        shape.load_binary(source)
        for item in shape.get_dml_list()[:1] + shape.get_dig_list():
            name = item.decode('cp1252')
            if Path(name).name != name or '\\' in name:
                raise ValueError('Interior resource must be a filename: ' + name)
            (work / name).write_bytes(read(name))
        materials = interior_dml.dml()
        materials.load_binary(read(shape.get_dml_list()[0].decode('cp1252')))
        for material in materials.materials:
            name = material.name
            png = texture_png(name) if name.strip() else None
            if png:
                (work / (Path(name).stem + '.png')).write_bytes(png)
        with contextlib.redirect_stdout(io.StringIO()):
            export_interior.main(str(work / (stem + '.dis')), str(work), str(work), str(work))
        model = json.loads((work / (stem + '.json')).read_text(encoding='utf-8'))
        if not model.get('vertices'):
            raise ValueError('Nothing to draw')
        return model


def terrain_material_pairs(block):
    dtype = '<u2' if block.get('wideMaterials') else 'u1'
    return np.frombuffer(block['materials'], dtype).reshape(block['size'], block['size'], 2)


def stitch_terrain(index, read_block):
    """A terrain of several different blocks (Starsiege: a 12 x 12 grid of 32 blocks) as one block: the grid's
    heights, materials and lightmaps laid side by side, neighbours sharing their edge rows. Rows run along file y."""
    blocks = {number: read_block(number) for number in sorted(set(index['blockMap']))}
    first_block = blocks[index['blockMap'][0]]
    size, light_width = first_block['size'], first_block['lightWidth']
    if any(block['size'] != size or block['lightWidth'] != light_width for block in blocks.values()):
        raise ValueError('Terrain blocks differ in size')
    columns, rows, step = index['columns'], index['rows'], light_width - 1
    if rows != columns:
        raise ValueError('Only square terrain grids are supported')
    heights = np.zeros((rows * size + 1, columns * size + 1), '<f4')
    wide = any(block.get('wideMaterials') for block in blocks.values())
    materials = np.zeros((rows * size, columns * size, 2), '<u2' if wide else 'u1')
    light = np.zeros((rows * step + 1, columns * step + 1), '<u2')
    for row in range(rows):
        for column in range(columns):
            block = blocks[index['blockMap'][row * columns + column]]
            heights[row * size:(row + 1) * size + 1, column * size:(column + 1) * size + 1] = \
                np.frombuffer(block['heights'], '<f4').reshape(size + 1, size + 1)
            materials[row * size:(row + 1) * size, column * size:(column + 1) * size] = terrain_material_pairs(block)
            light[row * step:(row + 1) * step + 1, column * step:(column + 1) * step + 1] = \
                np.frombuffer(block['light'], '<u2').reshape(light_width, light_width)
    return {'size': rows * size, 'heights': heights.tobytes(), 'materials': materials.tobytes(), 'lightWidth': rows * step + 1,
            'light': light.tobytes(), **({'wideMaterials': True} if wide else {})}


def clip_preview(path):
    """A placed model's preview for baking its power clip. A texture the install lacks is stored as '' (the page
    draws it magenta), which load_model_data refuses; the clip keeps no texture names, so a slot label stands in."""
    names = json.loads(Path(path).read_text(encoding='utf-8')).get('material_textures') or []
    return load_model_data(path, material_overrides={str(slot): '[Slot %d: missing]' % slot for slot, name in enumerate(names) if name == ''})


def import_mission(install, mission_path, root, model_dir=ROOT / 'static/model_json', mission=None):
    """Write one mission's pack to root/maps/<id>; returns its scene. Shared textures go to root/textures.
    `mission` is an already read node tree (tools/starsiege_mission.py); else the file is a Tribes text mission."""
    mission = mission or parse_mission(mission_path.read_text(encoding='cp1252', errors='replace'))
    nodes = list(walk(mission))
    folders, resources, provenance, warnings, read = mission_resources(install, mission_path, nodes)

    def first(kind):
        return next((node['fields'] for node, _ in nodes if node['class'] == kind), {})

    palettes, haze = {}, None
    try:
        palettes, haze = read_palettes(read(first('simpalette')['filename']))
    except (KeyError, ValueError, struct.error):
        pass  # Installs with PNG textures ship no palette.

    def store(data, suffix):
        """Shared, content-named file under root/textures, so identical data is stored once."""
        stored = hashlib.sha1(data).hexdigest()[:20] + suffix
        (root / 'textures').mkdir(parents=True, exist_ok=True)
        if not (root / 'textures' / stored).exists():
            (root / 'textures' / stored).write_bytes(data)
        return stored

    def texture(name, alpha=False):
        """Stored PNG for a material bitmap; None when the install has no such bitmap."""
        for candidate in (Path(name).stem + '.png', Path(name).stem + '.bmp'):
            try:
                return store(bitmap_png(read(candidate), palettes, alpha), '.png')
            except (ValueError, KeyError, OSError, struct.error):
                continue
        return None

    def attributes(name):
        """Attribute flags of a material bitmap the install has as a PBMP, else 0."""
        try:
            return bitmap_attributes(read(Path(name).stem + '.bmp'))
        except (ValueError, KeyError, OSError, struct.error):
            return 0

    def material_names(name):
        materials = interior_dml.dml()
        materials.load_binary(read(name))
        return [material.name for material in materials.materials]

    terrain_node = first('simterrain')
    if 'tedfilename' not in terrain_node:
        raise ValueError('Mission has no terrain')
    # Missions mount their terrain volume by convention; one that does not still gets <terrain>.ted from beside it.
    terrain_volume = install.find(Path(terrain_node['tedfilename']).stem + '.ted', folders)
    if Path(terrain_node['tedfilename']).name.lower() not in resources and terrain_volume:
        resources.update(install.volume(terrain_volume))
        provenance.append({'volume': terrain_volume.name, 'sha256': install.sha256(terrain_volume)})
    index = read_terrain_index(read(terrain_node['tedfilename']))
    block_file = lambda number: read_terrain_block(read('%s#%d.dtb' % (Path(terrain_node['tedfilename']).stem, number)))  # noqa: E731
    if len(set(index['blockMap'])) == 1:  # Tribes: one block repeated without end.
        block = block_file(index['blockMap'][0])
    else:  # A grid of different blocks drawn once, as one big block.
        block = stitch_terrain(index, block_file)
        index = {**index, 'columns': 1, 'rows': 1}
    # The block's own size is used: its arrays prove it, while some editors write a wrong detail count in the index.
    terrain_materials, textures = material_names(index['materialList']), {}
    for slot in np.unique(terrain_material_pairs(block)[:, :, 1]).tolist():
        if slot == 0xffff:
            continue
        stored = texture(terrain_materials[slot]) if slot < len(terrain_materials) else None
        if stored:
            textures[slot] = stored
        else:
            warnings.append('Missing terrain texture: %s' % (terrain_materials[slot] if slot < len(terrain_materials) else 'slot %d' % slot))

    def convert(stem, kind):
        """Export a building or shape the catalog lacks (a custom map's own) from the install into root/models."""
        suffix = '.dis' if kind == 'interior' else '.dts'
        try:
            source = read(stem + suffix)
        except ValueError:
            return None
        key = (hashlib.sha1(source).hexdigest(), first('simpalette').get('filename', '').lower())
        if key not in install.converted:
            install.converted[key] = None
            with tempfile.TemporaryDirectory() as work:
                work = Path(work)
                try:
                    (work / (stem + suffix)).write_bytes(source)
                    if kind == 'interior':
                        def decoded(name):
                            png = texture(name)
                            return (root / 'textures' / png).read_bytes() if png else None
                        model = export_mounted_interior(stem, source, read, decoded)
                    else:
                        with contextlib.redirect_stdout(io.StringIO()):
                            export_model.main(str(work / (stem + suffix)), str(work))
                        model = json.loads((work / (stem + '.json')).read_text(encoding='utf-8'))
                    if not model.get('vertices'):
                        raise ValueError('Nothing to draw')  # The shape exporter writes an empty model for meshes it cannot read.
                    # An additive bitmap (BMA_ADDITIVE) adds itself to the scene; the viewer reads that as flag 0x10000.
                    if model.get('material_flags'):
                        model['material_flags'] = [flags | (0x10000 if attributes(name) & 16 else 0)
                                                   for flags, name in zip(model['material_flags'], model['material_textures'])]
                    # Names in brackets stand for slots without a texture; a texture the install lacks stays empty.
                    # Shape bitmaps keep their transparency (colour-keyed and translucent PBMPs); buildings stay as baked.
                    model['material_textures'] = [name if name.startswith('[') else texture(name, alpha=kind != 'interior') or ''
                                                  for name in model['material_textures']] or ['[No material]']
                    data = json.dumps(model).encode()
                    name = '%s-%s.json' % (map_id(stem), hashlib.sha1(data).hexdigest()[:12])
                    (root / 'models').mkdir(parents=True, exist_ok=True)
                    (root / 'models' / name).write_bytes(data)
                    install.converted[key] = name
                except Exception:  # The exporter is tolerant of stock files only; any failure just leaves a placeholder.
                    pass
        return install.converted[key]

    def power_animation(stem, model, source):
        """The shape's baked "power" sequence, which StaticShape::onPower plays on a powered base: a JSON file (layout,
        times, IFL material remaps) naming a float32 file of vertex frames; None when the shape has no such sequence."""
        try:
            data = read(stem + '.dts')
        except ValueError:
            return None
        key = ('power', hashlib.sha1(data).hexdigest(), model)
        if key not in install.converted:
            install.converted[key] = None
            from tools.animate_t1 import load_animated_model
            with tempfile.TemporaryDirectory() as work:
                (Path(work) / (stem + '.dts')).write_bytes(data)
                try:
                    preview = clip_preview(root / 'models' / model if source == 'pack' else model_dir / (model + '.json'))
                    with contextlib.redirect_stdout(io.StringIO()):
                        baked = load_animated_model(stem, Path(work) / (stem + '.dts'), preview, only='power')
                except Exception:  # As the shape exporter: a file it cannot read just stays still.
                    return None
            if baked['animation_clips']:
                clip = baked['animation_clips'][0]
                frames = np.array([frame['vertices'] for frame in clip['frames']], dtype='<f4')
                slots = len(preview['material_textures'])  # A remap to a slot the model lacks is dropped.
                ifl = [keys for keys in ([key for key in track if key[1] < slots and key[2] < slots] for track in clip.get('ifl', [])) if keys]
                install.converted[key] = store(json.dumps({
                    'frames': store(frames.tobytes(), '.bin'), 'times': clip['times'], 'duration': clip['duration'],
                    'loop': clip['loop'], 'ifl': ifl, 'uvs': baked['uvs'], 'indices': baked['indices'],
                    'groups': baked['groups']}).encode(), '.json')
        return install.converted[key]

    sun = next((node['fields'] for node, _ in nodes if node['class'] == 'planet' and node['fields'].get('castshadows', '').lower() == 'true'), {})
    light = next((node['fields'] for node, _ in nodes if node['class'] == 'simlight' and node['fields'].get('type') == '1'), None)
    # SimLightSet::getSceneLighting adds every light's ambient to the scene's (a point light's is nearly always 0).
    ambient = [floats(node['fields'].get('ambient', '0 0 0')) for node, _ in nodes
               if node['class'] == 'simlight' and (sun or node['fields'] is not light)]
    if not sun and light:  # No shadow-casting planet: a directional SimLight (TS::Light type 1) shining along its aim is the sun.
        x, y, z = floats(light.get('aim', '0 0 -1'))
        sun = {'azimuth': math.degrees(math.atan2(-y, -x)) - 90 if x or y else 0,
               'incidence': math.degrees(math.asin(max(-1, min(1, -z / (math.hypot(x, y, z) or 1))))),
               'intensity': light.get('color', '0.6 0.6 0.6'), 'ambient': light.get('ambient', '0.4 0.4 0.4')}
    sun = {'azimuth': float(sun.get('azimuth', 0)), 'incidence': float(sun.get('incidence', 45)),
           'intensity': floats(sun.get('intensity', '0.6 0.6 0.6')), 'ambient': floats(sun.get('ambient', '0.4 0.4 0.4'))}
    sun['ambient'] = [sum(channel) for channel in zip(sun['ambient'], *ambient)]
    # Toward the sun in file space, as ArenaPrototype's PlanetPosition.
    turn, climb = math.radians(sun['azimuth'] + 90), math.radians(max(-89, min(89, sun['incidence'])))
    sun_direction = (math.cos(climb) * math.cos(turn), math.cos(climb) * math.sin(turn), math.sin(climb))

    def detail(candidate):
        """A placed interior's shape, the detail level export_interior draws and a reader of the file names it holds."""
        shape = interiorshape.interiorshape()
        shape.load_binary(read(candidate))
        return (shape, max(shape.lods, key=lambda lod: lod.min_pixels),
                lambda offset: shape.name_buffer[offset:shape.name_buffer.index(b'\0', offset)].decode('cp1252'))

    def lightmap(instance, stem, rotation, model_path):
        """Atlas and its coordinates for a placed building; None keeps the plain mission-sun shading.

        The mission's lit instance (name.N.dis) carries the sun and shadows. Without one (lighting volume
        missing, or a building placed without relighting) the building's own lighting plus the sun is used.
        """
        def sunlight(normal):
            rows = rotation_rows(rotation)
            facing = (1 + sum(sum(normal[k] * rows[k][axis] for k in range(3)) * sun_direction[axis] for axis in range(3))) / 2
            return [min(15, int(max(0, ambient + intensity * facing) * 16)) if facing > 0 else 0
                    for ambient, intensity in zip(sun['ambient'], sun['intensity'])]

        for candidate in (instance, stem + '.dis'):
            try:
                shape, lod, name = detail(candidate)
                lit = name(shape.lod_lightstate_offset[lod.light_state_index])
                base, mission = read_lighting(read(lit)), None
                if base['replaced'] is not None:
                    # name-<state><lod><light state>-<instance>.dil replaces maps of the building's own name-<...>.dil.
                    base, mission = read_lighting(read(re.sub(r'(-\d+)-[^-]*$', r'\1.dil', lit))), base
                png, coordinates, animation = bake_lightmap(read_geometry(read(name(lod.geometry_file_offset))), base, mission,
                                                            None if mission or shape.linked_interior else sunlight)
                if len(coordinates) // 8 == vertex_count(model_path):  # Else the preview model is of other geometry.
                    return {'map': store(png, '.png'), 'uv': store(coordinates, '.uv'), **({'anim': store(animation, '.anim')} if animation else {})}
            except Exception:  # The interior readers are tolerant of stock files only; any failure tries the next source.
                pass
        return None

    def shelter(instance, stem):
        """Stored pack_shelter data for a placed building, so rain and snow stay out of it; None lets them through."""
        for candidate in (instance, stem + '.dis'):
            try:
                shape, lod, name = detail(candidate)
                return store(pack_shelter(read_geometry(read(name(lod.geometry_file_offset))), shape.linked_interior), '.bsp')
            except Exception:  # As for the lightmap: any failure tries the next source.
                pass
        return None

    weather = first('snowfall')  # Rain or snow; the game leaves it hidden unless the mission says otherwise.
    try:
        weather = {'rain': weather.get('rain', '').lower() == 'true', 'intensity': max(0, min(1, float(weather['intensity']))),
                   'wind': floats(weather.get('wind', '0 0 0'))} if weather.get('suspendrendering', '').lower() == 'false' else None
    except (KeyError, ValueError):
        weather = None
    # The browser's custom buildings use one chosen mission palette. Maps must keep
    # exporting their own mounted version (and vertex order for lightmap UVs).
    custom_buildings = t1_building_names(model_dir)
    models = {path.stem.lower(): path.stem for path in model_dir.glob('*.json') if path.stem not in custom_buildings}
    datablocks = install.datablocks(mission_path.parent)
    shapes = {name: block['shape'] for name, block in datablocks.items() if 'shape' in block}
    objects, viewpoints, missing, unlit, lights = [], [], set(), set(), []
    zones, bots = rpg_places(nodes)
    for entity, (node, groups) in enumerate(nodes + bots):
        fields = node['fields']
        if 'position' not in fields or node['class'] == 'simterrain':
            continue
        matrix = placement(floats(fields['position']), floats(fields.get('rotation', '0 0 0')))
        if node['class'] == 'simlight':  # A point light (TS::Light type 2); static ones are already in the baked lightmaps.
            if fields.get('type') == '2' and float(fields.get('range', 0)) > 0:
                lights.append({'position': matrix[12:15], 'range': float(fields['range']), 'color': floats(fields.get('color', '1 1 1')),
                               'static': fields.get('isstatic', '').lower() == 'true'})
            continue
        if node['class'] == 'marker':
            if 'observerdroppoints' in groups:
                viewpoints.append(matrix)
            continue
        if node['class'] == 'droppoint':  # Starsiege vehicle drop points: views from about a HERC's cockpit height.
            x, y, z = floats(fields['position'])
            viewpoints.append(placement((x, y, z + 8), floats(fields['rotation'])))
            continue
        if node['class'] == 'interiorshape':
            shape, kind = re.sub(r'(\.\d+)?\.dis$', '', fields.get('filename', ''), flags=re.I), 'interior'
        else:  # A Tribes datablock names its shape; a Starsiege shape carries its file.
            shape, kind = shapes.get(fields.get('datablock', '').lower()) or Path(fields.get('shapefile', '')).stem, 'shape'
        if not shape:
            continue
        model, source = models.get(shape.lower()), 'catalog'
        if not model:
            model, source = convert(shape, kind), 'pack'
        if not model:
            missing.add('%s %s' % (kind, shape.lower()))
        objects.append({'name': fields.get('name') or node['name'] or shape, 'model': model, 'source': source, 'matrix': matrix,
                        'entity': entity, 'classname': node['class'], 'datablock': fields.get('datablock', ''),
                        'npc': node.get('npc', False) or node['class'] in ('player', 'aiplayer')})
        if model and node['class'] in ('staticshape', 'sensor', 'turret') and fields.get('datablock'):
            animation = power_animation(shape, model, source)  # Tribes datablocks only; Starsiege's scripts differ.
            if animation:
                objects[-1]['animation'] = animation
        if node['class'] == 'item':
            if fields.get('rotates', '').lower() == 'true':
                objects[-1]['spin'] = True  # Item::clientProcess turns it 3 rad/s about z.
            glow = datablocks.get(fields.get('datablock', '').lower(), {}).get('light')
            if glow:
                lights.append({'position': matrix[12:15], 'range': glow['radius'], 'color': glow['color'], 'static': False,
                               **({'pulse': glow['time']} if glow['type'] == 2 else {})})
        if model and kind == 'interior':
            light = lightmap(fields['filename'], shape, floats(fields.get('rotation', '0 0 0')),
                             root / 'models' / model if source == 'pack' else model_dir / (model + '.json'))
            if light:
                objects[-1]['light'] = light
            else:
                unlit.add(shape.lower())
            cover = shelter(fields['filename'], shape)  # Every map: the page's Weather list can lend a dry one rain.
            if cover:
                objects[-1]['shelter'] = cover
    warnings += ['No preview model for ' + item for item in sorted(missing)]
    shapeless = sorted({node['fields']['datablock'] for node, _ in bots if not shapes.get(node['fields']['datablock'].lower())})
    if shapeless:  # The mod's scripts are not beside its missions folder (e.g. a staged mission without its mod).
        warnings.append('Town NPCs left out, no datablock for: ' + ', '.join(shapeless))
    if unlit:
        warnings.append('No lightmap, plain sun shading instead: ' + ', '.join(sorted(unlit)))

    if not viewpoints:  # Training and some custom missions have no observer cameras: look down on the placed objects.
        centre = first('missioncenterpos')
        x, y = (float(centre.get('x', 0)) + float(centre.get('w', 0)) / 2, float(centre.get('y', 0)) + float(centre.get('h', 0)) / 2)
        if objects:
            x, y = (sum(item['matrix'][12] for item in objects) / len(objects), -sum(item['matrix'][14] for item in objects) / len(objects))
        top = max(struct.unpack('<%df' % (len(block['heights']) // 4), block['heights']))
        viewpoints.append(placement((x, y - 150, top + 60), (-.5, 0, 0)))

    # Sky, as ArenaPrototype's TribesUnityEnvironment draws it: sixteen panels of the sky material list's textures
    # with caps in corner texels of the first one, or a plain sky colour for a mission without a material list.
    # Fog uses the palette haze colour, else the first texture's bottom-left texel, else the sky colour.
    sky = first('sky')
    try:
        dome = {'color': [round(max(0, min(1, value)) * 255) for value in floats(sky.get('skycolor', ''))]}
    except ValueError:
        dome = {'color': [128, 140, 150]}
    try:
        stored = [texture(name) for name in material_names(sky['dmlname'])]
        with Image.open(root / 'textures' / stored[0]) as image:
            image = image.convert('RGB')
            slots = [int(sky.get('textures[%d]' % slot, slot % 2)) for slot in range(16)]
            dome = {'textures': [None if value < 0 else stored[value % len(stored)] for value in slots],
                    'size': float(sky.get('size', 600)), 'feature': float(sky.get('featureposition', 0)),
                    'top': list(image.getpixel((0, 0))), 'bottom': list(image.getpixel((image.width - 1, image.height - 1)))}
            haze = haze or list(image.getpixel((0, image.height - 1)))
    except (KeyError, ValueError, IndexError, TypeError, OSError, struct.error):
        haze = haze or dome['color']
    # Sky objects, after ArenaPrototype's TribesUnityEnvironment: each planet that has a bitmap (suns and moons), the
    # star field's three colours, and the six lens flare bitmaps when a planet asks for a flare.
    planets, stars, flare = [], None, None
    for node, _ in nodes:
        fields = node['fields']
        if node['class'] == 'starfield':
            stars = [floats(fields.get('colors[%d]' % shade, default)) for shade, default in enumerate(('1 1 1', '.5 .5 .5', '.25 .25 .25'))]
        if node['class'] == 'planet' and fields.get('filename'):
            stored = texture(fields['filename'], True)
            if not stored:
                warnings.append('Missing planet bitmap: ' + fields['filename'])
                continue
            planets.append({'texture': stored, 'azimuth': float(fields.get('azimuth', 0)), 'incidence': float(fields.get('incidence', 30)),
                            'size': float(fields.get('size', 2000)), 'distance': float(fields.get('distance', 19000)),
                            'intensity': floats(fields.get('intensity', '0 0 0')), 'flare': fields.get('uselensflare', '').lower() == 'true'})
    if any(planet['flare'] for planet in planets):
        try:
            flare = [texture(name, True) for name in material_names('lensflare.dml')[:6]]
        except (ValueError, KeyError, struct.error):
            pass
        if not flare or len(flare) < 6 or not all(flare):
            flare = None
            warnings.append('Lens flare bitmaps not found')

    description = install.find(mission_path.stem + '.dsc', folders)
    kind = re.search(r'\$MDESC::Type\s*=\s*"([^"]*)"', description.read_text(encoding='cp1252', errors='replace')) if description else None
    scene = {
        'id': map_id(mission_path.stem), 'mission': mission_path.stem, 'type': kind[1] if kind else '',
        'terrain': {'squares': block['size'], 'unit': index['unit'], 'columns': index['columns'], 'rows': index['rows'],
                    'position': floats(terrain_node.get('position', '0 0 0')), 'lightWidth': block['lightWidth'],
                    'textures': textures, **({'wideMaterials': True} if block.get('wideMaterials') else {}),
                    'visibleDistance': float(terrain_node.get('visibledistance', 500)),
                    'hazeDistance': float(terrain_node.get('hazedistance', 250)),
                    # The viewer draws haze the way DarkStar does (see applySettings); other games' packs leave this out.
                    'hazeModel': 'darkstar'},
        'sun': sun, 'lights': lights,
        'haze': haze, 'sky': dome, 'planets': planets, 'stars': stars, 'flare': flare, 'weather': weather, 'objects': objects, 'viewpoints': viewpoints, 'warnings': warnings,
        **({'zones': zones} if zones else {})}

    # Build beside the target, then swap, so a failed import never leaves a half-written map.
    target = root / 'maps' / scene['id']
    target.parent.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix='importing-', dir=target.parent))
    (staging / 'heights.bin').write_bytes(block['heights'])
    (staging / 'materials.bin').write_bytes(block['materials'])
    (staging / 'light.bin').write_bytes(block['light'])
    (staging / 'scene.json').write_text(json.dumps(scene), encoding='utf-8')
    (staging / 'SOURCES.json').write_text(json.dumps({
        'mission': {'file': mission_path.name, 'sha256': hashlib.sha256(mission_path.read_bytes()).hexdigest()},
        'policy': 'Volumes mounted by the mission, later volumes win; then other base volumes; then loose files.',
        'volumes': provenance}, indent=2), encoding='utf-8')
    if (target / 'scene.json').is_file():
        shutil.rmtree(target)
    staging.rename(target)
    return scene


def import_maps(game_base, output, missions=None, replace=False, model_dir=ROOT / 'static/model_json'):
    """Import every mission of an install, or the given mission files/folders. Returns a report."""
    install = Install(game_base)
    paths = []
    for item in [Path(item) for item in missions or [install.base / 'missions']]:
        found = sorted(item.glob('*.[mM][iI][sS]')) if item.is_dir() else [item] if item.is_file() and item.suffix.lower() == '.mis' else []
        if not found:
            raise ValueError('No mission files found: %s' % item)
        paths += found
    output = Path(output)
    report = {'imported': [], 'skipped': [], 'failed': {}, 'warnings': {}}
    for path in paths:
        if not replace and (output / 'maps' / map_id(path.stem) / 'scene.json').is_file():
            report['skipped'].append(path.stem)
            continue
        try:
            scene = import_mission(install, path, output, model_dir)
        except (ValueError, KeyError, IndexError, OSError, struct.error, zipfile.BadZipFile) as error:
            report['failed'][path.stem] = str(error) or type(error).__name__
            for leftover in (output / 'maps').glob('importing-*'):
                shutil.rmtree(leftover, ignore_errors=True)
            continue
        report['imported'].append(path.stem)
        if scene['warnings']:
            report['warnings'][path.stem] = scene['warnings']
    maps = []
    for scene_path in sorted((output / 'maps').glob('*/scene.json')) if (output / 'maps').is_dir() else []:
        scene = json.loads(scene_path.read_text(encoding='utf-8'))
        maps.append({'id': scene['id'], 'name': scene['mission'], 'type': scene['type'], 'warnings': len(scene['warnings'])})
    output.mkdir(parents=True, exist_ok=True)
    (output / 'index.json').write_text(json.dumps(sorted(maps, key=lambda item: item['name'].lower())), encoding='utf-8')
    if report['imported'] or not (output / 'terrain-sets.json').is_file():
        from t1_terrain_sets import build_sets  # The Terrain list: other worlds' and Tribes 2's tiles (~1 min).
        try:
            build_sets(install, output, output.parent / 't2-maps/base/textures/terrain')
        except (ValueError, KeyError, OSError, struct.error, zipfile.BadZipFile) as error:
            report['failed']['Terrain sets'] = str(error) or type(error).__name__
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--game-base', type=Path, required=True, help='Tribes folder or its base folder')
    parser.add_argument('--mission', type=Path, action='append', help='mission file or folder of missions; default: every mission in the install')
    parser.add_argument('--output', type=Path, default=LOCAL_DATA / 't1-maps')
    parser.add_argument('--replace', action='store_true', help='re-import maps that already exist in the output')
    args = parser.parse_args()
    result = import_maps(args.game_base, args.output, args.mission, args.replace)
    print('Imported %d, skipped %d existing, failed %d into %s' % (
        len(result['imported']), len(result['skipped']), len(result['failed']), args.output))
    for name, reason in result['failed'].items():
        print('Failed:', name, '-', reason)
    for name, items in result['warnings'].items():
        for item in items:
            print('Warning:', name, '-', item)
