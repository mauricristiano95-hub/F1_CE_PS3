"""Season packs: an editable copy of the game's cars, drivers and database in MODS/<pack>/, compiled into the files
the runtime overrides (runtime/mods.cpp). The original game files are only read.

  python -I tools/season_pack.py template <USRDIR> <MODS/pack> [--models]
  python -I tools/season_pack.py helmets <USRDIR> <PLAYER_HELMETS/pack>
  python -I tools/season_pack.py build <USRDIR> <MODS/pack | PLAYER_HELMETS/pack> [--only CARS/Renault,...]
  python -I tools/season_pack.py tyremaker <MODS/pack> <name> [--like Bridgestone|Michelin]
  python -I tools/season_pack.py wheelmodels <USRDIR> <MODS/pack>    adds WHEELS/model to a pack made without --models
  python -I tools/season_pack.py teamwheels <USRDIR> <MODS/pack> <Team|all>  exports per-team wheel models to CARS/<team>/wheels/
  python -I tools/season_pack.py cargeometry <USRDIR> <MODS/pack>  writes starter DATABASE/car_geometry.json (wheelbase/track)
  python -I tools/season_pack.py carlods <USRDIR> <MODS/pack>        adds the car model files a pack lacks (lod1/lod2)
  python -I tools/season_pack.py genlods <USRDIR> <MODS/pack> <team> makes a car's _lod1 / _lod2 / _damage model files from
                                                                     its edited close-up one (tools/car_lods.py)
  python -I tools/season_pack.py wheeltextures <USRDIR> <MODS/pack>  adds the classic cars' tyre sidewalls to an older pack
  python -I tools/season_pack.py figures <USRDIR> <MODS/pack> [--models]   adds DRIVERS/<id>/figure (and model) to
                                                                            an older pack
  python -I tools/season_pack.py steering <USRDIR> <MODS/pack> [--models]   adds STEERING/ to an older pack (or
                                                                            its models)
  python -I tools/season_pack.py garage <USRDIR> <MODS/pack>         adds the pit garage pictures to an older pack
  python -I tools/season_pack.py helmetmodels <USRDIR> <MODS/pack>   adds HELMETS/ (the helmet shape models) to a pack
                                                                     made without --models
  python -I tools/season_pack.py share <USRDIR> <MODS/pack> <out.zip>  builds, then zips only what the game needs to run
                                                                     the pack (to give to other players)
  python -I tools/season_pack.py music <USRDIR> <MODS/pack> <file> <audio file>   a piece of the game's music (<file>
                                                                     as in tools/audio.py MUSIC, e.g. frontend22_0.mp3)
                                                                     replaced by any MP3 / WAV / FLAC / OGG file
  python -I tools/season_pack.py commentary <USRDIR> <MODS/pack> <set> <clip id,...> <audio file | mute | revert>
                                                                     commentary clips of a set (gbr06, ts_gbr06, ...:
                                                                     tools/audio.py) replaced, silenced or back to the
                                                                     game's; <clip id> 'folder' and a folder: every
                                                                     <clip id>.mp3 / .wav / .flac / .ogg in it

template writes (folders named by the database ids: CARS/Honda, DRIVERS/jbutton, ...)
  pack.ini                          name and description shown by the launcher / Content Manager
  DATABASE/entities.json            drivers, teams, cars, tracks: names, texts, car numbers, ratings, driver
                                    nationality (a countries id) (tools/entities.py)
                                    The first 11 team rows and 22 driver rows are in the order of the game (menus,
                                    pit lane, entry list); each of the 22 drivers needs exactly one seat
  DATABASE/dynamics.json            per-team car performance: aero, engine, gearbox, failure rates (tools/dynamics.py)
  DATABASE/points.txt               the points of 1st, 2nd, ... (read by the game itself, runtime/mods.cpp)
  DATABASE/driver_positions.json    per team where the driver sits in the car: forward, up, side (cm) and recline
                                    (degrees) of the car's AttachPoints.sg driverposition node (body, arms, helmet
                                    and steering wheel move together; the cockpit camera stays): fit the driver to
                                    a new car model; build writes the changed ones (CARS/<team>/offline.wad/...)
                                    entities.json also holds the Quick Race grid: teams grid_group (1 = front row
                                    group; the game's 1 1 1 3 2 2 3 2 4 4 4) and drivers grid_pace (0-100, 50
                                    neutral); build writes them to DATABASE/grid.txt (runtime/grid.cpp)
  CARS/<team>/livery/*.png          base paint (uv0) and sponsor decals (uv1) of the race model, their low-detail
                                    (LOD) versions for distant cars, panels, driver branding swaps (one per car);
                                    names differ per team: template.json "teams" says which file is which
                                    (specular / specular_lod: the paint's specular map; the decals have none,
                                    they shine as the paint under them)
  CARS/<team>/livery/*_reflection.png  a greyscale copy of each reflection map's alpha channel, the mask the game
                                    reads (material slot Reflectivity; white = most reflective): edit this one,
                                    build puts it back into the alpha of the map (any size: the map's colour is
                                    scaled to it). SpecularIntensity maps are greyscale already (no copy)
                                    The liveries without a reflection map (most 2006 cars: one reflectivity for
                                    the whole car) get a white <paint>_reflection.png (uv0, like the paint): once it
                                    is edited, build gives the livery material a mask texture (the shaders of the
                                    car's own LOD livery, sg.add_reflection_map) in the race and garage models
  CARS/<team>/driver/*.png          the drivers' overalls and arms seen in the car
  CARS/<team>/ui/*.png              team logo, driver select picture
  CARS/<team>/ui/MapIcon.png        the team's dot on the track maps (16 x 16, the season's 11 teams): build pastes
                                    it into UI/hud/textures/MapTeamIcon06.png's place for the team (map_icon_u / _v
                                    in entities.json); older packs get them on their next build
  CARS/<team>/model/<team>.obj      with --models: the car (lod0) for Blender, with its textures as DDS; edit it
                                    (any vertex / triangle count, new UVs) and build imports the changed parts into
                                    the race model and the garage model (sg.py objimport; object names must stay;
                                    skinned parts are not); the decal UVs (uv1) are not in the OBJ
                                    Or a simplified model made from scratch (no object named like an exported
                                    part): the whole lod0 is replaced; objects named after the parts the game
                                    moves (SUSPENSION_FL/FR, WHEELANDSCOOP_FL/FR, REAR_WING, NOSE, FRONT_WING, or
                                    any node name such as brakediscfl) go under that node, the others are fixed to
                                    the car; each .mtl material becomes a game material (a game material name such
                                    as windscreen or carbonfiber uses the game's), its map_Kd a PNG of that name
                                    next to the .mtl or in livery/, else the path in the .mtl (PNG or BMP); its
                                    specular map map_Ks or <picture>_s.png (build makes a flat one to paint next
                                    to a pack PNG that has none; it also masks the reflections, unless there is a
                                    <picture>_reflection.png: white = reflective), on the car's reflective paint.
                                    A car material of the game (driverswap, ...) given an upright PNG in the .mtl
                                    keeps the UVs made on it. The top wishbones (skinned, in no file) go
                                    with the rest of their side's suspension arms
  CARS/<team>/model/<team>.glb      with --models: the same car as glTF with both UV sets (UVMap = paint,
                                    UVMap.001 = decals) and the scene tree, using the livery PNGs above (edit them,
                                    Image > Reload in Blender); run tools/blender_decals.py in Blender after the
                                    import to layer the decals on the paint. Export from Blender as glTF Binary
                                    over this file: build imports the changed parts, decal UVs included (when both
                                    the .glb and the .obj were edited, the .glb is used)
  CARS/<team>/model/<team>_damage.*  made by genlods: the pieces the edited car breaks into (the debris of the wings
                                    and the nose, the broken nose; car_damage.py), named after the game's own; what
                                    the file lacks of them is empty in the game. Without it a car that crashes
                                    shows the 2006 one's pieces
  CARS/<team>/model/<team>_lod1.*, _lod2.*  with --models: the low-detail cars (seen from further away), imported
                                    like the close one (lod2 is the furthest); genlods makes them from the edited
                                    close-up model (each part with 30 % of the triangles, then 30 % of those; parts
                                    and new materials named <name>_LOD, pictures livery/<picture>_LOD.png a quarter
                                    as wide and high); the files it replaces go to model/old_lods/
  DRIVERS/<id>/figure/*.png         the driver's garage (driver select) and podium figures: face (<name>_c, normal
                                    _n, specular _s), hair, cap, eyes, teeth, overalls (one PNG for a texture both
                                    figures use)
  DRIVERS/<id>/model/*.glb          with --models: those figures (Garage, Podium_Head / _Eyes / _Body) as glTF using
                                    the figure PNGs, a reference for painting: skinned with many bones, not imported
  DRIVERS/<id>/Helmet/*.png        helmet Colour and Specular (the paint; the shape is chosen in entities.json:
                                    helmet_model 0-2 = HELMETS/Helmet<n>, helmet_vent 0-5 = HELMETS/Vent<n>, -1 none)
  HELMETS/<shape>/<shape>.obj       with --models: the helmet shapes for Blender (in-car shells, vents and their
                                    low-detail versions, Garage_Helmet, Classic_<car>); build imports edited ones
                                    (the rigid one-bone kind: in-car and garage helmets; not the classic heads);
                                    <shape>.glb next to it, as the car's
  DRIVERS/<id>/ui/*.png             pre-race photo, driver select picture
  WHEELS/Alloys/*.png               wheel rims (colour _CA, normal _N, _Blurred_CA for spinning wheels); a car names its
                                    rims in the database, several cars share some (Alloy_Default: Honda, MF1, Super
                                    Aguri): template.json "teams" lists each team's; a car's own ones are new files
                                    Alloy_<name>_CA / _Blurred_CA / _N.png next to them (own_rims), added to the game
                                    by build
  WHEELS/SideWalls/*.png, Tred/     tyre sidewalls (per tyre maker: _BS Bridgestone, _M Michelin; <classic>_SideWall:
                                    a classic car's own set, the rim face included) and treads
                                    the tyre maker of a car = its sidewall set, entities.json cars
                                    tyre_sidewall_texture
                                    (Models/TextureSwaps/Wheels/SideWalls/<set>); tyremaker starts a custom maker:
                                    <name>_SideWall_Blur0-3.png (a copy of a maker's set to paint; Blur1-3 are the
                                    spinning versions, a missing one uses Blur0), added to the game by build
  WHEELS/model/Wheels.obj, .glb     with --models: the tyres and rims every car uses (lod0-2, punctured rims not
                                    exported), using the WHEELS/ PNGs; build imports edited ones like the cars'
  WHEELS/model/Wheels_Garage.*      the garage / menu car's wheels (stream.wad wheels_fe.sg), edited separately
  CARS/<team>/wheels/Wheels.{glb,obj}, Wheels_Garage.{glb,obj}  optional per-team wheels (teamwheels): when edited,
                                    built to models/wheels/<team>/wheels.sg (+ companions) and
                                    Models/Wheels/<Team>/Wheels_FE.sg, with entities.bin updated automatically
  STEERING/<team>/*.png             the steering wheel's textures (Generic: the far / low detail drivers' wheel)
  STEERING/<team>/model/*.obj, .glb with --models: the steering wheel (and McLaren / WilliamsFW18 the dash) model;
                                    its display mesh shows the live display through its UVs on the 256x256 layout
                                    of the exported swdisplay.png (shift lights in the top 32 rows)
  STEERING/LCDDisplaySource.png     the live display's digits and symbols (white on transparent)
  CREW/<team>/*.png                 pit crew overalls and textures
  CREW/<team>/Garage_*.png          the team's parts of the pit garage sheets (garage logo boards, pit canopy),
  CREW/Shared/Garage_*.png          the parts of no team; template.json "garage": the sheet and the part's box
  COUNTRIES/<country>/*.png         flag, driver select picture (used for custom drivers)
  UI/<path>.png                     the other menu, HUD and TV overlay images whose paths are known
  AUDIO/MUSIC/USRDIR/audio/*.mp3    not written by template: the music the pack replaces (menu music, podium anthems
                                    in music/atm_<country>.mp3; tools/audio.py lists them), added by the Content
                                    Manager's Audio tab or the music command; the game plays them as they are, build
                                    converts the ones not in its format (48 kHz MP3; or a .wav / .flac / .ogg of
                                    the original's name dropped there)
  AUDIO/COMMENTARY/<set>/<id>.mp3   not written by template: commentary clips the pack replaces (0 bytes: silenced),
                                    set = the game's file (gbr06, ts_gbr06, ...); runtime/mods.cpp serves them
  DATABASE/engines.json             not written by template: {team: {"onboard": set, "outside": set}} (the engine
                                    recordings, folders of audio/grainengine); build writes DATABASE/engines.txt
                                    (read by runtime/lineup.cpp)
  template.json                    what each editable file replaces, where the game uses it ("used_in": the race
                                    car in game, the garage / menu car, menus), its original checksum; "teams": the
                                    role of each team's livery and wheel files
Where the textures are used: the race model (offline.wad CarParts.sg) is the car in races and time trials; the
garage model (stream.wad <Team>06_fe.sg) is the car in the menus (driver select garage). The garage model embeds its
own copy of the sponsor decals (build updates both from the one PNG) but takes the base paint from the race model
(tested 2026-11-14: a race-model-only paint change showed in the garage); LOD textures are race only.
Progress lines for the Content Manager: "PROGRESS <done>/<total> <what>".
helmets writes a player helmet pack instead (PLAYER_HELMETS/<pack>/ next to MODS, chosen apart from the season
pack and applied over it, so a player's own helmet goes with every season pack):
  PlayerNN/*.png                    the 45 helmet designs a player profile can choose (Colour, Specular;
                                    Drivers/Players/PlayerNN/Helmet/ in offline.wad)
  pack.ini, template.json           as above
The PNGs are upright (the game stores its textures upside down; build turns them back).
build compares every editable file with its template checksum and compiles the changed ones (PNG, or a DDS of the
same name used as it is, i.e. upside down; any size, encoded in the original's format) into marker folders:
  CARS/<team>/offline.wad/Models/<Model>/CarParts.sg      race model (textures embedded)
  CARS/<team>/stream.wad/Models/<Model>/<Model>_fe.sg     garage / menu model, when it embeds the texture too or
                                                          the OBJ changed parts it shares with the race model
  <folder>/<archive>.wad/<path>                           stand-alone textures, in every archive that has a copy
                                                          (and the custom tyre makers' new sidewall textures, the
                                                          cars' own rims)
  WHEELS/model/<archive>.wad/models/wheels/...            edited wheel models
  CARS/<team>/offline.wad/models/wheels/<team>/...        edited per-team race wheel model (+ companions)
  CARS/<team>/stream.wad/Models/Wheels/<Team>/Wheels_FE.sg  edited per-team garage wheel model
  STEERING/<team>/offline.wad/Animations/Driver/...       steering wheels / dashes (edited textures or model)
  CARS/<team>/offline.wad/Models/<Model>/AttachPoints.sg  the driver's place in the car (driver_positions.json)
                                                          (PlayerNN/offline.wad/... in a helmet pack)
  DATABASE/offline.wad/entities.bin                       (the game reads offline.wad's copy, not update.wad's)
  DATABASE/offline.wad/dynamics.bin                       (likewise)
  DATABASE/stream.wad/Animations/Frontend/DriverSelect/   a changed abbreviation's garage figure (the original
                                                          driver's model and animations under the new name)
  PATCHES/patches.txt, PATCHES/*.gtf                      the garage sheets with the edited parts and where each
                                                          copy is in the track scenes (GARAGE_PARTS below)
Files built earlier that no longer differ are removed, so reverting an edit restores the original.
Menu pictures (stand-alone textures without mipmaps: team logos, driver portraits, flags) are built uncompressed
(A8R8G8B8), up to 1024x1024 pixels: DXT breaks up small logos (MENU_UNCOMPRESSED).
Pictures and models are built side by side on every core; what they gave is kept in <pack>/.build_cache under the
checksum of everything it was made from (build_cache.py), so the next build only makes what changed. The folder can be
deleted at any time and is not part of an exported .zip.
Model files at their template places that template.json does not list (a pack made without --models, the models
copied in from another pack) are always imported: an unedited export changes nothing.
Parts deleted from an edited model file stay as they were in the game, unless pack.ini has [build]
remove_deleted_parts=1 (the Content Manager's "Deleted parts" switch): then each part the file was exported with and
no longer has gets an empty placeholder (sg.import_meshes remove_missing: drawn as nothing), so bolts and details can
simply be deleted in Blender.
Pictures bigger than 2048x2048 are halved until they fit (a .dds loses its top mip levels; one without mips is an
error). Car pictures (CARS/ and the textures of new model materials) can be capped at 1024 instead: pack.ini [build]
max_texture_size=1024 (the Content Manager's "Car textures" switch). All the cars of a race share the game's 256 MB of
RSX memory, and a pack of 2048x2048 liveries can fill it (the second race load hangs).
Season packs made before the specular maps were named get the roles and the _reflection.png files on their next build
(and those made before 2026-11-30 the new masks of the liveries without a reflection map).
"""
import concurrent.futures
import configparser
import contextlib
import copy
import functools
import hashlib
import json
import math
import multiprocessing
import os
import struct
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import audio  # noqa: E402
import build_cache  # noqa: E402
import car_damage  # noqa: E402
import car_lods  # noqa: E402
import car_geometry  # noqa: E402
import dynamics  # noqa: E402
import entities  # noqa: E402
import gtf  # noqa: E402
import sg  # noqa: E402
import track_merge  # noqa: E402
import wad  # noqa: E402

# database team id -> car model folder (Models/<folder>/CarParts.sg)
TEAMS = {'Renault': 'Renault06', 'McLaren': 'McLaren06', 'Ferrari': 'Ferrari06', 'Toyota': 'Toyota06',
         'Williams': 'Williams06', 'Honda': 'Honda06', 'RedBull': 'RedBull06', 'BMW': 'BMWSauber06',
         'Midland': 'Midland06', 'ToroRosso': 'ToroRosso06', 'SuperAguri': 'SuperAguri06', 'Lotus72e': 'Lotus_72e',
         'CooperClimax': 'CooperClimax', 'RenaultRS01': 'RenaultRS01', 'HondaRA272': 'HondaRA272',
         'Lotus49c': 'Lotus49c', 'WilliamsFW18': 'WilliamsFW18', 'WilliamsFW06': 'WilliamsFW06',
         'Alfa158': 'AlfaRomeo158'}
ARCHIVES = ['offline.wad', 'stream.wad']
HELMET_MODELS = ([('offline.wad', f'Animations/Driver/Helmet/{n}.sg') for n in
                  ['Helmet0', 'Helmet1', 'Helmet2', 'LodHelmet0', 'Vent0', 'Vent1', 'Vent2', 'Vent3', 'Vent4', 'Vent5',
                   'LodVent0', 'LodVent1', 'LodVent2', 'LodVent3', 'LodVent4']] +
                 [('stream.wad', 'Animations/FrontEnd/Avatar/Helmet.sg')] +
                 [('offline.wad', f'Animations/Driver/Classics/{c}/Head.sg') for c in
                  ['Lotus49c', 'Lotus72e', 'AlfaRomeo158', 'CooperClimax', 'HondaRA272', 'RenaultRS01', 'WilliamsFW06',
                   'WilliamsFW18']])
# tyre makers: a car names its sidewall texture set in entities.json cars tyre_sidewall_texture (the game adds
# _Blur0-3.gtf, the higher numbers drawn as the wheel spins faster); a custom maker is a set
# WHEELS/SideWalls/<name>_SideWall_Blur0-3 made in the pack (new_tyre_maker), which build adds to the archives. The sidewall normal map has no lettering.
SIDEWALLS = 'Models/TextureSwaps/Wheels/SideWalls/'
# Quick Race grid (runtime/grid.cpp): each AI driver scores 200 x team grid_group + random(1..200) - 2 x (grid_pace -
# 50), lowest first, the players last; the game's groups (by team position in its script) as defaults
GRID_GROUPS = {'Renault': 1.0, 'McLaren': 1.0, 'Ferrari': 1.0, 'Toyota': 3.0, 'Williams': 2.0, 'Honda': 2.0,
               'RedBull': 3.0, 'BMW': 2.0, 'Midland': 4.0, 'ToroRosso': 4.0, 'SuperAguri': 4.0}
