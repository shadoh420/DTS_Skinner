"""Tribes 1 map import and serving boundaries; the real import runs only when T1_GAME_BASE is set."""
import hashlib
import io
import json
import math
import os
from pathlib import Path
import re
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from PIL import Image

from app import app
from tools.import_t1_map import (Install, bake_lightmap, bitmap_attributes, bitmap_png, clip_preview, import_maps, interior_dml, light_colours, lzh_expand, map_id,
                                 open_volume, pack_shelter, parse_mission, placement, read_lighting, read_palettes,
                                 read_terrain_block, read_terrain_index, rpg_places, walk)

MISSION = '''//--- export object begin ---//
instant SimGroup "MissionGroup" {
	instant SimVolume "tedFile" {
		fileName = "Raindance.ted";
	};
	instant InteriorShape {
		filename = "cube.0.dis";
		position = "1 2 3";
	};
};
//--- export object end ---//
exec("server/game/ctf");
'''


def pvol(members):
    """A classic volume: {name: (stored bytes, expanded size, compression)}."""
    blocks, records, names = b'', b'', b''
    for name, (stored, size, compression) in members.items():
        records += struct.pack('<IIIIB', 0, len(names), 8 + len(blocks), size, compression)
        blocks += b'VBLK' + len(stored).to_bytes(3, 'little') + b'\x80' + stored
        names += name.encode() + b'\0'
    return (b'PVOL' + struct.pack('<I', 8 + len(blocks)) + blocks + b'vols' + struct.pack('<I', len(names)) + names
            + b'\0' * (len(names) & 1) + b'voli' + struct.pack('<I', len(records)) + records)


def chunk(tag, body):
    return tag + struct.pack('<I', len(body)) + body


