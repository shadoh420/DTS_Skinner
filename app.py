# app.py

from flask import Flask, send_from_directory, render_template, abort, jsonify, request, send_file
from flask_socketio import SocketIO
from watchdog.observers import Observer
from watchdog.events import FileSystemEventHandler
from tools.notes import read_notes, save_note
from tools.model_data import load_model_data, default_texture, model_sort_key, material_texture_refs, read_families, save_families, rename_family, t1_building_names, t1_default_families, TEXTURE_GAMES, MODEL_GAMES
from tools.obj_exporter import json_to_obj_zip
from tools.local_data import LOCAL_DATA
from tools.texture_storage import open_texture
from tools.texture_workshop import normalize_transform, transform_image, transformed_name, texture_metadata, read_tags, save_tags, texture_files, TEXTURE_SUFFIXES
import hashlib
import io
import json
import shutil
import pathlib
import re
import threading
import os
import sys
import webbrowser # To open the web browser
import subprocess # For opening folders on Linux/macOS
import gzip
import zipfile
from tools.import_q3 import import_catalog as import_q3_catalog, current_import
from tools.import_t1_map import import_maps as import_t1_maps
from tools.import_t2_map import import_maps as import_t2_maps
from tools.import_q3_map import import_maps as import_q3_maps
from tools.import_rtcw_map import import_maps as import_rtcw_maps
from tools.import_et_map import import_maps as import_et_maps
from tools.import_jk2_map import import_maps as import_jk2_maps
from tools.import_ja_map import import_maps as import_ja_maps
from tools.import_reflex_map import import_maps as import_reflex_maps
from tools.import_diabotical_map import import_maps as import_diabotical_maps
from tools.import_n64_map import import_maps as import_n64_maps
from tools.import_diabotical_models import import_catalog as import_diabotical_catalog
from tools.import_reflex_models import import_catalog as import_reflex_catalog
from tools.import_ta import import_catalog as import_ta_catalog, dts_source as ta_dts_source
from tools.import_tv import import_catalog as import_tv_catalog
from tools.import_t1_mod import import_catalog as import_t1_mod
from tools.import_starsiege import import_catalog as import_starsiege_catalog
from tools.import_earthsiege import import_catalog as import_earthsiege_catalog
from tools.import_redbaron import import_catalog as import_redbaron_catalog
from tools.import_unreal import import_catalog as import_unreal_catalog
from tools.import_quake import import_catalog as import_quake_catalog
from tools.import_quake2 import import_catalog as import_quake2_catalog
from tools.import_daikatana import import_catalog as import_daikatana_catalog
from tools.import_anachronox import import_catalog as import_anachronox_catalog
from tools.import_sin import import_catalog as import_sin_catalog
from tools.import_rtcw import import_catalog as import_rtcw_catalog
from tools.import_et import import_catalog as import_et_catalog
from tools.import_jk2 import import_catalog as import_jk2_catalog
from tools.import_ja import import_catalog as import_ja_catalog
from tools.import_vtmb import import_catalog as import_vtmb_catalog
from tools.import_eye import import_catalog as import_eye_catalog
from tools.import_tas import import_catalog as import_tas_catalog
from tools.import_nos import import_catalog as import_nos_catalog
from tools.import_tvg import import_catalog as import_tvg_catalog
from tools.import_eye_map import import_maps as import_eye_maps
from tools.import_tvg_map import import_maps as import_tvg_maps
from tools.import_tas_map import import_maps as import_tas_maps
from tools.import_nos_map import import_maps as import_nos_maps
from tools.import_doom3 import import_catalog as import_doom3_catalog
from tools import quake4_policy
from tools.import_azrael import import_catalog as import_azrael_catalog
from tools.import_quake_map import import_maps as import_quake_maps
from tools.import_quake2_map import import_maps as import_quake2_maps
from tools.import_daikatana_map import import_maps as import_daikatana_maps
from tools.import_anachronox_map import import_maps as import_anachronox_maps
from tools.import_sin_map import import_maps as import_sin_maps
from tools.import_vtmb_map import import_maps as import_vtmb_maps
from tools.import_azrael_map import import_maps as import_azrael_maps
from tools.import_redbaron_map import import_maps as import_redbaron_maps
from tools.import_unreal_map import import_maps as import_unreal_maps

# --- System Tray Imports ---
try:
    from pystray import MenuItem as item, Icon as icon, Menu as menu
    from PIL import Image
    HAS_PYSTRAY = True
except ImportError:
    print("WARNING: pystray or Pillow not installed. System tray icon will not be available.")
    print("         Install with: pip install pystray Pillow")
    HAS_PYSTRAY = False

# --- Path Setup ---
if getattr(sys, 'frozen', False) and hasattr(sys, '_MEIPASS'):
    root = pathlib.Path(sys._MEIPASS) # PyInstaller temporary path
else:
    root = pathlib.Path(__file__).resolve().parent
print(f"Application root determined as: {root}")

static_dir = root / "static"
templates_dir = root / "templates"
textures_dir = static_dir / "textures" # For PNGs
if getattr(sys, 'frozen', False):
    # Skins edited by the user must survive PyInstaller's temporary extraction.
    textures_dir = pathlib.Path(sys.executable).resolve().parent / "static" / "textures"
    textures_dir.mkdir(parents=True, exist_ok=True)
    for source in (static_dir / "textures").rglob("*.png"):
        destination = textures_dir / source.relative_to(static_dir / "textures")
        destination.parent.mkdir(parents=True, exist_ok=True)
        if not destination.exists():
            shutil.copy2(source, destination)
model_json_dir = static_dir / "model_json" # Where pre-processed JSONs are stored
# Older builds kept their imports next to the app, where releases still ship their animation caches.
app_local_data_dir = (pathlib.Path(sys.executable).resolve().parent if getattr(sys, 'frozen', False) else root) / 'local-data'
local_data_dir = LOCAL_DATA
q3_dir = local_data_dir / 'q3'
diabotical_dir = local_data_dir / 'diabotical'
reflex_models_dir = local_data_dir / 'reflex-models'
# Conversion packs and mods, each its own game: model_json, textures, catalog.json (and dts) in local-data/<game>.
pack_dirs = {game: local_data_dir / game for game in ('ta', 'tv', 'trpg', 'sw', 'rm', 't2rpg', 'ss', 'es1', 'es2', 'rb3d', 'unreal', 'ut', 'dx', 'quake', 'quake2', 'daikatana', 'anachronox', 'sin', 'rtcw', 'et', 'jk2', 'ja', 'azrael', 'vtmb', 'eye', 'tvg', 'tas', 'nos', 'ge', 'doom3', 'quake4')}
# The Tribes 1 mods' import names them so (tools/import_t1_mod.py); IronSphere comes from tools/import_t2.py --game t2rpg.
T1_MODS = {'trpg': 'T1 RPG mod', 'sw': 'Star Wars mods', 'rm': 'RedMoon RPG mod'}
import_lock = threading.Lock()


# --- Flask App Setup ---
app = Flask(__name__, static_folder=str(static_dir), template_folder=str(templates_dir))
# Default origins: only the host the page was opened on (localhost / 127.0.0.1 / [::1]), not any site.
socketio = SocketIO(app)

# --- Global variable to control Flask server thread ---
flask_server_thread = None
server_port = 5000
stop_event = threading.Event() # Used to signal the Flask server to shut down

# --- Flask Routes ---
@app.route("/")
def index():
    return render_template("index.html")


@app.route('/maps/')
def maps_viewer():
    response = send_from_directory(static_dir / 't2-maps/skinner', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; script-src 'self' 'unsafe-eval'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; connect-src 'self'; worker-src 'self' blob:"
    return response


@app.route('/t2-map-data/<path:filename>')
def t2_map_data(filename):
    return send_from_directory(local_data_dir / 't2-maps', filename)


def foreign_request():
    # Local filesystem mutations require same-origin JSON, not a cross-site form.
    return request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site'


@app.route('/import_t2_maps', methods=['POST'])
def import_t2_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error='Enter your local Tribes 2 folder.'), 400
    if any(not isinstance(payload.get(key, ''), str) for key in ('ironsphere', 'ironsphereRoot')):
        return jsonify(error='IronSphere paths must be text.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_t2_maps(payload['game'].strip(), local_data_dir / 't2-maps', payload.get('replace') is True,
                                      payload.get('ironsphere', '').strip() or None,
                                      payload.get('ironsphereRoot', '').strip() or None))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/t2_map_mounts', methods=['POST'])
def t2_map_mounts():
    """Keep the mount transforms the viewer read from the pack's shapes, so it reads them once per import."""
    if foreign_request():
        return jsonify(error='Mounts must be stored from this Skinner window.'), 403
    payload = request.get_json(silent=True) if request.is_json and (request.content_length or 0) <= 1 << 20 else None
    number = lambda values, count: isinstance(values, list) and len(values) == count and all(type(v) in (int, float) for v in values)
    if not isinstance(payload, dict) or not all(
            isinstance(shape, str) and isinstance(nodes, dict) and all(
                isinstance(node, str) and isinstance(at, dict) and set(at) == {'position', 'rotation'}
                and number(at['position'], 3) and number(at['rotation'], 4) for node, at in nodes.items())
            for shape, nodes in payload.items()):
        return jsonify(error='Expected mount transforms.'), 400
    pack = local_data_dir / 't2-maps'
    if not (pack / 'manifest.json').is_file():
        return jsonify(error='No map pack.'), 404
    (pack / 'mounts.json').write_text(json.dumps(payload), encoding='utf-8')
    return jsonify(shapes=len(payload))


@app.route('/maps/t1/')
def t1_maps_viewer():
    response = send_from_directory(static_dir / 't1-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/t1-map-data/<path:filename>')
