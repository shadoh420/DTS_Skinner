"""Joe's TS::Shape v9 and GridBlock v6 disk records."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

from PIL import Image

from dts_module import dts
from dts_module.terrain import terrain
from tools import export_model
from tools.animate_t1 import load_animated_model
from tools.import_t1_map import import_maps, open_volume, read_terrain_block, stitch_terrain, terrain_material_pairs
from tools.model_data import load_model_data

ROOT = Path(__file__).resolve().parents[1]
TED = ROOT / 'tests/fixtures/t1-wide.ted'
DISC = ROOT / 'tools/dts_files/disc.DTS'


def shape_v9(path=DISC):
    """Force-convert a stock v8 shape. Only the version, PERS size and keys change."""
    data = bytearray(path.read_bytes())
    nodes, seqs, subs, count = struct.unpack_from('<4I', data, 24)
    start = 108 + nodes * 10 + seqs * 32 + subs * 6
    records = bytearray()
    for pos, key, packed in struct.iter_unpack('<fHH', data[start:start + count * 8]):
        flags = sum(1 << i for i in range(4) if packed & (0x8000 >> i))
        records.extend(struct.pack('<fIHBB', pos, key, packed & 4095, flags, 0))
    data[start:start + count * 8] = records
    struct.pack_into('<I', data, 4, len(data) - 8)
    struct.pack_into('<I', data, 20, 9)
    return data, start


def write_mission(folder):
    shutil.copyfile(TED, folder / 'wide.ted')
    mission = folder / 'Wide.mis'
    mission.write_text('instant SimGroup "MissionGroup" {\ninstant SimTerrain {\ntedFileName = "wide.dtf";\n};\n};\n')
    names = [b'grass.bmp'] * 300 + [b'rock.bmp']
    (folder / 'lush.dml').write_bytes(b'PERS' + bytes(4) + struct.pack('<H', 16) + b'TS::MaterialList'
        + struct.pack('<3i', 2, 1, len(names)) + b''.join(bytes(16) + n.ljust(32, b'\0') for n in names))
    for name, colour in [('grass', 'green'), ('rock', 'grey')]:
        Image.new('RGB', (2, 2), colour).save(folder / (name + '.png'))
    return mission


class WideAssetTests(unittest.TestCase):
    def test_forced_disc_exports_same_preview_as_stock(self):
        with tempfile.TemporaryDirectory() as temp, redirect_stdout(StringIO()):
            folder = Path(temp)
            converted = folder / DISC.name
            converted.write_bytes(shape_v9()[0])
            export_model.main(DISC, folder)
            output = folder / 'disc.json'
            stock = json.loads(output.read_text())
            export_model.main(converted, folder)
            self.assertEqual(json.loads(output.read_text()), stock)
            self.assertGreater(len(stock['vertices']), 0)

    def test_disc_wide_fields_and_following_meshes(self):
        data, offset = shape_v9()
        struct.pack_into('<IHBB', data, offset + 4, 1048575, 65535, 0xfa, 123)
        with redirect_stdout(StringIO()):
            shape = dts()
            self.assertTrue(shape.load_binary(data))
            key = shape.keyframes[0]
            self.assertEqual((key.key_value, key.material_slot, key.mat_index), (1048575, 65535, 0x5fff))
            self.assertEqual((len(shape.keyframes), len(shape.meshes), len(shape.material_list)), (152, 10, 3))
            struct.pack_into('<I', data, offset + 4, 1048576)
            with self.assertRaisesRegex(ValueError, 'keyframe value'):
                dts().load_binary(data)

    def test_wide_ifl_remap_reaches_animation_export(self):
        source = DISC.with_name('energygun.DTS')
        data, start = shape_v9(source)
        with tempfile.TemporaryDirectory() as temp, redirect_stdout(StringIO()):
            shape = dts()
            shape.load_file(source)
            seq = next(s for s in shape.sequences if s.num_ifl_subsequences)
            key = shape.sub_sequences[seq.first_ifl_subsequence].first_key_frame
            struct.pack_into('<IH', data, start + 12 * key + 4, 65536, 4096)
            path = Path(temp) / source.name
            path.write_bytes(data)
            preview = load_model_data(ROOT / 'static/model_json/energygun.json')
            clip, = load_animated_model('energygun', path, preview, only='ambient')['animation_clips']
            self.assertEqual(clip['ifl'][0][0][1:], (4096, 65536))

    def test_zip_ted_import_preserves_slots_and_holes(self):
        # Top-left 2x2 squares from stock Raindance v5. The v6 conversion keeps the
        # heights, light and orientation and exercises slot 300, NoMaterial and an out-of-range slot.
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            mission = write_mission(folder)
            pack = folder / 'pack'
            report = import_maps(folder, pack, [mission])
            self.assertEqual((report['imported'], report['failed']), (['Wide'], {}))
            out = pack / 'maps/wide'
            terrain = json.loads((out / 'scene.json').read_text())['terrain']
            self.assertTrue(terrain['wideMaterials'])
            self.assertEqual(set(terrain['textures']), {'53', '300'})
            self.assertNotEqual(terrain['textures']['53'], terrain['textures']['300'])
            self.assertEqual(struct.unpack('<8H', (out / 'materials.bin').read_bytes()),
                             (2, 53, 1, 300, 13, 65535, 11, 65535))
            self.assertEqual(struct.unpack('<9H', (out / 'light.bin').read_bytes())[-1], 48059)
            self.assertAlmostEqual(struct.unpack('<9f', (out / 'heights.bin').read_bytes())[0], 36.84345, places=4)

    def test_mixed_width_grid(self):
        block = read_terrain_block(open_volume(TED)['wide#0.dtb']())
        legacy = {**block, 'wideMaterials': False, 'materials': bytes([4, 120]) * 4}
        grid = stitch_terrain({'columns': 2, 'rows': 2, 'blockMap': [0, 1, 1, 0]}, [legacy, block].__getitem__)
        self.assertEqual(terrain_material_pairs(grid)[0].tolist(), [[4, 120], [4, 120], [2, 53], [1, 300]])

    def test_terrain_module_keeps_wide_image_indices(self):
        ground = terrain()
        self.assertTrue(ground.load_file(TED))
        self.assertEqual(ground.get_material_map_image().tolist(), [[65535, 65535], [53, 300]])