GRID_BY_POSITION = [1.0, 1.0, 1.0, 3.0, 2.0, 2.0, 3.0, 2.0, 4.0, 4.0, 4.0]
# rims: a car names its colour and normal map in entities.json cars rim_colour_texture / rim_normal_texture (the game
# makes the spinning one's name from the colour's: _CA -> _blurred_ca). The game's own sets as its cars name them:
# {name: (colour, normal) file stems}; any other Alloy_<name>_CA in a pack's WHEELS/Alloys is a set made there (own_rims)
ALLOYS = 'Models/TextureSwaps/Wheels/Alloys/'
GAME_RIMS = {'Default': ('Alloy_Default', 'Alloy_Default'), 'Renault': ('Alloy_Renault', 'Alloy_Renault'),
             'McLaren': ('Alloy_Mclaren', 'Alloy_Mclaren'), 'Ferrari': ('Alloy_Ferrari', 'Alloy_Default'),
             'Toyota': ('Alloy_Toyota', 'Alloy_Default'), 'Williams': ('Alloy_Williams', 'Alloy_Williams'),
             'Red Bull': ('Alloy_RedBull', 'Alloy_RedBull'), 'BMW Sauber': ('Alloy_BMWSauber', 'Alloy_BMWSauber'),
             'Toro Rosso': ('Alloy_Tororosso', 'Alloy_RedBull')}
RIM_FILES = ('_CA', '_Blurred_CA', '_N')
TYRE_MAKERS = {'Bridgestone': 'Default_SideWall_BS', 'Michelin': 'Default_SideWall_M'}
SIDEWALL_LEVELS = 4
# the race model's detail levels (CarParts.sg branches), each exported to its own model file
CAR_LODS = ('lod0', 'lod1', 'lod2')
CAR_LEVELS = (*CAR_LODS, 'damage')      # the branches of a car model that have a file of their own
# the drivers' front-end figures, found by the abbreviation (entities driver field 6): the driver select garage
# loads Animations/Frontend/DriverSelect/<abbr>.<ext> (0x236028: model with head, hair, cap, eyes, teeth, overalls
# and the face morphs; skeleton, body and face animations; <abbr>.wad bundles the same files, the loose .sg is the
# one drawn), the podium Animations/Drivers/<ABBR>_Head/_Eyes/_Body.sg (on the shared DriverSkin skeleton). A new
# abbreviation has no files: the game shows "Disc read error" and retries forever, so build adds the original
# driver's files under the new name. The figures are skinned with many bones: their textures are editable, the
# models are exported for reference only (not imported)
DRIVER_POSES = 'Animations/Frontend/DriverSelect/'
DRIVER_POSE_FILES = ('sg', 'sgskel', 'skel', 'anim', 'face', 'fanm', 'idx', 'wad')
PODIUM_PARTS = ('Head', 'Eyes', 'Body')


def figure_models(abbr):
    """The figure models of a driver abbreviation: [(archive, wad path, pack model stem)]."""
    return ([('stream.wad', f'{DRIVER_POSES}{abbr.lower()}.sg', 'Garage')] +
            [('offline.wad', f'Animations/Drivers/{abbr.upper()}_{p}.sg', f'Podium_{p}') for p in PODIUM_PARTS])


def figure_files(abbr):
    """Every game file of a driver abbreviation's figures: [wad path]."""
    return ([f'{DRIVER_POSES}{abbr.lower()}.{ext}' for ext in DRIVER_POSE_FILES] +
            [f'Animations/Drivers/{abbr.upper()}_{p}.sg' for p in PODIUM_PARTS])
# the tyre models every car uses (entities cars wheels_wad / frontend_wheels_model): pack path stem, the meshes
# exported
WHEEL_MODELS = [('offline.wad', 'models/wheels/wheels.sg', 'WHEELS/model/Wheels', {'lod0', 'lod1', 'lod2'}),
                ('stream.wad', 'models/wheels/wheels_fe.sg', 'WHEELS/model/Wheels_Garage', None)]
# 2006 teams that load external wheel models (entities cars wheels_wad / frontend_wheels_model);
# classics (including WilliamsFW06) embed their wheels inside CarParts.sg and have wheels_wad = None.
WHEEL_TEAMS = tuple(t for t, m in TEAMS.items() if m.endswith('06') and t != 'WilliamsFW06')
# Companion files EBOOT sub_0030D974 (0x30FE08..0x310220) opens beside <dir>/wheels.sg:
WHEEL_COMPANIONS = (
    'wheels.skel', 'wheels.sgskel',
    'puncture_fl.anim', 'puncture_fr.anim', 'puncture_rl.anim', 'puncture_rr.anim',
)
# Per-team wheel slots under CARS/<team>/wheels/: (kind, src_archive, src_path, file_stem, only)
TEAM_WHEEL_SLOTS = (
    ('race', 'offline.wad', 'models/wheels/wheels.sg', 'Wheels', {'lod0', 'lod1', 'lod2'}),
    ('garage', 'stream.wad', 'models/wheels/wheels_fe.sg', 'Wheels_Garage', None),
)
# wheel model texture names -> pack PNG stems (the models name the swapped textures by their source files)
WHEEL_TEXTURE_ALIASES = {'wheels_tyrewall_bs_blur0': 'default_sidewall_bs_blur0',
                         'default_tyretred_dry_ca': 'default_tyretred_dry_blur0_ca',
                         'default_tyretred_dry_s': 'default_tyretred_dry_blur0_s',
                         'default_tyretred_dry_n': 'default_tyretred_dry_blur0_n',
                         'wheels_tyretred_dry_n': 'default_tyretred_dry_blur0_n'}
# steering wheels: STEERING/<team>/ <- (archive, wad path, model file stem). A 2006 driver holds
# Animations/Driver/Body/<car dynamics_key>SteeringWheel.sg (the far / low detail drivers the generic one), a
# classic one <car steering_wheel_dir>SteeringWheel.sg; car dash_model names a dash model (+ .sg) hung on the car
# model's dash / dashboard node.
# The display mesh's texture Textures/SWDisplay.gtf is replaced in game by the live display (gear, speed, revs, shift
# lights) drawn each frame from Animations/Driver/LCDDisplaySource.gtf: its UVs place the display, the picture
# itself is only a layout guide (not editable).
_BODY = 'Animations/Driver/Body/'
STEERING_MODELS = {team: [('offline.wad', f'{_BODY}{f}SteeringWheel.sg', f'{team}_SteeringWheel')] for team, f in
                   [('Renault', 'renault'), ('McLaren', 'McLaren'), ('Ferrari', 'Ferrari'), ('Toyota', 'toyota'),
                    ('Williams', 'Williams'), ('Honda', 'Honda'), ('RedBull', 'RedBull'), ('BMW', 'Bmw'),
                    ('Midland', 'midland'), ('ToroRosso', 'ToroRosso'), ('SuperAguri', 'SuperAguri'),
                    ('Generic', 'Generic')]}
STEERING_MODELS['McLaren'].append(('offline.wad', f'{_BODY}McLarenDash.sg', 'McLaren_Dash'))
STEERING_MODELS.update({team: [('offline.wad', f'Animations/Driver/Classics/{f}/SteeringWheel.sg', f'{team}_SteeringWheel')]
                        for team, f in [('Lotus72e', 'Lotus72e'), ('CooperClimax', 'CooperClimax'),
                                        ('RenaultRS01', 'RenaultRS01'), ('HondaRA272', 'HondaRA272'),
                                        ('Lotus49c', 'Lotus49c'), ('WilliamsFW18', 'WilliamsFW18'),
                                        ('WilliamsFW06', 'WilliamsFW06'), ('Alfa158', 'AlfaRomeo158')]})
STEERING_MODELS['WilliamsFW18'].append(('offline.wad', f'{_BODY}WilliamsFw18Dash.sg', 'WilliamsFW18_Dash'))
SW_DISPLAY = 'swdisplay'
# pit garages: the garage logo boards and the pit canopies are sheets the teams share, embedded in the scenes of every
# track, which the game reads as loose files (USRDIR/tracks/<track>/<track>_normal.sg, _lod.sg and the Time Trial
# _timetest.sg, _timetest_lod.sg; the <track>.wad archives hold copies it never opens). The lod copies are smaller,
# Monaco's canopies too. Each team's part of a sheet is a pack PNG cut from the standard copy (GARAGE_SOURCE):
# CREW/<team>/Garage_*.png, CREW/Shared/ the parts of no team. Build pastes the edited parts into every copy of their
# sheet (scaled to it) and writes the sheets with the places of the copies (PATCHES/, runtime/mods.cpp): a scene is
# ~70 MB, 80 of them would not fit a pack. Boxes: left, top, right, bottom as fractions of the upright sheet.
GARAGE_SOURCE = 'tracks/silverstone/silverstone_normal.sg'
GARAGE_PARTS = {
    'CREW/Renault/Garage_Canopy': ('ol_canopy_combined01_cs', (0, 0, .25, .5), 'Pit canopy'),
    'CREW/Renault/Garage_Logos': ('garage_int_logos1_cb', (0, 0, .5, .5), 'Garage logo boards'),
    'CREW/McLaren/Garage_Canopy': ('ol_canopy_combined02_cs', (.305, 0, .5, 1), 'Pit canopy'),
    'CREW/McLaren/Garage_Logos': ('garage_int_logos1_cb', (.5, 0, 1, .5), 'Garage logo boards'),
    'CREW/Ferrari/Garage_Canopy': ('ol_canopy_combined01_cs', (.25, 0, .5, .5), 'Pit canopy'),
    'CREW/Ferrari/Garage_Logos': ('garage_int_logos1_cb', (0, .5, .5, 1), 'Garage logo boards'),
    'CREW/Toyota/Garage_Canopy': ('ol_canopy_combined02_cs', (.725, 0, 1, 1), 'Pit canopy'),
    'CREW/Toyota/Garage_Logos': ('garage_int_logos1_cb', (.5, .5, 1, 1), 'Garage logo boards'),
    'CREW/Williams/Garage_Canopy': ('ol_canopy_combined01_cs', (.5, 0, .75, .5), 'Pit canopy'),
    'CREW/Williams/Garage_Logos': ('garage_int_logos2_cb', (0, 0, .5, .5), 'Garage logo boards'),
    'CREW/Honda/Garage_Canopy': ('ol_canopy_combined01_cs', (.75, 0, 1, .5), 'Pit canopy'),
    'CREW/Honda/Garage_Logos': ('garage_int_logos2_cb', (.5, 0, 1, .5), 'Garage logo boards'),
    'CREW/RedBull/Garage_Canopy': ('ol_canopy_combined01_cs', (0, .5, .25, 1), 'Pit canopy'),
    'CREW/RedBull/Garage_Logos': ('garage_int_logos2_cb', (0, .5, .5, .75), 'Garage logo board'),
    'CREW/BMW/Garage_Canopy': ('ol_canopy_combined01_cs', (.5, .5, .75, 1), 'Pit canopy'),
    'CREW/BMW/Garage_Logos': ('garage_int_logos2_cb', (.5, .5, 1, .75), 'Garage logo boards'),
    'CREW/Midland/Garage_Canopy': ('ol_canopy_combined03_co', (.25, 0, .5, 1), 'Pit canopy (logo in the alpha)'),
    'CREW/Midland/Garage_Logos': ('garage_int_logos2_cb', (0, .75, .5, 1), 'Garage sponsor board'),
    'CREW/ToroRosso/Garage_Canopy': ('ol_canopy_combined01_cs', (.25, .5, .5, 1), 'Pit canopy'),
    'CREW/ToroRosso/Garage_Canopy2': ('ol_canopy_combined03_co', (0, 0, .25, 1), 'Pit canopy wall'),
    'CREW/ToroRosso/Garage_Logos': ('garage_int_logos3_cb', (0, 0, 1, 1), 'Garage logo board'),
    'CREW/SuperAguri/Garage_Canopy': ('ol_canopy_combined01_cs', (.75, .5, 1, 1), 'Pit canopy'),
    'CREW/SuperAguri/Garage_Canopy2': ('ol_canopy_combined03_co', (.875, 0, 1, 1), 'Pit canopy wall'),
    'CREW/SuperAguri/Garage_Logos': ('garage_int_logos2_cb', (.5, .75, 1, 1), 'Garage sponsor board'),
    'CREW/Shared/Garage_Canopy_Grille': ('ol_canopy_combined02_cs', (0, 0, .305, 1), 'Pit canopy grille'),
    'CREW/Shared/Garage_Canopy_Dark': ('ol_canopy_combined02_cs', (.5, 0, .725, 1), 'Pit canopy panels'),
    'CREW/Shared/Garage_Canopy_Boards': ('ol_canopy_combined03_co', (.5, 0, .875, 1), 'Pit canopy boards (Grand Prix, '
                                                                                       'Bridgestone)'),
    'CREW/Shared/Garage_Boards': ('garage_int_boards_ca', (0, 0, 1, 1), 'Garage colour panels'),
    'CREW/Shared/Garage_Monitors': ('ol_canopy_monitors_cs', (0, 0, 1, 1), 'Pit canopy monitors'),
}
GARAGE_SHEETS = sorted({s for s, _, _ in GARAGE_PARTS.values()})


# the team dots of the track maps: one sheet (64 x 128, upright), each race team's dot the 16 x 16 cell at its
# map_icon_u / map_icon_v (entities.py); a pack has each dot as CARS/<team>/ui/MapIcon.png, pasted back by Build
MAP_ICON_SHEET = ('offline.wad', 'HUD/Textures/MapTeamIcon06.gtf', 'UI/hud/textures/MapTeamIcon06.png')
MAP_ICON_SIZE = 16


def map_icon_rel(team):
    return f'CARS/{team}/ui/MapIcon.png'


def garage_colour_only(sheet):
    """The _cs sheets keep the specular mask in their alpha (not a transparency): their parts are opaque PNGs and
    build keeps the sheet's own alpha (the shine) under the edited colour."""
    return sheet.endswith('_cs')
POINTS_TXT = '''# Points of 1st, 2nd, 3rd ... (up to 22 places; places not listed score nothing). The game reads this file
# itself when the season pack is selected; the original system is 10 8 6 5 4 3 2 1. Example (2010): 25 18 15 12 10 8 6 4 2 1
10 8 6 5 4 3 2 1
'''
UI_PREFIXES = ('frontend/textures/', 'tvoverlays/', 'hud/textures/', 'loading/')


def sha1(path):
    return hashlib.sha1(Path(path).read_bytes()).hexdigest()


def progress(done, total, what):
    print(f'PROGRESS {done}/{total} {what}', flush=True)


def log(text):
    print(text, flush=True)


def tex_stem(path):
    return path.replace('\\', '/').split('/')[-1].rsplit('.', 1)[0].lower()


def livery_roles(game, team, model):
    """The race model's livery files: paint / decals (the two-layer material of the lod0 meshes) and their LOD
    versions (the two-layer material of the other meshes), as pack paths."""
    s = game.scene('offline.wad', f'Models/{model}/CarParts.sg')
    if s is None:
        return {}
    mats = {m.name: m for m in s.materials}
    tex = {t.name: t for t in s.textures}

    def car_tex(m, slot):
        """The embedded car texture of a material slot (not the shared ../ ones, e.g. the tyre dirt layer)."""
        t = tex.get(m.samplers.get(slot))
        ok = t is not None and t.gtf is not None and t.path.replace('\\', '/').lower().startswith('textures/')
        return t if ok else None
    roles, body, specs = {}, {}, []
    for node, world, depth, path in s.walk():
        m = node.mesh and mats.get(node.mesh.material)
        if not m:
            continue
        lod = 'lod0' not in path
        paint, decals = car_tex(m, 'BaseColour'), car_tex(m, 'BaseColour2')
        if paint:
            specs.append((lod, paint, car_tex(m, 'Reflectivity'), car_tex(m, 'SpecularIntensity')))
        if paint and decals:
            for t, role in ((paint, 'paint'), (decals, 'decals')):
                roles.setdefault(role + ('_lod' if lod else ''), f'CARS/{team}/livery/{tex_stem(t.path)}.png')
        elif paint and not lod and 'tre' not in tex_stem(paint.path):
            # the livery mesh (lotus49c_liveryshape, ...) first, else the most geometry
            body[paint.path] = body.get(paint.path, 0) + node.mesh.nverts + (10 ** 7 if node.name.endswith('liveryshape') else 0)
    if 'paint' not in roles and body:
        # one-layer liveries (most classic cars)
        roles['paint'] = f'CARS/{team}/livery/{tex_stem(max(body, key=body.get))}.png'
    # the paint's specular map (most 2006 cars have one on the LOD material only; the lod0 ones use a constant);
    # the decals have none, they shine as the paint under them
    for lod, paint, refl, inten in specs:
        sfx = '_lod' if lod else ''
        if (refl or inten) and f'CARS/{team}/livery/{tex_stem(paint.path)}.png' == roles.get('paint' + sfx):
            rel = f'CARS/{team}/livery/{tex_stem((refl or inten).path)}.png'
            roles.setdefault('specular' + sfx, rel)
            if refl:
                roles.setdefault('specular' + sfx + '_mask', mask_rel(rel))
    return roles


def helmet_stem(path):
    """The HELMETS/<stem>/ folder name of a helmet shape model."""
    if path.lower().startswith('animations/driver/classics/'):
        return 'Classic_' + path.split('/')[-2]
    if path.lower().startswith('animations/frontend/'):
        return 'Garage_Helmet'
    return path.split('/')[-1].rsplit('.', 1)[0]


def untracked_models(pack, manifest):
    """Model files at their template places that template.json does not list (a pack made without --models and
    the models copied in, e.g. from another pack): {pack path: [archive, wad path]}. Imported as edited; an
    unedited export changes nothing."""
    out = {}
    for team, model in TEAMS.items():
        for lod in CAR_LEVELS:
            for ext in ('.glb', '.obj'):
                out[car_model_stem(team, lod) + ext] = ['offline.wad', f'Models/{model}/CarParts.sg']
    for archive, path in HELMET_MODELS:
        stem = helmet_stem(path)
        for ext in ('.glb', '.obj'):
            out[f'HELMETS/{stem}/{stem}{ext}'] = [archive, path]
    for archive, path, stem, _ in WHEEL_MODELS:
        for ext in ('.glb', '.obj'):
            out[f'{stem}{ext}'] = [archive, path]
    for team, models in STEERING_MODELS.items():
        for archive, path, stem in models:
            for ext in ('.glb', '.obj'):
                out[f'STEERING/{team}/model/{stem}{ext}'] = [archive, path]
    known = manifest.get('models', {})
    return {rel: t for rel, t in out.items() if rel not in known and (pack / rel).exists()}


def mask_rel(rel):
    """The greyscale copy of a reflection map's alpha channel (the mask the game reads), next to it."""
    return rel[:-4] + '_reflection.png'


def reflection_maps(game, team, model):
    """Pack paths of the team's textures used as reflection masks (material slot Reflectivity: the mask is the
    alpha channel) in the race and garage models."""
    out = set()
    for archive, path in [('offline.wad', f'Models/{model}/CarParts.sg')] + garage_models(game, model):
        s = game.scene(archive, path)
        if s is None:
            continue
        tex = {t.name: t for t in s.textures}
        for m in s.materials:
            t = tex.get(m.samplers.get('Reflectivity'))
            if t is not None and t.gtf is not None and t.path.replace('\\', '/').lower().startswith('textures/'):
                out.add(f'CARS/{team}/livery/{tex_stem(t.path)}.png')
    return out


def write_reflection_masks(pack, manifest, rels):
    """For each reflection map PNG of the pack, a greyscale PNG of its alpha (white = most reflective) that is
    easier to edit; build puts it back into the map's alpha."""
    n = 0
    for rel in sorted(rels):
        info = manifest['files'].get(rel)
        mrel = mask_rel(rel)
        if info is None or mrel in manifest['files'] or not (pack / rel).exists():
            continue
        w, h, px = gtf.read_png(pack / rel)
        a = px[3::4]
        grey = bytearray(w * h * 4)
        grey[0::4] = grey[1::4] = grey[2::4] = a
        grey[3::4] = b'\xff' * (w * h)
        gtf.write_png(pack / mrel, w, h, bytes(grey))
        manifest['files'][mrel] = {'sha1': sha1(pack / mrel), 'targets': [], 'alpha_of': rel,
                                   'used_in': info.get('used_in', [])}
        n += 1
    return n


