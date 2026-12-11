"""T1 weapon sound wiring (tools/import_t1_sounds.py), from script text alone: no game data."""
import json
from pathlib import Path
import tempfile
import unittest

from tools.import_t1_sounds import import_t1_sounds, wiring

SCRIPTS = '''
SoundProfileData Profile3dNear { baseVolume = 0; };
SoundProfileData Profile3dNearLoop { baseVolume = 0; flags = SFX_IS_LOOPING; };
SoundData SoundFireChaingun { wavFileName = "machinegun.wav"; profile = Profile3dNearLoop; };
SoundData SoundSpinUp { wavFileName = "Machgun3.wav"; profile = Profile3dNear; };
SoundData SoundPickUpWeapon { wavFileName = "Pku_weap.wav"; profile = Profile3dNear; };
ItemImageData ChaingunImage
{
	shapeFile = "chaingun";
	weaponType = 1; // Spinning
	lightColor = { 0.6, 1, 1 };

	sfxFire = SoundFireChaingun;
	sfxActivate = SoundPickUpWeapon;
	sfxSpinUp = SoundSpinUp;
};
'''


class WiringTest(unittest.TestCase):
    def test_states_loops_and_a_field_brace(self):
        # The sounds come after lightColor's own `};`, which the map importer's block rule stops at.
        wired = wiring([SCRIPTS])['chaingun']
        self.assertEqual(wired['fire'], dict(block='SoundFireChaingun', file='machinegun.wav', loop=True))
        self.assertEqual(wired['activation']['file'], 'Pku_weap.wav')
        self.assertEqual(wired['spin'], dict(block='SoundSpinUp', file='Machgun3.wav', loop=False))  # no sfxReady
        self.assertNotIn('reload', wired)
        self.assertEqual(wired['weapon_type'], 1)  # the chain skinner.js and native follow after activation and fire

    def test_import_copies_only_named_files_ogg_fallback(self):
        with tempfile.TemporaryDirectory() as root:
            base = Path(root, 'base')
            (base / 'scripts').mkdir(parents=True)
            (base / 'scripts' / 'weapons.cs').write_text(SCRIPTS, encoding='cp1252')
            (base / 'machinegun.ogg').write_bytes(b'OggS loop')  # 1.40: the .ogg of the script's .wav
            (base / 'Pku_weap.wav').write_bytes(b'RIFF pickup')
            (base / 'unused.wav').write_bytes(b'RIFF')
            out = Path(root, 'out')
            result = import_t1_sounds(root, out)
            self.assertEqual((result['weapons'], result['files'], result['missing']), (1, 2, ['Machgun3.wav']))
            self.assertEqual(sorted(p.name for p in (out / 'files').iterdir()), ['machinegun.ogg', 'pku_weap.wav'])
            index = json.loads((out / 'index.json').read_text(encoding='utf-8'))
            self.assertEqual(index['chaingun']['fire']['url'], 'files/machinegun.ogg')
            self.assertNotIn('url', index['chaingun']['spin'])
            self.assertEqual(index['chaingun']['weapon_type'], 1)


if __name__ == '__main__':
    unittest.main()