def t1_map_data(filename):
    # Files under textures/ and models/ are named by their content, so a browser need never ask for one twice.
    shared = filename.startswith(('textures/', 'models/'))
    response = send_from_directory(local_data_dir / 't1-maps', filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


t1_sky_cache, t1_sky_lock = {}, threading.Lock()
SKY_LIST_VERSION = 6  # Part of the cache stamp: bump it when the entries scene_skies, scene_weather or the t2_mission_* readers build change.


# Packs whose skies the T1 Maps page can draw, by game: (group label, how the pack stores it, its sections). 'dome' is
# the T1 viewer's sixteen-panel dome (scene.sky), 'q3' a Quake III sky shader (scene.shaders[].sky), 'q2' a Quake II
# six-face skybox (scene.skybox.faces), drawn as a Q3 box: both use the rt/bk/lf/ft/up/dn faces the same way (gl_warp.c,
# tr_sky.c). Sections are pack sub-folders with their own index.json, maps/ and textures/ ('' the pack itself); a fourth
# element names the pack folder and data route when they are not the game's own (UT lives in the Unreal pack).
SKY_PACKS = {'t1': ('Tribes', 'dome', ('',)), 'q3': ('Quake III Arena', 'q3', ('',)), 'ss': ('Starsiege', 'dome', ('',)),
             'es1': ('Earthsiege', 'dome', ('',)), 'es2': ('Earthsiege 2', 'dome', ('',)),
             'rtcw': ('Return to Castle Wolfenstein', 'q3', ('',)), 'et': ('Wolfenstein: Enemy Territory', 'q3', ('',)),
             'jk2': ('Jedi Outcast', 'q3', ('',)), 'ja': ('Jedi Academy', 'q3', ('',)), 'quake2': ('Quake II', 'q2', ('',)),
             'daikatana': ('Daikatana', 'q2', ('',)), 'anachronox': ('Anachronox', 'q2', ('',)),
             'sin': ('SiN', 'q2', ('sin', '2015', 'ctf')), 'vtmb': ('Vampire: The Masquerade – Bloodlines', 'q2', ('',)),
             'eye': ('E.Y.E.: Divine Cybermancy', 'q2', ('',)), 'quake': ('Quake (1996)', 'quake1', ('', 'hipnotic', 'rogue')),
             'nos': ('Nosgoth', 'ue3dome', ('',)), 'unreal': ('Unreal', 'ue1', ('unreal',)),
             'ut': ('Unreal Tournament', 'ue1', ('ut',), 'unreal'), 'dx': ('Deus Ex', 'ue1', ('',)),
             'tvg': ('Tribes: Vengeance', 'ue1', ('',)), 't2': ('Tribes 2', 't2mis', ('',))}
UE1_POWER = {'unreal': 1 / (2.5 * .5), 'ut': .67, 'dx': 1 / (2.5 * .6)}  # unreal-maps/viewer.js POWER: each game's display gamma.
PLACEHOLDER_SKIES = {'eye_sky_plain.png'}  # E.Y.E.'s stand-in for its HDR skies: one flat colour (import_eye_map.py).


def scene_skies(kind, scene, row, game=None):
    """The skies a map's scene holds for one SKY_PACKS kind, as (sky, extra entry fields)."""
    if kind == 'dome':
        return [(scene['sky'], {})] if (scene.get('sky') or {}).get('textures') else []
    if kind == 'q3':
        return [(shader, {}) for shader in scene.get('shaders') or [] if isinstance(shader, dict) and shader.get('sky')]
    if kind == 'quake1':  # The sky texture's two layers (skies.js quake1); a rerelease skybox map is a box.
        if not (scene.get('skybox') or {}).get('faces'):
            return [(dict(name=group['name'], texture=group['texture']), {'renderer': 'quake1'})
                    for group in {g.get('texture'): g for g in scene.get('groups') or [] if g.get('kind') == 'sky' and g.get('texture')}.values()]
    if kind == 'ue1':  # The sky zone of the level itself (skies.js unreal): which map, and its SkyZoneInfo.
        sky = scene.get('sky')
        if not (sky and sky.get('origin') and len(sky.get('rotation') or ()) == 9):
            return []
        # Deus Ex may carry its own display power; Vengeance's page draws through its lighting's (its adapter builds the level).
        power = (scene.get('display') or {}).get('power') if game == 'dx' else (scene.get('lighting') or {}).get('display_power') if game == 'tvg' else None
        return [(dict(name=row.get('title') or row.get('name') or row['id'], map=row['id'], **{k: sky[k] for k in ('origin', 'rotation', 'rotator', 'rate') if k in sky}),
                 {'renderer': 'vengeance' if game == 'tvg' else 'unreal',
                  'power': power if isinstance(power, (int, float)) and power > 0 else UE1_POWER.get(game, 1)})]
    if kind == 't2mis':  # A Tribes 2 mission's Sky (t2_mission_sky), drawn as a Q3 box with its cloud layers or a colour.
        sky = scene.get('t2sky')
        return [(sky, {'renderer': 'dome'} if 'color' in sky else {})] if sky else []
    if kind == 'ue3dome':  # Dome meshes the importer flags sky (skies.js meshes), centred on the first one's pivot.
        library = scene.get('model_library') or {}
        placed = [(library[i['look']], i['matrix']) for i in scene.get('instances') or []
                  if (library.get(i.get('look')) or {}).get('sky') and len(i.get('matrix') or ()) == 16]
        placed.sort(key=lambda item: item[0].get('sky_order', -10001))  # Background dome (-10002) first.
        if not placed:
            return []
        centre = placed[0][1][12:15]
        models = [dict(file=m['geometry']['file'], arrays=m['geometry']['arrays'], store=m.get('store', 'models'),
                       groups=[{k: g.get(k) for k in ('start', 'count', 'texture', 'settings', 'kind')} for g in m.get('groups') or []],
                       matrix=matrix[:12] + [v - c for v, c in zip(matrix[12:15], centre)] + matrix[15:]) for m, matrix in placed]
        return [(dict(name=placed[0][0].get('source', row['id']), models=models), {'renderer': 'meshes'})]
    faces = (scene.get('skybox') or {}).get('faces') or {}
    boxed = [(faces.get(side) or {}).get('texture') for side in ('rt', 'bk', 'lf', 'ft', 'up', 'dn')]
    if not all(boxed) or set(boxed) <= PLACEHOLDER_SKIES:
        return []
    power = (scene.get('lighting') or {}).get('display_power')  # The page's own display ramp (Bloodlines), if any.
    box = dict(box=boxed)
    if scene['skybox'].get('rotate'):  # skyrotate, degrees a second about skyaxis; only then, so still skies keep their ids.
        box.update(rotate=scene['skybox']['rotate'], axis=scene['skybox'].get('axis') or [0, 0, 1])
    return [(dict(name=scene['skybox'].get('name') or row['id'], stages=[], sky=box), {'power': power} if power else {})]


def t2_mission_text(root, manifest, name, mission):
    """A Tribes 2 mission's .mis text (None if unreadable) and the resources it sees: base/ and its mission pack's own."""
    resources = (manifest.get('resources') or {}) | (((manifest.get('missionPacks') or {}).get(name) or {}).get('resources') or {})
    found = resources.get((mission.get('resourcePath') or '').lower())
    try:
        return (root / 'base' / found[0]).read_text(encoding='latin1') if found else '', resources
    except OSError:
        return None, resources


def mis_objects(text, kind):
    """The quoted fields of each of a mission's `new <kind>(...) {...};` objects."""
    return [dict(re.findall(r'^\s*(\w+(?:\[\d+\])?)\s*=\s*"([^"]*)"', body, re.M))
            for body in re.findall(r'new\s+' + kind + r'\s*\([^)]*\)\s*\{(.*?)\};', text, re.S | re.I)]


def mis_fields(text, kind):
    """The quoted fields of a mission's first `new <kind>(...) {...};` object."""
    return (mis_objects(text, kind) or [{}])[0]


PRECIPITATION_FIELDS = {'dataBlock', 'percentage', 'color1', 'color2', 'color3', 'offsetSpeed', 'minVelocity', 'maxVelocity', 'maxNumDrops', 'maxRadius'}
# Not their place (a borrowing map strikes and drops about its own camera): only how often, how wide and what colour.
LIGHTNING_FIELDS = {'scale', 'strikesPerMinute', 'strikeWidth', 'boltStartRadius', 'color', 'fadeColor'}
FIREBALL_FIELDS = {'dropRadius', 'dropsPerMinute', 'minDropAngle', 'maxDropAngle', 'startVelocity', 'dropHeight', 'dropDir'}


def t2_datablocks(root, resources, *scripts):
    """Each `datablock Kind(Name) {...};` in the scripts, by (kind, name) lowercased: its fields, an array field's
    index joined to its name (emitters[0] is emitters0)."""
    blocks = {}
    for script in scripts:
        found = resources.get(script)
        try:
            text = (root / 'base' / found[0]).read_text(encoding='latin1') if found else ''
        except OSError:
            continue
        for kind, key, body in re.findall(r'datablock\s+(\w+)\s*\(\s*(\w+)\s*\)\s*\{(.*?)\};', text, re.S | re.I):
            blocks[kind.lower(), key.lower()] = {name + (str(int(index)) if index else ''): value.strip()
                                                 for name, index, value in re.findall(r'^\s*(\w+)(?:\[(\d+)\])?\s*=\s*"?([^";]*)"?\s*;', body, re.M)}
    return blocks


def t2_field(block, name, fallback=None):
    """A datablock field by name, as Torque reads it: in any case."""
    return next((value for key, value in block.items() if key.lower() == name.lower()), fallback)


def t2_emitter(blocks, name):
    """A ParticleEmitterData and its first ParticleData as the T2 page reads them (environment.tsx emitterData and
    particleData, V12's defaults), in numbers; None when either is missing. A particle's keys are [time, r, g, b, a, size]."""
    emitter = blocks.get(('particleemitterdata', str(name or '').lower()), {})
    particle = next((blocks[key] for item in t2_field(emitter, 'particles', '').split() if (key := ('particledata', item.lower())) in blocks), None)
    if not particle:
        return None
    number = lambda block, field, fallback: float(t2_field(block, field, fallback))
    times = [0, number(particle, 'times1', 1), number(particle, 'times2', 2), number(particle, 'times3', 2)]
    count = next((i for i in range(3) if times[i] >= 1), 3)
    colour = lambda i: ([float(v) for v in t2_field(particle, f'colors{i}', '1 1 1 1').split()] + [1] * 4)[:4]
    animated = t2_field(particle, 'animateTexture', '0').lower() not in ('0', 'false', '')
    first, texture = t2_field(particle, 'animTexName0', ''), t2_field(particle, 'textureName', '')
    return dict(period=max(1, number(emitter, 'ejectionPeriodMS', 100)) / 1000, velocity=number(emitter, 'ejectionVelocity', 2),
                variance=number(emitter, 'velocityVariance', 1), theta=[number(emitter, 'thetaMin', 0), number(emitter, 'thetaMax', 90)],
                lifetime=number(emitter, 'lifetimeMS', 0) / 1000,
                particle=dict(life=number(particle, 'lifetimeMS', 1000) / 1000, variance=number(particle, 'lifetimeVarianceMS', 0) / 1000,
                              inherit=number(particle, 'inheritedVelFactor', 0), gravity=number(particle, 'gravityCoefficient', 0),
                              drag=number(particle, 'dragCoefficient', 0), texture=(first if animated and first else texture or first).lower(),
                              keys=[[times[i], *colour(i), number(particle, f'sizes{i}', 1)] for i in range(count + 1)]))


def t2_mission_weather(root, manifest, name, mission):
    """A Tribes 2 mission's weather as the T2 page reads it (map-client/environment.tsx), or None when it has none:
    its Precipitation (the object's fields, its PrecipitationData datablock's from scripts/weather.cs, and the Sky's
    wind; None without one), its Lightning objects with their LightningData's strike texture (scripts/lightning.cs)
    and its FireballAtmosphere with the Debris, emitters and particles of its datablock chain, in numbers."""
    text, resources = t2_mission_text(root, manifest, name, mission)
    if not text or not re.search(r'new\s+(Precipitation|Lightning|FireballAtmosphere)\s*\(', text, re.I):
        return None
    blocks = t2_datablocks(root, resources, 'scripts/weather.cs', 'scripts/lightning.cs')
    falls, sky = re.search(r'new\s+Precipitation\s*\(', text, re.I), mis_fields(text, 'Sky')
    precipitation = mis_fields(text, 'Precipitation')
    precipitation = {k: v for k, v in precipitation.items() if k in PRECIPITATION_FIELDS}  # Not its place: missions share it.
    lightning = []
    for strike in mis_objects(text, 'Lightning'):
        texture = t2_field(blocks.get(('lightningdata', strike.get('dataBlock', '').lower()), {}), 'strikeTextures0', 'special/skyLightning')
        lightning.append({k: v for k, v in strike.items() if k in LIGHTNING_FIELDS} | {'texture': texture.lower()})
    fireballs = []
    for atmosphere in mis_objects(text, 'FireballAtmosphere'):
        # V12's FireballAtmosphere::onAdd sets the Debris's terminal velocity to startVelocity.
        debris = blocks.get(('debrisdata', t2_field(blocks.get(('fireballatmospheredata', atmosphere.get('dataBlock', '').lower()), {}), 'fireball', '').lower()))
        if debris is None:
            continue
        explosion = blocks.get(('explosiondata', t2_field(debris, 'explosion', '').lower()), {})
        burst = t2_emitter(blocks, t2_field(explosion, 'particleEmitter'))
        fireballs.append(dict(object={k: v for k, v in atmosphere.items() if k in FIREBALL_FIELDS},
                              trails=[found for i in range(4) if (found := t2_emitter(blocks, t2_field(debris, f'emitters{i}')))],
                              burst=burst and burst | dict(density=float(t2_field(explosion, 'particleDensity', 10)), radius=float(t2_field(explosion, 'particleRadius', 1))),
                              bursts=[found for i in range(4) if (found := t2_emitter(blocks, t2_field(explosion, f'emitter{i}')))],
                              explosionLife=float(t2_field(explosion, 'lifetimeMS', 1000)) / 1000))
    datablock = blocks.get(('precipitationdata', precipitation.get('dataBlock', '').lower()), {})
    return dict(object=precipitation if falls else None, datablock=datablock, sky={k: sky[k] for k in ('windVelocity', 'windEffectPrecipitation') if k in sky and falls},
                **({'lightning': lightning} if lightning else {}), **({'fireballs': fireballs} if fireballs else {}))


def scene_weather(kind, scene):
    """The weather a map's scene holds for one SKY_PACKS kind, as (name, renderer, weather), or None: a T1-family
    mission's rain or snow, a Quake III family map's (without RTCW's misc_snow columns, which belong to their spot) with
    a JA or JK2 map's wind and lightning, or a Tribes 2 mission's Precipitation, Lightning and FireballAtmosphere.
    Weather with no rain or snow of its own blows or strikes over the borrowing map's own."""
    weather = scene.get('weather')
    if kind == 'dome' and isinstance(weather, dict) and isinstance(weather.get('wind'), list):
        name = f"{'Rain' if weather.get('rain') else 'Snow'} {round(100 * weather.get('intensity', 1))}%"
        return name + (' · wind {:g} {:g}'.format(*(round(v, 2) for v in weather['wind'][:2])) if any(weather['wind'][:2]) else ''), 't1', weather
    if kind == 'q3' and isinstance(weather or [], list):
        specs = [spec for spec in weather or [] if isinstance(spec, dict) and spec.get('type') in ('rain', 'snow') and not spec.get('column')]
        identity, storm = (scene.get('lighting') or {}).get('identityLight', .5), scene.get('storm')
        if specs or storm:  # JA and JK2 wind and lightning: import_jk2_map storm.
            name = ' + '.join(spec['type'].title() for spec in specs)
            name = ' · '.join(filter(None, [name, storm and storm.get('wind') and ('wind' if name else 'Wind'),
                                            storm and storm.get('lightning') and ('lightning' if name or storm.get('wind') else 'Lightning')]))
            return name, 'q3', dict(specs=specs, identity=identity) | ({'storm': storm} if storm else {})
    if kind == 't2mis' and scene.get('t2weather'):
        found = scene['t2weather']
        name = ' · '.join(filter(None, [found['object'] is not None and (found['object'].get('dataBlock') or 'Precipitation'),
                                        found.get('lightning') and 'lightning', found.get('fireballs') and 'fireballs']))
        return name[:1].upper() + name[1:], 't2', found
    return None


def t2_mission_sky(root, manifest, name, mission):
    """A Tribes 2 mission's Sky object as a Q3 sky shader: its material list's first six names are the box faces
    (front, right, back, left, top, down: Quake's bk, rt, ft, lf, up, dn; the top a quarter turn round, the turn that
    joins its edges to the sides) and the next three the cloud layers, each at
    its cloudHeightPer and scrolling at its cloudSpeed (t2-mapper's misToScene: speed per 32 ms). Files under base/;
    a mission pack's (IronSphere's) own files serve its mission only. A down face no file has (the TR2 mod's
    volcanic_starrynite_v5_DN never shipped) is null in the box, which the viewer fills with a plain colour."""
    text, resources = t2_mission_text(root, manifest, name, mission)
    if text is None:
        return None
    fields = mis_fields(text, 'Sky')
    if fields.get('useSkyTextures', '1') == '0':  # A solid sky colour: the T1 viewer's untextured dome.
        rgb = [float(v) for v in fields.get('SkySolidColor', '0 0 0').split()[:3]]
        return dict(name='solid colour', color=[round(min(max(v, 0), 1) * 255) for v in rgb]) if len(rgb) == 3 else None
    if not fields.get('materialList'):
        return None
    dml = resources.get('textures/' + fields['materialList'].lower())
    try:
        lines = [line.strip().lower() for line in (root / 'base' / dml[0]).read_text(encoding='latin1').splitlines()] if dml else []
    except OSError:
        return None
    def file(line):  # A name with or without its extension.
        return next((name for name in (line, *(f'{line}.{ext}' for ext in ('png', 'jpg', 'bmp'))) if f'textures/{name}' in resources and '.' in name), None)
    faces = [file(line) for line in lines[:6]] if len(lines) >= 6 else []
    if len(faces) < 6 or not all(faces[:5]):
        return None
    front, right, back, left, top, down = faces
    stages = []
    for layer, line in enumerate(lines[7:10]):
        cloud = file(line) if line else None
        speed = [float(v) for v in fields.get(f'cloudSpeed[{layer}]', '0 0').split()[:2]] + [0, 0]
        if cloud:
            stages.append(dict(map=cloud, blend=['gl_src_alpha', 'gl_one_minus_src_alpha'],
                               tcMods=[['scroll', speed[0] * 1000 / 32, speed[1] * 1000 / 32]]))
    return dict(name=fields['materialList'], stages=stages, sky=dict(box=[right, front, left, back, top, down], cloudHeight=512, upTurn=1))  # Top face: seam check.


@app.route('/t1-map-skies')
def t1_map_skies():
    """Skies the T1 Maps page can swap in, each listed once: every pack in SKY_PACKS that is imported. Entry ids are
    the game and a hash of the sky, so a saved choice survives re-imports (and T1/Q3 ids are unchanged)."""
    return jsonify(t1_sky_list())


@app.route('/t1-map-weather')
def t1_map_weather():
    """Weather the T1 Maps page can swap in (its Weather list), found by the same scan: each distinct rain, snow or
    storm (wind, lightning, fireballs) once, with the maps that have it."""
    return jsonify(t1_sky_scan()['weather'])


def t1_sky_list():
    return t1_sky_scan()['skies']


def t1_sky_scan():
    """The Sky and Weather lists, scanned again only when a pack's index changes. A full library takes about 15 s, so
    the lists are kept in the data folder for the next start too (t1-map-skies.json), and the app starts the scan as it starts."""
    roots = [(game, section, local_data_dir / f'{(entry[3:] or (game,))[0]}-maps' / section) for game, entry in SKY_PACKS.items() for section in entry[2]]
    listed = lambda root: root / ('manifest.json' if (root / 'manifest.json').is_file() else 'index.json')  # Tribes 2 lists missions in its manifest.
    stamp = [SKY_LIST_VERSION, str(local_data_dir), *(listed(root).stat().st_mtime_ns if listed(root).is_file() else 0 for *_, root in roots)]
    saved = local_data_dir / 't1-map-skies.json'
    with t1_sky_lock:  # A request waits for the scan the app started rather than running a second one.
        if t1_sky_cache.get('stamp') == stamp:
            return t1_sky_cache
        try:
            kept = json.loads(saved.read_text(encoding='utf-8'))
            if kept['stamp'] == stamp and isinstance(kept['skies'], list) and isinstance(kept['weather'], list):
                t1_sky_cache.update(kept)
                return t1_sky_cache
        except (OSError, ValueError, KeyError, TypeError):
            pass  # None kept yet, or unreadable: scan.
        skies, weathers = {}, {}
        for game, section, root in roots:
            group, kind, _, *pack = SKY_PACKS[game]
            try:
                index = json.loads(listed(root).read_text(encoding='utf-8'))
            except (OSError, ValueError):
                continue
            manifest = index
            if kind == 't2mis':
                index = [dict(id=name, name=mission.get('displayName') or name, mission=mission)
                         for name, mission in (index.get('missions') or {}).items()] if isinstance(index, dict) else []
            for row in index if isinstance(index, list) else []:
                try:
                    if kind == 't2mis':
                        scene = {'t2sky': t2_mission_sky(root, manifest, row['id'], row['mission']),
                                 't2weather': t2_mission_weather(root, manifest, row['id'], row['mission'])}
                    else:
                        scene = json.loads((root / 'maps' / row['id'] / 'scene.json').read_text(encoding='utf-8'))
                except (OSError, ValueError, KeyError, TypeError, AttributeError):
                    continue
                for sky, extra in scene_skies(kind, scene, row, game):
                    key = game + json.dumps(sky, sort_keys=True)
                    if key not in skies:
                        skies[key] = dict(id=game + '-' + hashlib.sha1(key.encode()).hexdigest()[:12], game=game, maps=[],
                                          group=group,  # One list group per game; a pack's own section is noted.
                                          section=row.get('group') if row.get('group') not in (None, group) else None,
                                          name=sky['name'].removeprefix('textures/') if kind != 'dome' else None, sky=sky,
                                          renderer='dome' if kind == 'dome' else 'q3',
                                          base=f'/{(pack or [game])[0]}-map-data/' + (section + '/' if section else '') + ('base/' if kind == 't2mis' else ''),
                                          visible=(scene.get('terrain') or {}).get('visibleDistance') if kind == 'dome' else None)  # A dome's shape follows its mission's.
                        skies[key].update(extra)
                    elif skies[key]['section'] != row.get('group'):  # Noted only while every map with it shares it.
                        skies[key]['section'] = None
                    skies[key]['maps'].append(row.get('name', row['id']))
                found = scene_weather(kind, scene)
                if found:
                    name, renderer, weather = found
                    key = game + json.dumps(weather, sort_keys=True)
                    entry = weathers.setdefault(key, dict(id=game + '-' + hashlib.sha1(key.encode()).hexdigest()[:12], game=game, group=group,
                                                          section=row.get('group') if row.get('group') not in (None, group) else None,
                                                          name=name, renderer=renderer, weather=weather, maps=[],
                                                          base=f'/{(pack or [game])[0]}-map-data/' + (section + '/' if section else '') + ('base/' if kind == 't2mis' else '')))
                    if entry['maps'] and entry['section'] != row.get('group'):
                        entry['section'] = None
                    entry['maps'].append(row.get('name', row['id']))
        t1_sky_cache.update(stamp=stamp, skies=list(skies.values()), weather=list(weathers.values()))
        try:
            saved.with_suffix('.tmp').write_text(json.dumps(t1_sky_cache), encoding='utf-8')
            os.replace(saved.with_suffix('.tmp'), saved)
        except OSError:
            pass  # No data folder yet: the list is simply scanned again next start.
        return t1_sky_cache


@app.route('/import_t1_maps', methods=['POST'])
def import_t1_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip() or not isinstance(payload.get('missions', ''), str):
        return jsonify(error='Enter your local Tribes folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        missions = [payload['missions'].strip()] if payload.get('missions', '').strip() else None
        return jsonify(import_t1_maps(payload['game'].strip(), local_data_dir / 't1-maps', missions, payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


# Starsiege Maps: the T1 viewer over a pack tools/import_ss_map.py writes.
@app.route('/maps/ss/')
def ss_maps_viewer():
    response = send_from_directory(static_dir / 'ss-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/ss-map-data/<path:filename>')
def ss_map_data(filename):
    shared = filename.startswith(('textures/', 'models/'))  # Content-named, as the T1 pack's.
    response = send_from_directory(local_data_dir / 'ss-maps', filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


@app.route('/import_ss_maps', methods=['POST'])
def import_ss_maps_route():
    from tools.import_ss_map import import_maps as import_ss_maps
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip() or not isinstance(payload.get('missions', ''), str):
        return jsonify(error='Enter your Starsiege folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        missions = [payload['missions'].strip()] if payload.get('missions', '').strip() else None
        return jsonify(import_ss_maps(payload['game'].strip(), local_data_dir / 'ss-maps', missions, payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


# Earthsiege 1 and 2 Maps: the T1 viewer over packs tools/import_es_map.py writes.
@app.route('/maps/<any(es1, es2):game>/')
def es_maps_viewer(game):
    response = send_from_directory(static_dir / 'es-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/<any(es1, es2):game>-map-data/<path:filename>')
def es_map_data(game, filename):
    return send_from_directory(local_data_dir / f'{game}-maps', filename)


@app.route('/import_es_maps/<any(es1, es2):game>', methods=['POST'])
def import_es_maps_route(game):
    from tools.import_es_map import import_maps as import_es_maps
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip() or not isinstance(payload.get('missions', ''), str):
        return jsonify(error='Enter your Earthsiege folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        missions = [pathlib.Path(payload['missions'].strip()).stem] if payload.get('missions', '').strip() else None
        return jsonify(import_es_maps(payload['game'].strip(), local_data_dir / f'{game}-maps', game, missions, payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/q3/')
def q3_maps_viewer():
    response = send_from_directory(static_dir / 'q3-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/q3-map-data/<path:filename>')
def q3_map_data(filename):
    # Files under textures/, bsp/ and models/ are named by their content, so a browser need never ask for one twice.
    shared = filename.startswith(('textures/', 'bsp/', 'models/'))
    response = send_from_directory(local_data_dir / 'q3-maps', filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


@app.route('/import_q3_maps', methods=['POST'])
def import_q3_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error='Enter your local Quake 3 folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_q3_maps(payload['game'].strip(), local_data_dir / 'q3-maps', payload.get('replace') is True))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/rtcw/')
def rtcw_maps_viewer():
    # Share the exact page controls; only RTCW labels, notes and parameters differ.
    text = (static_dir / 'q3-maps/index.html').read_text(encoding='utf-8')
    text = text.replace('Q3 Maps', 'RTCW Maps').replace('Quake 3 folder', 'RTCW folder').replace('C:\\Games\\Quake 3 Arena', 'C:\\Games\\RTCW')
    text = text.replace('<script defer src="/static/q3-maps/viewer.js">', '<script defer src="/static/rtcw-maps/viewer.js"></script>\n  <script defer src="/static/q3-maps/viewer.js">')
    start = text.index('Imports every map in baseq3')
    end = text.index('</span>',start)
    text = text[:start] + 'Imports Single player and Multiplayer maps from your RTCW Main folder, with each section’s pk3 overrides. The install is only read.' + text[end:]
    start = text.index('<span id="notes">') + len('<span id="notes">')
    end = text.index('</span>',start)
    text = text[:start] + 'Free-flight preview of lightmapped surfaces, patches, skies, spawn-state brush entities, props and pickups. Fog and AI characters are not drawn. No gameplay, audio, particles, sun sprites, portal cameras or scripted movement; placed models are lit evenly. Lighting follows the classic renderer and your local settings, subject to retail game comparison.' + text[end:]
    response = app.response_class(text, mimetype='text/html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/maps/et/')
def et_maps_viewer():
    text = rtcw_maps_viewer().get_data(as_text=True)
    text = text.replace('RTCW Maps', 'ET Maps').replace('RTCW folder', 'Enemy Territory folder').replace('C:\\Games\\RTCW', 'C:\\Games\\Wolfenstein Enemy Territory')
    text = text.replace('<script defer src="/static/q3-maps/viewer.js">', '<script defer src="/static/et-maps/viewer.js"></script>\n  <script defer src="/static/q3-maps/viewer.js">')
    text = text.replace('<button id="reset">', '<label><input id="built" type="checkbox"> Show finished constructibles</label>\n    <button id="reset">')
    text = text.replace('Imports Single player and Multiplayer maps from your RTCW Main folder, with each section’s pk3 overrides.', 'Imports ET maps from your etmain folder, including map-start and finished construction states.')
    text = text.replace('Fog and AI characters are not drawn.', 'Fog is not drawn. Constructibles start as spawned; the checkbox shows final construction stages (Axis for unowned, mutually exclusive team builds). Later script movement and damage effects are not simulated.')
    text = text.replace('Lighting follows the classic renderer and your local settings, subject to retail game comparison.', 'Lighting targets this PC’s measured retail ET 2.60b result: no hardware gamma, texture gamma from local settings (default 1.3), and no final display ramp. A machine with working hardware gamma uses the display ramp instead.')
    response = app.response_class(text, mimetype='text/html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/maps/jk2/')
def jk2_maps_viewer(game='jk2'):
    text = rtcw_maps_viewer().get_data(as_text=True)
    text = text.replace('RTCW Maps', 'Jedi Outcast Maps').replace('RTCW folder', 'Jedi Outcast folder').replace('C:\\Games\\RTCW', 'C:\\Games\\Jedi Outcast\\GameData')
    text = text.replace('<script defer src="/static/q3-maps/viewer.js">', '<script defer src="/static/jk2-maps/viewer.js"></script>\n  <script defer src="/static/q3-maps/viewer.js">')
    start = text.index('Imports Single player')
    end = text.index('</span>', start)
    text = text[:start] + 'Imports Jedi Outcast maps in Single player and Multiplayer sections from the shared base archives. The install is only read.' + text[end:]
    start = text.index('<span id="notes">') + len('<span id="notes">')
    end = text.index('</span>', start)
    text = text[:start] + 'Lightmapped surfaces, patches, far-box skies, spawn-state brushes, props and pickups. Fog, NPCs, surface-sprite foliage, portal cameras, particles and ICARUS scripts are not drawn. Water and slime stages still draw without fog. Lightstyles show their first sample; props use the light grid at spawn, without dynamic lights. MP uses FFA and the first eligible start. Lighting targets this PC’s measured software gamma and GL_LINEAR_MIPMAP_NEAREST filtering; a machine with working hardware gamma uses a display ramp instead. Retail SP 1.03 has no r_mapOverBrightBits setting: BSP light stays at 1×. Placed-model lighting awaits retail comparison.' + text[end:]
    if game == 'ja':
        text = text.replace('Jedi Outcast', 'Jedi Academy')
        text = text.replace('<script defer src="/static/q3-maps/viewer.js">', '<script defer src="/static/ja-maps/viewer.js"></script>\n  <script defer src="/static/q3-maps/viewer.js">')
        start = text.index('<span id="notes">') + len('<span id="notes">')
        end = text.index('</span>', start)
        text = text[:start] + 'Lightmapped surfaces, patches, far-box skies, spawn-state brushes, static models, props and pickups. Fog, NPCs (including NPC_Vehicle spawners), surface-sprite foliage, portal skies/cameras, particles and ICARUS scripts are not drawn. Lightstyles show their first sample; props use the light grid without dynamic lights. MP uses each map’s native CTF, duel, FFA or Siege mode and the first eligible Red/team 1 start; the game chooses starts at runtime. Lighting assumes this PC has no hardware gamma: overbright 0 and gamma 1 give no brightness boost. Nearest mip filtering matches retail JA SP v1.0.1.0 on this PC. Worldspawn distanceCull limits the far view; sky remains at the far depth.' + text[end:]
    response = app.response_class(text, mimetype='text/html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/maps/ja/')
def ja_maps_viewer():
    return jk2_maps_viewer('ja')


@app.route('/rtcw-map-data/<path:filename>')
@app.route('/et-map-data/<path:filename>')
@app.route('/jk2-map-data/<path:filename>')
@app.route('/ja-map-data/<path:filename>')
def rtcw_map_data(filename):
    shared = filename.startswith(('textures/', 'bsp/', 'models/'))
    game = request.path.split('-map-data/')[0].lstrip('/')
    if game == 'ja' and filename.startswith('textures/'):
        from tools.texture_storage import map_data_path
        path = map_data_path(local_data_dir, game, filename, game_textures(game))
        if path is None or not path.is_file(): abort(404)
        return send_file(path, max_age=0)
    response = send_from_directory(local_data_dir / (game+'-maps'), filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


@app.route('/import_rtcw_maps', methods=['POST'])
@app.route('/import_et_maps', methods=['POST'])
@app.route('/import_jk2_maps', methods=['POST'])
@app.route('/import_ja_maps', methods=['POST'])
def import_rtcw_maps_route():
    game = request.path.removeprefix('/import_').removesuffix('_maps')
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error=f'Enter your local {game.upper()} folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        importer = {'et': import_et_maps, 'rtcw': import_rtcw_maps, 'jk2': import_jk2_maps, 'ja': import_ja_maps}[game]
        return jsonify(importer(payload['game'].strip(), local_data_dir / (game+'-maps'), payload.get('replace') is True))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/quake/')
def quake_maps_viewer():
    response = send_from_directory(static_dir / 'quake-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/quake-map-data/<path:filename>')
def quake_map_data(filename):
    return send_from_directory(local_data_dir / 'quake-maps', filename)


@app.route('/import_quake_maps', methods=['POST'])
def import_quake_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your Quake install folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_quake_maps(payload['path'].strip(), local_data_dir / 'quake-maps',
                                         payload.get('replace') is True, payload.get('game', 'quake')))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()

@app.route('/maps/quake2/')
def quake2_maps_viewer():
    response = send_from_directory(static_dir / 'quake2-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/quake2-map-data/<path:filename>')
def quake2_map_data(filename):
    return send_from_directory(local_data_dir / 'quake2-maps', filename)


@app.route('/import_quake2_maps', methods=['POST'])
def import_quake2_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your classic Quake II folder.'), 400
    if payload.get('game', 'quake2') not in ('quake2', 'xatrix', 'rogue', 'ctf'):
        return jsonify(error='Choose Quake II, The Reckoning, Ground Zero or CTF.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_quake2_maps(payload['path'].strip(), local_data_dir / 'quake2-maps',
                                         payload.get('replace') is True, payload.get('game', 'quake2')))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/daikatana/')
def daikatana_maps_viewer():
    response = send_from_directory(static_dir / 'daikatana-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/daikatana-map-data/<path:filename>')
def daikatana_map_data(filename):
    return send_from_directory(local_data_dir / 'daikatana-maps', filename)


@app.route('/import_daikatana_maps', methods=['POST'])
def import_daikatana_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your Daikatana data folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_daikatana_maps(payload['path'].strip(), local_data_dir / 'daikatana-maps',
                                         payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/azrael/')
def azrael_maps_viewer():
    response = send_from_directory(static_dir / 'azrael-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/azrael-map-data/<path:filename>')
def azrael_map_data(filename):
    return send_from_directory(local_data_dir / 'azrael-maps', filename)


@app.route('/import_azrael_maps', methods=['POST'])
def import_azrael_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json:
        return jsonify(error='Expected JSON.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error="Enter your Azrael's Tear folder."), 400
    if payload.get('game', 'azrael') != 'azrael':
        return jsonify(error="Unknown Azrael's Tear section."), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_azrael_maps(payload['path'].strip(), local_data_dir / 'azrael-maps', payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 400
    finally:
        import_lock.release()


@app.route('/maps/rb3d/')
def redbaron_maps_viewer():
    response = send_from_directory(static_dir / 'rb3d-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/rb3d-map-data/<path:filename>')
def redbaron_map_data(filename):
    return send_from_directory(local_data_dir / 'rb3d-maps', filename)


@app.route('/import_rb3d_maps', methods=['POST'])
def import_redbaron_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error='Enter your Red Baron 3D folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_redbaron_maps(payload['game'].strip(), local_data_dir / 'rb3d-maps',
                                           payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/sin/')
def sin_maps_viewer():
    response = send_from_directory(static_dir / 'sin-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/sin-map-data/<path:filename>')
def sin_map_data(filename):
    return send_from_directory(local_data_dir / 'sin-maps', filename)


@app.route('/import_sin_maps', methods=['POST'])
def import_sin_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json:
        return jsonify(error='Expected JSON.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your SiN folder.'), 400
    game = payload.get('game', 'sin')
    if game not in ('sin', '2015', 'ctf'):
        return jsonify(error='Unknown SiN section.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_sin_maps(payload['path'].strip(), local_data_dir / 'sin-maps',
                                       payload.get('replace') is True, game))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 400
    finally:
        import_lock.release()


@app.route('/maps/anachronox/')
def anachronox_maps_viewer():
    response = send_from_directory(static_dir / 'anachronox-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/anachronox-map-data/<path:filename>')
def anachronox_map_data(filename):
    return send_from_directory(local_data_dir / 'anachronox-maps', filename)


@app.route('/import_anachronox_maps', methods=['POST'])
def import_anachronox_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your Anachronox folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_anachronox_maps(payload['path'].strip(), local_data_dir / 'anachronox-maps',
                                         payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/quake4/')
@app.route('/maps/doom3/')
def doom3_maps_viewer():
    response = send_from_directory(static_dir / 'doom3-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/quake4-map-data/<path:filename>')
@app.route('/doom3-map-data/<path:filename>')
def doom3_map_data(filename):
    game='quake4' if request.path.startswith('/quake4-') else 'doom3'
    if filename.startswith('textures/'):
        name = filename.removeprefix('textures/')
        return send_from_directory(game_textures(game), name,
                                   mimetype='image/vnd-ms.dds' if name.lower().endswith('.dds') else None)
    return send_from_directory(local_data_dir / (game+'-maps'), filename)


@app.route('/import_quake4_maps', methods=['POST'])
@app.route('/import_doom3_maps', methods=['POST'])
def import_doom3_maps_route():
    quake4=request.path=='/import_quake4_maps'
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your '+('Quake 4' if quake4 else 'Doom 3')+' folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        from tools.import_doom3_map import import_maps
        if quake4:
            from tools import quake4_policy
            return jsonify(import_maps(payload['path'].strip(), local_data_dir, replace=payload.get('replace') is True,policy=quake4_policy))
        return jsonify(import_maps(payload['path'].strip(), local_data_dir, replace=payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/tvg/')
@app.route('/maps/tas/')
@app.route('/maps/nos/')
def tvg_maps_viewer():
    game = request.path.split('/')[2]
    response = send_from_directory(static_dir / (game + '-maps'), 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/tvg-map-data/<path:filename>')
@app.route('/tas-map-data/<path:filename>')
@app.route('/nos-map-data/<path:filename>')
def tvg_map_data(filename):
    game = request.path.split('/')[1].removesuffix('-map-data')
    manifest = local_data_dir / (game + '-maps') / 'model-library.json'
    library = json.loads(manifest.read_text(encoding='utf-8')) if manifest.is_file() else {}
    root = pathlib.Path(library.get('root', pack_dirs[game]))
    if filename.startswith('textures/'):
        name = filename.removeprefix('textures/')
        if pathlib.PurePosixPath(name).name != name or '\\' in name:
            abort(404)
        directory = game_textures(game)
        if not (directory / name).is_file():
            directory = root / 'textures'  # A sample can reference the full, read-only models import.
        return send_from_directory(directory, name, mimetype='image/vnd-ms.dds' if name.lower().endswith('.dds') else None)
    if filename.startswith(('models/', 'map-models/')):
        kind, name = filename.split('/', 1)
        if not re.fullmatch(r'[a-f0-9]{64}\.bin', name):
            abort(404)
        store = pathlib.Path(library.get('map_root', pack_dirs[game])) if kind == 'map-models' else root
        return send_from_directory(store / 'model_json', name)
    # The adapter explicitly decompresses this stored binary, so do not let
    # send_file infer Content-Encoding:gzip (which fetch would decode first).
    return send_from_directory(local_data_dir / (game + '-maps'), filename,
                               mimetype='application/gzip' if filename.endswith('.bin.gz') else None)


@app.route('/import_tvg_maps', methods=['POST'])
@app.route('/import_tas_maps', methods=['POST'])
@app.route('/import_nos_maps', methods=['POST'])
def import_tvg_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your game install folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        importer = {'/import_tas_maps':import_tas_maps,'/import_nos_maps':import_nos_maps,'/import_tvg_maps':import_tvg_maps}[request.path]
        return jsonify(importer(payload['path'].strip(), local_data_dir, payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/eye/')
def eye_maps_viewer():
    response = send_from_directory(static_dir / 'eye-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/eye-map-data/<path:filename>')
def eye_map_data(filename):
    if filename.startswith('textures/'):
        name = filename.removeprefix('textures/')
        return send_from_directory(game_textures('eye'), name,
                                   mimetype='image/vnd-ms.dds' if name.lower().endswith('.dds') else None)
    if filename.startswith('models/'):
        name = filename.removeprefix('models/')
        if not re.fullmatch(r'[a-f0-9]{64}\.bin', name):
            abort(404)
        manifest = local_data_dir / 'eye-maps' / 'model-library.json'
        root = pathlib.Path(json.loads(manifest.read_text(encoding='utf-8'))['root']) if manifest.is_file() else pack_dirs['eye']
        return send_from_directory(root / 'model_json', name)
    return send_from_directory(local_data_dir / 'eye-maps', filename)


@app.route('/import_eye_maps', methods=['POST'])
def import_eye_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your E.Y.E. folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_eye_maps(payload['path'].strip(), local_data_dir / 'eye-maps', payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/vtmb/')
def vtmb_maps_viewer():
    response = send_from_directory(static_dir / 'vtmb-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/vtmb-map-data/<path:filename>')
def vtmb_map_data(filename):
    if filename.startswith('textures/'):
        name = filename.removeprefix('textures/')
        return send_from_directory(game_textures('vtmb'), name,
                                   mimetype='image/vnd-ms.dds' if name.lower().endswith('.dds') else None)
    return send_from_directory(local_data_dir / 'vtmb-maps', filename)


@app.route('/import_vtmb_maps', methods=['POST'])
def import_vtmb_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your Bloodlines folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_vtmb_maps(payload['path'].strip(), local_data_dir / 'vtmb-maps',
                                         payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/unreal/')
@app.route('/maps/dx/')
def unreal_maps_viewer():
    response = send_from_directory(static_dir / ('dx-maps' if request.path == '/maps/dx/' else 'unreal-maps'), 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/unreal-map-data/<path:filename>')
@app.route('/dx-map-data/<path:filename>')
def unreal_map_data(filename):
    if request.path.startswith('/dx-map-data/') and filename.startswith('textures/'):
        name = filename.removeprefix('textures/')
        return send_from_directory(game_textures('dx'), name,
                                   mimetype='image/vnd-ms.dds' if name.lower().endswith('.dds') else None)
    return send_from_directory(local_data_dir / ('dx-maps' if request.path.startswith('/dx-map-data/') else 'unreal-maps'), filename)


@app.route('/import_unreal_maps', methods=['POST'])
@app.route('/import_dx_maps', methods=['POST'])
def import_unreal_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your game folder.'), 400
    dx = request.path == '/import_dx_maps'
    game = payload.get('game', 'dx' if dx else 'unreal')
    if game not in (('dx',) if dx else ('unreal', 'ut')):
        return jsonify(error='Unknown game.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        destination = local_data_dir / 'dx-maps' if dx else local_data_dir / 'unreal-maps' / game
        return jsonify(import_unreal_maps(payload['path'].strip(), destination,
                                          payload.get('replace') is True, game))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/reflex/')
def reflex_maps_viewer():
    response = send_from_directory(static_dir / 'reflex-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/reflex-map-data/<path:filename>')
def reflex_map_data(filename):
    # Map files are named by their content, so a browser need never ask for one twice.
    shared = filename.startswith('maps/')
    response = send_from_directory(local_data_dir / 'reflex-maps', filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


@app.route('/import_reflex_maps', methods=['POST'])
def import_reflex_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error='Enter your local Reflex Arena folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_reflex_maps(payload['game'].strip(), local_data_dir / 'reflex-maps', payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/diabotical/')
def diabotical_maps_viewer():
    response = send_from_directory(static_dir / 'diabotical-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/diabotical-map-data/<path:filename>')
def diabotical_map_data(filename):
    # Block and texture files are named by their content, so a browser need never ask for one twice.
    shared = filename.startswith(('maps/', 'textures/'))
    response = send_from_directory(local_data_dir / 'diabotical-maps', filename, max_age=31536000 if shared else None)
    response.cache_control.immutable = shared
    return response


@app.route('/import_diabotical_maps', methods=['POST'])
def import_diabotical_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('game'), str) or not payload['game'].strip():
        return jsonify(error='Enter your local Diabotical folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_diabotical_maps(payload['game'].strip(), local_data_dir / 'diabotical-maps', payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/maps/n64/')
def n64_maps_viewer():
    response = send_from_directory(static_dir / 'n64-maps', 'index.html')
    response.headers['Content-Security-Policy'] = "default-src 'self'; img-src 'self' data: blob:; connect-src 'self'"
    return response


@app.route('/n64-map-data/<path:filename>')
def n64_map_data(filename):
    return send_from_directory(local_data_dir / 'n64-maps', filename)


@app.route('/import_n64_maps', methods=['POST'])
def import_n64_maps_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('folder'), str) or not payload['folder'].strip():
        return jsonify(error='Enter the folder you extracted the maps to.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_n64_maps(payload['folder'].strip(), local_data_dir / 'n64-maps', payload.get('replace') is True))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


def selected_game():
    game = request.args.get("game", "t1")
    if game not in MODEL_GAMES:
        abort(400, "Unknown game")
    return game


def texture_game():
    """The texture library a request names: a game's models' library, or Reflex's (textures only: no models)."""
    game = request.args.get("game", "t1")
    if game not in TEXTURE_GAMES:
        abort(400, "Unknown texture library")
    return game


def game_textures(game):
    if game == 'reflex':
        return local_data_dir / 'reflex-maps' / 'textures'
    if game == 'diabotical':
        return diabotical_dir / 'textures'
    if game in pack_dirs:
        return pack_dirs[game] / 'textures'
    return q3_dir / 'textures' if game == 'q3' else textures_dir / "t2" if game == "t2" else textures_dir


def all_texture_dirs():
    return {source: game_textures(source) for source in TEXTURE_GAMES}


def model_path(name):
    if name in (".", "..") or any(c in name for c in '/\\:\r\n'):
        abort(400, "Invalid model name")
    directory = static_dir / "t2" / "model_json" if selected_game() == "t2" else model_json_dir
    if selected_game() == 'q3':
        active = current_import(q3_dir)
        catalog_path = active/'catalog.json'
        entries = json.loads(catalog_path.read_text(encoding='utf-8')) if catalog_path.is_file() else []
        if not any(entry['model_name']==name and entry['status']=='ready' for entry in entries):
            abort(404, 'Model is not available in the current Q3 catalog.')
        directory = active / 'model_json'
    if selected_game() in ('diabotical', 'reflex', *pack_dirs):
        directory = {'diabotical': diabotical_dir, 'reflex': reflex_models_dir, **pack_dirs}[selected_game()] / 'model_json'  # Entries with no preview have no file.
    path = directory / (name + ".json")
    if not path.is_file():
        abort(404, "Model has no supported preview geometry; see catalog coverage.")
    return path


def material_overrides():
    try:
        value = json.loads(request.args.get("materials", "{}"))
        if not isinstance(value, dict) or len(value) > 4096:
            raise ValueError("Material overrides must be a slot-to-texture object")
        return value
    except (ValueError, TypeError) as exc:
        abort(422, str(exc))


@app.route("/list_textures")
def list_textures():
    return jsonify(sorted((p.name for p in texture_files(game_textures(texture_game()))), key=model_sort_key))


@app.route('/texture_metadata')
def get_texture_metadata():
    game = texture_game()
    include_hue = request.args.get('details') != 'dimensions'
    try:
        tags = read_tags(local_data_dir / 'texture-tags.json').get(game, {})
    except (OSError, ValueError) as exc:
        return jsonify(error=f'Cannot read texture tags: {exc}'), 422
    result = []
    for path in sorted(texture_files(game_textures(game)), key=lambda p: model_sort_key(p.name)):
        try:
            metadata = texture_metadata(path, game, include_hue=include_hue)
        except FileNotFoundError:
            continue  # An editor may replace/delete a texture during enumeration.
        except (OSError, ValueError) as exc:
            metadata = dict(width=None, height=None, hue=None, error=str(exc))
        result.append(dict(filename=path.name, tags=tags.get(path.name, []), **metadata))
    return jsonify(result)


@app.route('/texture_tags', methods=['POST'])
def set_texture_tags():
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Tags must be edited from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON tags request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or set(payload) != {'filename', 'tags'}:
        return jsonify(error='Expected filename and tags.'), 400
    game = texture_game()
    try:
        filename = payload['filename']
        material_texture_refs(dict(game='t1', material_textures=[filename], material_texture_games=[game]))
        if not filename.lower().endswith(TEXTURE_SUFFIXES):
            raise ValueError('Tags require a PNG, JPG or DDS texture filename')
        if not (game_textures(game) / filename).is_file():
            return jsonify(error='Texture no longer exists.'), 404
        tags = save_tags(local_data_dir / 'texture-tags.json', game, filename, payload['tags'])
        return jsonify(filename=filename, tags=tags)
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422


@app.route("/texture_versions")
def texture_versions():
    # Local polling keeps reloads available when offline, including atomic saves/deletes.
    versions = {}
    for path in texture_files(game_textures(texture_game())):
        try:
            stat = path.stat()
            versions[path.name] = [stat.st_mtime_ns, stat.st_size, str(stat.st_ino)]
        except FileNotFoundError:
            pass  # An editor can atomically replace a file while the directory is read.
    return jsonify(versions)

@app.route("/data_dir")
def data_dir():
    # Shown when a game's catalog is empty: a leftover SKINNER_DATA_DIR otherwise looks like lost imports.
    return jsonify(path=str(local_data_dir), override=bool(os.environ.get('SKINNER_DATA_DIR')))


@app.route("/list_models")
def list_models():
    if selected_game() in ("t2", "q3", "diabotical", "reflex", *pack_dirs):
        catalog = {'q3': current_import(q3_dir) / 'catalog.json', 'diabotical': diabotical_dir / 'catalog.json',
                   'reflex': reflex_models_dir / 'catalog.json', **{g: d / 'catalog.json' for g, d in pack_dirs.items()}}.get(selected_game(), static_dir / "t2" / "catalog.json")
        if not catalog.exists():
            return jsonify([])
        entries = json.loads(catalog.read_text(encoding="utf-8"))
        return jsonify(with_families(sorted(entries, key=lambda x: model_sort_key(x["model_name"]))))
    # List models based on existing .json files in static/model_json/
    models = []
    if model_json_dir.exists():
        buildings, shipped = t1_building_names(model_json_dir), t1_default_families(model_json_dir)
        for f_path in model_json_dir.iterdir():
            if not f_path.is_file() or f_path.suffix.casefold() != '.json':
                continue
            model_name_stem = f_path.stem
            # Guessing texture name for DTS models can still be useful for the dropdown's default
            # For DIS, the JSON itself will list all textures.
            guessed_texture_name = default_texture(model_name_stem)
            # 'type' is not strictly needed if all are JSON, but can be kept if UI uses it.
            models.append({"model_name": model_name_stem, "texture_name": guessed_texture_name,
                           "game": "t1", "category": "Custom map buildings" if model_name_stem in buildings else shipped.get(model_name_stem, "Complete T1 catalog"), "status": "ready"})
    else:
        print(f"Model JSON directory not found: {model_json_dir}")
        
    models.sort(key=lambda x: model_sort_key(x["model_name"]))
    if not models:
        print(f"No pre-processed .json models found in {model_json_dir}. Please run batch export scripts.")
    return jsonify(with_families(models))


def with_families(entries):
    """The user's own families replace the imported category; import_category keeps the original."""
    try:
        families = read_families(local_data_dir / 'model-families.json').get(selected_game(), {})
    except (OSError, ValueError) as exc:
        print(f"Model families not applied: {exc}")
        return entries
    for entry in entries:
        if entry["model_name"] in families:
            entry["import_category"] = entry.get("category")
            entry["category"] = families[entry["model_name"]]
    return entries


@app.route('/model_families', methods=['POST'])
def set_model_families():
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Families must be edited from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 1_000_000:
        return jsonify(error='Expected a JSON families request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or set(payload) != {'models', 'family'}:
        return jsonify(error='Expected models and family.'), 400
    try:
        family = save_families(local_data_dir / 'model-families.json', selected_game(), payload['models'], payload['family'])
        return jsonify(family=family, models=payload['models'])
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422


@app.route('/model_families/rename', methods=['POST'])
def rename_model_family():
    """{family, name}: rename one of the user's families; an empty name deletes it."""
    if foreign_request():
        return jsonify(error='Families must be edited from this Skinner window.'), 403
    payload = request.get_json(silent=True) if request.is_json and (request.content_length or 0) <= 8192 else None
    if not isinstance(payload, dict) or set(payload) != {'family', 'name'}:
        return jsonify(error='Expected family and name.'), 400
    try:
        return jsonify(models=rename_family(local_data_dir / 'model-families.json', selected_game(), payload['family'], payload['name']))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422


@app.route('/notes', methods=['GET', 'POST'])
def notes():
    """The user's notes (tools/notes.py). GET lists them, or ?page=&subject= gives one; POST {page, subject, text} saves."""
    try:
        if request.method == 'GET':
            found = read_notes(local_data_dir / 'notes.json')
            if 'page' in request.args:
                found = [n for n in found if (n['page'], n['subject']) == (request.args['page'], request.args.get('subject', ''))]
            return jsonify(found)
        if foreign_request():
            return jsonify(error='Notes must be written from this Skinner window.'), 403
        payload = request.get_json(silent=True) if request.is_json and (request.content_length or 0) <= 1 << 20 else None
        if not isinstance(payload, dict) or set(payload) != {'page', 'subject', 'text'}:
            return jsonify(error='Expected page, subject and text.'), 400
        return jsonify(note=save_note(local_data_dir / 'notes.json', payload['page'], payload['subject'], payload['text']))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422


@app.after_request
def add_notes_to_map_pages(response):
    # The blocking helper runs before deferred/module viewers; its UI mounts when the header exists.
    # Every map page also gets the notes box; the pages' CSP allows same-origin scripts.
    if request.path.startswith('/maps/') and response.status_code == 200 and response.mimetype == 'text/html':
        response.direct_passthrough = False
        html = response.get_data().replace(b'<head>', b'<head><script src="/static/npc-toggle.js"></script>', 1)
        response.set_data(html.replace(b'</body>', b'<script src="/static/import-timer.js"></script><script src="/static/notes.js"></script></body>', 1))
    return response


@app.route('/q3_inventory')
def q3_inventory():
    return send_from_directory(str(current_import(q3_dir)), 'inventory.json', max_age=0)


@app.route('/import_q3', methods=['POST'])
def import_q3():
    # Local filesystem mutations require same-origin JSON, not a cross-site form.
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter a local game folder or PK3 file.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_q3_catalog(payload['path'], q3_dir))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/import_diabotical', methods=['POST'])
def import_diabotical():
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your local Diabotical folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_diabotical_catalog(payload['path'].strip(), diabotical_dir))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/import_reflex', methods=['POST'])
def import_reflex():
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your local Reflex Arena folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        return jsonify(import_reflex_catalog(payload['path'].strip(), reflex_models_dir, local_data_dir / 'reflex-maps'))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/import_ta', methods=['POST'])
@app.route('/import_tv', methods=['POST'])
@app.route('/import_trpg', methods=['POST'])
@app.route('/import_sw', methods=['POST'])
@app.route('/import_rm', methods=['POST'])
@app.route('/import_ss', methods=['POST'])
@app.route('/import_es1', methods=['POST'])
@app.route('/import_es2', methods=['POST'])
@app.route('/import_rb3d', methods=['POST'])
@app.route('/import_unreal', methods=['POST'])
@app.route('/import_ut', methods=['POST'])
@app.route('/import_dx', methods=['POST'])
@app.route('/import_quake', methods=['POST'])
@app.route('/import_quake2', methods=['POST'])
@app.route('/import_daikatana', methods=['POST'])
@app.route('/import_azrael', methods=['POST'])
@app.route('/import_sin', methods=['POST'])
@app.route('/import_rtcw', methods=['POST'])
@app.route('/import_et', methods=['POST'])
@app.route('/import_ja', methods=['POST'])
@app.route('/import_doom3', methods=['POST'])
@app.route('/import_quake4', methods=['POST'])
@app.route('/import_nos', methods=['POST'])
@app.route('/import_tas', methods=['POST'])
@app.route('/import_tvg', methods=['POST'])
@app.route('/import_eye', methods=['POST'])
@app.route('/import_vtmb', methods=['POST'])
@app.route('/import_jk2', methods=['POST'])
@app.route('/import_anachronox', methods=['POST'])
def import_conversion_pack():
    game = request.path.removeprefix('/import_')
    if request.headers.get('Origin', request.host_url.rstrip('/')) != request.host_url.rstrip('/') or request.headers.get('Sec-Fetch-Site') == 'cross-site':
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error=f'Enter the {game.upper()} folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    try:
        if game in T1_MODS:
            return jsonify(import_t1_mod(payload['path'].strip(), pack_dirs[game], textures_dir, game, T1_MODS[game]))
        if game in ('es1', 'es2'):
            return jsonify(import_earthsiege_catalog(payload['path'].strip(), pack_dirs[game], game))
        if game in ('unreal', 'ut', 'dx'):
            return jsonify(import_unreal_catalog(payload['path'].strip(), pack_dirs[game], game))
        if game == 'azrael':
            return jsonify(import_azrael_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'ja':
            return jsonify(import_ja_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'quake4':
            return jsonify(import_doom3_catalog(payload['path'].strip(), pack_dirs[game], policy=quake4_policy))
        if game == 'doom3':
            return jsonify(import_doom3_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'nos':
            return jsonify(import_nos_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'tas':
            return jsonify(import_tas_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'tvg':
            return jsonify(import_tvg_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'eye':
            return jsonify(import_eye_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'vtmb':
            return jsonify(import_vtmb_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'jk2':
            return jsonify(import_jk2_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'et':
            return jsonify(import_et_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'rtcw':
            return jsonify(import_rtcw_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'sin':
            return jsonify(import_sin_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'anachronox':
            return jsonify(import_anachronox_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'daikatana':
            return jsonify(import_daikatana_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'quake2':
            return jsonify(import_quake2_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'quake':
            return jsonify(import_quake_catalog(payload['path'].strip(), pack_dirs[game]))
        if game == 'rb3d':
            return jsonify(import_redbaron_catalog(payload['path'].strip(), pack_dirs[game]))
        importer = {'ta': import_ta_catalog, 'tv': import_tv_catalog, 'ss': import_starsiege_catalog}[game]
        return jsonify(importer(payload['path'].strip(), pack_dirs[game], textures_dir))
    except (OSError, ValueError, KeyError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/model_thumbnail/<game>/<filename>')
def model_thumbnail(game, filename):
    # The game editor's own picture of a model, copied by the import.
    folders = {'diabotical': diabotical_dir, 'reflex': reflex_models_dir}
    if game not in folders:
        abort(404)
    return send_from_directory(folders[game] / 'thumbnails', filename, max_age=0)


MAP_OBJ_PACKS = {'quake': ('quake-maps', ('quake', 'hipnotic', 'rogue', 'qextras', 'dopa', 'mg1', 'mg3', 'qctf')),
                 'quake2': ('quake2-maps', ('quake2', 'xatrix', 'rogue', 'ctf')),
                 'sin': ('sin-maps', ('sin', '2015', 'ctf')), 'unreal': ('unreal-maps', ('unreal', 'ut')),
                 'dx': ('dx-maps', ('dx',)), 'azrael': ('azrael-maps', ('azrael',)), 'anachronox': ('anachronox-maps', ('anachronox',)),
                 'daikatana': ('daikatana-maps', ('daikatana',)), 'eye': ('eye-maps', ('eye',)), 'vtmb': ('vtmb-maps', ('vtmb',)),
                 'nos': ('nos-maps', ('nos',)), 'tas': ('tas-maps', ('tas',)), 'tvg': ('tvg-maps', ('tvg',))}
INSTANCED_MAP_PAGES = ('nos', 'tas', 'tvg')  # Placed meshes in model stores (tvg_map_data), terrain in terrain.bin.


@app.route('/export_map_obj/<page>/<game>/<map_id>')
def export_map_obj(page, game, map_id):
    """A Maps page's shown map as OBJ/MTL with textures in a ZIP (tools/map_obj_exporter.py)."""
    from tools.map_obj_exporter import map_to_obj_zip
    if page not in MAP_OBJ_PACKS or game not in MAP_OBJ_PACKS[page][1] or not re.fullmatch(r'[A-Za-z0-9_.-]+', map_id) or '..' in map_id:
        abort(404)
    root = local_data_dir / MAP_OBJ_PACKS[page][0]
    pack = root / game if page in ('sin', 'unreal') or game != page else root  # The viewer's dataRoot per page.
    folder = pack / 'maps' / map_id
    if not (folder / 'scene.json').is_file():
        abort(404, f"Map '{map_id}' is not imported")
    output = io.BytesIO()
    try:
        stores, texture_dirs = None, [pack / 'textures', root / 'textures', game_textures(page)]
        if page in INSTANCED_MAP_PAGES:
            manifest = root / 'model-library.json'
            library = json.loads(manifest.read_text(encoding='utf-8')) if manifest.is_file() else {}
            models = pathlib.Path(library.get('root', pack_dirs[page]))
            stores = {'models': models / 'model_json', 'map-models': pathlib.Path(library.get('map_root', pack_dirs[page])) / 'model_json'}
            texture_dirs.append(models / 'textures')
        map_to_obj_zip(folder, texture_dirs, page, output, stores)
    except (OSError, ValueError, KeyError, TypeError) as exc:  # OSError: a placed mesh buffer is missing.
        abort(422, str(exc))
    output.seek(0)
    return send_file(output, as_attachment=True, download_name=f'{page}_{map_id}_obj.zip', mimetype='application/zip')


@app.route('/export_glb/<model_name>')
def export_glb(model_name):
    from tools.glb_exporter import model_to_glb
    game = selected_game()
    path = model_path(model_name)
    overrides = material_overrides()
    try:
        preview = load_model_data(path, request.args.get('texture'), overrides)
        # Azrael bakes its clips at import, beside the models.
        cache = (pack_dirs[game] / 'animations' if game == 'azrael' else app_local_data_dir / 'animations' / game) / (model_name+'.json.gz')
        if (cache.is_file() and game not in ('t2', 'dx', 'vtmb', 'eye', 'tvg', 'tas', 'nos')
                and not (game == 't1' and preview.get('interior_uv_version') == 2)):
            with gzip.open(cache, 'rt', encoding='utf-8') as stream:
                data = json.load(stream)
            data = dict(preview, **data)
            data['material_textures'] = preview['material_textures']
        elif game == 'q3':
            from tools.import_q3 import load_animated_model
            data = load_animated_model(model_name, path.parent.parent, preview)
        elif game == 't1':
            from tools.animate_t1 import load_animated_model
            data = load_animated_model(model_name, None, preview)
        elif game in ('ta', 'tv', 'ss', *T1_MODS):
            from tools.animate_t1 import load_animated_model
            source = ta_dts_source(pack_dirs[game], model_name)
            try:
                data = load_animated_model(source.stem, source, preview)  # The stem marks player armors.
            except ValueError as exc:  # The armors' sequences are too big to bake.
                data = dict(preview, animation_clips=[], animation_status=f'static: {exc}')
        elif game in ('diabotical', 'reflex', 't2rpg', 'es1', 'es2', 'rb3d', 'unreal', 'ut', 'dx', 'quake', 'quake2', 'daikatana', 'anachronox', 'sin', 'rtcw', 'et', 'jk2', 'ja', 'azrael', 'vtmb', 'eye', 'tvg', 'tas', 'nos', 'ge', 'doom3', 'quake4'):
            # Props and pickups do not animate; IronSphere's sequences stay in its scripts' DSQs, not imported.
            data = dict(preview, animation_clips=[], animation_status='static')
        else:
            from tools.animate_t2 import load_animated_model
            data = load_animated_model(model_name, None, preview)
        # Animation caches retain geometry, but texture choices belong to this request.
        data['material_textures'] = preview['material_textures']
        data['material_texture_games'] = preview['material_texture_games']
        data['material_texture_transforms'] = preview['material_texture_transforms']
        output = io.BytesIO(model_to_glb(data, game_textures(game),
                                       texture_dirs=all_texture_dirs()))
        response = send_file(output, as_attachment=True, download_name=f'{game}_{model_name}.glb', mimetype='model/gltf-binary')
        response.headers['X-Skinner-Animation-Clips'] = str(len(data.get('animation_clips', [])))
        response.headers['X-Skinner-Animation-Status'] = data.get('animation_status', 'available')
        return response
    except (OSError, ValueError, KeyError, TypeError) as exc:
        return jsonify(error=str(exc)), 422

# Models page playback: a T1-family model's baked clips, the caches the GLB export reads (tools/animate_t1.py).
# ?list=1 gives each clip's name, loop and duration; without it the cache goes out as stored, gzipped JSON.
_clip_lists = {}


@app.route("/model_anim/<model_name>")
def model_anim(model_name):
    if ".." in model_name or "/" in model_name or "\\" in model_name: abort(400)
    game = selected_game()
    cache = app_local_data_dir / 'animations' / game / (model_name + '.json.gz')
    if game not in ('t1', 'ta', 'tv', 'ss', *T1_MODS) or not cache.is_file():  # a static model: nothing to list
        return jsonify(clips=[]) if request.args.get('list') else (jsonify(error='No animation for this model.'), 404)
    if request.args.get('list'):
        key = (str(cache), cache.stat().st_mtime_ns)
        if key not in _clip_lists:
            with gzip.open(cache, 'rt', encoding='utf-8') as stream:
                clips = json.load(stream).get('animation_clips', [])
            _clip_lists[key] = [dict(name=c['name'], loop=bool(c.get('loop')), duration=c.get('duration', 0)) for c in clips]
        return jsonify(clips=_clip_lists[key])
    response = send_file(cache, mimetype='application/json')
    response.headers['Content-Encoding'] = 'gzip'
    return response


# Weapon sounds, imported from the user's own Tribes folder (tools/import_t1_sounds.py); none ship with Skinner.
@app.route('/import_t1_sounds', methods=['POST'])
def import_t1_sounds_route():
    if foreign_request():
        return jsonify(error='Import must be started from this Skinner window.'), 403
    if not request.is_json or request.content_length is None or request.content_length > 8192:
        return jsonify(error='Expected a small JSON import request.'), 400
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get('path'), str) or not payload['path'].strip():
        return jsonify(error='Enter your local Tribes folder.'), 400
    if not import_lock.acquire(blocking=False):
        return jsonify(error='Another import is running. Wait for it to finish.'), 409
    from tools.import_t1_sounds import import_t1_sounds
    try:
        return jsonify(import_t1_sounds(payload['path'].strip(), local_data_dir / 't1-sounds'))
    except (OSError, ValueError) as exc:
        return jsonify(error=str(exc)), 422
    finally:
        import_lock.release()


@app.route('/t1-sound-data/<path:filename>')
def t1_sound_data(filename):
    return send_from_directory(local_data_dir / 't1-sounds', filename)


@app.route("/model_json/<model_name>")
def get_model_json(model_name):
    if ".." in model_name or "/" in model_name or "\\" in model_name: abort(400)
    
    json_path = model_path(model_name)
    
    if not json_path.exists():
        # With pre-processing, if JSON doesn't exist, it's a 404.
        print(f"ERROR: Pre-processed JSON for '{model_name}' not found at {json_path}.")
        abort(404, f"Model data for '{model_name}' not found. Please ensure it has been pre-processed by running the appropriate batch export script (e.g., batch_export_dts.py or batch_export_interiors.py).")
    try:
        return jsonify(load_model_data(json_path, request.args.get("texture"), material_overrides()))
    except (ValueError, KeyError, TypeError) as exc:
        abort(422, str(exc))

@app.route("/texture/<texture_filename>")
def get_texture(texture_filename):
    if ".." in texture_filename or any(c in texture_filename for c in '/\\:\r\n\0'): abort(400)
    directory = game_textures(texture_game())
    try:
        for key in ('flip_x', 'flip_y'):
            if request.args.get(key, '0') not in ('0', '1'):
                raise ValueError('Texture flips must be 0 or 1')
        rotation = request.args.get('rotation', '0')
        if rotation not in ('0', '90', '180', '270'):
            raise ValueError('Rotation must be 0, 90, 180 or 270 degrees')
        transform = normalize_transform(dict(rotation=int(rotation), flip_x=request.args.get('flip_x') == '1',
                                             flip_y=request.args.get('flip_y') == '1'))
    except ValueError as exc:
        return jsonify(error=str(exc)), 422
    download = request.args.get('download') == '1'
    if any(transform.values()) or download or request.args.get('opaque') == '1' or request.args.get('preview') == '1':
        # Derived copies exist only in memory until the user downloads/exports one.
        path = directory / texture_filename
        if not path.is_file():
            abort(404)
        from PIL import Image
        try:
            output = io.BytesIO()
            with open_texture(path) as source:
                image = transform_image(source, transform)
                # T2 opaque alpha contains reflectivity: discard only for inspection.
                if request.args.get('opaque') == '1' and not download:
                    image = image.convert('RGB')
                image.save(output, format='PNG')
            output.seek(0)
            return send_file(output, mimetype='image/png', max_age=0, as_attachment=download,
                             download_name=transformed_name(texture_filename, transform))
        except (OSError, ValueError):
            abort(422, "Cannot decode texture")
    return send_from_directory(str(directory), texture_filename, max_age=0,
                               mimetype='image/vnd-ms.dds' if texture_filename.lower().endswith('.dds') else None)

@app.route("/export_obj/<model_name>")
def export_obj(model_name):
    """
    Export a model as OBJ/MTL with textures bundled in a ZIP archive.
    """
    import re

    # Validate model name (security: prevent path traversal)
    if ".." in model_name or "/" in model_name or "\\" in model_name:
        abort(400, "Invalid model name")
    
    # Additional validation: only alphanumeric, underscore, hyphen
    if not re.fullmatch(r'[a-zA-Z0-9_.-]+', model_name):
        abort(400, "Invalid model name characters")
    
    # Check if JSON file exists
    json_path = model_path(model_name)
    if not json_path.exists():
        abort(404, f"Model '{model_name}' not found. Ensure it has been pre-processed.")

    overrides = material_overrides()
    try:
        # Stream an in-memory archive; repeated exports leave no temporary ZIPs.
        output = io.BytesIO()
        json_to_obj_zip(json_path, game_textures(selected_game()), output, model_name,
                        fallback_texture=request.args.get("texture"), material_overrides=overrides,
                        texture_dirs=all_texture_dirs())
        output.seek(0)
        return send_file(output, as_attachment=True,
                         download_name=f"{model_name}_export.zip",
                         mimetype="application/zip")

    except (ValueError, KeyError, TypeError) as exc:
        abort(422, str(exc))
    except Exception as e:
        print(f"Error exporting model '{model_name}': {e}")
        import traceback
        traceback.print_exc()
        abort(500, f"Export failed: {str(e)}")

# --- File Watcher ---
class TextureWatcher(FileSystemEventHandler):
    def on_created(self, event):
        self.on_modified(event)

    def on_moved(self, event):
        if not event.is_directory:
            self.notify_texture(event.dest_path)

    def on_modified(self, event):
        if event.is_directory: return
        self.notify_texture(event.src_path)

    def notify_texture(self, path):
        src_path = pathlib.Path(path)
        if src_path.parent == textures_dir and src_path.suffix.lower() == '.png':
            print(f"Texture modified: {src_path.name}")
            socketio.emit("texture_updated", {"filename": src_path.name})
        elif src_path.parent == textures_dir / "t2" and src_path.suffix.lower() == '.png':
            socketio.emit("texture_updated", {"filename": src_path.name, "game": "t2"})

texture_observer = None # Global observer instance
def start_watcher():
    global texture_observer
    if not textures_dir.exists():
        print(f"Texture directory {textures_dir} not found. Watcher not started.")
        return
    if texture_observer is None: # Start only if not already running
        texture_observer = Observer()
        texture_observer.schedule(TextureWatcher(), str(textures_dir), recursive=True)
        texture_observer.start()
        print(f"Watching for texture changes in {textures_dir}")

def stop_watcher():
    global texture_observer
    if texture_observer and texture_observer.is_alive():
        texture_observer.stop()
        texture_observer.join() # Wait for the thread to finish
        texture_observer = None
        print("Texture watcher stopped.")

# --- Flask Server Thread Function ---
def run_flask_app():
    print(f"Flask server thread started. PID: {os.getpid()}, Thread: {threading.get_ident()}")
    try:
        # The app is opened as http://localhost, which resolves to IPv6 first: with no listener there every
        # connection waits about 200 ms before falling back to IPv4, and each request is its own connection.
        from werkzeug.serving import make_server
        threading.Thread(target=make_server('::1', server_port, app, threaded=True).serve_forever, daemon=True).start()
    except OSError:
        pass  # No IPv6 loopback, or its port is taken: localhost still works over IPv4.
    try:
        socketio.run(app, host="127.0.0.1", port=server_port,
                     use_reloader=False, debug=False, 
                     allow_unsafe_werkzeug=True) # allow_unsafe_werkzeug for programmatic shutdown
        print("Flask server has shut down.")
    except OSError as e:
        if e.errno == 98: # Address already in use
             print(f"ERROR starting Flask server: Port 5000 is already in use.")
        else:
            print(f"ERROR starting Flask server in thread: {e}")
    except Exception as e:
        print(f"UNEXPECTED ERROR in Flask server thread: {e}")
    finally:
        stop_event.set() # Signal that the server thread is done

# --- System Tray Functions ---
tray_icon_instance = None

def open_textures_folder(icon=None, item=None):
    global textures_dir
    folder_path = str(textures_dir.resolve())
    print(f"Opening textures folder: {folder_path}")
    try:
        if sys.platform == "win32":
            os.startfile(folder_path)
        elif sys.platform == "darwin":
            subprocess.Popen(["open", folder_path])
        else: # Linux and other UNIX-like
            subprocess.Popen(["xdg-open", folder_path])
    except Exception as e:
        print(f"Error opening textures folder '{folder_path}': {e}")

def open_browser(icon=None, item=None):
    webbrowser.open_new_tab(f"http://localhost:{server_port}/")

def quit_application(icon=None, item=None):
    global tray_icon_instance
    print("Quit application called.")
    
    if HAS_PYSTRAY and tray_icon_instance:
        print("Stopping tray icon...")
        tray_icon_instance.stop() # This should allow the tray_icon_instance.run() to unblock

    stop_watcher()
    stop_event.set()
    # Werkzeug 3 has no request-side shutdown; the server thread is a daemon, so exiting the process ends it.
    print("Exiting application with os._exit(0)...")
    os._exit(0)


def setup_tray_icon():
    global tray_icon_instance
    if not HAS_PYSTRAY:
        print("System tray icon disabled (pystray/Pillow not found).")
        return

    try:
        icon_path = root / "static" / "tray_icon.png" 
        image = None
        if icon_path.exists():
            image = Image.open(str(icon_path))
        else:
            print(f"WARNING: Tray icon image not found at {icon_path}. Using default system icon if available or no icon.")
        
        tray_menu = menu(
            item('Open Skinner', open_browser, default=True),
            item('Open Textures Folder', open_textures_folder),
            menu.SEPARATOR,
            item('Quit Skinner', quit_application)
        )
        tray_icon_instance = icon("DTS Skinner", image, "DTS Model Skinner", tray_menu)
        
    except Exception as e:
        print(f"Error setting up tray icon: {e}")
        import traceback
        traceback.print_exc()
        tray_icon_instance = None # Ensure it's None if setup fails

# --- Main Application Logic  ---
if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="DTS model skin previewer")
    parser.add_argument('--no-browser', action='store_true')
    parser.add_argument('--no-tray', action='store_true')
    parser.add_argument('--port', type=int, default=5000)
    args = parser.parse_args()
    server_port = args.port
    if args.no_tray:
        HAS_PYSTRAY = False
    # A second launch opens the copy already running instead of starting another on the same port (Windows lets
    # both listen, and requests then reach either). ponytail: two launches within the first's startup both start.
    import urllib.request
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{server_port}/", timeout=3) as response:
            running = b"DTS Model Skinner" in response.read()
    except OSError:
        running = False
    if running:
        print(f"Already running on port {server_port}.")
        if not args.no_browser:
            open_browser()
        sys.exit(0)
    if not local_data_dir.exists() and app_local_data_dir.is_dir() and not os.environ.get('SKINNER_DATA_DIR'):
        local_data_dir.mkdir(parents=True) # an older build's imports carried over once; later builds find them here
        for item in app_local_data_dir.iterdir():
            if item.name != 'animations':
                shutil.move(item, local_data_dir / item.name)
    print(f"Imported data: {local_data_dir}")
    threading.Thread(target=t1_sky_list, daemon=True).start()  # The Sky list's first scan, before a Maps page asks.
    textures_dir.mkdir(parents=True, exist_ok=True)
    model_json_dir.mkdir(parents=True, exist_ok=True) # Crucial for pre-processing

    flask_server_thread = threading.Thread(target=run_flask_app, daemon=True)
    flask_server_thread.start()
    print(f"Flask server thread initiated (ID: {flask_server_thread.ident}).")

    start_watcher()

    if HAS_PYSTRAY:
        setup_tray_icon()
        if tray_icon_instance:
            print("Starting tray icon. Main thread will block here.")
            if not args.no_browser:
                threading.Timer(1.5, open_browser).start()
            try:
                tray_icon_instance.run() # This is the blocking call for pystray
            except KeyboardInterrupt: # Allow Ctrl+C to quit if run from console
                print("Keyboard interrupt received, quitting application.")
                quit_application()
            except SystemExit: # pystray might raise this on icon.stop()
                print("SystemExit caught from pystray, application should be quitting.")
            except Exception as e: # Catch other errors during tray run
                print(f"Error running tray icon: {e}")
                quit_application()
            finally:
                print("Tray icon run() method has exited.")
                # If quit_application wasn't called or didn't fully exit, ensure it does.
                if not stop_event.is_set(): # Check if already signaled
                    quit_application() 
        else: 
            print("Failed to setup tray icon. Running without tray.")
            print("Open http://localhost:5000/ in your browser.")
            print("Press Ctrl+C in this console to quit.")
            try:
                while not stop_event.is_set(): stop_event.wait(timeout=1.0)
            except KeyboardInterrupt: print("Ctrl+C received, quitting.")
            finally: quit_application()
    else:
        print("No system tray. Flask server running in a daemon thread.")
        print("Open http://localhost:5000/ in your browser.")
        print("Press Ctrl+C in this console to quit.")
        try:
            while not stop_event.is_set(): stop_event.wait(timeout=1.0)
        except KeyboardInterrupt: print("Ctrl+C received, quitting.")
        finally: quit_application()