NEW_MASK_SIZE = 512


def new_reflection_mask(game, team, model, roles):
    """The reflection mask a livery without one can be given: (pack path of the mask PNG, {'material', 'texture',
    'path', 'models': [[archive, wad path], ...]}) or None. The race model's lod0 paint + decals material has one
    constant reflectivity, and the model has a paint + decals + mask material (its LOD livery) whose shaders it can
    take; the garage model's material of the same name gets the mask too."""
    paint = roles.get('paint')
    if not paint or roles.get('specular') or roles.get('specular_mask'):
        return None
    path = f'Models/{model}/CarParts.sg'
    race = game.scene('offline.wad', path)
    if race is None or sg.reflection_donor(race) is None:
        return None
    tex = {t.name: t for t in race.textures}
    two = {'BaseColour', 'BaseColour2'}
    mat = next((m for m in race.materials if set(m.samplers) == two and tex.get(m.samplers['BaseColour']) and
                f'CARS/{team}/livery/{tex_stem(tex[m.samplers["BaseColour"]].path)}.png' == paint), None)
    if mat is None:
        return None
    models = [['offline.wad', path]]
    for archive, fe in garage_models(game, model):
        s = game.scene(archive, fe)
        if s and any(m.name == mat.name and set(m.samplers) == two for m in s.materials):
            models.append([archive, fe])
    return mask_rel(paint), {'material': mat.name, 'texture': f'{mat.name}_reflection',
                             'path': f'textures/{Path(paint).stem}_reflection.gtf', 'models': models}


def write_new_reflection_masks(game, pack, manifest):
    """A white reflection mask (all reflective: the car's constant) for each livery without a reflection map, as
    the team's specular_mask; template.json "new_mask" says what build adds once it is edited."""
    n = 0
    with tempfile.TemporaryDirectory() as tmp:
        white = Path(tmp) / 'white.png'
        gtf.write_png(white, NEW_MASK_SIZE, NEW_MASK_SIZE, b'\xff' * (NEW_MASK_SIZE * NEW_MASK_SIZE * 4))
        for team, model in TEAMS.items():
            roles = manifest.get('teams', {}).get(team)
            found = roles is not None and new_reflection_mask(game, team, model, roles)
            if not found or found[0] in manifest['files']:
                continue
            rel, info = found
            if not (pack / rel).exists():
                (pack / rel).parent.mkdir(parents=True, exist_ok=True)
                (pack / rel).write_bytes(white.read_bytes())
            manifest['files'][rel] = {'sha1': sha1(white), 'targets': [], 'new_mask': info,
                                      'used_in': ['garage', 'race'] if len(info['models']) > 1 else ['race']}
            roles['specular_mask'] = rel
            n += 1
    manifest['new_reflection_masks'] = True
    return n


def encode_new_mask(job):
    """GTF bytes of an edited new reflection mask (a process pool job): its grey in all four channels, in the
    format of the model's LOD livery mask (`like`)."""
    pack, rel, like = job
    w, h, px = gtf.read_png(pack / rel)
    grey = bytearray(w * h * 4)
    for c in range(4):
        grey[c::4] = px[0::4]
    return gtf.gtf_from_rgba(w, h, gtf.flip_rows(w, h, bytes(grey)), like)


