"""T1 weapon sounds for the Models page, read from the user's own Tribes folder (nothing ships with Skinner).

The install's scripts wire them (playerInventory.cpp Player::setImageState): entering a state plays its sequence and
its sound, so activation -> sfxActivate, fire -> sfxFire, reload -> sfxReload, ready -> sfxReady; the spin thread turns
while the image is Ready, so spin takes sfxReady, else sfxSpinUp (the chaingun's). A sound loops when its profile's
flags have SFX_IS_LOOPING. The file is the SoundData's wavFileName, else the .ogg of the same name (1.40 installs).
Native's read_weapon_sounds (native/src/main.cc) reads the same way.

Writes <out>/index.json ({shape stem: {sequence: {block, file, loop}, weapon_type: n}}) and only the files it names.
weapon_type is the image's weaponType (0 single shot, 1 spinning, 2 sustained, 3 disc launcher), when the script sets it.
"""
import json
import re
import shutil
import sys
from pathlib import Path

from tools.import_t1_map import Install

HEADER = re.compile(r'^[ \t]*(\w+Data)[ \t]+(\w+)\s*\{', re.M)
STATES = (('activation', 'sfxActivate'), ('fire', 'sfxFire'), ('reload', 'sfxReload'), ('ready', 'sfxReady'))


def blocks(text):
    """(kind, name, body) of each `XxxData name { ... };`, ended at the brace that matches its own: the map importer's
    first-`};` rule would end the chaingun's image at `lightColor = { 0.6, 1, 1 };`, before its sounds."""
    for match in HEADER.finditer(text):
        depth = 0
        for at in range(match.end() - 1, len(text)):
            depth += {'{': 1, '}': -1}.get(text[at], 0)
            if not depth:
                yield match[1].lower(), match[2].lower(), text[match.end():at]
                break


def field(body, key):
    found = re.search(r'(?<!\w)' + key + r'\s*=\s*([^;]*);', body, re.I)
    return found[1].strip().strip('"') if found else ''


def wiring(texts):
    """Shape stem -> sequence -> {block, file, loop}, from script texts in load order (later blocks win)."""
    images, sounds, looping = {}, {}, set()
    for text in texts:
        for kind, name, body in blocks(text):
            if kind == 'itemimagedata':
                images[name] = {key: field(body, key) for key in ('shapeFile', 'sfxActivate', 'sfxFire', 'sfxReload', 'sfxReady', 'sfxSpinUp', 'weaponType')}
            elif kind == 'sounddata':
                sounds[name] = (field(body, 'wavFileName'), field(body, 'profile').lower())
            elif kind == 'soundprofiledata':
                (looping.add if 'sfx_is_looping' in field(body, 'flags').lower() else looping.discard)(name)

    def sound(image, key):
        block = image[key]
        file, profile = sounds.get(block.lower(), ('', ''))
        return dict(block=block, file=file, loop=profile in looping) if file else None

    result = {}
    for name in sorted(images):
        image = images[name]
        shape = Path(image['shapeFile']).stem.lower()
        if not shape or shape in result:  # the first image for a shape, as native
            continue
        states = {seq: s for seq, key in STATES if (s := sound(image, key))}
        if spin := sound(image, 'sfxReady') or sound(image, 'sfxSpinUp'):
            states['spin'] = spin
        if re.fullmatch(r'-?\d+', image['weaponType']):  # how the image moves between states (skinner.js chainNext)
            states['weapon_type'] = int(image['weaponType'])
        if states:
            result[shape] = states
    return result


def import_t1_sounds(game, out_dir):
    install = Install(game)
    members = install.everything()  # every .vol/.zip member directly in base
    loose = {path.name.lower(): path for path in sorted(install.base.rglob('*')) if path.suffix.lower() in ('.cs', '.wav', '.ogg')}
    texts = [reader().decode('cp1252', 'replace') for name, reader in sorted(members.items()) if name.endswith('.cs')]
    texts += [path.read_text(encoding='cp1252', errors='replace') for name, path in loose.items() if name.endswith('.cs')]
    wired = wiring(texts)
    out_dir = Path(out_dir)
    if out_dir.exists():
        shutil.rmtree(out_dir)
    (out_dir / 'files').mkdir(parents=True)
    written, missing = {}, set()
    for states in wired.values():
        for state in (s for s in states.values() if isinstance(s, dict)):
            for name in (state['file'].lower(), Path(state['file']).stem.lower() + '.ogg'):
                if name in written or name in loose or name in members:
                    if name not in written:
                        data = loose[name].read_bytes() if name in loose else members[name]()
                        (out_dir / 'files' / name).write_bytes(data)
                        written[name] = len(data)
                    state['url'] = 'files/' + name
                    break
            else:
                missing.add(state['file'])
    (out_dir / 'index.json').write_text(json.dumps(wired, indent=1, sort_keys=True), encoding='utf-8')
    return dict(weapons=len(wired), files=len(written), bytes=sum(written.values()), missing=sorted(missing))


if __name__ == '__main__':
    print(json.dumps(import_t1_sounds(sys.argv[1], sys.argv[2]), indent=1))