class T1MapTests(unittest.TestCase):
    def test_mission_parser_is_case_insensitive_and_stops_at_export_end(self):
        nodes = list(walk(parse_mission(MISSION)))
        self.assertEqual([(node['class'], node['name'], groups) for node, groups in nodes][1:], [
            ('simgroup', 'MissionGroup', ('',)), ('simvolume', 'tedFile', ('', 'missiongroup')),
            ('interiorshape', '', ('', 'missiongroup'))])
        self.assertEqual((nodes[2][0]['fields']['filename'], nodes[3][0]['fields']['filename']), ('Raindance.ted', 'cube.0.dis'))
        with self.assertRaisesRegex(ValueError, 'Unbalanced'):
            parse_mission('instant SimGroup "open" {')

    def test_datablocks_keep_shapes_and_item_lights(self):
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / 'flag.cs').write_text('ItemData Flag\n{\n\tshapeFile = "flag";\n\tlightType = 2;   // Pulsing\n'
                                                     '\tlightRadius = 4;\n\tlightColor = { 1, 0.5, 0};\n};\n'
                                                     'ItemData Plain\n{\n\tshapeFile = "plain";\n\tlightType = 3;\n};\n')
            install = Install(directory)
            self.assertEqual(install.shapes(Path(directory)), {'flag': 'flag', 'plain': 'plain'})
            self.assertEqual(install.datablocks(Path(directory))['flag']['light'],
                             {'type': 2, 'radius': 4.0, 'time': 1.5, 'color': [1.0, 0.5, 0.0]})
            self.assertNotIn('light', install.datablocks(Path(directory))['plain'])  # Weapon fire: not a placed item's glow.

    def test_placement_maps_z_up_to_viewer_space(self):
        self.assertEqual(placement((1, 2, 3), (0, 0, 0)), [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 3, -2, 1])
        # A positive DarkStar z rotation turns the file x axis toward file +y, which is viewer -z.
        turned = placement((0, 0, 0), (0, 0, math.pi / 2))
        for actual, expected in zip(turned[:3], (0, 0, -1)):
            self.assertAlmostEqual(actual, expected)

    def test_lzh_matches_the_decoder_verified_on_stock_terrain(self):
        output, consumed = lzh_expand(bytes((index * 37 + 11) & 255 for index in range(400)), 0, 300)
        self.assertEqual((len(output), consumed), (300, 65))
        self.assertEqual(hashlib.sha256(output).hexdigest(), 'be7d5874ddcf7b4979f83518f80faa412bea666310d5f9aa4b174379bb18bf51')
        with self.assertRaisesRegex(ValueError, 'Truncated'):
            lzh_expand(b'\x00', 0, 300)

    def test_terrain_index_layout(self):
        data = (b'GFIL' + struct.pack('<iii', 0, 1, 8) + b'lush.dml' + struct.pack('<iii', 1, 9, 3) + bytes(40)
                + struct.pack('<iii', 3, 3, 0) + struct.pack('<9i', *[0] * 9))
        self.assertEqual(read_terrain_index(data), {'materialList': 'lush.dml', 'squares': 256, 'unit': 8, 'columns': 3,
                                                    'rows': 3, 'blockMap': (0,) * 9})

    def test_classic_volumes_are_read_and_found_under_either_extension(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'classic.vol').write_bytes(pvol({'Plain.TXT': (b'stored', 6, 0), 'runs.txt': (b'\x83a\x02bc', 5, 1)}))
            members = open_volume(root / 'classic.vol')
            self.assertEqual({name: read() for name, read in members.items()}, {'plain.txt': b'stored', 'runs.txt': b'aaabc'})
            (root / 'broken.vol').write_bytes(b'PVOL' + bytes(12))
            with self.assertRaisesRegex(ValueError, 'Unsupported volume'):
                open_volume(root / 'broken.vol')
            # Newer installs ship .zip where missions name .vol and the reverse; either name finds the file.
            self.assertEqual(Install(root).find('Classic.zip', [root]), root / 'classic.vol')

    def test_indexed_bitmap_takes_colours_from_the_palette_it_names(self):
        colours = bytes([255, 0, 0, 0, 0, 255, 0, 0, 0, 0, 255, 0, 255, 255, 255, 0]) + bytes(252 * 4)
        palettes, haze = read_palettes(b'PL98' + struct.pack('<iiii', 1, 0, 0, 2) + bytes(32) + colours + struct.pack('<II', 7, 0))
        self.assertEqual(haze, [0, 0, 255])
        bitmap = (b'PBMP' + bytes(4) + chunk(b'head', struct.pack('<5i', 0, 2, 2, 8, 0))
                  + chunk(b'data', bytes([0, 1, 9, 9, 2, 3, 9, 9])) + chunk(b'DETL', struct.pack('<i', 1)) + chunk(b'PiDX', struct.pack('<I', 7)))
        with Image.open(io.BytesIO(bitmap_png(bitmap, palettes))) as image:
            self.assertEqual([image.getpixel((x, y)) for y in range(2) for x in range(2)], [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255)])
        with self.assertRaisesRegex(ValueError, 'no palette'):
            bitmap_png(bitmap, {})
        # Sky sprites keep transparency: a bitmap flagged colour-keyed (1) is clear at palette index 0, one flagged
        # translucent (4) takes each palette entry's fourth byte, and an unflagged one stays opaque.
        colours = bytes([255, 0, 0, 0, 0, 255, 0, 128, 0, 0, 255, 255, 255, 255, 255, 255]) + bytes(252 * 4)
        palettes, _ = read_palettes(b'PL98' + struct.pack('<iiii', 1, 0, 0, 2) + bytes(32) + colours + struct.pack('<II', 7, 2))
        for flags, alphas in ((1, [0, 255, 255, 255]), (4, [0, 128, 255, 255]), (8, [255] * 4)):
            sprite = (b'PBMP' + bytes(4) + chunk(b'head', struct.pack('<5i', 0, 2, 2, 8, flags))
                      + chunk(b'data', bytes([0, 1, 9, 9, 2, 3, 9, 9])) + chunk(b'PiDX', struct.pack('<I', 7)))
            with Image.open(io.BytesIO(bitmap_png(sprite, palettes, True))) as image:
                self.assertEqual((image.mode, [image.getpixel((x, y))[3] for y in range(2) for x in range(2)], image.getpixel((1, 0))[:3]),
                                 ('RGBA', alphas, (0, 255, 0)))
            self.assertEqual(bitmap_attributes(sprite), flags)
        self.assertEqual(bitmap_attributes(b'BM' + bytes(60)), 0)

    def test_a_converted_model_missing_a_texture_still_bakes_its_power_clip(self):
        # A pack's own shape whose texture the install lacks keeps '' in that slot (drawn magenta), which the model
        # loader refuses; Ultra_Warfare's turret_laser lost its power clip that way.
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'turret.json'
            path.write_text(json.dumps({'vertices': [0, 0, 0, 1, 0, 0, 0, 1, 0], 'uvs': [0, 0, 1, 0, 0, 1], 'indices': [0, 1, 2],
                                        'material_textures': ['a.png', '', '[Slot 2: No Texture Specified]'],
                                        'groups': [{'start': 0, 'count': 3, 'materialIndex': 1}]}), encoding='utf-8')
            self.assertEqual(clip_preview(path)['material_textures'], ['a.png', '[Slot 1: missing]', '[Slot 2: No Texture Specified]'])

    def test_catalog_material_flags_line_up_with_the_slots(self):
        # tools/t1_material_flags.py added them to the shipped shapes with unshaded, transparent or translucent slots.
        flagged = {}
        for path in (Path(app.static_folder) / 'model_json').glob('*.json'):
            model = json.loads(path.read_text(encoding='utf-8'))
            if 'material_flags' in model:
                self.assertEqual(len(model['material_flags']), len(model['material_textures']), path.stem)
                flagged[path.stem.lower()] = model['material_flags']
        self.assertGreaterEqual(len(flagged), 100)
        self.assertEqual(flagged['ammopad'][2], 0x103)  # The station's display: unshaded.
        self.assertTrue(all(flag & 0x12000 == 0x12000 for flag in flagged['forcefield_3x4'][:6]))  # Translucent, additive bitmap.

    def test_windows_bitmap_takes_colours_from_the_game_palette_it_names(self):
        # The engine colours an 8-bit Windows bitmap from the palette bfReserved2 names (g_bitmap.cpp readMSBitmap),
        # not its own: the Star Wars RPG skins carry a grey palette and name 1136, the shape palette.
        source = Image.new('P', (2, 1))
        source.putpalette([value for grey in range(256) for value in (grey, grey, grey)])
        source.putdata([0, 1])
        stream = io.BytesIO()
        source.save(stream, 'BMP')
        own = stream.getvalue()
        palettes = {7: ([255, 0, 0, 0, 255, 0] + [0] * 762, [255] * 256)}
        for named, expected in ((7, [(255, 0, 0), (0, 255, 0)]), (0, [(0, 0, 0), (1, 1, 1)])):
            data = own[:8] + struct.pack('<H', named) + own[10:]
            with Image.open(io.BytesIO(bitmap_png(data, palettes))) as image:
                self.assertEqual([image.getpixel((x, 0)) for x in range(2)], expected)
        shape = bitmap_png(own[:8] + struct.pack('<H', 1136) + own[10:], {})
        with Image.open(io.BytesIO(shape)) as image:
            self.assertNotEqual(image.getpixel((1, 0)), (1, 1, 1))

    def test_rpg_town_npcs_and_zones_come_from_the_mod_and_its_one_line_groups(self):
        mission = """instant SimGroup "MissionGroup" {
            instant SimGroup "Zones" {
                instant SimGroup "PROTECTED Keldrin Town" {
                    instant Marker "Marker1" { position = "0 0 0"; rotation = "0 0 0"; };
                    instant Marker "Marker1" { position = "100 200 50"; rotation = "0 0 0"; };
                    instant SimGroup "AMBIENTSOUND area_plains.wav 10";
                    instant SimGroup "DropPoints" {
                        instant Marker "Marker1" { position = "10 20 5"; rotation = "0 0 0"; };
                    };
                };
                instant SimGroup "WATER water" {
                    instant Marker "Marker1" { position = "0 0 0"; rotation = "0 0 0"; };
                };
            };
            instant SimGroup "TownBots" {
                instant SimGroup "merchant1" {
                    instant Marker "keldrin merchant" { position = "1 2 3"; rotation = "0 0 1"; };
                    instant SimGroup "NAME merchant";
                    instant SimGroup "RACE MaleHuman";
                };
            };
        };""".replace('{ ', '{\n').replace('; ', ';\n').replace('; }', ';\n}')
        zones, bots = rpg_places(list(walk(parse_mission(mission))))
        self.assertEqual([(zone['name'], zone['kind'], zone['matrix'][12:15]) for zone in zones],
                         [('Keldrin Town', 'PROTECTED', placement([10, 20, 5], (0, 0, 0))[12:15])])
        self.assertEqual([(node['name'], node['fields']) for node, _ in bots],
                         [('merchant', {'datablock': 'MaleHumanTownBot', 'position': '1 2 3', 'rotation': '0 0 1'})])
        with tempfile.TemporaryDirectory() as folder:  # Mods/RPG: scripts beside MISSIONS, whole datablocks on one line
            base, mod = Path(folder, 'base'), Path(folder, 'Mods', 'RPG')
            for path in (base, mod / 'MISSIONS', mod / 'scripts'):
                path.mkdir(parents=True)
            (mod / 'scripts' / 'rpgstaticshape.cs').write_text(
                'StaticShapeData MaleHumanTownBot{\tclassName = "TownBot";\tshapeFile = "rpgmalehuman";};'
                'StaticShapeData Other{\tshapeFile = "other";};\n')
            self.assertEqual(Install(base).shapes(mod / 'MISSIONS').get('malehumantownbot'), 'rpgmalehuman')

    def test_raw_terrain_blocks_and_version_2_material_lists_are_read(self):
        heights, light = struct.pack('<4f', 1, 2, 3, 4), struct.pack('<4H', 255, 128, 16, 0)  # One 8-bit light level per word.
        block = read_terrain_block(b'GBLK' + struct.pack('<Ii16siiffii', 0, 0, b'block-0', 1, 0, 1, 4, 1, 1) + heights + b'\x00\x07' + light)
        self.assertEqual((block['heights'], block['materials'], block['lightWidth'], block['light']),
                         (heights, b'\x00\x07', 2, struct.pack('<4H', 0xffff, 0x8888, 0x1111, 0)))
        with self.assertRaisesRegex(ValueError, 'Truncated'):
            read_terrain_block(b'GBLK' + struct.pack('<Ii16siiffii', 0, 0, b'block-0', 1, 0, 1, 4, 1, 1) + heights)
        with self.assertRaisesRegex(ValueError, 'Unexpected terrain block layout'):  # A size the data does not fill exactly.
            read_terrain_block(b'GBLK' + struct.pack('<Ii16siiffii', 0, 0, b'block-0', 1, 0, 1, 4, 1, 1) + heights + b'\x00\x07' + light + b'\x00')
        materials = interior_dml.dml()  # Version 2 records end at the 32-byte name.
        materials.load_binary(b'PERS' + bytes(4) + struct.pack('<H', 16) + b'TS::MaterialList' + struct.pack('<3i', 2, 1, 2)
                              + bytes(16) + b'lsky0.BMP'.ljust(32, b'\0') + bytes(16) + b'lsky1.bmp'.ljust(32, b'\0'))
        self.assertEqual([material.name for material in materials.materials], ['lsky0.BMP', 'lsky1.bmp'])

    def test_lightmap_bake_adds_light_states_and_sun_and_maps_vertices_into_the_atlas(self):
        def lighting(kind, surfaces, maps, tail, states=b'', state_data=b'', lights=b''):
            body = (struct.pack('<8i', 77, 0, 1, len(states) // 16, len(state_data) // 8, len(lights) // 24, len(surfaces) // 12, len(maps))
                    + states + state_data + lights + surfaces + maps + struct.pack('<I', 0) + tail)
            return b'PERS' + bytes(4) + struct.pack('<H', len(kind)) + kind + bytes(len(kind) & 1) + struct.pack('<i', 7) + body

        # One 2x1 Huffman-coded surface (bit 1 -> leaf 0, bit 0 -> leaf 1) and one light whose state 0 is full red
        # with an intensity map of 255 and 8: the first texel gains red, the second is below the threshold.
        base = read_lighting(lighting(
            b'ITRLighting', struct.pack('<i2h4B', 0x40000000, 1, 0, 2, 1, 0, 0), b'\x01\x00\xff\x08',
            b'\x01' + struct.pack('<2i', 1, 2) + struct.pack('<2i', -1, -2) + struct.pack('<2I', 0x123, 0x456),
            states=struct.pack('<4Hf2h', 0xff00, 0, 0, 0, 0, 1, 0), state_data=struct.pack('<2hi', 0, 0, 2),
            lights=struct.pack('<4ifI', 0, -1, 1, 0, 0, 0)))
        self.assertEqual((base['replaced'], light_colours(base, 0)), (None, [0x123, 0x456]))
        mission = read_lighting(lighting(b'ITRMissionLighting', b'', b'', b'\x00' + struct.pack('<i', 0) + b'\x00'))
        self.assertEqual(mission['replaced'], {})
        with self.assertRaisesRegex(ValueError, 'Unsupported interior lighting'):
            read_lighting(b'PERS' + bytes(40))

        surface = SimpleNamespace(num_verts=3, vert_id=0, tsx=1, tsy=0, flags=0xc0, plane_id=0)
        geometry = SimpleNamespace(build_id=77, surfaces=[surface], verts=[(0, 0), (0, 1), (0, 2)], points2f=[(0, 0), (1, 0), (1, 1)],
                                   planes=[SimpleNamespace(x=0, y=0, z=1)])
        normals = []
        png, coordinates, animation = bake_lightmap(geometry, base, mission, lambda normal: normals.append(normal) or (0, 1, 2))
        self.assertIsNone(animation)
        with Image.open(io.BytesIO(png)) as atlas:  # 2x1 map inside a one-texel gutter of its own edge texels.
            self.assertEqual((atlas.size, atlas.getpixel((1, 1)), atlas.getpixel((2, 1)), atlas.getpixel((0, 0)), atlas.getpixel((3, 2))),
                             ((4, 3), (255, 3 * 17, 5 * 17), (4 * 17, 6 * 17, 8 * 17), (255, 3 * 17, 5 * 17), (4 * 17, 6 * 17, 8 * 17)))
        self.assertEqual(normals, [(0, 0, 1)])
        for actual, expected in zip(struct.unpack('<6f', coordinates), (1.5 / 4, .5, 3.5 / 4, .5, 3.5 / 4, 2.5 / 3)):
            self.assertAlmostEqual(actual, expected)
        # A light flagged auto-start (1) with two states is animated by the game: it stays out of the atlas and is
        # returned as one cell (the surface's place in the atlas) and, per state, a colour and that cell's intensity map.
        moving = read_lighting(lighting(
            b'ITRLighting', struct.pack('<i2h4B', 0x40000000, 1, 0, 2, 1, 0, 0), b'\x01\x00\xff\x08\x10\x20',
            b'\x01' + struct.pack('<2i', 1, 2) + struct.pack('<2i', -1, -2) + struct.pack('<2I', 0x123, 0x456),
            states=struct.pack('<4Hf2h', 0xff00, 0, 0, 0, 0, 1, 0) + struct.pack('<4Hf2h', 0, 0x8000, 0, 0, .5, 1, 1),
            state_data=struct.pack('<2hi', 0, 0, 2) + struct.pack('<2hi', 0, 0, 4), lights=struct.pack('<4ifI', 0, -1, 2, 0, 1.5, 1)))
        png, _, animation = bake_lightmap(geometry, moving)
        with Image.open(io.BytesIO(png)) as atlas:
            self.assertEqual((atlas.getpixel((1, 1)), atlas.getpixel((2, 1))), ((17, 2 * 17, 3 * 17), (4 * 17, 5 * 17, 6 * 17)))
        self.assertEqual(animation, struct.pack('<2i4HIfi', 1, 1, 1, 1, 2, 1, 1, 1.5, 2)
                         + struct.pack('<f3H2xi2i', 0, 0xff00, 0, 0, 1, 0, 0) + struct.pack('<f3H2xi2i', .5, 0, 0x8000, 0, 1, 0, 2) + b'\xff\x08\x10\x20')
        geometry.build_id = 78
        with self.assertRaisesRegex(ValueError, 'does not match'):
            bake_lightmap(geometry, base)

    def test_shelter_holds_the_box_the_bsp_and_the_outside_faces_each_leaf_sees(self):
        # Leaves 0-42 are reserved, 43 is the one solid leaf and 44 the one real empty leaf, which sees the min-x face.
        empty = [SimpleNamespace(flags=0, pvs_id=0)] * 43 + [SimpleNamespace(flags=1 << 1, pvs_id=1)]
        geometry = SimpleNamespace(min_point=(0, 0, 0), max_point=(1, 2, 3), leaves_solid=[None], leaves_empty=empty, pvs_bits=[0xff, 0x83],
                                   planes=[SimpleNamespace(x=0, y=0, z=1, d=-1.5)], bsp_nodes=[SimpleNamespace(plane_id=0, front=-45, back=-44)])
        leaves = bytes(44) + b'\x80'
        self.assertEqual(pack_shelter(geometry, False), struct.pack('<6f2i4fH2h', 0, 0, 0, 1, 2, 3, 1, 1, 0, 0, 1, -1.5, 0, -45, -44) + leaves)
        # A linked interior keeps precipitation out of its whole box: no tree to walk.
        self.assertEqual(pack_shelter(geometry, True), struct.pack('<6f2i', 0, 0, 0, 1, 2, 3, 0, 0) + leaves)

    def test_import_reports_bad_input_and_failed_missions_without_writing_maps(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with self.assertRaisesRegex(ValueError, 'Game folder not found'):
                import_maps(root / 'absent', root / 'pack')
            (root / 'base/missions').mkdir(parents=True)
            with self.assertRaisesRegex(ValueError, 'No mission files found'):
                import_maps(root, root / 'pack')
            (root / 'base/missions/My Map.mis').write_text(MISSION)
            report = import_maps(root, root / 'pack')
            self.assertEqual((report['imported'], report['failed']), ([], {'My Map': 'Mission has no terrain'}))
            self.assertEqual(json.loads((root / 'pack/index.json').read_text()), [])
            self.assertFalse(list((root / 'pack').glob('maps/*')))
            self.assertEqual(map_id('My Map'), 'my_map')

    def test_sky_list_has_each_t1_dome_and_q3_sky_once(self):
        dome = {'textures': ['a.png'], 'size': 600.0, 'feature': 0.0, 'top': [1, 2, 3], 'bottom': [4, 5, 6]}
        toxic = {'name': 'textures/skies/toxicsky', 'stages': [], 'sky': {'cloudHeight': 512.0}}
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for game, rows in {'t1-maps': {'raindance': {'sky': dome, 'terrain': {'visibleDistance': 450}}, 'snowblind': {'sky': dome},
                                           'old': {'sky': {'color': [0, 0, 0]}}},
                               'q3-maps': {'q3dm5': {'shaders': [None, toxic, {'name': 'wall'}]}, 'q3dm2': {'shaders': [toxic]}}}.items():
                (root / game).mkdir()
                (root / game / 'index.json').write_text(json.dumps([{'id': key, 'name': key, 'group': 'Quake III Arena'} for key in rows]))
                for key, scene in rows.items():
                    (root / game / 'maps' / key).mkdir(parents=True)
                    (root / game / 'maps' / key / 'scene.json').write_text(json.dumps(scene))
            with patch('app.local_data_dir', root):
                skies = app.test_client().get('/t1-map-skies').json
        self.assertEqual([(s['game'], s['group'], s['name'], s['maps'], s['visible']) for s in skies],
                         [('t1', 'Tribes', None, ['raindance', 'snowblind'], 450), ('q3', 'Quake III Arena', 'skies/toxicsky', ['q3dm5', 'q3dm2'], None)])

    def test_routes_are_local_and_confined_to_pack(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 't1-maps').mkdir()
            (root / 't1-maps/index.json').write_text('[]')
            (root / 't1-maps/textures').mkdir()
            (root / 't1-maps/textures/0123456789abcdef0123.png').write_bytes(b'png')
            (root / 'secret.txt').write_text('outside pack')
            client = app.test_client()
            with patch('app.local_data_dir', root):
                with client.get('/maps/t1/') as response:
                    self.assertEqual(response.status_code, 200)
                    self.assertIn("default-src 'self'", response.headers['Content-Security-Policy'])
                with client.get('/t1-map-data/index.json') as response:
                    self.assertEqual(response.json, [])
                    self.assertNotIn('immutable', response.headers.get('Cache-Control', ''))
                # Content-named files are kept by the browser; the map list and scenes are asked for each time.
                with client.get('/t1-map-data/textures/0123456789abcdef0123.png') as response:
                    self.assertIn('immutable', response.headers['Cache-Control'])
                with client.get('/t1-map-data/../secret.txt') as response:
                    self.assertEqual(response.status_code, 404)
                self.assertEqual(client.post('/import_t1_maps', json={'game': str(root)}, headers={'Origin': 'http://elsewhere.example'}).status_code, 403)
                self.assertEqual(client.post('/import_t1_maps', json={'game': ''}).status_code, 400)
                with client.post('/import_t1_maps', json={'game': str(root / 'absent')}) as response:
                    self.assertEqual((response.status_code, response.json['error'][:21]), (422, 'Game folder not found'))

    @unittest.skipUnless(os.environ.get('T1_GAME_BASE'), 'set T1_GAME_BASE to a Tribes 1 folder to import Raindance')
    def test_raindance_objects_resolve_and_spawns_sit_on_the_terrain(self):
        with tempfile.TemporaryDirectory() as directory:
            pack, install = Path(directory) / 'pack', Install(os.environ['T1_GAME_BASE'])
            mission_file = install.find('Raindance.mis', [install.base / 'missions'])
            report = import_maps(install.base, pack, [mission_file])
            self.assertEqual((report['imported'], report['failed'], report['warnings']), (['Raindance'], {}, {}))
            scene = json.loads((pack / 'maps/raindance/scene.json').read_text())
            # The placed-object count differs slightly between game versions; every one resolves to a model.
            self.assertGreaterEqual(len(scene['objects']), 50)
            self.assertTrue(all(item['model'] for item in scene['objects']))
            self.assertEqual(len(scene['viewpoints']), 7)
            # DarkStar haze: the band starts at h²/v (at most 0.75 v), 89 m here, not at the mission's 200.
            terrain = scene['terrain']
            self.assertEqual(terrain['hazeModel'], 'darkstar')
            self.assertAlmostEqual(min(terrain['hazeDistance'] ** 2 / terrain['visibleDistance'], .75 * terrain['visibleDistance']), 89, delta=1)
            self.assertEqual(json.loads((pack / 'index.json').read_text())[0]['id'], 'raindance')
            # Every building carries its mission lightmap: an atlas plus two coordinates per model vertex.
            lit = [item for item in scene['objects'] if 'light' in item]
            self.assertGreaterEqual(len(lit), 30)
            for item in lit:
                with Image.open(pack / 'textures' / item['light']['map']) as atlas:
                    self.assertEqual(atlas.mode, 'RGB')
                model = json.loads((Path(app.static_folder) / 'model_json' / (item['model'] + '.json')).read_text())
                self.assertEqual((pack / 'textures' / item['light']['uv']).stat().st_size, len(model['vertices']) // 3 * 8)
            # Buildings with lights the game animates carry them apart from the atlas, each cell inside the atlas gutter.
            moving = [item['light'] for item in lit if 'anim' in item['light']]
            self.assertTrue(moving)
            for light in moving:
                animation = (pack / 'textures' / light['anim']).read_bytes()
                with Image.open(pack / 'textures' / light['map']) as atlas:
                    for x, y, width, height in struct.iter_unpack('<4H', animation[8:8 + struct.unpack_from('<i', animation, 4)[0] * 8]):
                        self.assertTrue(0 < x and x + width < atlas.width and 0 < y and y + height < atlas.height)
            self.assertEqual((len(scene['sky']['textures']), scene['weather']['rain']), (16, True))
            # Every building carries what keeps rain out (here its own, elsewhere the Weather list's): its box, its BSP and a byte per leaf.
            for item in lit:
                cover = (pack / 'textures' / item['shelter']).read_bytes()
                planes, nodes = struct.unpack_from('<2i', cover, 24)
                tree = list(struct.iter_unpack('<H2h', cover[32 + planes * 16:32 + planes * 16 + nodes * 6]))
                self.assertTrue(all(plane < planes and -leaf - 1 < len(cover) - 32 - planes * 16 - nodes * 6 and max(front, back) < nodes
                                    for plane, front, back in tree for leaf in (front, back) if leaf < 0))
            # Powered shapes carry their baked "power" sequence (StaticShape::onPower): the radar's turn, the
            # generator's IFL material frames; a frames file of float32 vertices per time.
            animated = {item['model']: item['animation'] for item in scene['objects'] if item.get('animation')}
            self.assertLessEqual({'generator', 'radar', 'inventory_sta'}, set(animated))
            clip = json.loads((pack / 'textures' / animated['generator']).read_text())
            self.assertTrue(clip['loop'] and clip['ifl'])
            self.assertEqual((pack / 'textures' / clip['frames']).stat().st_size, len(clip['times']) * len(clip['uvs']) // 2 * 12)
            # The flags glow and pulse (Item::getLight); the repair pack turns.
            self.assertEqual([(light['range'], light['pulse'], light['static']) for light in scene['lights']], [(4.0, 1.5, False)] * 2)
            self.assertTrue(any(item.get('spin') for item in scene['objects'] if item['datablock'] == 'RepairPack'))
            # SandStorm has five coloured point lights (SimLight type 2), none of them static.
            self.assertEqual(import_maps(install.base, pack, [install.find('SandStorm.mis', [install.base / 'missions'])])['failed'], {})
            lights = json.loads((pack / 'maps/sandstorm/scene.json').read_text())['lights']
            self.assertEqual((len(lights), {light['static'] for light in lights}, lights[0]['range']), (5, {False}, 8.0))
            # Raindance's sun has no bitmap and it has no star field; Blastside's sun has one, with a lens flare.
            self.assertEqual((scene['planets'], scene['stars'], scene['flare']), ([], None, None))
            self.assertEqual(import_maps(install.base, pack, [install.find('Blastside.mis', [install.base / 'missions'])])['failed'], {})
            blastside = json.loads((pack / 'maps/blastside/scene.json').read_text())
            self.assertEqual(([planet['flare'] for planet in blastside['planets']], len(blastside['flare'])), ([True], 6))
            # Valhalla has no shadow-casting planet: its directional SimLight, aimed down a cube diagonal, is the sun.
            self.assertEqual(import_maps(install.base, pack, [install.find('Valhalla.mis', [install.base / 'missions'])])['failed'], {})
            sun = json.loads((pack / 'maps/valhalla/scene.json').read_text())['sun']
            self.assertEqual((round(sun['azimuth']), round(sun['incidence'], 1), sun['intensity']), (-225, 35.3, [.5, .5, .5]))
            for stored in [blastside['planets'][0]['texture'], *blastside['flare']]:
                with Image.open(pack / 'textures' / stored) as sprite:
                    self.assertEqual((sprite.mode, sprite.getextrema()[3][0]), ('RGBA', 0))
            for stored in [*scene['terrain']['textures'].values(), *scene['sky']['textures']]:
                self.assertTrue((pack / 'textures' / stored).is_file())
            self.assertEqual(import_maps(install.base, pack, [mission_file])['skipped'], ['Raindance'])
            # A custom mission elsewhere that forgets to mount its terrain volume still finds Raindance.ted in the install.
            custom = Path(directory) / 'Unmounted.mis'
            custom.write_text(re.sub(r'fileName = "Raindance\.ted";', 'fileName = "";', mission_file.read_text(encoding='cp1252'), flags=re.I), encoding='cp1252')
            self.assertEqual(import_maps(install.base, pack, [custom])['imported'], ['Unmounted'])
            # Against an empty catalog every building and shape is exported from the install instead, as a custom map's
            # own would be, and comes out as the catalog's model with every texture found.
            bare = Path(directory) / 'bare'
            (bare / 'catalog').mkdir(parents=True)
            self.assertEqual(import_maps(install.base, bare / 'pack', [mission_file], model_dir=bare / 'catalog')['failed'], {})
            exported = json.loads((bare / 'pack/maps/raindance/scene.json').read_text())
            self.assertEqual(({item['source'] for item in exported['objects']}, exported['warnings']), ({'pack'}, []))
            catalog = {path.stem.lower(): path for path in (Path(app.static_folder) / 'model_json').glob('*.json')}
            for name in {item['model'] for item in exported['objects']}:
                model, twin = (json.loads(path.read_text()) for path in (bare / 'pack/models' / name, catalog[name.rsplit('-', 1)[0]]))
                self.assertEqual((model['vertices'], all(model['material_textures'])), (twin.get('vertices', twin.get('v')), True))
                # The exporter now writes the material flags; this PNG install cannot mark additive bitmaps (0x10000).
                if 'material_flags' in twin:
                    self.assertEqual(model['material_flags'], [flag & 0xffff for flag in twin['material_flags']], name)
            # A custom mission folder whose own script places shapes the catalog lacks: the install's editor arrow is
            # exported; its cube, which the shape exporter reads no geometry from, is reported and left a placeholder.
            custom = Path(directory) / 'custom'
            custom.mkdir()
            placed = ''.join('instant StaticShape "%s" {\ndataBlock = "%s";\nposition = "0 0 90";\n};\n' % (name, name) for name in ('Arrow', 'Cube'))
            group = 'instant SimGroup "MissionGroup" {\n'
            (custom / 'Shapes.mis').write_text(mission_file.read_text(encoding='cp1252').replace(group, group + placed, 1), encoding='cp1252')
            (custom / 'Shapes.cs').write_text('StaticShapeData Arrow\n{\n\tshapeFile = "arrow50";\n};\nStaticShapeData Cube\n{\n\tshapeFile = "cube8";\n};\n')
            self.assertEqual(import_maps(install.base, pack, [custom])['warnings'], {'Shapes': ['No preview model for shape cube8']})
            shapes = {item['name']: item for item in json.loads((pack / 'maps/shapes/scene.json').read_text())['objects']}
            self.assertEqual((shapes['Arrow']['source'], shapes['Arrow']['model'][:8], shapes['Cube']['model']), ('pack', 'arrow50-', None))
            self.assertTrue(json.loads((pack / 'models' / shapes['Arrow']['model']).read_text())['vertices'])
            heights = struct.unpack('<66049f', (pack / 'maps/raindance/heights.bin').read_bytes())
            mission = parse_mission(mission_file.read_text(encoding='cp1252'))
            spawns = [[float(value) for value in node['fields']['position'].split()]
                      for node, groups in walk(mission) if node['class'] == 'marker' and 'random' in groups]

            def ground(x, y):  # Row-major heights, x then y, eight units per square, bilinear.
                column, row = (x + 3072) / 8 % 256, (y + 3072) / 8 % 256
                i, j, u, v = int(column), int(row), column % 1, row % 1
                south = heights[j * 257 + i] * (1 - u) + heights[j * 257 + i + 1] * u
                north = heights[(j + 1) * 257 + i] * (1 - u) + heights[(j + 1) * 257 + i + 1] * u
                return south * (1 - v) + north * v

            above = sorted(z - ground(x, y) for x, y, z in spawns)
            self.assertEqual(len(above), 15)
            # Spawn points stand on the ground; the last one stands on a base roof.
            self.assertTrue(-1 < above[0] and above[-2] < 5, above)


if __name__ == '__main__':
    unittest.main()