def merged_pixels(pack, rel, mrel, mask_changed):
    """(w, h, upright RGBA) of a pack PNG, with the alpha taken from its reflection mask PNG when that changed
    (the colour is scaled to the mask's size when they differ)."""
    w, h, px = gtf.read_png(pack / rel)
    if not mask_changed:
        return w, h, px
    mw, mh, mpx = gtf.read_png(pack / mrel)
    if (mw, mh) != (w, h):
        out = bytearray(mw * mh * 4)
        for y in range(mh):
            sy = y * h // mh
            for x in range(mw):
                s = (sy * w + x * w // mw) * 4
                out[(y * mw + x) * 4:(y * mw + x) * 4 + 4] = px[s:s + 4]
        w, h, px = mw, mh, out
    px = bytearray(px)
    px[3::4] = mpx[0::4]
    return w, h, bytes(px)


# Menu pictures (files of their own, without mipmaps: team logos, driver portraits, flags, ...) are drawn about 1:1 on
# the screen, where the 4x4 blocks of DXT show: at most 4 colours of one line each, so a small logo with red, yellow
# and black next to each other breaks up (2026-12-26: Ferrari 2007 with its bar code, the BMW drivers). They are stored
# uncompressed, as the game stores its own menu frames, up to this many pixels (4 bytes each instead of 1).
MENU_UNCOMPRESSED = 1024 * 1024


def encode_texture(job):
    """GTF bytes of one changed pack texture in the format of the original `like`, menu: uncompressed."""
    pack, rel, mrel, mask_changed, src, like, limit, menu = job
    if src.suffix == '.png':
        w, h, px = gtf.shrink(*merged_pixels(pack, rel, mrel, mask_changed), limit)
        kind = 'A8R8G8B8' if menu and w * h <= MENU_UNCOMPRESSED else None
        if like.kind == 'DXT5' and Path(rel).stem.lower().endswith('_n'):
            px = gtf.packed_normal(px)      # (every DXT5 _n texture of the game has X in the alpha)
        return gtf.gtf_from_rgba(w, h, gtf.flip_rows(w, h, px), like, kind)
    return sg.texture_from_file(src, like, flip=True, limit=limit)


@contextlib.contextmanager
def working_on(rel):
    """The jobs run side by side: an error names the pack file it comes from."""
    try:
        yield
    except Exception as e:
        raise RuntimeError(f'{rel}: {type(e).__name__}: {e}') from e


def encode_cached(job):
    """encode_texture through the pack's build cache (a process pool job)."""
    cache, key, encode = job
    data = cache.get(key)
    if data is None:
        with working_on(encode[1]):
            data = encode_texture(encode)
        cache.put(key, data)
    return data


@functools.lru_cache(maxsize=1)
def _worker_game(usrdir, folder, version):
    return Game(usrdir, build_cache.Cache(folder, version))


def worker_game(usrdir, cache):
    """The Game of a pool process, kept for its next jobs."""
    return _worker_game(usrdir, cache.folder, cache.version)


def model_source(pack, rel):
    """(text of an OBJ / bytes of a .glb, its material definitions)."""
    f = pack / rel
    if rel.endswith('.glb'):
        src = f.read_bytes()
        return src, sg.gltf_materials(src, f.parent)
    src = f.read_text(encoding='utf-8', errors='replace')
    return src, sg.obj_materials(src, f.parent)


def scan_model(job):
    """Pool job before import_model, for the edited files of one game model: writes the flat specular maps their new
    materials lack and works out what the import depends on. Returns (cache key of the import, its result when the
    cache has it, log lines, [(cache key, pack file, texture kind, material)] of the pictures to encode first)."""
    cache, limit, usrdir, pack, rels, archive, path, remove = job
    sg.CACHE, sg.MAX_TEXTURE = cache, limit
    game, log, parts, wanted = worker_game(usrdir, cache), [], [archive, path, limit, remove], []
    sources = [(archive, path)]
    if path.endswith('/CarParts.sg'):
        sources += garage_models(game, path.split('/')[1])
        parts.append(json.dumps(car_geometry.load_car_geometry(pack), sort_keys=True))
    parts += [game.stored(a, p) for a, p in sources]
    for rel in rels:
        with working_on(rel):
            src, defs = model_source(pack, rel)
            if rel.endswith('.obj'):
                # a flat specular map to paint for each new material texture of the pack that has none
                made = sg.missing_specular_maps(src, (pack / rel).parent)
                for png, w, h, level in made:
                    gtf.write_png(png, w, h, bytes((level, level, level, 255)) * (w * h))
                    log.append(f'  {png.relative_to(pack).as_posix()}: made (flat specular map of {png.stem[:-2]}, '
                               f'paint it)')
                if made:
                    defs = sg.obj_materials(src, (pack / rel).parent)
                parts += [rel, src]
            else:
                parts += [rel, src, *sg._gltf_doc(src, (pack / rel).parent)[1]]
            for name, info in defs.items():
                parts.append(name)
                parts += [x for k in sorted(info) for x in (k, info[k].name if isinstance(info[k], Path) else info[k])]
            wanted.append((rel, src if rel.endswith('.obj') else None, defs))
    key = cache.key('model', *parts)
    stored = cache.get(key)
    have = {sg.safe(m.name) for m in game.scene(archive, path).materials} if stored is None else set()
    textures = []
    for rel, text, defs in wanted:
        for name in sg.new_material_names(text, defs, have):
            for kind in sg.MATERIAL_TEXTURES:
                k = sg.texture_key(kind, defs[name])
                if not cache.has(k):            # (also marks them as still in use)
                    textures.append((k, rel, kind, name))
            have.add(sg.safe(name))
    if stored is not None:
        return key, unpack_result(stored), log, []
    return key, None, log, textures


def encode_material(job):
    """Pool job: one picture of a new material (scan_model), left in the cache for import_model."""
    cache, limit, pack, rel, kind, name = job
    sg.CACHE, sg.MAX_TEXTURE = cache, limit
    with working_on(f'{rel}, material {name}'):
        sg.MATERIAL_TEXTURES[kind](model_source(pack, rel)[1][name])


def pack_result(models, log):
    """import_model's result as bytes (not a pickle: a pack may come from anywhere)."""
    head = json.dumps({'models': [[*k, len(d)] for k, d in models.items()], 'log': log}).encode()
    return struct.pack('<I', len(head)) + head + b''.join(models.values())


def unpack_result(data):
    n, = struct.unpack_from('<I', data)
    head, p, models = json.loads(data[4:4 + n]), 4 + n, {}
    for archive, path, size in head['models']:
        models[archive, path] = data[p:p + size]
        p += size
    return models, head['log']


def import_model(job):
    """Pool job: the edited OBJ / glTF files of one game model (a car's detail levels, one after the other) put into
    it, and a car's close-up parts into its garage models too: ({(archive, wad path): .sg bytes}, log lines)."""
    (cache, limit, usrdir, pack, rels, archive, path, remove), key = job
    sg.CACHE, sg.MAX_TEXTURE = cache, limit
    game, models, log = worker_game(usrdir, cache), {}, []
    for rel in rels:
        with working_on(rel):
            log.append(f'{rel}: imported')
            src, _ = model_source(pack, rel)
            reader = sg.import_gltf if rel.endswith('.glb') else sg.import_obj
            load = functools.partial(reader, base_dir=(pack / rel).parent)
            race, names = models.get((archive, path)) or game.get(archive, path), []
            pivots = {}
            if path.endswith('/CarParts.sg') and Path(rel).parts[0] == 'CARS':
                team = Path(rel).parts[1]
                config = car_geometry.load_car_geometry(pack).get(team)
                if car_geometry.has_suspension_edit(config):
                    pivots = car_geometry.team_suspension_pivots(game, team, path.split('/')[1], config)
                    if pivots:
                        race = car_geometry.set_sg_transform_positions(race, pivots)
            # a car file can be a simplified model (sg.simple_car_parts): a whole new car of its detail level
            lod = car_level(rel) if Path(rel).parts[0] == 'CARS' else None
            models[archive, path] = load(race, src, log=lambda m: log.append('  ' + m), changed=names,
                                         remove_missing=model_scope(rel) if remove or lod == 'damage' else None,
                                         simple=lod)
            lod0 = {n for n in names if 'lod0' in n.split('.')}
            if path.endswith('/CarParts.sg') and lod0:
                # the garage model has the same lod0 parts: the same edits, placed by the race model's transforms
                for fe_archive, fe_path in garage_models(game, path.split('/')[1]):
                    base = models.get((fe_archive, fe_path)) or game.get(fe_archive, fe_path)
                    if pivots:
                        base = car_geometry.set_sg_transform_positions(base, pivots)
                    fe = load(base, src,
                              log=lambda m: log.append(f'  {fe_path}: ' + m), ref=race, only=lod0,
                              remove_missing=True if remove else None)
                    if fe != game.get(fe_archive, fe_path):
                        models[fe_archive, fe_path] = fe
    cache.put(key, pack_result(models, log))
    return models, log


def import_models(pool, jobs, pictures):
    """Runs the imports of [(group, scan_model job)] on the pool, each once the pictures of its new materials are
    encoded (a picture is encoded once, whichever cars share it), and waits for them and for the futures `pictures`.
    Returns {(group, archive, wad path): .sg bytes}."""
    out, step, textures, waiting, finished = {}, {f: ('picture',) for f in pictures}, {}, {}, 0

    def submit(what, fn, job, *info):
        f = pool.submit(fn, job)
        step[f] = (what, *info)
        return f

    def finish(group, job, models, log):
        print('\n'.join(log))
        out.update({(group, *k): d for k, d in models.items()})
    for group, job in jobs:
        submit('scan', scan_model, job, group, job)
    while step:
        for f in concurrent.futures.wait(step, return_when=concurrent.futures.FIRST_COMPLETED).done:
            what, *info = step.pop(f)
            finished += 1
            if what == 'scan':
                group, job = info
                key, stored, log, wanted = f.result()
                if log:
                    print('\n'.join(log))
                if stored:
                    finish(group, job, *stored)
                    continue
                cache, limit, _, pack = job[:4]
                for k, rel, kind, name in wanted:
                    if k not in textures:
                        textures[k] = submit('texture', encode_material, (cache, limit, pack, rel, kind, name))
                waiting[key] = (group, job, [textures[k] for k, *_ in wanted])
            elif what == 'import':
                finish(*info, *f.result())
            else:
                f.result()
            for key, (group, job, needs) in list(waiting.items()):
                if all(n.done() for n in needs):
                    del waiting[key]
                    submit('import', import_model, (job, key), group, job)
        progress(finished, finished + len(step) + len(waiting), 'textures and models')
    return out


def read_entities(path):
    """A pack's entities.json, the field names of older packs renamed (entities.migrate)."""
    ents = json.loads(Path(path).read_text(encoding='utf-8'))
    entities.migrate(ents)
    return ents


def grid_defaults(ents):
    """Gives the race teams without a grid_group the game's and their drivers without a grid_pace 50; returns how
    many values were added (packs made before 2026-11-29 have none)."""
    n = 0
    teams = ents.get('teams', [])[:entities.RACE_TEAMS]
    seated = {t.get(k) for t in teams for k in ('driver1', 'driver2')}
    for i, t in enumerate(teams):
        if 'grid_group' not in t:
            t['grid_group'] = GRID_GROUPS.get(t['id'], GRID_BY_POSITION[i])
            n += 1
    for d in ents.get('drivers', []):
        if d['id'] in seated and 'grid_pace' not in d:
            d['grid_pace'] = 50.0
            n += 1
    return n


def write_engines(pack):
    """DATABASE/engines.txt from engines.json: "<team> <onboard set> <outside set>" of the teams with another engine
    sound, read by runtime/lineup.cpp."""
    f, out = Path(pack) / audio.ENGINES_JSON, Path(pack) / 'DATABASE' / 'engines.txt'
    choices = audio.engine_choices(json.loads(f.read_text(encoding='utf-8')) if f.exists() else {})
    if choices:
        out.write_text('# engine sound of each team: onboard and outside recordings (DATABASE/engines.json)\n' +
                       ''.join(f'{t} {c["onboard"]} {c["outside"]}\n' for t, c in choices.items()),
                       encoding='utf-8', newline='\n')
        print(f'DATABASE/engines.txt: {len(choices)} team(s) with another engine sound')
    elif out.exists():
        out.unlink()


def write_grid(pack, ents):
    """DATABASE/grid.txt from the grid values of entities.json (removed when there are none)."""
    lines = [f"team {t['id']} {float(t['grid_group']):g}" for t in ents.get('teams', [])
             if t.get('grid_group') is not None]
    lines += [f"driver {d['id']} {float(d['grid_pace']):g}" for d in ents.get('drivers', [])
              if d.get('grid_pace') is not None]
    out = Path(pack) / 'DATABASE' / 'grid.txt'
    text = ('# Quick Race grid (season_pack.py build, from entities.json grid_group / grid_pace)\n' +
            ''.join(line + '\n' for line in lines)) if lines else ''
    if not text:
        if out.exists():
            out.unlink()
            print("DATABASE/grid.txt: removed (the game's Quick Race grid)")
        return
    if not out.exists() or out.read_text(encoding='utf-8') != text:
        out.write_text(text, encoding='utf-8', newline='\n')
        print(f'DATABASE/grid.txt: Quick Race grid ({len(lines)} values)')


def car_of(ents, team):
    """A team's car record in entities.json (Honda -> Honda2006; the classics share the team id)."""
    return next((c for c in ents['cars'] if c['id'] in (team + '2006', team)), None)


# ---------------------------------------------------------------------- the driver's place in the car
# Each car model's AttachPoints.sg has a node "driverposition": where the game puts the driver. Body, arms, helmet and
# steering wheel move with it, the cockpit camera does not; its rotation is applied too (tested 2026-12-13 with
# a pack override: 30 cm up lifted the whole driver out of the Honda, 20 degrees about X reclined him). The 2006 cars
# differ by a few cm, all with no rotation. DRIVER_POSITIONS: {team: {forward, up, side: cm (+ = to the front, up,
# to the left), recline: degrees (+ = head back)}}; build writes the teams that differ from the game to
# CARS/<team>/<archive>/Models/<Model>/AttachPoints.sg.
DRIVER_POSITIONS = 'DATABASE/driver_positions.json'
DRIVER_POSITION_KEYS = ('forward', 'up', 'side', 'recline')


def attach_points(game, model):
    """(archive, wad path) of a car model's AttachPoints.sg (the classics' are named in lower case), or None."""
    for name in (f'Models/{model}/AttachPoints.sg', f'Models/{model}/attachpoints.sg'):
        for archive in game.where(name):
            return archive, name
    return None


def _driver_node(data):
    """Offset of the driverposition node's matrix (12 floats: 3x3 rows, then the translation)."""
    key = sg.pack_string('driverposition')
    at = data.find(key)
    if at < 0:
        raise ValueError('no driverposition node')
    return at + len(key)


def driver_position(data):
    m = struct.unpack_from('>12f', data, _driver_node(data))
    return {'forward': round(m[11] * 100, 1), 'up': round(m[10] * 100, 1), 'side': round(m[9] * 100, 1),
            'recline': round(math.degrees(math.atan2(-m[5], m[4])), 1) + 0.0}     # (+ 0.0: no -0.0)


def with_driver_position(data, pos):
    """AttachPoints.sg with the driver at pos (DRIVER_POSITION_KEYS; the rotation becomes the recline alone)."""
    a = math.radians(pos['recline'])
    c, s = math.cos(a), math.sin(a)
    out = bytearray(data)
    struct.pack_into('>12f', out, _driver_node(data), 1, 0, 0, 0, c, -s, 0, s, c,
                     pos['side'] / 100, pos['up'] / 100, pos['forward'] / 100)
    return bytes(out)


def game_driver_positions(game):
    """{team: driver position} of every car model (TEAMS) as the game has it."""
    out = {}
    for team, model in TEAMS.items():
        if ap := attach_points(game, model):
            out[team] = driver_position(game.get(*ap))
    return out


def build_driver_positions(game, pack, outputs, selected):
    f = Path(pack) / DRIVER_POSITIONS
    edits = json.loads(f.read_text(encoding='utf-8')) if f.exists() else {}
    for team, pos in edits.items():
        ap = attach_points(game, TEAMS[team]) if team in TEAMS else None
        rel = f'CARS/{team}/{ap[0]}/{ap[1]}' if ap else None
        if not rel or not selected(rel):
            continue
        data = game.get(*ap)
        orig = driver_position(data)
        new = {k: float(pos.get(k, orig[k])) for k in DRIVER_POSITION_KEYS}
        changed = [k for k in DRIVER_POSITION_KEYS if abs(new[k] - orig[k]) >= 0.05]
        if changed:
            outputs[rel] = with_driver_position(data, new)
            print(f'{team}: driver position ' + ', '.join(f'{k} {new[k]:g} (game {orig[k]:g})' for k in changed))


def unused_texture(path):
    """Whether a texture (pack or wad path) is one the game never loads: the spinning rims' normal maps, on the disc for
    Default, McLaren and Williams (it makes only the _Blurred_CA name and keeps the rim's one normal map)."""
    lo = path.lower()
    return 'wheels/alloys/' in lo and lo.rsplit('.', 1)[0].endswith('_blurred_n')


def drop_unused_textures(pack, manifest):
    """Takes the unused textures out of a pack made before 2026-12-28 (template.json, and the PNG unless it was edited:
    then it stays, build ignores it). Returns how many; the caller writes template.json."""
    rels = [rel for rel in manifest.get('files', {}) if unused_texture(rel)]
    for rel in rels:
        info, png = manifest['files'].pop(rel), Path(pack) / rel
        if png.exists() and sha1(png) == info.get('sha1'):
            png.unlink()
    for roles in (manifest.get('teams') or {}).values():
        roles.pop('rim_blurred_normal', None)
    return len(rels)


def wheel_roles(ents, team, files):
    """The wheel files a team's car names (entities cars: rims colour / normal, tyre sidewall and tread). The game
    finds files whatever their case, and the database spells some otherwise (Alloy_RedBull_CA, the file
    Alloy_Redbull_CA): the names returned are the files'."""
    car = car_of(ents, team)
    if car is None:
        return {}
    by_lower = {f.lower(): f for f in files if f.startswith('WHEELS/')}

    def rel_of(p):
        rel = 'WHEELS/' + '/'.join(p.replace('\\', '/').split('/')[3:]).rsplit('.', 1)[0] + '.png' if p else None
        return rel and by_lower.get(rel.lower(), rel)
    out = {}
    colour, normal = rel_of(car.get('rim_colour_texture')), rel_of(car.get('rim_normal_texture'))
    for key, rel in (('rim', colour), ('rim_normal', normal)):
        if rel and rel in files:
            out[key] = rel
    if colour:
        spinning = by_lower.get(colour.lower().replace('_ca.png', '_blurred_ca.png'))
        if spinning and spinning != colour:
            out['rim_blurred'] = spinning
    for key, field in (('sidewall', 'tyre_sidewall_texture'), ('tread', 'tyre_tread_texture')):
        base = rel_of((car.get(field) or '') + '.x') if car.get(field) else None
        if base:
            stem = base.rsplit('.', 1)[0].lower()
            out[key] = sorted(f for f in files if f.lower().startswith(stem))
    return out


def own_rim_stems(pack):
    """The rim sets made in the pack: ['Alloy_<name>'] (WHEELS/Alloys colour pictures of no game set)."""
    game = {stem.lower() for stems in GAME_RIMS.values() for stem in stems}
    out = {}
    for f in sorted((Path(pack) / 'WHEELS' / 'Alloys').glob('Alloy_*_CA.*')):
        stem = f.stem[:-len('_CA')]
        if f.suffix.lower() in ('.png', '.dds') and not stem.lower().endswith('_blurred') and stem.lower() not in game:
            out.setdefault(stem.lower(), stem)
    return list(out.values())


def own_rim_file(pack, stem, end):
    """The picture of an own rim set (end: RIM_FILES), None when it is missing."""
    base = Path(pack) / 'WHEELS' / 'Alloys' / f'{stem}{end}'
    return next((f for ext in ('.dds', '.png') if (f := base.with_name(base.name + ext)).exists()), None)


def rim_sets(pack):
    """{name: {rim_colour_texture, rim_normal_texture}}: the game's rims and the pack's own ones."""
    def fields(colour, normal):
        return {'rim_colour_texture': f'{ALLOYS}{colour}_CA.gtf', 'rim_normal_texture': f'{ALLOYS}{normal}_N.gtf'}
    out = {name: fields(*stems) for name, stems in GAME_RIMS.items()}
    for stem in own_rim_stems(pack):
        normal = stem if own_rim_file(pack, stem, '_N') else 'Alloy_Default'
        out.setdefault(stem[len('Alloy_'):], fields(stem, normal))
    return out


def rim_set_of(car, sets):
    """The name of the rim set a car uses, None when its two files are of no set."""
    def key(c):
        return tuple((c.get(k) or '').replace('\\', '/').lower() for k in ('rim_colour_texture', 'rim_normal_texture'))
    return next((n for n, f in sets.items() if key(f) == key(car)), None)


def pack_wheel_files(pack, files):
    """files (template.json's) and the pictures of the pack's own rims, for wheel_roles."""
    return [*files, *(f'WHEELS/Alloys/{stem}{end}.png' for stem in own_rim_stems(pack) for end in RIM_FILES
                      if own_rim_file(pack, stem, end))]


def own_rims(pack, ents, team, files):
    """Rims of its own for a team's car: copies of the pictures it uses now (edits included) as WHEELS/Alloys/
    Alloy_<team>_CA / _Blurred_CA / _N; pictures made earlier are kept. Returns (set name, [files copied]); the caller
    puts rim_sets(pack)[name] in the car."""
    car = car_of(ents, team)
    roles = wheel_roles(ents, team, pack_wheel_files(pack, files))
    if car is None or not roles.get('rim'):
        raise ValueError(f'{team}: no rim pictures to copy (part of the car model, or not in this pack)')
    taken = {stem.lower() for stems in GAME_RIMS.values() for stem in stems}
    taken |= {Path((c.get('rim_colour_texture') or '').replace('\\', '/')).stem.lower().removesuffix('_ca')
              for c in ents['cars'] if c is not car}
    stem = next(s for n in range(1, 99) if (s := f'Alloy_{team}' + ('' if n == 1 else '_Own' if n == 2 else f'_Own{n - 1}'))
                .lower() not in taken)
    made = []
    for end, key in zip(RIM_FILES, ('rim', 'rim_blurred', 'rim_normal')):
        if not roles.get(key) or own_rim_file(pack, stem, end):
            continue
        for ext in ('.png', '.dds'):
            src = (Path(pack) / roles[key]).with_suffix(ext)
            if src.exists():
                made.append(src.with_name(f'{stem}{end}{ext}'))
                made[-1].write_bytes(src.read_bytes())
    if not own_rim_file(pack, stem, '_CA'):
        raise ValueError(f'{Path(pack) / roles["rim"]} is missing: create the pack again')
    return stem[len('Alloy_'):], made


def own_rim_sources(game, pack, files):
    """The pack's own rims for cmd_build, in the form of template.json's files: new entries of every archive that has the
    game's rims, encoded like the default ones ('like'), or the game's own file for a copy nobody edited ('copy_of')."""
    original = {}       # checksum of a rim picture as the template wrote it -> its game file
    for rel, info in files.items():
        if rel.startswith('WHEELS/Alloys/') and info.get('targets'):
            original[info['sha1']] = info['targets'][0][1]
    out = {}
    for stem in own_rim_stems(pack):
        for end in RIM_FILES:
            src = own_rim_file(pack, stem, end)
            if src is None and end == '_Blurred_CA':
                src = own_rim_file(pack, stem, '_CA')
                print(f'WARNING: {stem}{end}.png is missing: {src.name} is used for the spinning wheels too')
            if src is None:
                continue
            like = f'{ALLOYS}Alloy_Default{end}.gtf'
            out[f'WHEELS/Alloys/{stem}{end}.png'] = {
                'sha1': None, 'source': f'WHEELS/Alloys/{src.stem}.png', 'like': like, 'copy_of': original.get(sha1(src)),
                'targets': [(archive, f'{ALLOYS}{stem}{end}.gtf', None) for archive in game.where(like)]}
    return out


def check_rims(pack):
    """Warns about cars that name own rims whose pictures are gone."""
    ents = Path(pack) / 'DATABASE' / 'entities.json'
    known = {stem.lower() for stems in GAME_RIMS.values() for stem in stems} | {s.lower() for s in own_rim_stems(pack)}
    for car in read_entities(ents).get('cars', []) if ents.exists() else []:
        stem = Path((car.get('rim_colour_texture') or '').replace('\\', '/')).stem[:-len('_CA')]
        if stem and stem.lower() not in known:
            print(f'WARNING: {car["id"]}: its rims WHEELS/Alloys/{stem}_CA.png are missing (choose others in the Content '
                  f'Manager, Rims and tyres)')


# the classic cars' wheel pictures in their own models (CARS/<team>/livery/<name>.png): the rim and the tyre side are one
# picture; in races their sidewall set (WHEELS/SideWalls/<car>_SideWall_Blur0-3) is drawn in its place
CLASSIC_WHEELS = {
    'Lotus72e': {'wheel': 'lotus72_wheel_1', 'wheel_normal': 'lotus72_wheel_n', 'tread': 'lotus72_tread',
                 'tread_normal': 'lotus72_tread_n'},
    'CooperClimax': {'wheel': 'cooperclimax_tyreside', 'badge': 'cooperwheelbadge', 'tread': 'cooperclimax_tred'},
    'RenaultRS01': {'wheel': 'renaultrs01_tyre_wall', 'wheel_normal': 'renaultrs01_tyre_wall_n',
                    'tread': 'renaultrs01_tyre_tred', 'tread_normal': 'renaultrs01_tyre_tred_n'},
    'HondaRA272': {'wheel_normal': 'hondara272_wheel_1_n', 'tread': 'lotustread', 'tread_normal': 'hondara272_tread_n'},
    'Lotus49c': {'wheel': 'lotus49c_wheel_ca', 'tread': 'lotus49c_tred_ca', 'tread_normal': 'lotus49c_tred_n'},
    'WilliamsFW18': {'wheel': 'williamsfw18_tyre_ca', 'wheel_normal': 'williamsfw18_tyre_n',
                     'tread': 'williamsfw18_tred_s', 'tread_normal': 'williamsfw18_tred_n'},
    'WilliamsFW06': {'wheel': 'williamsfw06_tyre_ca', 'wheel_normal': 'williamsfw06_tyre_n', 'rim': 'uber_alloy',
                     'tread': 'williamsfw06_tred_s', 'tread_normal': 'williamsfw06_tred_n'},
    'Alfa158': {'wheel': 'alfaromeo158_wheeltexture', 'wheel_normal': 'alfaromeo158_wheeltexture_n',
                'tread': 'alfaromeo158_tyretred_ca', 'tread_normal': 'alfaromeo158_tyretred_n'}}
NORMAL_NOTE = 'A normal map (bumps), green = up; an ordinary RGB one works'


def wheel_cards(team, roles, teams_roles):
    """The rim and tyre pictures of a team for the Content Manager (its wheel_roles; teams_roles: every team's):
    [{title, rel or None, shared: the other teams that use the file, note}]."""
    def shared(key, rel):
        return [t for t, r in teams_roles.items() if t != team and rel and r.get(key) == rel]

    def card(title, rel, note='', users=()):
        return {'title': title, 'rel': rel, 'note': note, 'shared': list(users)}
    out = []
    if team in CLASSIC_WHEELS:
        for n, rel in enumerate(roles.get('sidewall') or []):
            out.append(card('Wheel in races: rim and tyre side' if not n else f'Wheel in races, spinning ({n})', rel,
                            '' if not n else 'The higher the number, the faster the wheel turns'))
        own = {k: f'CARS/{team}/livery/{v}.png' for k, v in CLASSIC_WHEELS[team].items()}
        for key, title, note in (('wheel', "The car model's own wheel", 'The garage car; races draw the pictures above'),
                                 ('wheel_normal', 'Wheel normal map', NORMAL_NOTE), ('rim', 'Rim colour', ''),
                                 ('badge', 'Wheel nut badge', ''), ('tread', 'Tyre tread', ''),
                                 ('tread_normal', 'Tyre tread bump map', NORMAL_NOTE)):
            if key in own:
                out.append(card(title, own[key], note))
        return out
    for key, title, note in (('rim', 'Rim', ''), ('rim_blurred', 'Rim, spinning (blurred)', ''),
                             ('rim_normal', 'Rim normal map', 'Also used when spinning. ' + NORMAL_NOTE)):
        rel = roles.get(key)
        out.append(card(title, rel, note, shared(key, rel)))
    tread = {Path(f).stem.lower(): f for f in roles.get('tread') or []}
    for kind, word in (('dry', 'dry'), ('intermediate', 'inter'), ('wet', 'wet')):
        for end, title, note in (('ca', f'Tyre tread ({kind})', ''), ('n', f'Tyre tread bump map ({kind})', NORMAL_NOTE)):
            rel = next((f for s, f in tread.items() if s.endswith(f'_{word}_blur0_{end}')), None)
            spinning = sum(s.endswith(f'_{end}') and f'_{word}_blur' in s for s in tread) - 1
            if spinning > 0:
                note += ('. ' if note else '') + f'Spinning: Blur1-{spinning}, next to it'
            out.append(card(title, rel, note, shared('tread', roles.get('tread'))))
    return out


def tyre_makers(pack):
    """{maker name: sidewall prefix}: the game's two and the custom sets in the pack's WHEELS/SideWalls."""
    out = dict(TYRE_MAKERS)
    builtin = {p.lower() for p in TYRE_MAKERS.values()}
    # the classic cars' own sets are game files (template.json lists them), drawn on their wheels only
    m = Path(pack) / 'template.json'
    originals = {rel.lower() for rel in json.loads(m.read_text()).get('files', {})} if m.exists() else set()
    for f in sorted((Path(pack) / 'WHEELS' / 'SideWalls').glob('*_SideWall_Blur0.*')):
        prefix = f.stem[:-len('_Blur0')]
        if f'wheels/sidewalls/{f.stem}.png'.lower() in originals:
            continue
        if prefix.lower() not in builtin and f.suffix.lower() in ('.png', '.dds'):
            out.setdefault(prefix[:-len('_SideWall')], prefix)
    return out


def tyre_maker_of(car, makers):
    """The maker name of a car's sidewalls (its prefix when no maker has it), None when the car names none."""
    prefix = (car.get('tyre_sidewall_texture') or '').replace('\\', '/').split('/')[-1]
    return next((n for n, p in makers.items() if p.lower() == prefix.lower()), prefix or None)


def set_tyre_maker(car, makers, name):
    car['tyre_sidewall_texture'] = SIDEWALLS + makers[name]


def sidewall_files(pack, prefix):
    """The pack's PNGs of a sidewall set (Blur0 first)."""
    return sorted((Path(pack) / 'WHEELS' / 'SideWalls').glob(f'{prefix}_Blur?.png'))


def new_tyre_maker(pack, name, like='Bridgestone'):
    """Starts a custom maker: a copy of a maker's sidewall PNGs as WHEELS/SideWalls/<name>_SideWall_Blur0-3.png."""
    if not name or not all(c.isalnum() or c in '_-' for c in name):
        raise ValueError('tyre maker names: letters, digits, _ and - only')
    makers = tyre_makers(pack)
    if name.lower() in (n.lower() for n in makers):
        raise ValueError(f'tyre maker {name} exists already')
    src = Path(pack) / 'WHEELS' / 'SideWalls'
    made = []
    for n in range(SIDEWALL_LEVELS):
        f = src / f'{makers[like]}_Blur{n}.png'
        if not f.exists():
            raise ValueError(f'{f} is missing: create the pack again')
        made.append(src / f'{name}_SideWall_Blur{n}.png')
        made[-1].write_bytes(f.read_bytes())
    return made


def team_wheel_wad_dir(team):
    return f'models/wheels/{team.lower()}'


def team_wheel_fe_path(team):
    return f'Models/Wheels/{team}/Wheels_FE.sg'


def wheel_texture_png(pack, t):
    """The pack PNG a wheel model texture shows (rims, sidewalls, treads from WHEELS/), else None."""
    wdir = Path(pack) / 'WHEELS'
    if not wdir.is_dir():
        return None
    stem = tex_stem(t.path)
    stem = WHEEL_TEXTURE_ALIASES.get(stem, stem)
    return next((p for p in wdir.rglob('*.png') if p.stem.lower() == stem
                 and 'model' not in p.parts), None)


def team_wheel_texture_png(pack, ents, team, t):
    """The pack PNG a per-team wheel model texture shows: prefers the team's own rim/sidewall PNG from WHEELS/
    (via entities.json), falling back to wheel_texture_png."""
    stem = tex_stem(t.path)
    stem = WHEEL_TEXTURE_ALIASES.get(stem, stem)
    car = car_of(ents, team) if ents else None
    if car:
        def _rel_png(p):
            if not p:
                return None
            parts = p.replace('\\', '/').split('/')[3:]
            return (Path(pack) / 'WHEELS' / '/'.join(parts)).with_suffix('.png') if parts else None
        candidates = []
        if 'alloy' in stem or 'rim' in stem:
            colour = _rel_png(car.get('rim_colour_texture'))
            normal = _rel_png(car.get('rim_normal_texture'))
            if 'blur' in stem:
                if '_n' in stem and normal:
                    candidates.append(normal.with_name(normal.name.replace('_N.png', '_Blurred_N.png')))
                elif colour:
                    candidates.append(colour.with_name(colour.name.replace('_CA.png', '_Blurred_CA.png')))
            elif stem.endswith('_n') and normal:
                candidates.append(normal)
            elif colour:
                candidates.append(colour)
        elif 'sidewall' in stem and car.get('tyre_sidewall_texture'):
            sw = _rel_png(car.get('tyre_sidewall_texture') + '.x')
            if sw:
                suffix = stem[stem.rfind('_blur'):] if '_blur' in stem else '_blur0'
                candidates.append(sw.with_name(sw.stem + suffix.replace('_blur', '_Blur') + '.png'))
        for cand in candidates:
            if cand.exists():
                return cand
    return wheel_texture_png(pack, t)


def car_texture_png(livery, t):
    """The pack livery PNG of a car model texture (the embedded textures/... ones), else None."""
    f = livery / f'{tex_stem(t.path)}.png'
    return f if t.path.replace('\\', '/').lower().startswith('textures/') and f.exists() else None


def used_in(rel, targets, roles=None):
    """Where the game uses a pack file: 'race' (the car in races / time trials, or in-game textures), 'garage'
    (the garage / menu car), 'menus' (menu and loading screens)."""
    out = set()
    for archive, path, key in targets:
        lo = path.lower()
        if lo.endswith('carparts.sg'):
            out.add('race')
        elif lo.endswith('_fe.sg'):
            out.add('garage')
        elif lo.startswith(('frontend/', 'loading/')):
            out.add('menus')
        elif lo.startswith('animations/drivers/'):
            out.add('podium')
        elif archive == 'stream.wad':
            out.add('garage')
        else:
            out.add('race')
    if roles and rel in (roles.get('paint'), roles.get('specular')):
        out.add('garage')       # the garage model takes the race model's base paint (and its specular map)
    return sorted(out)


USED_IN_TEXT = {'race': 'in game (races, time trials)', 'garage': 'garage / menu car', 'menus': 'menus',
                'podium': 'podium'}


def _leave_with_parent():
    """Pool process start: ends the process when the one that started it is gone (the Content Manager's Cancel kills
    only that one; the workers would wait for their next job for ever)."""
    parent = multiprocessing.parent_process()
    threading.Thread(target=lambda: (parent.join(), os._exit(1)), daemon=True).start()


def process_pool():
    return concurrent.futures.ProcessPoolExecutor(initializer=_leave_with_parent)


class Game:
    def __init__(self, usrdir, cache=None):
        """cache: a build_cache.Cache that keeps the unpacked entries (LZSS in Python, ~0.5 s a car model)."""
        self.usrdir, self.cache = Path(usrdir), cache or build_cache.Cache()
        self.wads = {a: wad.Wad(self.usrdir / a) for a in ARCHIVES}
        names = [n.strip() for n in open(Path(__file__).with_name('wad_names.txt'), encoding='latin1') if n.strip()]
        self.names = list({wad.name_hash(n): n for n in reversed(names)}.values())   # one spelling per hash
        self.unpacked = {}      # (archive, path) -> data unpacked by preload, taken by scene()

    def preload(self, items, what):
        """Unpacks the compressed entries of [(archive, path)] on every core, for scene() and get() (the figures are
        ~190 MB of LZSS: half a minute on one core)."""
        jobs = []
        for archive, path in dict.fromkeys(items):
            e = self.wads[archive].by_hash.get(wad.name_hash(path))
            if e is not None and e[2] != e[3] and (archive, path) not in self.unpacked:
                if self.cache.folder is None or not self.cache.has(self.entry_key(archive, path)):
                    jobs.append((archive, path, e))
        if not jobs:
            return
        with process_pool() as pool:
            for i, data in enumerate(pool.map(unpack_entry, [(self.wads[a].path, e) for a, _, e in jobs])):
                self.unpacked[jobs[i][:2]] = data
                if self.cache.folder is not None:
                    self.cache.put(self.entry_key(*jobs[i][:2]), data)
                progress(i + 1, len(jobs), what)

    def get(self, archive, path):
        # the car models are read once per texture: keep them unpacked (LZSS in Python, ~0.5 s each)
        if path.lower().endswith('.sg'):
            return self.scene(archive, path).data if self.scene(archive, path) else None
        return self.unpack(archive, path)

    def unpack(self, archive, path):
        """The bytes of an archive entry (None: there is none), from preload or the cache when they have it."""
        data = self.unpacked.pop((archive, path), None)
        if data is not None:
            return data
        e = self.wads[archive].by_hash.get(wad.name_hash(path))
        if e is None or e[2] == e[3] or self.cache.folder is None:
            return self.wads[archive].get(path)
        return unpack_cached((self.cache, self.entry_key(archive, path), (self.wads[archive].path, e)))

    def entry_key(self, archive, path):
        return self.cache.key('entry', self.stored(archive, path))

    def stored(self, archive, path):
        """The bytes of an archive entry as they are in the archive (packed or not): enough to tell it apart."""
        _, offset, _, stored = self.wads[archive].by_hash[wad.name_hash(path)]
        with open(self.wads[archive].path, 'rb') as f:
            f.seek(offset)
            return f.read(stored)

    @functools.lru_cache(maxsize=None)
    def scene(self, archive, path):
        data = self.unpack(archive, path)
        try:
            return sg.SceneGraph(data) if data is not None else None
        except ValueError as e:      # the other mesh storage kind (some classic drivers' heads), not decoded
            print(f'{path}: skipped ({e})')
            return None

    def where(self, path):
        """Archives that have an entry of this path."""
        return [a for a in ARCHIVES if wad.name_hash(path) in self.wads[a].by_hash]

    def track_scenes(self):
        """The loose track scenes (USRDIR-relative, as the game names them), the racing lines left out."""
        return sorted(f.relative_to(self.usrdir).as_posix() for f in self.usrdir.glob('tracks/*/*.sg')
                      if not f.stem.lower().endswith('_racingline'))


def unpack_entry(job):
    """Game.preload worker: one archive entry, unpacked."""
    path, (_, offset, size, stored) = job
    with open(path, 'rb') as f:
        f.seek(offset)
        data = f.read(stored)
    return data if stored == size else wad.lzss_decode(data, size)


def garage_models(game, model):
    """The garage / menu models of a car: [(archive, wad path)]."""
    return [('stream.wad', n) for n in game.names
            if n.lower().startswith(f'models/{model.lower()}/') and n.lower().endswith('_fe.sg')
            and 'stream.wad' in game.where(n)]


def model_sources(game, team, model):
    """Team textures embedded in the race and garage models: {pack path: [(archive, wad path, texture key)]}."""
    out = {}
    models = [('offline.wad', f'Models/{model}/CarParts.sg')] + garage_models(game, model)
    for archive, path in models:
        data = game.get(archive, path)
        if data is None:
            continue
        for t in game.scene(archive, path).textures:
            if t.gtf is None or t.gtf.cube or not t.path.replace('\\', '/').lower().startswith('textures/'):
                continue
            stem = t.path.replace('\\', '/').split('/')[-1].rsplit('.', 1)[0].lower()
            out.setdefault(f'CARS/{team}/livery/{stem}.png', []).append((archive, path, stem))
    return out


def figure_sources(game, ents):
    """The drivers' garage and podium figure textures (face, hair, cap, eyes, teeth, overalls; one PNG for the same
    texture in both): {pack path: [(archive, wad path, texture key)]}."""
    game.preload([(a, p) for d in ents['drivers'] if d.get('abbreviation')
                  for a, p, _ in figure_models(d['abbreviation'])], 'reading the garage and podium figures')
    out = {}
    for d in ents['drivers']:
        if not d.get('abbreviation'):
            continue
        for archive, path, _ in figure_models(d['abbreviation']):
            s = game.scene(archive, path)
            for t in s.textures if s else []:
                if t.gtf is not None and not t.gtf.cube:
                    out.setdefault(f'DRIVERS/{d["id"]}/figure/{tex_stem(t.path)}.png', []).append(
                        (archive, path, tex_stem(t.path)))
    return out


def car_model_stem(team, lod):
    """Pack path (no extension) of a team's car model file of one detail level: CARS/Honda/model/Honda(_lod1)."""
    return f'CARS/{team}/model/{team}' + ('' if lod == 'lod0' else f'_{lod}')


def car_model_jobs(game, pack, team, model, models_written, lods):
    """Writes the car model OBJs of the given detail levels (lod0 the close car, lod1 / lod2 the far ones) and
    returns their glTF jobs, to run once the livery PNGs exist."""
    jobs, target = [], ('offline.wad', f'Models/{model}/CarParts.sg')
    (pack / 'CARS' / team / 'model').mkdir(parents=True, exist_ok=True)
    have = {n.name for n, _, depth, _ in game.scene(*target).walk() if depth == 2}    # the classics: lod0 only
    for lod in (lod for lod in lods if lod in have):
        stem = car_model_stem(team, lod)
        sg.cmd_obj(game.scene(*target), pack / f'{stem}.obj', {lod})
        models_written[f'{stem}.obj'] = list(target)
        jobs.append((target, f'{stem}.glb', {lod}, functools.partial(car_texture_png, pack / 'CARS' / team / 'livery')))
    return jobs


def write_reference_models(game, pack, jobs):
    """Runs glTF jobs of models build does not import: {pack path: sha1} (build says so when one is edited)."""
    out = {}
    for (archive, path), rel, only, texture_file in jobs:
        (pack / rel).parent.mkdir(parents=True, exist_ok=True)
        sg.cmd_gltf(game.scene(archive, path), pack / rel, only, texture_file=texture_file)
        out[rel] = sha1(pack / rel)
    return out


def figure_model_jobs(game, pack, ents):
    """The figure models' glTF jobs (reference for painting: build does not import them), to run once the figure
    PNGs exist: [((archive, wad path), pack path, None, texture file function)]."""
    jobs = []
    for d in ents['drivers']:
        for archive, path, stem in figure_models(d['abbreviation']) if d.get('abbreviation') else []:
            if game.scene(archive, path) is not None:
                jobs.append(((archive, path), f'DRIVERS/{d["id"]}/model/{stem}.glb', None,
                             functools.partial(steering_texture_png, pack / 'DRIVERS' / d['id'] / 'figure')))
    return jobs


def player_helmet_sources(game):
    """The player profile's helmet designs: {helmet pack path: [(archive, wad path, None)]}."""
    out = {}
    for n in game.names:
        parts = n.replace('\\', '/')[:-4].split('/')
        if n.lower().endswith('.gtf') and len(parts) == 5 and [x.lower() for x in parts[:2]] == ['drivers', 'players']:
            for archive in game.where(n):
                out.setdefault(f'{parts[2]}/{parts[4]}.png', []).append((archive, n, None))
    return out


def standalone_sources(game, ents):
    """Stand-alone textures with known paths (not the player helmets): {pack path: [(archive, wad path, None)]}."""
    drivers = {r['id'].lower(): r['id'] for r in ents['drivers']}
    teams = {t.lower(): t for t in TEAMS}
    teams.update({r['id'].lower(): r['id'] for r in ents['teams'] if r['id'] in TEAMS})
    countries = {r['id'].lower(): r['id'] for r in ents['countries']}
    swaps = {}          # file name prefix -> team (driver branding swaps)
    for team, model in TEAMS.items():
        swaps[model.lower() + '_'] = team
    out = {}
    for n in game.names:
        lo = n.lower().replace('\\', '/')
        if not lo.endswith('.gtf'):
            continue
        parts = lo[:-4].split('/')
        orig = n.replace('\\', '/')[:-4].split('/')
        rel = None
        if unused_texture(lo):
            continue
        if lo.startswith('models/textureswaps/wheels/'):
            rel = 'WHEELS/' + '/'.join(orig[3:])
        elif lo == 'animations/driver/lcddisplaysource.gtf':
            rel = 'STEERING/LCDDisplaySource'
        elif parts[0] == 'drivers' and len(parts) > 2 and parts[1] in drivers:
            rel = f'DRIVERS/{drivers[parts[1]]}/' + '/'.join(orig[2:])
        elif parts[0] == 'teams' and len(parts) > 3 and parts[2] == 'pitcrew' and parts[1] in teams:
            rel = f'CREW/{teams[parts[1]]}/' + '/'.join(orig[3:])
        elif parts[0] == 'teams' and len(parts) > 2 and parts[1] in teams:
            rel = f'CARS/{teams[parts[1]]}/driver/' + '/'.join(orig[2:])
        elif parts[-1].startswith(tuple(swaps)) and ('textureswaps' in parts or parts[0] == 'effects'):
            team = next(t for p, t in swaps.items() if parts[-1].startswith(p))
            rel = f'CARS/{team}/livery/{parts[-1]}'
        elif lo.startswith('frontend/textures/teamlogos/big/') and parts[-1] in teams:
            rel = f'CARS/{teams[parts[-1]]}/ui/TeamLogo_Big'
        elif lo.startswith('frontend/textures/prerace/drivers/') and parts[-1] in drivers:
            rel = f'DRIVERS/{drivers[parts[-1]]}/ui/PreRace'
        elif lo.startswith('frontend/textures/prerace/driver_select/'):
            x = parts[-1]
            rel = f'DRIVERS/{drivers[x]}/ui/DriverSelect' if x in drivers else \
                f'CARS/{teams[x]}/ui/DriverSelect' if x in teams else \
                f'COUNTRIES/{countries.get(x, orig[-1])}/DriverSelect'
        elif lo.startswith('frontend/textures/profile/flags/'):
            rel = f'COUNTRIES/{countries.get(parts[-1], orig[-1])}/Flag'
        elif lo.startswith(UI_PREFIXES):
            rel = 'UI/' + '/'.join(parts[:-1] + orig[-1:])     # the game spells folders both ways (FrontEnd)
        if rel is None:
            continue
        for archive in game.where(n):
            out.setdefault(rel + '.png', []).append((archive, n, None))
    return out


def write_upright_png(job):
    """(GTF bytes, png path): the texture's top mip level as an upright PNG (the game stores textures upside down)."""
    raw, png = job
    t = gtf.Gtf(raw)
    Path(png).parent.mkdir(parents=True, exist_ok=True)
    w, h, px = gtf.decode_level(t, 0)
    gtf.write_png(png, w, h, gtf.flip_rows(w, h, px))


def pack_option(pack, section, key, default=''):
    """A value of the pack's pack.ini."""
    ini = configparser.ConfigParser(interpolation=None)
    try:
        ini.read(Path(pack) / 'pack.ini', encoding='utf-8')
    except configparser.Error:
        return default
    return ini.get(section, key, fallback=default)


def car_level(rel):
    """The branch of the car model a car's model file is about: lod0-2 or damage."""
    end = Path(rel).stem.rsplit('_', 1)[-1]
    return end if end in CAR_LEVELS[1:] else 'lod0'


def model_scope(rel):
    """The node names a model file was exported with (sg --only), for remove_missing: True = the whole model."""
    p = Path(rel)
    if p.parts[0] == 'CARS':
        return car_damage.SCOPE if car_level(rel) == 'damage' else {car_level(rel)}
    for _, _, stem, only in WHEEL_MODELS:
        if rel.rsplit('.', 1)[0] == stem:
            return set(only) if only else True
    return True


def group_of(rel):
    """Folder of the pack the built files of an editable file go to (CARS/Honda, DRIVERS/jbutton, UI, Player05)."""
    p = Path(rel).parts
    return p[0] if p[0] == 'UI' or len(p) < 3 else f'{p[0]}/{p[1]}'


def cmd_template(usrdir, pack, models):
    game = Game(usrdir)
    pack = Path(pack)
    if (pack / 'template.json').exists():
        raise SystemExit(f'{pack} already has a template; delete it first')
    ents = entities.export(entities.parse(game.get('offline.wad', 'entities.bin')))
    log(f'Database: {len(ents["drivers"])} drivers, {len(ents["teams"])} teams, {len(ents["cars"])} cars')
    sources, models_written, team_roles, gltf_jobs, reflections = {}, {}, {}, [], set()
    for i, (team, model) in enumerate(TEAMS.items()):
        progress(i, len(TEAMS), f'reading the {team} car models')
        if game.get('offline.wad', f'Models/{model}/CarParts.sg') is None:
            log(f'{team}: no race model, skipped')
            continue
        found = model_sources(game, team, model)
        for rel, targets in found.items():
            sources.setdefault(rel, []).extend(targets)
        team_roles[team] = livery_roles(game, team, model)
        reflections |= reflection_maps(game, team, model)
        log(f'{team}: {len(found)} car textures (race model' +
            (', garage model' if garage_models(game, model) else '') + ')' +
            ''.join(f', {k} {Path(v).name}' for k, v in team_roles[team].items() if '_lod' not in k))
        if models:
            gltf_jobs += car_model_jobs(game, pack, team, model, models_written, CAR_LODS)
    progress(len(TEAMS), len(TEAMS), 'car models read')
    found = standalone_sources(game, ents)
    for rel, targets in found.items():
        sources.setdefault(rel, []).extend(targets)
    log(f'{len(found)} other textures with known names (drivers, helmets, crew, wheels, menus)')
    found = figure_sources(game, ents)
    for rel, targets in found.items():
        sources.setdefault(rel, []).extend(targets)
    log(f'{len(found)} garage and podium figure textures (faces, overalls, caps)')
    for team in team_roles:
        team_roles[team].update(wheel_roles(ents, team, sources))
    if models:
        log('Helmet shapes: exporting OBJ models')
        # helmet shapes, shared by the drivers (entities.json: helmet_model, helmet_vent); the paint is per driver
        for archive, path in HELMET_MODELS:
            if game.scene(archive, path) is None:
                continue
            stem = helmet_stem(path)
            rel = f'HELMETS/{stem}/{stem}.obj'
            (pack / rel).parent.mkdir(parents=True, exist_ok=True)
            sg.cmd_obj(game.scene(archive, path), pack / rel)
            models_written[rel] = [archive, path]
            gltf_jobs.append(((archive, path), rel[:-4] + '.glb', None, None))
        log('Tyres: exporting the wheel models')
        gltf_jobs += wheel_model_jobs(game, pack, models_written)
        log('Steering wheels: exporting the models')
        gltf_jobs += steering_model_jobs(game, pack, models_written)
    figure_jobs = figure_model_jobs(game, pack, ents) if models else []
    found = steering_sources(game)
    for rel, targets in found.items():
        sources.setdefault(rel, []).extend(targets)
    log(f'{len(found)} steering wheel textures')
    manifest = {'files': {}, 'built': [], 'teams': team_roles, 'specular_maps': True}
    write_images(pack, sources, game, manifest)
    log(f'{write_garage(game, pack, manifest)} pit garage pictures (team parts of the shared garage sheets)')
    log(f'{write_map_icons(game, pack, manifest)} track map dots (team parts of the HUD map dot sheet)')
    if gltf_jobs:
        log('Exporting glTF models (both UV sets, for Blender)')
    # the glTF files use the pack's PNGs themselves: written after them
    for (archive, path), rel, only, texture_file in gltf_jobs:
        sg.cmd_gltf(game.scene(archive, path), pack / rel, only, texture_file=texture_file)
        models_written[rel] = [archive, path]
    manifest['models'] = {rel: {'sha1': sha1(pack / rel), 'target': t} for rel, t in models_written.items()}
    if figure_jobs:
        log('Exporting the garage and podium figures (glTF, for reference)')
        manifest['reference_models'] = write_reference_models(game, pack, figure_jobs)
    for rel, info in manifest['files'].items():
        team = Path(rel).parts[1] if rel.startswith('CARS/') else None
        info['used_in'] = used_in(rel, info['targets'], team_roles.get(team))
    log(f'{write_reflection_masks(pack, manifest, reflections)} reflection masks (greyscale copies of the alpha)')
    log(f'{write_new_reflection_masks(game, pack, manifest)} new reflection masks (liveries without a reflection map)')
    log('Database files: entities.json, dynamics.json, points.txt, grid.txt, driver_positions.json')
    db = pack / 'DATABASE'
    db.mkdir(parents=True, exist_ok=True)
    grid_defaults(ents)
    write_grid(pack, ents)
    (db / 'entities.json').write_text(json.dumps(ents, indent=1, ensure_ascii=False), encoding='utf-8', newline='\n')
    manifest['database'] = sha1(db / 'entities.json')
    dyn = dynamics.export(dynamics.parse(game.get('offline.wad', 'dynamics.bin')))
    (db / 'dynamics.json').write_text(json.dumps(dyn, indent=1), encoding='utf-8', newline='\n')
    manifest['dynamics'] = sha1(db / 'dynamics.json')
    if not (db / 'points.txt').exists():
        (db / 'points.txt').write_text(POINTS_TXT, encoding='utf-8', newline='\n')
    (pack / DRIVER_POSITIONS).write_text(json.dumps(game_driver_positions(game), indent=1), encoding='utf-8', newline='\n')
    finish_template(pack, manifest)


def cmd_helmets(usrdir, pack):
    game = Game(usrdir)
    pack = Path(pack)
    if (pack / 'template.json').exists():
        raise SystemExit(f'{pack} already has a template; delete it first')
    manifest = {'files': {}, 'built': []}
    write_images(pack, player_helmet_sources(game), game, manifest)
    for rel, info in manifest['files'].items():
        info['used_in'] = used_in(rel, info['targets'])
    finish_template(pack, manifest)


def write_images(pack, sources, game, manifest):
    """Writes every source texture as an upright PNG and records it in the manifest."""
    jobs = []
    items = sorted(sources.items())
    for i, (rel, targets) in enumerate(items):
        if i % 50 == 0:
            progress(i, len(items), 'extracting textures from the game files')
        archive, path, key = targets[0]
        try:
            if key:
                tex = sg.find_texture(game.scene(archive, path), key)
                raw = game.scene(archive, path).data[tex.gtf_at:tex.gtf_end]
            else:
                raw = game.get(archive, path)
            if gtf.Gtf(raw).cube:
                continue
        except ValueError:
            continue        # a format gtf.py does not handle
        jobs.append((raw, str(pack / rel)))
    log(f'Decoding {len(jobs)} textures to PNG')
    # decoding is pure Python: one process per core
    with process_pool() as pool:
        for i, _ in enumerate(pool.map(write_upright_png, jobs, chunksize=4)):
            if i % 10 == 0 or i + 1 == len(jobs):
                progress(i + 1, len(jobs), f'writing PNG {Path(jobs[i][1]).relative_to(pack).as_posix()}')
    for rel, targets in sorted(sources.items()):
        if (pack / rel).exists():
            manifest['files'][rel] = {'sha1': sha1(pack / rel), 'targets': targets}


def wheel_model_jobs(game, pack, models_written):
    """Writes the wheel model OBJs (shared by every car; the rims, sidewalls and treads are the WHEELS/ textures
    each car names) and returns their glTF jobs, to run once the WHEELS PNGs exist."""
    jobs = []
    for archive, path, stem, only in WHEEL_MODELS:
        if game.scene(archive, path) is None:
            continue
        (pack / stem).parent.mkdir(parents=True, exist_ok=True)
        sg.cmd_obj(game.scene(archive, path), pack / f'{stem}.obj', only)
        models_written[f'{stem}.obj'] = [archive, path]
        jobs.append(((archive, path), f'{stem}.glb', only, functools.partial(wheel_texture_png, pack)))
    return jobs


def steering_sources(game):
    """Textures embedded in the steering wheel and dash models (not the display layout, which the game replaces):
    {pack path: [(archive, wad path, texture key)]}."""
    out = {}
    for team, models in STEERING_MODELS.items():
        for archive, path, _ in models:
            s = game.scene(archive, path)
            for t in s.textures if s else []:
                stem = tex_stem(t.path)
                if t.gtf is None or t.gtf.cube or stem == SW_DISPLAY:
                    continue
                out.setdefault(f'STEERING/{team}/{stem}.png', []).append((archive, path, stem))
    return out


def steering_model_jobs(game, pack, models_written):
    """Writes the steering wheel / dash model OBJs and returns their glTF jobs (to run once the STEERING PNGs
    exist; the display layout is written next to the glTF as its own PNG)."""
    jobs = []
    for team, models in STEERING_MODELS.items():
        for archive, path, stem in models:
            if game.scene(archive, path) is None:
                continue
            rel = f'STEERING/{team}/model/{stem}'
            (pack / rel).parent.mkdir(parents=True, exist_ok=True)
            sg.cmd_obj(game.scene(archive, path), pack / f'{rel}.obj')
            models_written[f'{rel}.obj'] = [archive, path]
            jobs.append(((archive, path), f'{rel}.glb', None, functools.partial(steering_texture_png, pack / 'STEERING' / team)))
    return jobs


def steering_texture_png(folder, t):
    f = folder / f'{tex_stem(t.path)}.png'
    return f if f.exists() else None


def cmd_steering(usrdir, pack, models):
    """Adds STEERING/ (textures, and with models the 3D models) to a season pack made before it; files already in
    the pack are kept."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    sources = {rel: t for rel, t in steering_sources(game).items() if rel not in manifest['files']}
    sources.update({rel: t for rel, t in standalone_sources(game, read_entities(
        pack / 'DATABASE' / 'entities.json')).items()
        if rel.startswith('STEERING/') and rel not in manifest['files']})
    if sources:
        write_images(pack, sources, game, manifest)
        log(f'{len(sources)} steering wheel textures added')
    known = manifest.setdefault('models', {})
    if models:
        if any(rel.startswith('STEERING/') for rel in known):
            log('the steering wheel models are in the pack already')
        else:
            written = {}
            for (archive, path), rel, only, texture_file in steering_model_jobs(game, pack, written):
                sg.cmd_gltf(game.scene(archive, path), pack / rel, only, texture_file=texture_file)
                written[rel] = [archive, path]
            for rel, t in written.items():
                known[rel] = {'sha1': sha1(pack / rel), 'target': t}
            log(f'{len(written)} steering wheel model files written')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def cmd_wheeltextures(usrdir, pack):
    """Adds the WHEELS/ textures a season pack made before their names were known lacks (the classic cars' tyre
    sidewalls); files already in the pack are kept."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    ents = read_entities(pack / 'DATABASE' / 'entities.json')
    sources = {rel: t for rel, t in standalone_sources(game, ents).items()
               if rel.startswith('WHEELS/') and rel not in manifest['files'] and not (pack / rel).exists()}
    if sources:
        write_images(pack, sources, game, manifest)
        for rel in sources:
            if rel in manifest['files']:
                manifest['files'][rel]['used_in'] = used_in(rel, manifest['files'][rel]['targets'], None)
    for team, roles in manifest['teams'].items():
        roles.update(wheel_roles(ents, team, manifest['files']))
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
    log(f'{len(sources)} wheel textures added')


def cmd_carlods(usrdir, pack):
    """Adds the car model files a season pack lacks (the lod1 / lod2 ones of packs made before them; all of them in a
    pack made without --models); files already there are kept."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    known = manifest.setdefault('models', {})
    written = {}
    for team, model in TEAMS.items():
        lods = [lod for lod in CAR_LODS if not any((pack / f'{car_model_stem(team, lod)}{ext}').exists()
                                                    for ext in ('.obj', '.glb'))]
        if lods and game.scene('offline.wad', f'Models/{model}/CarParts.sg') is not None:
            jobs = car_model_jobs(game, pack, team, model, written, lods)
            for target, rel, only, texture_file in jobs:
                sg.cmd_gltf(game.scene(*target), pack / rel, only, texture_file=texture_file)
                written[rel] = list(target)
            if jobs:
                log(f'{team}: {", ".join(sorted(next(iter(j[2])) for j in jobs))} written')
    for rel, t in written.items():
        known[rel] = {'sha1': sha1(pack / rel), 'target': t}
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def cmd_genlods(usrdir, pack, team):
    """Makes a team's lod1 / lod2 / damage model files from its edited close-up one (car_lods.generate): the .glb when
    it is edited, else the .obj, as build picks them. Files of the same detail levels that this did not write itself (made
    by hand, or edited since) are moved to CARS/<team>/model/old_lods/."""
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if team not in TEAMS:
        raise SystemExit(f'{team}: no such car')
    game = Game(usrdir)
    scene = game.scene('offline.wad', f'Models/{TEAMS[team]}/CarParts.sg')
    if scene is None or not any(n.name == 'lod1' for n, _, depth, _ in scene.walk() if depth == 2):
        raise SystemExit(f'{team}: this car has no low-detail models in the game')
    known, made = manifest.get('models', {}), manifest.setdefault('generated_lods', {})
    stem = pack / car_model_stem(team, 'lod0')

    def edited(path):
        rel = path.relative_to(pack).as_posix()
        return path.exists() and sha1(path) != known.get(rel, {}).get('sha1')
    source = next((f for f in (stem.with_name(f'{team}.glb'), stem.with_name(f'{team}.obj')) if edited(f)), None)
    if source is None:
        raise SystemExit(f'{team}: its close-up model is not edited (model/{team}.obj or .glb): the original LODs of '
                         f'the game fit it')
    print(f'{team}: LODs and damage from {source.name}')
    old = stem.parent / 'old_lods'

    def put_away(path):
        rel = path.relative_to(pack).as_posix()
        if not path.exists() or sha1(path) == made.get(rel):
            return
        old.mkdir(exist_ok=True)
        n, dst = 1, old / path.name
        while dst.exists():
            n += 1
            dst = old / f'{path.stem}_{n}{path.suffix}'
        path.replace(dst)
        print(f'  {rel}: the old one is in {dst.relative_to(pack).as_posix()}')

    def setup(paths):
        for path in paths:
            if edited(path):
                put_away(path)
        # an edited .glb goes before the .obj in build: one of an earlier LOD would win over the new files
        for lod in CAR_LEVELS[1:]:
            other = stem.with_name(f'{team}_{lod}.glb')
            if source.suffix == '.obj' and edited(other):
                put_away(other)
                if other.exists():      # (one this made itself: nothing to keep)
                    other.unlink()
    remove = pack_option(pack, 'build', 'remove_deleted_parts', '0').strip() == '1'
    try:
        written = car_lods.generate(source, stem, scene, pack / 'CARS' / team / 'livery', not remove, setup, progress)
    except ValueError as e:
        raise SystemExit(str(e))
    for path in written:
        made[path.relative_to(pack).as_posix()] = sha1(path)
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def cmd_figures(usrdir, pack, models):
    """Adds the garage and podium figure textures (DRIVERS/<id>/figure/, and with models the figures as glTF) to a
    season pack made before them; files already in the pack are kept."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    # the figures are found by the original abbreviations (the pack's own may be renamed ones)
    ents = entities.export(entities.parse(game.get('offline.wad', 'entities.bin')))
    sources = {rel: t for rel, t in figure_sources(game, ents).items() if rel not in manifest['files']}
    if sources:
        # pictures put in the pack by hand under a game texture's name are kept: the template gets the original's
        # sha1 (decoded aside), so build takes them as edited
        kept = {rel: t for rel, t in sources.items() if (pack / rel).exists()}
        if len(kept) < len(sources):
            write_images(pack, {rel: t for rel, t in sources.items() if rel not in kept}, game, manifest)
        if kept:
            with tempfile.TemporaryDirectory() as tmp:
                write_images(Path(tmp), kept, game, manifest)
            log(f'{len(kept)} figure textures already in the pack kept: ' + ', '.join(sorted(kept)))
        for rel in sources:
            if rel in manifest['files']:
                manifest['files'][rel]['used_in'] = used_in(rel, manifest['files'][rel]['targets'])
        log(f'{len(sources)} garage and podium figure textures added')
    if models:
        refs = manifest.setdefault('reference_models', {})
        jobs = [j for j in figure_model_jobs(game, pack, ents) if not (pack / j[1]).exists()]
        refs.update(write_reference_models(game, pack, jobs))
        log(f'{len(jobs)} figure models written')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def cmd_wheelmodels(usrdir, pack):
    """Adds the tyre models to a season pack made without --models (an edited copy already there is kept)."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    known = manifest.setdefault('models', {})
    edited = [s for _, _, s, _ in WHEEL_MODELS for ext in ('.obj', '.glb')
              if (pack / f'{s}{ext}').exists() and sha1(pack / f'{s}{ext}') != known.get(f'{s}{ext}', {}).get('sha1')]
    if edited:
        raise SystemExit(f'{pack}: {", ".join(sorted(set(edited)))} edited already: not exported again '
                         f'(move the files away to export the originals)')
    written = {}
    for (archive, path), rel, only, texture_file in wheel_model_jobs(game, pack, written):
        sg.cmd_gltf(game.scene(archive, path), pack / rel, only, texture_file=texture_file)
        written[rel] = [archive, path]
    for rel, t in written.items():
        known[rel] = {'sha1': sha1(pack / rel), 'target': t}
        print(f'{pack / rel}: written')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def cmd_cargeometry(usrdir, pack):
    """Writes a starter DATABASE/car_geometry.json for all 2006 teams (refuses to overwrite an existing file)."""
    _ = usrdir
    pack = Path(pack)
    tmpl_path = pack / 'template.json'
    if not tmpl_path.exists():
        raise SystemExit(f'{pack}: not a season pack (no template.json)')
    manifest = json.loads(tmpl_path.read_text(encoding='utf-8'))
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    out = pack / car_geometry.CAR_GEOMETRY_JSON
    if out.exists():
        raise SystemExit(f'{out} already exists; edit it directly (or delete it to regenerate defaults)')
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(car_geometry.starter_json(WHEEL_TEAMS), indent=1), encoding='utf-8', newline='\n')
    print(f'{out}: starter car geometry written for {len(WHEEL_TEAMS)} teams')


def build_car_geometry(game, pack, outputs, selected):
    """Applies DATABASE/car_geometry.json shifts and custom front suspension kinematics to
    AttachPoints.sg, CarParts.skel/.sgskel, Suspension*.anim, and <Model>_fe.sg (composing on
    top of outputs already produced for AttachPoints.sg and *_fe.sg).
    Returns {team: entry} for all teams with active geometry, suspension, or inertia overrides."""
    geom = car_geometry.load_car_geometry(pack)
    active = {}
    for team, entry in geom.items():
        if team not in WHEEL_TEAMS or not car_geometry.has_geom_edit(entry):
            continue
        active[team] = entry
        spatial = car_geometry.has_spatial_edit(entry)
        has_susp = car_geometry.has_suspension_edit(entry)
        if not (spatial or has_susp):
            continue
        if not (selected(f'CARS/{team}') or selected(car_geometry.CAR_GEOMETRY_JSON) or selected('DATABASE')):
            continue
        model = TEAMS[team]
        dx_f, dz_f, dx_r, dz_r = car_geometry.team_deltas(entry)
        shift_rear = bool(entry.get('shift_rear_aero', False))
        susp_cfg = entry.get('suspension') if has_susp else None
        pivots = {}
        # 1. AttachPoints.sg (only when wheelbase/track shifted; compose on top of driver_positions output)
        if spatial:
            ap = attach_points(game, model)
            if ap:
                ap_rel = f'CARS/{team}/{ap[0]}/{ap[1]}'
                ap_base = outputs.get(ap_rel) or game.get(*ap)
                outputs[ap_rel] = car_geometry.patch_attach_points(ap_base, dx_f, dz_f, dx_r, dz_r, shift_rear)
        # 2. Suspension{FL,FR,RL,RR}.anim (compute FL/FR pivot overrides for skel/sgskel/_fe.sg)
        for tag, side, dx, dz in (
            ('FL', 'fl', dx_f, dz_f),
            ('FR', 'fr', -dx_f, dz_f),
            ('RL', 'rl', dx_r, dz_r),
            ('RR', 'rr', -dx_r, dz_r),
        ):
            wpath = f'Models/{model}/Suspension{tag}.anim'
            raw = game.get('offline.wad', wpath)
            if raw is None:
                continue
            if side in ('fl', 'fr') and susp_cfg:
                anim_bytes, pv = car_geometry.patch_suspension_anim(raw, side, dx, dz, susp_cfg=susp_cfg)
                pivots.update(pv)
                outputs[f'CARS/{team}/offline.wad/{wpath}'] = anim_bytes
            elif spatial:
                outputs[f'CARS/{team}/offline.wad/{wpath}'] = car_geometry.patch_suspension_anim(raw, side, dx, dz)
        # 3. CarParts.skel & CarParts.sgskel (apply shift first, then absolute suspension pivots if any)
        if spatial or pivots:
            for ext, shift_fn, set_fn in (
                ('.skel', car_geometry.patch_skel, car_geometry.set_skel_positions),
                ('.sgskel', car_geometry.patch_sgskel, car_geometry.set_sg_transform_positions),
            ):
                wpath = f'Models/{model}/CarParts{ext}'
                raw = game.get('offline.wad', wpath)
                if raw is not None:
                    buf = shift_fn(raw, dx_f, dz_f, dx_r, dz_r, shift_rear) if spatial else raw
                    if pivots:
                        buf = set_fn(buf, pivots)
                    outputs[f'CARS/{team}/offline.wad/{wpath}'] = buf
        # 4. Garage model <Model>_fe.sg (compose on top of livery/mesh output if present)
        if spatial or pivots:
            for fe_arch, fe_path in garage_models(game, model):
                fe_rel = f'CARS/{team}/{fe_arch}/{fe_path}'
                fe_base = outputs.get(fe_rel) or game.get(fe_arch, fe_path)
                if fe_base is not None:
                    buf = car_geometry.patch_garage_model(fe_base, dx_f, dz_f, dx_r, dz_r, shift_rear) if spatial else fe_base
                    if pivots:
                        buf = car_geometry.set_sg_transform_positions(buf, pivots)
                    outputs[fe_rel] = buf
        wb_cm = float(entry.get('front_z_cm', 0.0) or 0.0) - float(entry.get('rear_z_cm', 0.0) or 0.0)
        parts_msg = []
        if spatial:
            parts_msg.append(f'wheelbase {wb_cm:+g} cm, F-track {float(entry.get("front_track_cm", 0.0) or 0.0):+g} cm, '
                             f'R-track {float(entry.get("rear_track_cm", 0.0) or 0.0):+g} cm')
        if shift_rear:
            parts_msg.append('rear aero shifted')
        if pivots:
            parts_msg.append(f'{len(pivots)} custom suspension pivot(s)')
        elif has_susp:
            parts_msg.append('suspension travel updated')
        print(f'{team}: car geometry (' + ', '.join(parts_msg) + ')')
    return active


def cmd_teamwheels(usrdir, pack, target='all'):
    """Exports per-team wheel models (Wheels.{obj,glb}, Wheels_Garage.{obj,glb}) into CARS/<team>/wheels/."""
    game = Game(usrdir)
    pack = Path(pack)
    tmpl_path = pack / 'template.json'
    manifest = json.loads(tmpl_path.read_text(encoding='utf-8'))
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    by_lower = {t.lower(): t for t in WHEEL_TEAMS}
    if target.lower() == 'all':
        teams = list(WHEEL_TEAMS)
    else:
        teams = []
        for tok in target.split(','):
            key = tok.strip().lower()
            if not key:
                continue
            if key not in by_lower:
                raise SystemExit(
                    f'{tok.strip()}: not a 2006 team with external wheels '
                    f'(valid: {", ".join(WHEEL_TEAMS)}, or all)'
                )
            if by_lower[key] not in teams:
                teams.append(by_lower[key])
        if not teams:
            raise SystemExit(f'no valid teams specified (valid: {", ".join(WHEEL_TEAMS)}, or all)')
    db = pack / 'DATABASE' / 'entities.json'
    ents = read_entities(db) if db.exists() else entities.export(entities.parse(game.get('offline.wad', 'entities.bin')))
    tracked = manifest.setdefault('team_wheels', {})
    edited = []
    for team in teams:
        for _, _, _, stem, _ in TEAM_WHEEL_SLOTS:
            for ext in ('.obj', '.glb'):
                rel = f'CARS/{team}/wheels/{stem}{ext}'
                p = pack / rel
                if p.exists() and rel in tracked and sha1(p) != tracked[rel]['sha1']:
                    edited.append(rel)
    if edited:
        raise SystemExit(f'{pack}: {", ".join(edited)} edited already: not exported again '
                         f'(move the files away to export the originals)')
    for team in teams:
        tex_fn = functools.partial(team_wheel_texture_png, pack, ents, team)
        for kind, archive, path, stem, only in TEAM_WHEEL_SLOTS:
            scene = game.scene(archive, path)
            if scene is None:
                continue
            base = pack / f'CARS/{team}/wheels/{stem}'
            base.parent.mkdir(parents=True, exist_ok=True)
            sg.cmd_obj(scene, base.with_suffix('.obj'), only)
            sg.cmd_gltf(scene, base.with_suffix('.glb'), only, texture_file=tex_fn)
            for ext in ('.obj', '.glb'):
                rel = f'CARS/{team}/wheels/{stem}{ext}'
                tracked[rel] = {'sha1': sha1(pack / rel), 'kind': kind, 'team': team}
                print(f'{pack / rel}: written')
    tmpl_path.write_text(json.dumps(manifest, indent=1), newline='\n')


def build_team_wheels(game, pack, manifest, outputs, selected, remove):
    """Builds edited per-team wheel models from CARS/<team>/wheels/ into CARS/<team>/offline.wad/... and
    CARS/<team>/stream.wad/..., returning {team: {'race': bool, 'garage': bool}} of active overrides."""
    tracked = manifest.get('team_wheels', {})
    active = {}
    for team in WHEEL_TEAMS:
        flags = {'race': False, 'garage': False}
        wdir_rel = f'CARS/{team}/wheels'
        for kind, src_archive, src_path, stem, only in TEAM_WHEEL_SLOTS:
            if kind == 'race':
                out_sg = f'CARS/{team}/offline.wad/{team_wheel_wad_dir(team)}/wheels.sg'
            else:
                out_sg = f'CARS/{team}/stream.wad/{team_wheel_fe_path(team)}'
            if not selected(wdir_rel):
                flags[kind] = (pack / out_sg).exists()
                continue
            chosen = None
            for ext in ('.glb', '.obj'):
                rel = f'{wdir_rel}/{stem}{ext}'
                p = pack / rel
                if not p.exists():
                    continue
                info = tracked.get(rel)
                if info is None or sha1(p) != info.get('sha1'):
                    chosen = (rel, p, info is None)
                    break
            if chosen is None:
                continue
            rel, p, untracked = chosen
            print(f'{rel}: ' + ('not in template.json (team_wheels): imported' if untracked else 'changed'))
            base = game.get(src_archive, src_path)
            if rel.endswith('.glb'):
                src_bytes = p.read_bytes()
                load = lambda data, **kw: sg.import_gltf(data, src_bytes, base_dir=p.parent, **kw)  # noqa: E731
            else:
                src_text = p.read_text(encoding='utf-8', errors='replace')
                for png, w, h, level in sg.missing_specular_maps(src_text, p.parent):
                    gtf.write_png(png, w, h, bytes((level, level, level, 255)) * (w * h))
                    print(f'  {png.relative_to(pack).as_posix()}: made (flat specular map of {png.stem[:-2]}, paint it)')
                load = lambda data, **kw: sg.import_obj(data, src_text, base_dir=p.parent, **kw)  # noqa: E731
            scope = (set(only) if only else True) if remove else None
            built_sg = load(base, log=lambda m: print('  ' + m), remove_missing=scope, simple=None)
            outputs[out_sg] = built_sg
            if kind == 'race':
                dst_dir = team_wheel_wad_dir(team)
                for fn in WHEEL_COMPANIONS:
                    comp = game.get('offline.wad', f'models/wheels/{fn}')
                    if comp is not None:
                        outputs[f'CARS/{team}/offline.wad/{dst_dir}/{fn}'] = comp
            flags[kind] = True
        if flags['race'] or flags['garage']:
            active[team] = flags
    return active


SHARE_README = '''{name}: an F1 CE season pack.

Install: put the "{name}" folder into the MODS folder next to the launcher (MODS/{name}/), then choose it in the
launcher: General > Mods > Season pack.

This copy holds only the files the game reads (the built game files, the database, the points system); the Content
Manager's editable pictures and 3D models are not in it.
'''


def share_files(pack):
    """The files of a built pack the game and the launcher read (runtime/mods.cpp, launcher/options.cpp): everything
    under an archive (*.wad) or USRDIR marker folder, DATABASE/points.txt and grid.txt, PATCHES/, the database the
    launcher's Quick Race driver list reads, and pack.ini: [pack relative paths]."""
    pack = Path(pack)
    keep = {'pack.ini', 'DATABASE/points.txt', 'DATABASE/grid.txt', 'DATABASE/engines.txt', 'DATABASE/entities.json'}
    out = []
    for f in sorted(pack.rglob('*')):
        if not f.is_file():
            continue
        rel = f.relative_to(pack).as_posix()
        parts = rel.split('/')
        if (rel in keep or parts[0] == 'PATCHES' or parts[:2] == ['AUDIO', 'COMMENTARY'] or
                any(p.lower().endswith('.wad') or p.lower() == 'usrdir' for p in parts[:-1])):
            out.append(rel)
    return out


def cmd_share(usrdir, pack, out_zip):
    """Builds the pack, then writes a zip of what the game needs to run it (share_files) under a folder of the pack's
    name, with a short README: the pack to give to other players."""
    import zipfile
    pack = Path(pack)
    if build_rc := cmd_build(usrdir, pack):
        print('the pack could not be built: no zip written')
        return build_rc
    files = share_files(pack)
    if not any('.wad/' in f.lower() or f.startswith('PATCHES/') for f in files):
        print('NOTE: nothing in this pack changes the game files yet (no edits built): the zip holds only the database')
    name = pack.name
    out_zip = Path(out_zip)
    tmp = out_zip.with_name(out_zip.name + '.part')
    total = sum((pack / f).stat().st_size for f in files)
    done = 0
    with zipfile.ZipFile(tmp, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr(f'{name}/README.txt', SHARE_README.format(name=name))
        for i, rel in enumerate(files):
            z.write(pack / rel, f'{name}/{rel}')
            done += (pack / rel).stat().st_size
            if i % 10 == 0 or i + 1 == len(files):
                progress(done // 1024, max(1, total // 1024), f'zipping {rel}')
    tmp.replace(out_zip)
    print(f'{out_zip}: {len(files)} files of the pack ({total / 1e6:.1f} MB, '
          f'{out_zip.stat().st_size / 1e6:.1f} MB zipped): extract it into MODS/')
    return 0


def cmd_music(pack, name, src):
    """A piece of the game's music (audio.MUSIC) replaced by an audio file, converted into the pack's AUDIO/MUSIC."""
    known = {m[0].lower(): m for m in audio.MUSIC}
    if name.lower() not in known:
        print(f'{name}: not one of the game\'s music files (tools/audio.py MUSIC)')
        return 1
    rel, label, _ = known[name.lower()]
    root = Path(pack) / audio.MUSIC_DIR
    progress(0, 1, f'converting {Path(src).name}')
    secs = audio.convert(src, root / rel)
    progress(1, 1, 'done')
    print(f'{label}: {Path(src).name} ({secs:.0f} s) -> {audio.MUSIC_DIR}/{rel}')
    return 0


def cmd_commentary(pack, stem, clips, src):
    """Commentary clips (comma-separated ids) replaced by src, silenced ('mute') or back to the game's ('revert');
    clips 'folder': every <id>.<audio> file of the folder src."""
    if clips == 'folder':
        files = sorted(f for f in Path(src).iterdir() if f.stem.isdigit() and f.suffix.lower() in audio.SOURCES)
        for i, f in enumerate(files):
            progress(i, len(files), f'converting {f.name}')
            audio.set_clip(pack, stem, int(f.stem), f)
        progress(len(files), max(1, len(files)), 'done')
        print(f'{stem}: {len(files)} clip(s) imported from {src}')
        return 0
    ids = [int(c) for c in clips.split(',') if c.strip()]
    for i, c in enumerate(ids):
        progress(i, len(ids), f'clip {c}')
        audio.set_clip(pack, stem, c, src)
    progress(len(ids), max(1, len(ids)), 'done')
    what = {'mute': 'silenced', 'revert': 'back to the game\'s'}.get(src, f'replaced by {Path(src).name}')
    print(f'{stem}: {len(ids)} clip(s) {what}')
    return 0


def cmd_helmetmodels(usrdir, pack):
    """Adds the helmet shape models (HELMETS/<shape>/, as template --models writes them) a season pack lacks; files
    already there are kept."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    known = manifest.setdefault('models', {})
    for archive, path in HELMET_MODELS:
        stem = helmet_stem(path)
        rel = f'HELMETS/{stem}/{stem}'
        if game.scene(archive, path) is None or any((pack / f'{rel}{ext}').exists() for ext in ('.obj', '.glb')):
            continue
        (pack / rel).parent.mkdir(parents=True, exist_ok=True)
        sg.cmd_obj(game.scene(archive, path), pack / f'{rel}.obj')
        sg.cmd_gltf(game.scene(archive, path), pack / f'{rel}.glb')
        for ext in ('.obj', '.glb'):
            known[f'{rel}{ext}'] = {'sha1': sha1(pack / f'{rel}{ext}'), 'target': [archive, path]}
        print(f'{pack / rel}: written')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def garage_sheet_copies(data):
    """The garage sheets embedded in a track scene: {sheet: [(offset, length)]} of each complete GTF copy (a texture
    node: its source path, then u32 kind, u32 length and the GTF)."""
    out = {}
    lo = data.lower()
    for sheet in GARAGE_SHEETS:
        name = f'/{sheet}.gtf'.encode()
        at = lo.find(name)
        while at >= 0:
            i = data.find(b'\x00\x09\x07', at + len(name), at + len(name) + 32)
            if i >= 4:
                n = struct.unpack_from('>I', data, i - 4)[0]
                try:
                    gtf.Gtf(data[i:i + n])
                    out.setdefault(sheet, []).append((i, n))
                except ValueError:
                    pass
            at = lo.find(name, at + len(name))
    return out


def upright_rgba(raw):
    """(w, h, upright RGBA) of a GTF's top level."""
    w, h, px = gtf.decode_level(gtf.Gtf(raw), 0)
    return w, h, gtf.flip_rows(w, h, px)


def box_pixels(box, w, h):
    """A GARAGE_PARTS box in pixels of a w x h sheet: (x0, y0, x1, y1)."""
    return round(box[0] * w), round(box[1] * h), round(box[2] * w), round(box[3] * h)


def crop_rgba(w, px, x0, y0, x1, y1):
    return b''.join(px[(y * w + x0) * 4:(y * w + x1) * 4] for y in range(y0, y1))


def resize_rgba(w, h, px, nw, nh):
    """RGBA scaled to nw x nh: halved with a box filter while at least twice too big, then bilinear."""
    while w >= 2 * nw and h >= 2 * nh and (w, h) != (nw, nh):
        w, h, px = gtf.mip_chain(w, h, px)[1]
    if (w, h) == (nw, nh):
        return px
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        fy = min(h - 1.0, max(0.0, (y + 0.5) * h / nh - 0.5))
        y0 = int(fy)
        y1, ty = min(h - 1, y0 + 1), fy - y0
        for x in range(nw):
            fx = min(w - 1.0, max(0.0, (x + 0.5) * w / nw - 0.5))
            x0 = int(fx)
            x1, tx = min(w - 1, x0 + 1), fx - x0
            a, b, c, d = (y0 * w + x0) * 4, (y0 * w + x1) * 4, (y1 * w + x0) * 4, (y1 * w + x1) * 4
            o = (y * nw + x) * 4
            for k in range(4):
                top = px[a + k] + (px[b + k] - px[a + k]) * tx
                bot = px[c + k] + (px[d + k] - px[c + k]) * tx
                out[o + k] = int(top + (bot - top) * ty + 0.5)
    return bytes(out)


def write_garage(game, pack, manifest):
    """Writes the garage parts (GARAGE_PARTS) a pack lacks, cut from the standard copy of their sheets; returns how
    many were written."""
    todo = {rel: part for rel, part in GARAGE_PARTS.items() if f'{rel}.png' not in manifest['files']}
    if not todo:
        return 0
    data = (game.usrdir / GARAGE_SOURCE).read_bytes()
    copies = garage_sheet_copies(data)
    sheets = {}
    for rel, (sheet, box, title) in sorted(todo.items()):
        if sheet not in copies:
            log(f'{rel}: no {sheet} in {GARAGE_SOURCE}, skipped')
            continue
        if sheet not in sheets:
            i, n = copies[sheet][0]
            sheets[sheet] = upright_rgba(data[i:i + n])
        w, h, px = sheets[sheet]
        x0, y0, x1, y1 = box_pixels(box, w, h)
        png = pack / f'{rel}.png'
        png.parent.mkdir(parents=True, exist_ok=True)
        part = crop_rgba(w, px, x0, y0, x1, y1)
        if garage_colour_only(sheet):
            part = bytearray(part)
            part[3::4] = bytes([255]) * (len(part) // 4)
        gtf.write_png(str(png), x1 - x0, y1 - y0, bytes(part))
        manifest['files'][f'{rel}.png'] = {'sha1': sha1(png), 'targets': [], 'used_in': ['race'],
                                           'garage': {'sheet': sheet, 'box': list(box), 'title': title}}
    return len(todo)


def cmd_garage(usrdir, pack):
    """Adds the pit garage parts (CREW/<team>/Garage_*.png, CREW/Shared/) to a season pack made before them."""
    game = Game(usrdir)
    pack = Path(pack)
    manifest = json.loads((pack / 'template.json').read_text())
    if 'teams' not in manifest:
        raise SystemExit(f'{pack}: not a season pack')
    log(f'{write_garage(game, pack, manifest)} pit garage pictures added')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')


def compose_sheet(job):
    """Process pool worker: (original GTF copy, sheet, [(box, edited part PNG path)]) -> the copy with the parts
    pasted in (each scaled to its box; the colour only on a _cs sheet), encoded like the copy."""
    raw, sheet, parts = job
    w, h, px = upright_rgba(raw)
    px = bytearray(px)
    keep_alpha = garage_colour_only(sheet)
    for box, png in parts:
        x0, y0, x1, y1 = box_pixels(box, w, h)
        if x1 <= x0 or y1 <= y0:
            continue
        pw, ph, ppx = gtf.read_png(png)
        part = resize_rgba(pw, ph, ppx, x1 - x0, y1 - y0)
        bw = (x1 - x0) * 4
        for y in range(y0, y1):
            row = bytearray(part[(y - y0) * bw:(y - y0 + 1) * bw])
            if keep_alpha:
                row[3::4] = px[(y * w + x0) * 4 + 3:(y * w + x1) * 4:4]
            px[(y * w + x0) * 4:(y * w + x1) * 4] = row
    out = gtf.gtf_from_rgba(w, h, gtf.flip_rows(w, h, bytes(px)), gtf.Gtf(raw))
    return out if len(out) == len(raw) else None


def build_garage(game, pack, manifest, outputs):
    """The edited garage parts pasted into every copy of their sheets in the track scenes: PATCHES/<sheet>_<id>.gtf
    (one per different copy) and PATCHES/patches.txt (scene, offset of the copy, file) for runtime/mods.cpp."""
    edited = {}         # sheet -> [(box, png)]
    for rel, info in manifest['files'].items():
        g = info.get('garage')
        if g and (pack / rel).exists() and sha1(pack / rel) != info['sha1']:
            edited.setdefault(g['sheet'], []).append((g['box'], str(pack / rel)))
            print(f'{rel}: changed (pit garages of every track)')
    if not edited:
        return
    scenes = game.track_scenes()
    print(f'reading the garage sheets of {len(scenes)} track scenes...')
    jobs, places = {}, []     # copy checksum -> compose job; (scene, offset, copy checksum)
    for scene in scenes:
        data = (game.usrdir / scene).read_bytes()
        for sheet, copies in garage_sheet_copies(data).items():
            if sheet not in edited:
                continue
            for i, n in copies:
                raw = data[i:i + n]
                key = hashlib.sha1(raw).hexdigest()[:10]
                jobs.setdefault(key, (sheet, (raw, sheet, edited[sheet])))
                places.append((scene, i, key))
    print(f'encoding {len(jobs)} garage sheet copies...')
    with process_pool() as pool:
        encoded = dict(zip(jobs, pool.map(compose_sheet, [j for _, j in jobs.values()])))
    lines = ['# garage sheets pasted into the track scenes (season_pack.py build): scene, offset of the embedded GTF, '
             'file in PATCHES/']
    for scene, offset, key in places:
        if encoded[key] is None:
            print(f'WARNING: {scene}: {jobs[key][0]} could not be encoded at the size of the original, left as is')
            continue
        name = f'{jobs[key][0]}_{key}.gtf'
        outputs[f'PATCHES/{name}'] = encoded[key]
        lines.append(f'{scene} {offset:#x} {name}')
    outputs['PATCHES/patches.txt'] = ('\n'.join(lines) + '\n').encode()


def bleed_rgba(w, h, px):
    """The transparent pixels given the colour of the nearest visible one (DXT fits a block's two colours to all its
    pixels: black around a dot pulls a ring of another colour towards the fill's)."""
    seen = [(i % w, i // w, px[i * 4:i * 4 + 3]) for i in range(w * h) if px[i * 4 + 3]]
    if not seen:
        return px
    out = bytearray(px)
    for i in range(w * h):
        if not px[i * 4 + 3]:
            x, y = i % w, i // w
            out[i * 4:i * 4 + 3] = min(seen, key=lambda s: (s[0] - x) ** 2 + (s[1] - y) ** 2)[2]
    return bytes(out)


def map_icon_cells(game, pack):
    """{team id: (x, y)} of the race teams' dots on the map dot sheet: the pack's map_icon_u / _v, else the game's."""
    original = entities.export(entities.parse(game.get('offline.wad', 'entities.bin')))
    db = Path(pack) / 'DATABASE' / 'entities.json'
    rows = {t['id']: t for t in read_entities(db).get('teams', [])} if db.exists() else {}
    out = {}
    for t in original['teams'][:entities.RACE_TEAMS]:
        r = rows.get(t['id'], {})
        out[t['id']] = (int(r.get('map_icon_u', t['map_icon_u'])), int(r.get('map_icon_v', t['map_icon_v'])))
    return out


def map_icon_sheet(game, pack):
    """(w, h, upright RGBA) of the map dot sheet: the pack's PNG (it may be edited), else the game's."""
    png = Path(pack) / MAP_ICON_SHEET[2]
    return gtf.read_png(str(png)) if png.exists() else upright_rgba(game.get(*MAP_ICON_SHEET[:2]))


def write_map_icons(game, pack, manifest):
    """Writes the race teams' map dots (CARS/<team>/ui/MapIcon.png) a pack lacks, cut from the dot sheet; returns how
    many were written."""
    cells = {t: c for t, c in map_icon_cells(game, pack).items() if map_icon_rel(t) not in manifest['files']}
    if not cells:
        return 0
    w, h, px = map_icon_sheet(game, pack)
    n = MAP_ICON_SIZE
    for team, (x, y) in sorted(cells.items()):
        png = pack / map_icon_rel(team)
        png.parent.mkdir(parents=True, exist_ok=True)
        gtf.write_png(str(png), n, n, crop_rgba(w, px, x, y, x + n, y + n))
        manifest['files'][map_icon_rel(team)] = {'sha1': sha1(png), 'targets': [], 'used_in': ['race'], 'map_icon': True}
    return len(cells)


def build_map_icons(game, pack, manifest, outputs):
    """The map dot sheet: the pack's sheet PNG (edited or not) with the edited team dots pasted in, encoded like the
    game's; nothing when neither changed. Returns the sheet's output path (built here, not as a picture of its own),
    or None when the sheet is a DDS (used as it is, without the dots)."""
    rel = MAP_ICON_SHEET[2]
    out = f'{group_of(rel)}/{MAP_ICON_SHEET[0]}/{MAP_ICON_SHEET[1]}'
    if (pack / rel).with_suffix('.dds').exists():
        print(f'WARNING: {rel}: the sheet is a DDS, used as it is: the edited track map dots are not pasted into it')
        return None
    info = manifest['files'].get(rel)
    sheet_changed = info is not None and (pack / rel).exists() and sha1(pack / rel) != info['sha1']
    edited = []
    for r, i in manifest['files'].items():
        if i.get('map_icon') and (pack / r).exists() and sha1(pack / r) != i['sha1']:
            edited.append(r)
            print(f'{r}: changed (the track map dot)')
    if sheet_changed:
        print(f'{rel}: changed')
    if not edited and not sheet_changed:
        return out
    w, h, px = map_icon_sheet(game, pack)
    px = bytearray(px)
    cells, n = map_icon_cells(game, pack), MAP_ICON_SIZE
    for r in edited:
        team = Path(r).parts[1]
        if team not in cells:
            print(f'WARNING: {r}: {team} is not a race team (no dot on the track maps), skipped')
            continue
        x0, y0 = cells[team]
        pw, ph, ppx = gtf.read_png(str(pack / r))
        dot = bleed_rgba(n, n, resize_rgba(pw, ph, ppx, n, n))
        for y in range(n):
            px[((y0 + y) * w + x0) * 4:((y0 + y) * w + x0 + n) * 4] = dot[y * n * 4:(y + 1) * n * 4]
    outputs[out] = gtf.gtf_from_rgba(w, h, gtf.flip_rows(w, h, bytes(px)), gtf.Gtf(game.get(*MAP_ICON_SHEET[:2])))
    return out


def finish_template(pack, manifest):
    if not (pack / 'pack.ini').exists():
        (pack / 'pack.ini').write_text(f'[pack]\nname={pack.name}\ndescription=\n', newline='\n')
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
    groups = {}
    for rel in manifest['files']:
        g = Path(rel).parts[0] if len(Path(rel).parts) > 2 else 'player helmet'
        groups[g] = groups.get(g, 0) + 1
    print(f'{pack}: template written: ' + ', '.join(f'{k} {v}' for k, v in sorted(groups.items())) + ' images')


def cmd_build(usrdir, pack, only=None):
    """only: build just these pack folders (CARS/Renault, DRIVERS/jbutton, WHEELS, DATABASE, ...): the files built
    earlier from the other folders stay as they are."""
    started = time.time()
    pack = Path(pack)
    cache = build_cache.Cache(pack / build_cache.FOLDER, build_cache.tools_digest())
    game = Game(usrdir, cache)
    manifest = json.loads((pack / 'template.json').read_text())
    drop_unused_textures(pack, manifest)
    if only:
        # the garage sheets (PATCHES) are made from the CREW folders
        only = set(only) | ({'PATCHES'} if any(o.split('/')[0] == 'CREW' for o in only) else set())
        print(f'building only {", ".join(sorted(only))}')

    def selected(rel):
        return not only or any(rel == o or rel.startswith(f'{o}/') for o in only)
    db = pack / 'DATABASE' / 'entities.json'
    if db.exists() and selected('DATABASE/entities.json'):
        problems = entities.lineup_problems(read_entities(db),
                                            entities.export(entities.parse(game.get('offline.wad', 'entities.bin'))))
        if problems:      # before the slow part and before any built file changes
            print('DATABASE/entities.json: the line-up is not valid, nothing built:\n  ' + '\n  '.join(problems) +
                  '\nOpen the pack in the Content Manager to repair it.')
            return 1
    if selected(audio.MUSIC_DIR) or selected(audio.COMMENTARY_DIR):
        try:
            audio.fix(pack)
            audio.fix_commentary(pack)
        except RuntimeError as e:
            print(f'WARNING: {e}')
    if 'teams' in manifest and not manifest.get('specular_maps'):
        # season packs made before 2026-11-17: name the specular maps and add the reflection mask PNGs
        reflections = set()
        for team, model in TEAMS.items():
            if team in manifest['teams']:
                roles = livery_roles(game, team, model)
                manifest['teams'][team].update({k: v for k, v in roles.items() if k.startswith('specular')})
                reflections |= reflection_maps(game, team, model)
        print(f'{write_reflection_masks(pack, manifest, reflections)} reflection masks added to this older pack')
        manifest['specular_maps'] = True
    if 'teams' in manifest and not manifest.get('new_reflection_masks'):
        print(f'{write_new_reflection_masks(game, pack, manifest)} reflection masks added for the liveries without '
              f'a reflection map (white = as before)')
    if 'teams' in manifest and not any(i.get('map_icon') for i in manifest['files'].values()):
        print(f'{write_map_icons(game, pack, manifest)} track map dots added to this older pack (CARS/<team>/ui/MapIcon.png)')
    masks = {info['alpha_of']: rel for rel, info in manifest['files'].items() if info.get('alpha_of')}
    sg_changes = {}         # (group, archive, wad path) -> [(texture key, GTF bytes)]
    outputs = {}            # pack-relative output path -> bytes
    # the map dot sheet is built with the team dots whenever it or a dot is selected
    sheet_out = None
    if selected(MAP_ICON_SHEET[2]) or any(i.get('map_icon') and selected(r) for r, i in manifest['files'].items()):
        sheet_out = build_map_icons(game, pack, manifest, outputs)
    jobs = {}               # (pack path, format) -> encode_texture job
    placed = []             # (job key, group, archive, wad path, texture key or None for a standalone GTF)
    # pictures bigger than 2048 are halved down to it; car pictures down to pack.ini [build] max_texture_size (2048, or
    # 1024: the Content Manager's "Car textures" switch): every car of a race shares the game's 256 MB of RSX memory
    try:
        car_limit = int(pack_option(pack, 'build', 'max_texture_size', '').strip() or sg.TEXTURE_CEILING)
    except ValueError:
        car_limit = sg.TEXTURE_CEILING
    sg.MAX_TEXTURE = car_limit if 0 < car_limit < sg.TEXTURE_CEILING else sg.TEXTURE_CEILING
    print(f'car textures: at most {sg.MAX_TEXTURE}x{sg.MAX_TEXTURE}' +
          (' (pack.ini max_texture_size)' if sg.MAX_TEXTURE < sg.TEXTURE_CEILING else ''))
    pictures = dict(manifest['files'])
    if selected('WHEELS/Alloys') and 'teams' in manifest:
        pictures.update(own_rim_sources(game, pack, manifest['files']))
        check_rims(pack)
    # the originals of the changed pictures, unpacked together
    game.preload([(archive, path) for rel, info in manifest['files'].items() if selected(rel) and info.get('targets')
                  and ((pack / rel).with_suffix('.dds').exists() or
                       (pack / rel).exists() and sha1(pack / rel) != info['sha1'])
                  for archive, path, _ in info['targets']], 'reading the game files')
    for rel, info in pictures.items():
        if (info.get('alpha_of') or info.get('new_mask') or info.get('garage') or info.get('map_icon') or
                (sheet_out and rel == MAP_ICON_SHEET[2]) or not selected(rel)):
            continue        # merged into the map it was taken from / added to its material / the garage sheets / the dots
        if info.get('copy_of'):
            outputs.update({f'{group_of(rel)}/{archive}/{path}': game.get(archive, info['copy_of'])
                            for archive, path, _ in info['targets']})
            print(f'{rel}: own rims (not edited yet)')
            continue
        srel = info.get('source', rel)
        src = pack / srel
        dds = src.with_suffix('.dds')
        mrel = masks.get(rel)
        mask_changed = bool(mrel) and (pack / mrel).exists() and sha1(pack / mrel) != manifest['files'][mrel]['sha1']
        if dds.exists():
            src = dds
            if mask_changed:
                print(f'{mrel}: ignored, {dds.name} is used as it is')
        elif not src.exists() or (sha1(src) == info['sha1'] and not mask_changed):
            continue
        group = group_of(rel)
        limit = sg.MAX_TEXTURE if Path(rel).parts[0] == 'CARS' else sg.TEXTURE_CEILING
        size = ''
        if src.suffix in ('.png', '.dds'):
            head = src.read_bytes()[:24]
            w, h = struct.unpack('>II', head[16:24]) if src.suffix == '.png' else struct.unpack('<II', head[12:20])[::-1]
            if max(w, h) > limit:
                nw, nh = w, h
                while max(nw, nh) > limit:
                    nw, nh = max(1, nw // 2), max(1, nh // 2)
                size = f' ({w}x{h} -> {nw}x{nh})'
        for archive, path, key in info['targets']:
            if key is None:
                like = gtf.Gtf(game.get(archive, info.get('like', path)))
            else:
                like = sg.find_texture(game.scene(archive, path), key).gtf
            # what the encoding takes from the original: one job per format (race and garage copies share one)
            menu = key is None and like.mips <= 1 and not like.cube
            fmt = (rel, like.kind, like.mips > 1, like.remap, menu)
            if fmt not in jobs:
                key_of = cache.key('picture', src.suffix, sha1(src), mask_changed and sha1(pack / mrel), limit, *fmt[1:])
                jobs[fmt] = (cache, key_of, (pack, srel, mrel, mask_changed, src, like, limit, menu))
            placed.append((fmt, group, archive, path, key))
        print(f'{rel}: changed' + (f' (alpha from {Path(mrel).name})' if mask_changed else '') + size)
    new_masks = {}          # pack path -> (new_mask info, encode_new_mask job) of the edited masks of liveries
    for rel, info in manifest['files'].items():
        m = info.get('new_mask')
        if m and selected(rel) and (pack / rel).exists() and sha1(pack / rel) != info['sha1']:
            race = game.scene(*m['models'][0])
            like = next(t for t in race.textures if t.name == sg.reflection_donor(race).samplers['Reflectivity']).gtf
            new_masks[rel] = (m, (pack, rel, like))
            print(f'{rel}: changed (the livery material {m["material"]} gets this reflection map)')
    models = dict(manifest.get('models', {}))
    models.update({rel: {'sha1': None, 'target': t} for rel, t in untracked_models(pack, manifest).items()})
    models = {rel: info for rel, info in models.items() if selected(rel)}
    for rel, digest in manifest.get('reference_models', {}).items():
        if selected(rel) and (pack / rel).exists() and sha1(pack / rel) != digest:
            print(f'WARNING: {rel}: changed, but the garage / podium figures are skinned with many bones and their '
                  f'geometry is not imported (only their textures, DRIVERS/<id>/figure/)')
    # glTF first (it carries the decal UVs): an OBJ edited as well for the same file is ignored; the files of one
    # model (the car's detail levels) are applied one after the other
    done = set()
    remove = pack_option(pack, 'build', 'remove_deleted_parts', '0').strip() == '1'
    if remove and models:
        print('deleted parts: removed in game (pack.ini remove_deleted_parts=1)')
    edited = {}             # (group, archive, wad path) -> [edited OBJ / glTF files]
    for rel, info in sorted(models.items(), key=lambda kv: not kv[0].endswith('.glb')):
        if not (pack / rel).exists() or sha1(pack / rel) == info['sha1']:
            continue
        if rel.rsplit('.', 1)[0] in done:
            print(f'{rel}: ignored, the .glb of this model is used')
            continue
        done.add(rel.rsplit('.', 1)[0])
        edited.setdefault((group_of(rel), *info['target']), []).append(rel)
        print(f'{rel}: ' + ('changed' if info['sha1'] else 'not in template.json (made by genlods, or a pack made without '
                            '3D models): imported'))
    # the pictures are encoded and the models imported side by side in other processes; what did not change since the
    # last build comes from the pack's build cache
    pool = process_pool() if jobs or new_masks or edited else None
    try:
        encoded = {fmt: pool.submit(encode_cached, job) for fmt, job in jobs.items()}
        encoded_masks = {rel: pool.submit(encode_new_mask, job) for rel, (_, job) in new_masks.items()}
        if jobs:
            print(f'encoding {len(jobs)} texture(s)...')
        # (group, archive, wad path) -> model with the edited geometry
        imported = import_models(pool, [(group, (cache, sg.MAX_TEXTURE, usrdir, pack, rels, archive, path, remove))
                                        for (group, archive, path), rels in edited.items()],
                                 [*encoded.values(), *encoded_masks.values()]) if pool else {}
    finally:
        if pool:
            pool.shutdown(cancel_futures=True)
    for fmt, group, archive, path, key in placed:
        data = encoded[fmt].result()
        if key is None:
            outputs[f'{group}/{archive}/{path}'] = data
        else:
            sg_changes.setdefault((group, archive, path), []).append((key, data))
    mask_adds = {}          # (group, archive, wad path) -> [(material, texture name, texture path, GTF, race model)]
    for rel, (m, _) in new_masks.items():
        data, race = encoded_masks[rel].result(), game.get(*m['models'][0])
        for archive, path in m['models']:
            mask_adds.setdefault((group_of(rel), archive, path), []).append(
                (m['material'], m['texture'], m['path'], data, race))
    for key in sorted(set(sg_changes) | set(imported) | set(mask_adds)):
        group, archive, path = key
        data = imported.get(key) or game.get(archive, path)
        if key in sg_changes:
            data = sg.replace_textures(data, sg_changes[key])
        for material, name, tex_path, tex, race in mask_adds.get(key, []):
            data = sg.add_reflection_map(data, material, name, tex_path, tex, donor=race)
        outputs[f'{group}/{archive}/{path}'] = data
    if selected('WHEELS/SideWalls'):
        generated = build_tyre_makers(game, pack, manifest.get('generated', {}), outputs)
    else:
        generated = manifest.get('generated', {})
    if selected('PATCHES'):
        build_garage(game, pack, manifest, outputs)
    build_driver_positions(game, pack, outputs, selected)
    active_geom = build_car_geometry(game, pack, outputs, selected)
    any_geom = bool(active_geom)
    had_geom = any(r.endswith(('.skel', '.sgskel', 'SuspensionFL.anim', 'SuspensionRL.anim')) and r.startswith('CARS/')
                   for r in manifest.get('built', []))
    active_team_wheels = build_team_wheels(game, pack, manifest, outputs, selected, remove)
    any_team_wheels = any(v['race'] or v['garage'] for v in active_team_wheels.values())
    had_team_wheels = any('/models/wheels/' in r.lower() and r.startswith('CARS/')
                          for r in manifest.get('built', []))
    stray = track_merge.find_stray_entities_bins(pack)
    if stray:
        print(f'WARNING: stray entities.bin outside DATABASE/ ({", ".join(stray)}) — '
              f'remove it or import the track via the Tracks tab so DATABASE/offline.wad/entities.bin is not overridden')
    db = pack / 'DATABASE' / 'entities.json'
    database = selected('DATABASE/entities.json')
    if (database and db.exists() and sha1(db) != manifest.get('database')) or any_team_wheels or had_team_wheels:
        ents = entities.parse(game.get('offline.wad', 'entities.bin'))
        original = entities.export(ents)
        edits = read_entities(db) if db.exists() else copy.deepcopy(original)
        for team, flags in active_team_wheels.items():
            car = car_of(edits, team)
            if car is None:
                continue
            if flags['race']:
                car['wheels_wad'] = f'{team_wheel_wad_dir(team)}/wheels.wad'
            if flags['garage']:
                car['frontend_wheels_model'] = team_wheel_fe_path(team)
        n = entities.apply(ents, edits) + entities.arrange(ents, edits, original)
        built_bin = entities.build(ents)
        # Apply bit-exact float32 / raw_words for any managed custom tracks so minimap coords stay bit-exact
        for slot_id, tinfo in (track_merge.load_tracks_state(pack).get('tracks') or {}).items():
            row = next((r for r in edits.get('tracks', []) if r.get('id') == slot_id), None)
            if row:
                built_bin = track_merge.apply_track_patch_to_bin(built_bin, slot_id, row, tinfo.get('raw_words'))
                n = max(n, 1)
        if n:
            outputs['DATABASE/offline.wad/entities.bin'] = built_bin
            print(f'DATABASE/entities.json: {n} change(s)' +
                  (f' (per-team wheels: {", ".join(sorted(active_team_wheels))})' if active_team_wheels else ''))
            if database and db.exists():
                build_driver_figures(game, edits, outputs, cache)
    db = pack / 'DATABASE' / 'dynamics.json'
    if (database and db.exists() and sha1(db) != manifest.get('dynamics')) or any_geom or had_geom:
        dyn = dynamics.parse(game.get('offline.wad', 'dynamics.bin'))
        n = dynamics.apply(dyn, json.loads(db.read_text(encoding='utf-8'))) if db.exists() else 0
        if any_geom:
            n += car_geometry.apply_dynamics_geometry(dyn, active_geom)
        if n:
            outputs['DATABASE/offline.wad/dynamics.bin'] = dynamics.build(dyn)
            print(f'DATABASE/dynamics.json: {n} change(s)' +
                  (f' (car geometry: {", ".join(sorted(active_geom))})' if active_geom else ''))
    db = pack / 'DATABASE' / 'entities.json'
    if database and db.exists():
        write_grid(pack, read_entities(db))
        write_engines(pack)
    team_wheel_cleanup = had_team_wheels and not any_team_wheels
    geom_cleanup = had_geom and not any_geom
    geom_sel = selected(car_geometry.CAR_GEOMETRY_JSON) or selected('DATABASE')
    for rel in manifest.get('built', []):
        parts = rel.split('/')
        tw_selected = (len(parts) >= 3 and parts[0] == 'CARS' and '/models/wheels/' in rel.lower()
                       and selected(f'CARS/{parts[1]}/wheels'))
        gm_selected = (geom_sel and rel.startswith('CARS/') and
                       rel.endswith(('.skel', '.sgskel', 'SuspensionFL.anim', 'SuspensionFR.anim',
                                     'SuspensionRL.anim', 'SuspensionRR.anim')))
        ent_cleanup = team_wheel_cleanup and rel == 'DATABASE/offline.wad/entities.bin'
        dyn_cleanup = geom_cleanup and rel == 'DATABASE/offline.wad/dynamics.bin'
        if (selected(rel) or rel == sheet_out or tw_selected or gm_selected or ent_cleanup or dyn_cleanup) and rel not in outputs and (pack / rel).exists():
            (pack / rel).unlink()
            print(f'{rel}: removed (back to the original)')
    for rel, data in outputs.items():
        p = pack / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        print(f'{rel}: built ({len(data)} bytes)')
    manifest['built'] = sorted(set(outputs) | {rel for rel in manifest.get('built', []) if not selected(rel) and
                                                (pack / rel).exists()})
    manifest['generated'] = generated
    (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
    if not only:
        cache.prune(started)
    print(f'{pack}: {len(outputs)} game file(s) in {time.time() - started:.0f} s')
    return 0


def unpack_cached(job):
    """unpack_entry through the pack's build cache (a process pool job)."""
    cache, key, entry = job
    data = cache.get(key)
    if data is None:
        data = unpack_entry(entry)
        cache.put(key, data)
    return data


def build_driver_figures(game, ents, outputs, cache):
    """Garage and podium figure files for every driver whose abbreviation the pack changed to one the game has no
    figure for: a copy of the driver's files (with the pack's edited figure textures) under the new name (the game
    opens them by name hash, so case does not matter)."""
    original = {d['id']: d for d in entities.export(entities.parse(game.get('offline.wad', 'entities.bin')))['drivers']}
    copies = {}         # output -> unpack_cached job (LZSS in Python: half a second each)
    for d in ents.get('drivers', []):
        old, new = (original.get(d.get('id')) or {}).get('abbreviation'), d.get('abbreviation')
        if not old or not new or new.lower() == old.lower():
            continue
        for src, dst in zip(figure_files(old), figure_files(new)):
            for archive in game.where(src):
                if game.where(dst):
                    continue
                edited = [data for rel, data in outputs.items() if rel.endswith(f'/{archive}/{src}')]
                copies.pop(out := f'DATABASE/{archive}/{dst}', None)
                if edited:
                    outputs[out] = edited[0]
                else:
                    copies[out] = (cache, game.entry_key(archive, src),
                                   (game.wads[archive].path, game.wads[archive].by_hash[wad.name_hash(src)]))
        print(f'{d["id"]}: abbreviation {old} -> {new}, garage and podium figures copied to the new name')
    if all(cache.has(key) for _, key, _ in copies.values()):
        outputs.update({out: unpack_cached(job) for out, job in copies.items()})
    else:
        with process_pool() as pool:
            outputs.update(zip(copies, pool.map(unpack_cached, copies.values())))


def build_tyre_makers(game, pack, generated, outputs):
    """The custom tyre makers' sidewall sets as new entries of every archive holding the original sets (encoded like
    the Bridgestone level of the same number; a missing level uses Blur0). Encoding is slow: a level whose PNG did
    not change since the last build keeps its built file. Returns {output: source checksum} for the next build."""
    makers = tyre_makers(pack)
    used = {}
    ents = pack / 'DATABASE' / 'entities.json'
    for car in read_entities(ents).get('cars', []) if ents.exists() else []:
        # the classic cars' wheels are part of the car model
        if car.get('tyre_sidewall_texture') and car.get('wheels_wad'):
            used.setdefault(tyre_maker_of(car, makers), []).append(car['id'])
    for name, cars in used.items():
        if name not in makers:
            print(f'WARNING: {", ".join(cars)}: tyre maker {name} has no WHEELS/SideWalls/{name}_Blur0-3 files '
                  f'(the game would have no sidewall texture)')
    out = {}
    for name, prefix in makers.items():
        if name in TYRE_MAKERS:
            continue
        files = {int(f.stem[-1]): f for f in sidewall_files(pack, prefix)}
        for n in range(SIDEWALL_LEVELS):
            src = files.get(n, files[0])
            like = f'{SIDEWALLS}{TYRE_MAKERS["Bridgestone"]}_Blur{n}.gtf'
            data = None
            for archive in game.where(like):
                rel = f'WHEELS/SideWalls/{archive}/{SIDEWALLS}{prefix}_Blur{n}.gtf'
                if data is None and generated.get(rel) == sha1(src) and (pack / rel).exists():
                    data = (pack / rel).read_bytes()
                if data is None:
                    data = sg.texture_from_file(src, gtf.Gtf(game.get(archive, like)), flip=True,
                                                limit=sg.TEXTURE_CEILING)
                outputs[rel] = data
                out[rel] = sha1(src)
        print(f'tyre maker {name}: {SIDEWALL_LEVELS} sidewall textures' +
              (f' (Blur{", Blur".join(str(n) for n in range(SIDEWALL_LEVELS) if n not in files)} from Blur0)'
               if len(files) < SIDEWALL_LEVELS else ''))
    return out


def main(argv):
    if len(argv) < 3:
        print(__doc__); return 1
    if argv[0] == 'template':
        cmd_template(argv[1], argv[2], '--models' in argv[3:])
    elif argv[0] == 'helmets':
        cmd_helmets(argv[1], argv[2])
    elif argv[0] == 'build':
        only = argv[argv.index('--only') + 1].split(',') if '--only' in argv[3:-1] else None
        return cmd_build(argv[1], argv[2], only)
    elif argv[0] == 'wheelmodels':
        cmd_wheelmodels(argv[1], argv[2])
    elif argv[0] == 'teamwheels':
        cmd_teamwheels(argv[1], argv[2], argv[3] if len(argv) > 3 else 'all')
    elif argv[0] == 'cargeometry':
        cmd_cargeometry(argv[1], argv[2])
    elif argv[0] == 'carlods':
        cmd_carlods(argv[1], argv[2])
    elif argv[0] == 'genlods' and len(argv) > 3:
        cmd_genlods(argv[1], argv[2], argv[3])
    elif argv[0] == 'wheeltextures':
        cmd_wheeltextures(argv[1], argv[2])
    elif argv[0] == 'figures':
        cmd_figures(argv[1], argv[2], '--models' in argv[3:])
    elif argv[0] == 'steering':
        cmd_steering(argv[1], argv[2], '--models' in argv[3:])
    elif argv[0] == 'garage':
        cmd_garage(argv[1], argv[2])
    elif argv[0] == 'helmetmodels':
        cmd_helmetmodels(argv[1], argv[2])
    elif argv[0] == 'share' and len(argv) > 3:
        return cmd_share(argv[1], argv[2], argv[3])
    elif argv[0] == 'music' and len(argv) > 4:
        return cmd_music(argv[2], argv[3], argv[4])
    elif argv[0] == 'commentary' and len(argv) > 5:
        return cmd_commentary(argv[2], argv[3], argv[4], argv[5])
    elif argv[0] == 'tyremaker':
        like = argv[argv.index('--like') + 1] if '--like' in argv else 'Bridgestone'
        for f in new_tyre_maker(argv[1], argv[2], like):
            print(f)
    else:
        print(__doc__); return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
