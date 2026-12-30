"""The Content Manager's backend (f1ce_content_manager, launcher/cm/): the season_pack.py work the window asks for
while it runs, as one JSON request per line on stdin and one reply per line on stdout.

  python -I -u tools/cm_backend.py

Request: {"id": n, "cmd": "<name>", ...}. Reply: {"id": n, "ok": true, "result": ..., "log": [lines]} or
{"id": n, "ok": false, "error": "...", "log": [...]}; "log" holds what the tools printed meanwhile. Requests are
answered in order, except "backdrop", "helmet_model" and "driver_model" (seconds of work: a thread of their own,
answered when done).
Commands:
  open      {game, pack}            a season pack's database and template, as the window shows them (older packs
                                    updated like the Python Content Manager did), the game's line-up and its problems
  rims      {pack, cars, teams}     rims / tyre files and tyre makers of each team (the cars as edited now)
  own_rims  {pack, cars, team}      rims of its own for a car: copies of the pictures it uses now
  new_maker {pack, name, like}      a custom tyre maker: a copy of a maker's sidewall PNGs
  backdrop  {game, base}            the pre-race backdrop made from the game's photos: <base>.png and <base>.json
  helmet_model {game, dir}          the player profiles' helmet (Helmet0) as <dir>/Helmet0.glb, for the livery editor
  driver_model {game, dir}          the in-car driver seated (sg.py posed glTF), for the car viewer's driver position:
                                    <dir>/Body.glb, Helmet0-2, Vent0-5, Wheel_<team> (Dash_<team>), Head_<classic
                                    team>, then <dir>/driver.json {version, wheels, dashes, heads} (written last)
  music     {game, pack}            the game's music (tools/audio.py MUSIC): each piece's original and the pack's
                                    replacement, with format and length
  play      {path, start}           a preview of an audio file from start (seconds) on the sound output; stop {}
  commentary {game, pack, lang}     the commentary of a language (gbr06, ...; its com and com_ts sets): per driver
                                    (audio.DRIVER_SOUNDS) and team the lines about them, each {set, clip, state:
                                    game / replaced / silenced / none}
  clip_play {game, pack, set, clip, original}   a commentary clip played (the pack's, else the game's)
  engine_play {game, pack, folder}  an engine set's recording played (grainengine/<folder>, the pack's version first)
  engine_decode {path}              an audio file as 48 kHz mono 16-bit WAV, for the engine editor: {file}
The long tasks (template, build, ...) run as season_pack.py processes of their own, not here.
"""
import contextlib
import copy
import functools
import io
import json
import shutil
import sys
import tempfile
import threading
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import audio  # noqa: E402
import gtf  # noqa: E402
import season_pack  # noqa: E402
import team_grid  # noqa: E402
import track_merge  # noqa: E402
from season_pack import entities  # noqa: E402

PROTOCOL = sys.stdout
OUT_LOCK = threading.Lock()


# ---------------------------------------------------------------------- the team colour backdrop (pre-race photos)
# The pre-race photos share one backdrop: white fading into the team colour, a dot pattern and a checkered flag,
# opaque above a straight bottom edge. Per pixel it is S - U * (255 - colour) / 255 (S: brightness, U: how much
# team colour), found by fitting every original photo with the colour of its top right corner; the median over the
# photos drops the drivers and cars, and the place every photo covers (behind the driver) is filled smoothly.
BACKDROP_CACHE = 'content_manager_backdrop'     # .png (S, U, known, alpha) and .json (original colours), launcher folder


def png_bytes(w, h, rgba):
    import struct
    import zlib
    rows = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))

    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(rows, 1)) + chunk(b'IEND', b''))


def corner_colour(w, px):
    """Average colour of the top right 24 x 24 pixels (only backdrop in every original photo)."""
    cs = [0, 0, 0]
    for y in range(24):
        for x in range(w - 24, w):
            for k in range(3):
                cs[k] += px[(y * w + x) * 4 + k]
    return tuple(round(v / 576) for v in cs)


def push_pull(vals, known, w, h):
    """vals with the unknown pixels (known 0) filled from coarser averages of the known ones."""
    if w <= 1 and h <= 1:
        return vals
    nw, nh = (w + 1) // 2, (h + 1) // 2
    cv, ck = [0.0] * (nw * nh), [0.0] * (nw * nh)
    for y in range(h):
        for x in range(w):
            k = known[y * w + x]
            if k:
                j = (y // 2) * nw + x // 2
                cv[j] += vals[y * w + x] * k
                ck[j] += k
    for j in range(nw * nh):
        if ck[j]:
            cv[j] /= ck[j]
            ck[j] = min(1.0, ck[j])
    cv = push_pull(cv, ck, nw, nh)
    out = list(vals)
    for y in range(h):
        fy = min(nh - 1.0, max(0.0, (y - 0.5) / 2))
        y0 = int(fy)
        y1, ay = min(nh - 1, y0 + 1), fy - y0
        for x in range(w):
            k = known[y * w + x]
            if k < 1:
                fx = min(nw - 1.0, max(0.0, (x - 0.5) / 2))
                x0 = int(fx)
                x1, ax = min(nw - 1, x0 + 1), fx - x0
                c = ((cv[y0 * nw + x0] * (1 - ax) + cv[y0 * nw + x1] * ax) * (1 - ay) +
                     (cv[y1 * nw + x0] * (1 - ax) + cv[y1 * nw + x1] * ax) * ay)
                out[y * w + x] = vals[y * w + x] * k + c * (1 - k)
    return out


def make_backdrop(pictures, w, h):
    """(S, U, known, alpha) bytes of the shared backdrop from the original photos [(RGBA, corner colour)]."""
    good = [(px, [255 - x for x in c]) for px, c in pictures if sum((255 - x) ** 2 for x in c) > 900]   # not white
    if len(good) < 4:
        raise ValueError('too few pre-race photos with a team colour')
    sv, uv, known = [0.0] * (w * h), [0.0] * (w * h), [0.0] * (w * h)
    for p in range(w * h):
        i = p * 4
        ss, us = [], []
        for px, d in good:
            # P_k = s*255 - s*t*255 * d_k/255 for the 3 channels: least squares for a = s*255, b = s*t
            sd, dd = d[0] + d[1] + d[2], d[0] * d[0] + d[1] * d[1] + d[2] * d[2]
            sp, spd = px[i] + px[i + 1] + px[i + 2], px[i] * d[0] + px[i + 1] * d[1] + px[i + 2] * d[2]
            det = 3 * dd - sd * sd
            if det < 1:
                continue
            b = (sp * sd - 3 * spd) / det
            ss.append(min(255.0, max(0.0, (sp + b * sd) / 3)))
            us.append(min(255.0, max(0.0, b * 255)))
        n = len(ss)
        if not n:
            continue
        ss.sort()
        us.sort()
        sv[p], uv[p] = ss[n // 2], us[n // 2]
        # the same in most photos and light (the tyres are black in every one)
        known[p] = 1.0 if max(ss[3 * n // 4] - ss[n // 4], us[3 * n // 4] - us[n // 4]) < 20 and sv[p] >= 150 else 0.0
    for _ in range(2):          # not the drivers' edges
        grown = list(known)
        for p in range(w * h):
            if not known[p]:
                x, y = p % w, p // w
                for q in (p - 1 if x else p, p + 1 if x < w - 1 else p, p - w if y else p, p + w if y < h - 1 else p):
                    grown[q] = 0.0
        known = grown
    sv, uv = push_pull(sv, known, w, h), push_pull(uv, known, w, h)
    # the left edge is never covered: its alpha per row is the backdrop's straight bottom edge
    rows = [sorted(px[(y * w + 40) * 4 + 3] for px, _ in pictures)[len(pictures) // 2] for y in range(h)]
    return (bytes(round(v) for v in sv), bytes(round(v) for v in uv), bytes(255 if k else 0 for k in known),
            b''.join(bytes((a,)) * w for a in rows))


def write_backdrop(usr, base):
    """Makes the backdrop from the game's 512 x 512 pre-race photos: <base>.png (R = S, G = U, B = known, A = alpha)
    and <base>.json (each photo's corner colour, by driver id). Returns the colours."""
    game = season_pack.Game(usr)
    pics, cols = [], {}
    for n in game.names:
        lo = n.lower().replace('\\', '/')
        if not (lo.startswith('frontend/textures/prerace/drivers/') and lo.endswith('.gtf')):
            continue
        raw = next((game.get(a, n) for a in game.where(n)), None)
        w, h, px = gtf.decode_level(gtf.Gtf(raw), 0) if raw else (0, 0, b'')
        if (w, h) == (512, 512):
            px = gtf.flip_rows(w, h, px)
            cols[Path(lo).stem] = corner_colour(w, px)
            pics.append((px, cols[Path(lo).stem]))
    s, u, known, a = make_backdrop(pics, 512, 512)
    out = bytearray(512 * 512 * 4)
    out[0::4], out[1::4], out[2::4], out[3::4] = s, u, known, a
    base = Path(base)
    base.with_suffix('.png').write_bytes(png_bytes(512, 512, bytes(out)))
    base.with_suffix('.json').write_text(json.dumps(cols), encoding='utf-8', newline='\n')
    return cols


# ---------------------------------------------------------------------- packs
def usrdir(game):
    g = Path(game or '')
    if not game:
        return None
    for c in (g / 'USRDIR', g, g / 'PS3_GAME' / 'USRDIR'):
        if (c / 'offline.wad').exists():
            return c
    return None


ORIGINALS = {}      # usrdir -> the game's entities export (read once)
FILES = {}          # pack folder -> the pack paths template.json lists (from open, for rims)


def original_of(usr):
    if not usr:
        return None
    key = str(usr)
    if key not in ORIGINALS:
        ORIGINALS[key] = entities.export(entities.parse(season_pack.Game(usr).get('offline.wad', 'entities.bin')))
    return ORIGINALS[key]


def load_json(p):
    return json.loads(p.read_text(encoding='utf-8')) if p.exists() else None


def fill_defaults(ents, original, log):
    """Values older packs lack: nationality (2026-11-21 drivers, 2026-11-22 teams) from the game, the Quick Race grid
    (2026-11-29)."""
    for section in ('drivers', 'teams'):
        orig = {r['id']: r for r in (original or {}).get(section, [])}
        for r in ents.get(section, []):
            if 'nationality' not in r and orig.get(r['id'], {}).get('nationality'):
                r['nationality'] = orig[r['id']]['nationality']
    if season_pack.grid_defaults(ents) and log:
        log.append("Quick Race grid: the game's groups and pace 50 filled in (saved with the next Save)")


@functools.lru_cache(maxsize=2)
def game_driver_positions(usr):
    return season_pack.game_driver_positions(season_pack.Game(usr)) if usr else {}


def cmd_open(a):
    pack, usr, log = Path(a['pack']), usrdir(a.get('game')), []
    ents = load_json(pack / 'DATABASE' / 'entities.json')
    if ents and entities.migrate(ents):
        log.append('DATABASE/entities.json: older field names updated (saved with the next Save)')
    manifest = load_json(pack / 'template.json') or {}
    if n := season_pack.drop_unused_textures(pack, manifest):
        (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
        log.append(f'{pack.name}: {n} rim pictures the game never uses removed (WHEELS/Alloys/*_Blurred_N)')
    roles = manifest.get('teams')
    if roles is None and manifest:
        # packs made before 2026-11-14: the livery roles found in the game's models now
        roles = {}
        if usr:
            game = season_pack.Game(usr)
            for team, model in season_pack.TEAMS.items():
                roles[team] = season_pack.livery_roles(game, team, model)
                roles[team].update(season_pack.wheel_roles(ents or {'cars': []}, team, manifest.get('files', {})))
        log.append(f'{pack.name}: made by an older version (no WHEELS folder, no "used in" data): create a new pack '
                   f'to get every feature')
    elif roles and not manifest.get('new_reflection_masks') and usr:
        # packs made before 2026-11-30: reflection masks for the liveries without a reflection map
        n = season_pack.write_new_reflection_masks(season_pack.Game(usr), pack, manifest)
        (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
        log.append(f'{pack.name}: {n} reflection masks added (cars that had one reflectivity all over)')
    if roles and usr and not any(i.get('map_icon') for i in manifest.get('files', {}).values()):
        # packs made before 2026-12-06: the teams' track map dots
        n = season_pack.write_map_icons(season_pack.Game(usr), pack, manifest)
        (pack / 'template.json').write_text(json.dumps(manifest, indent=1), newline='\n')
        log.append(f'{pack.name}: {n} track map dots added (CARS/<team>/ui/MapIcon.png)')
    roles = roles or {}
    FILES[str(pack)] = list(manifest.get('files', {}))
    dyn = load_json(pack / 'DATABASE' / 'dynamics.json')
    if dyn and season_pack.dynamics.migrate(dyn):
        log.append('DATABASE/dynamics.json: older field names updated (saved with the next Save)')
    original = original_of(usr)
    if (pack / 'DATABASE/grid_base.bin').is_file():
        original = entities.export(entities.parse((pack / 'DATABASE/grid_base.bin').read_bytes()))
    if original:
        race_teams, race_drivers = entities.race_ids(original)
    else:       # the 2006 cars (models <Team>06) and the drivers in their seats
        race_teams = [t for t, model in season_pack.TEAMS.items() if model.endswith('06')]
        race_drivers = [t.get(k) for t, k in entities.seats((ents or {}).get('teams', []), race_teams)]
    lineup = None
    if ents and original:
        problems = entities.lineup_problems(ents, original)
        if problems:
            fixed = copy.deepcopy(ents)
            lineup = {'problems': problems, 'done': entities.repair(fixed, original), 'fixed': fixed}
    if ents:
        fill_defaults(ents, original, log)
        if lineup:
            fill_defaults(lineup['fixed'], original, None)
    # each picture: where the game uses it, and whether it is a greyscale mask merged into another file's alpha
    files = {}
    for rel, info in manifest.get('files', {}).items():
        team = Path(rel).parts[1] if rel.startswith('CARS/') else None
        used = info.get('used_in') or season_pack.used_in(rel, info.get('targets', []), roles.get(team))
        files[rel] = {'used': [season_pack.USED_IN_TEXT[u] for u in used if u in season_pack.USED_IN_TEXT]}
        if info.get('alpha_of'):
            files[rel]['mask'] = True
        if info.get('garage'):      # a team's part of a pit garage sheet (season_pack.GARAGE_PARTS)
            files[rel] = {'used': ['pit garages'], 'title': info['garage'].get('title', '')}
        if info.get('map_icon'):    # a team's dot of the map dot sheet (season_pack.MAP_ICON_SHEET)
            files[rel] = {'used': ['track maps']}
    # the garage / podium figure textures of each driver: the overalls (body model) and the face (eyes model)
    figures = {}
    for rel, info in sorted(manifest.get('files', {}).items()):
        parts = rel.split('/')
        if len(parts) < 4 or parts[0] != 'DRIVERS' or parts[2] != 'figure' or rel.endswith('_n.png'):
            continue
        for key, end in (('body', '_Body.sg'), ('eyes', '_Eyes.sg')):
            if any(t[1].endswith(end) for t in info.get('targets', [])):
                figures.setdefault(parts[1], {}).setdefault(key, rel)
    pts = pack / 'DATABASE' / 'points.txt'
    points = ' '.join(x for line in (pts.read_text(encoding='utf-8').splitlines() if pts.exists() else [])
                      for x in line.split('#')[0].split())
    orig_rows = {s: {r['id']: r for r in (original or {}).get(s, [])} for s in ('drivers', 'teams')}
    # the driver's place in each car: the pack's values over the game's (older packs have no file)
    game_pos = dict(game_driver_positions(usr))
    aliases = manifest.get('grid_aliases') or {}
    for t in race_teams:
        if t not in game_pos:
            amap = aliases.get(f'CARS/{t}') or {}
            donor = next((old for old in amap if old in game_pos), None)
            if donor:
                game_pos[t] = dict(game_pos[donor])
    pos = load_json(pack / season_pack.DRIVER_POSITIONS) or {}
    driver_positions = {t: {k: pos.get(t, {}).get(k, p[k]) for k in season_pack.DRIVER_POSITION_KEYS}
                        for t, p in game_pos.items()}
    stray_entities = track_merge.find_stray_entities_bins(pack)
    if stray_entities:
        log.append(f'WARNING: stray entities.bin outside DATABASE/ ({", ".join(stray_entities)}) — '
                   f'this can override custom drivers in-game; import tracks via the Tracks tab instead')
    return {
        'ents': ents, 'dyn': dyn, 'roles': roles, 'files': files, 'figures': figures,
        'has_template': bool(manifest), 'specular_maps': 'specular_maps' in manifest,
        'race_teams': race_teams, 'race_drivers': race_drivers, 'lineup': lineup, 'points': points,
        'known_teams': list(dict.fromkeys([*season_pack.TEAMS, *race_teams])),
        'classic_models': [t for t, m in season_pack.TEAMS.items() if not m.endswith('06')],
        'orig_drivers': {i: f'{d.get("first_name") or ""} {d.get("last_name") or ""}'.strip()
                         for i, d in orig_rows['drivers'].items()},
        'orig_teams': {i: {'driver1': t.get('driver1'), 'driver2': t.get('driver2')}
                       for i, t in orig_rows['teams'].items()},
        'steering_teams': [t for t in dict.fromkeys([*season_pack.STEERING_MODELS, *race_teams]) if (pack / 'STEERING' / t).is_dir()],
        'crew_teams': [t for t in race_teams + ['Shared'] if (pack / 'CREW' / t).is_dir()],
        'points_header': season_pack.POINTS_TXT.rsplit('\n', 2)[0],
        'driver_positions': driver_positions, 'driver_positions_game': game_pos,
        'engines': audio.engine_choices(load_json(pack / audio.ENGINES_JSON)),
        'engine_own': {t: audio.engine_sets(t) for t in audio.TEAM_SOUNDS},
        'tracks_meta': track_merge.load_tracks_state(pack).get('tracks') or {}, 'stray_entities': stray_entities,
        'stock_tracks': (original or {}).get('tracks') or [],
        'restorable_teams': team_grid.restorable_teams(pack, usr),
        'donor_teams': list(team_grid.STOCK_TEAMS),
        'log': log,
    }


def cmd_rims(a):
    """Per team: the rim and tread pictures and who shares them (cards), the tyre maker (sidewall set) and its users;
    rim and tread_dry: what the 3D tyres show."""
    pack = Path(a['pack'])
    ents = {'cars': a.get('cars') or []}
    teams = a.get('teams') or []
    # found again from the cars as they are now: template.json keeps what the pack was made with (and before
    # 2026-12-28 without the rims the database spells in another case: Red Bull, Toro Rosso)
    files = season_pack.pack_wheel_files(pack, FILES.get(str(pack), []))
    roles = {t: season_pack.wheel_roles(ents, t, files) for t in teams}
    makers = season_pack.tyre_makers(pack)
    sets = season_pack.rim_sets(pack)
    out = {}
    for tid in teams:
        r = roles[tid]
        t = {'cards': season_pack.wheel_cards(tid, r, roles), 'rim': r.get('rim')}
        car = season_pack.car_of(ents, tid)
        # the classic cars' wheels are part of the car model: no tyre maker to choose
        maker = season_pack.tyre_maker_of(car, makers) if car and car.get('wheels_wad') else None
        t['maker'] = maker
        # the rim set the car uses (none: files of no set), and whether another car uses one of its pictures
        t['rims'] = season_pack.rim_set_of(car, sets) if maker else None
        t['rims_shared'] = bool(maker and r.get('rim')) and any(
            r.get(k) and r.get(k) == o.get(k) for x, o in roles.items() if x != tid for k in ('rim', 'rim_normal'))
        side = ([f.relative_to(pack).as_posix() for f in season_pack.sidewall_files(pack, makers[maker])]
                if maker in makers else r.get('sidewall') or [])
        t['side'] = side
        t['side_users'] = [x for x in teams if x != tid and maker and
                           season_pack.tyre_maker_of(season_pack.car_of(ents, x) or {}, makers) == maker]
        t['tread_dry'] = next((x for x in r.get('tread') or [] if 'dry_blur0_ca' in x.lower()), None)
        out[tid] = t
    return {'makers': {n: season_pack.SIDEWALLS + p for n, p in makers.items()},
            'builtin': list(season_pack.TYRE_MAKERS), 'rim_sets': sets, 'teams': out}


def cmd_own_rims(a):
    pack = Path(a['pack'])
    name, made = season_pack.own_rims(pack, {'cars': a.get('cars') or []}, a['team'], FILES.get(str(pack), []))
    return {'name': name, 'files': [f.name for f in made], 'fields': season_pack.rim_sets(pack)[name]}


def cmd_new_maker(a):
    like = a.get('like') if a.get('like') in season_pack.TYRE_MAKERS else 'Bridgestone'
    made = season_pack.new_tyre_maker(Path(a['pack']), a['name'], like)
    return {'files': [f.name for f in made], 'like': like,
            'field': season_pack.SIDEWALLS + f"{a['name']}_SideWall"}   # (the cars' tyre_sidewall_texture)


def cmd_backdrop(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError("the game's backdrop needs the game folder")
    return {'colours': write_backdrop(usr, a['base'])}


def cmd_helmet_model(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('the helmet model needs the game folder')
    scene = season_pack.Game(usr).scene('offline.wad', 'Animations/Driver/Helmet/Helmet0.sg')
    if scene is None:
        raise ValueError('Animations/Driver/Helmet/Helmet0.sg is not in offline.wad')
    out = Path(a['dir'])
    stage = out / 'making'      # (the editor loads Helmet0.glb as soon as it exists: moved in when complete)
    shutil.rmtree(stage, ignore_errors=True)
    stage.mkdir(parents=True)
    season_pack.sg.cmd_gltf(scene, stage / 'Helmet0.glb')
    shutil.rmtree(out / 'Helmet0_textures', ignore_errors=True)
    if (stage / 'Helmet0_textures').exists():
        (stage / 'Helmet0_textures').replace(out / 'Helmet0_textures')
    (stage / 'Helmet0.glb').replace(out / 'Helmet0.glb')
    shutil.rmtree(stage, ignore_errors=True)
    return {'file': str(out / 'Helmet0.glb')}


def cmd_music(a):
    usr = usrdir(a.get('game'))
    replaced = audio.music_files(a['pack'])
    out = []
    for rel, label, note in audio.MUSIC:
        orig = Path(usr) / 'audio' / rel if usr else None
        repl = replaced.get(rel.lower())
        out.append({'file': rel, 'label': label, 'note': note,
                    'original': str(orig) if orig and orig.exists() else '',
                    'original_info': audio.info(orig) if orig and orig.exists() else None,
                    'replaced': str(repl) if repl else '',
                    'replaced_rel': repl.relative_to(a['pack']).as_posix() if repl else '',
                    'replaced_info': audio.info(repl) if repl and repl.suffix.lower() == '.mp3' else None})
    return {'music': out, 'dir': str(Path(a['pack']) / audio.MUSIC_DIR)}


PLAYER = audio.Player()


def cmd_play(a):
    return PLAYER.play(a['path'], float(a.get('start', 0)))


def cmd_stop(a):
    PLAYER.stop()
    return True


COMMENTARY = {}     # (usrdir, set) -> audio.Commentary
TEMP = Path(tempfile.gettempdir()) / 'f1ce_content_manager'


def commentary_set(usr, stem):
    if (str(usr), stem) not in COMMENTARY:
        COMMENTARY[str(usr), stem] = audio.Commentary(usr, stem)
    return COMMENTARY[str(usr), stem]


def cmd_commentary(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('the commentary needs the game folder')
    lang = a['lang']
    sets = [st for st in (lang, 'ts_' + lang) if (Path(usr) / 'audio' / ('com_ts' if st.startswith('ts_') else 'com')
                                                   / f'{st}.idx').exists()]
    out = {'drivers': [], 'teams': [], 'tracks': [], 'other': [], 'sets': sets}
    packs = {st: audio.commentary_files(a['pack'], st) for st in sets}

    def line(st, clip, event=None):
        c, f = commentary_set(usr, st), packs[st].get(clip)
        state = ('silenced' if f.stat().st_size == 0 else 'replaced') if f else \
            'game' if c.clips[clip][0] >= 0 else 'none'
        out = {'set': st, 'clip': clip, 'state': state, 'shared': c.uses.get(clip, 1) - 1}
        if event is not None:
            out['event'] = event
        return out
    for kind, ids, key in (('driver', audio.DRIVER_SOUNDS, 'drivers'), ('team', audio.TEAM_SOUNDS, 'teams'),
                           ('track', audio.TRACK_SOUNDS, 'tracks')):
        for k, sid in enumerate(ids):
            out[key].append({'id': sid, 'lines': [line(st, clip) for st in sets
                                                  for clip in commentary_set(usr, st).lines(kind, k)]})
    # the race, session and general lines: one entry per event, its clips (the game picks one), the English
    # transcript of its first clip as a hint (rough: Windows' speech recognizer, tools/commentary_gbr06.txt)
    hints = transcripts()
    for st in sets:
        for e, clips in commentary_set(usr, st).other_events():
            out['other'].append({'set': st, 'event': e, 'text': hints.get(e, '') if not st.startswith('ts_') else '',
                                 'lines': [line(st, clip) for clip in clips]})
    return out


@functools.lru_cache(maxsize=1)
def transcripts():
    """{event: rough English text of its first clip} (tools/commentary_gbr06.txt: event, tab, text)."""
    f = Path(__file__).parent / 'commentary_gbr06.txt'
    out = {}
    for row in f.read_text(encoding='utf-8').splitlines() if f.exists() else []:
        e, _, t = row.partition('\t')
        if e.isdigit():
            out[int(e)] = t.strip()
    return out


def cmd_clip_play(a):
    usr = usrdir(a.get('game'))
    st, clip = a['set'], int(a['clip'])
    f = None if a.get('original') else audio.commentary_files(a['pack'], st).get(clip)
    if f is not None and f.stat().st_size:
        return PLAYER.play(f)
    data = commentary_set(usr, st).clip(clip) if usr else None
    if not data:
        raise ValueError(f'{st} has no clip {clip}')
    TEMP.mkdir(exist_ok=True)
    tmp = TEMP / f'{st}_{clip}.mp3'
    tmp.write_bytes(data)
    return PLAYER.play(tmp)


def cmd_engine_play(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('the engine sounds need the game folder')
    TEMP.mkdir(exist_ok=True)
    tmp = TEMP / f'engine_{a["folder"]}.wav'
    secs = audio.engine_wav(usr, a['folder'], tmp, a.get('pack'))
    r = PLAYER.play(tmp)
    r['secs'] = secs
    return r


def cmd_engine_decode(a):
    TEMP.mkdir(exist_ok=True)
    tmp = TEMP / 'engine_import.wav'
    audio.decode_mono(a['path'], tmp)
    return {'file': str(tmp)}


DRIVER_MODEL_VERSION = 2       # (model3d.cpp has it too)


def cmd_driver_model(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('the driver model needs the game folder')
    game = season_pack.Game(usr)
    out = Path(a['dir'])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'driver.json').unlink(missing_ok=True)

    def write(archive, path, name, anim=None):
        data = game.unpack(archive, path)
        if data is None:
            return None
        try:
            scene = season_pack.sg.SceneGraph(data, inline=True)     # (the Alfa Romeo 158's are the other mesh kind)
        except ValueError as e:
            print(f'{path}: skipped ({e})', file=sys.stderr)
            return None
        if anim:        # full left ... full right: the middle is straight ahead
            season_pack.sg.set_pose(scene, anim, len(next(iter(anim.values()))) // 2)
        season_pack.sg.cmd_gltf(scene, out / f'{name}.glb', pose=True)
        return f'{name}.glb'
    write('offline.wad', 'Animations/Driver/Body/Body.sg', 'Body')
    for n in ['Helmet0', 'Helmet1', 'Helmet2'] + [f'Vent{k}' for k in range(6)]:
        write('offline.wad', f'Animations/Driver/Helmet/{n}.sg', n)
    info = {'version': DRIVER_MODEL_VERSION, 'wheels': {}, 'dashes': {}, 'heads': {}, 'bodies': {}}
    for team, files in season_pack.STEERING_MODELS.items():
        for archive, path, _ in files:
            kind = 'dashes' if 'Dash' in path else 'wheels'
            folder, anim = path.rsplit('/', 1)[0], None
            if '/Classics/' in path:    # their files' own skeleton can be in the middle of a turn (Cooper, Alfa Romeo)
                data = game.unpack(archive, f'{folder}/Steer.anim')
                anim = data and season_pack.sg.read_anim(data)
            if f := write(archive, path, ('Dash_' if kind == 'dashes' else 'Wheel_') + team, anim):
                info[kind][team] = f
            if '/Classics/' in path and kind == 'wheels':     # the classic cars' drivers have their own head and body
                for part, key in (('Head', 'heads'), ('Body', 'bodies')):
                    if f := write(archive, f'{folder}/{part}.sg', f'{part}_{team}', anim):
                        info[key][team] = f
    (out / 'driver.json').write_text(json.dumps(info, indent=1), encoding='utf-8', newline='\n')
    return info


def cmd_track_import(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('importing a track needs the game folder')
    res = track_merge.import_track(Path(a['pack']), Path(a['src']), usr)
    msg = (f"track '{res['name']}' imported into slot {res['slot']} ({res['slot_folder']}): "
           f"{res['installed_count']} file(s) ({res['source']})")
    if res['stripped']:
        msg += f"; stripped {', '.join(res['stripped'])}"
    print(msg)
    return res


def cmd_track_revert(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('reverting a track needs the game folder')
    res = track_merge.revert_track(Path(a['pack']), a['slot'], usr)
    print(f"track slot {res['slot']} ({res['slot_folder']}) reverted to stock")
    return res


def cmd_team_remove(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('removing a team needs the game folder')
    res = team_grid.remove_team(Path(a['pack']), a['team'], usr)
    print(f"removed team {res['name']} ({res['team']}) and drivers {', '.join(res['drivers'])} "
          f"-> {res['team_count']} teams / {res['driver_count']} cars")
    return res


def cmd_team_restore(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('restoring a team needs the game folder')
    res = team_grid.restore_team(Path(a['pack']), a['team'], usr)
    print(f"restored team {res['name']} ({res['team']}) and drivers {', '.join(res['drivers'])} "
          f"-> {res['team_count']} teams / {res['driver_count']} cars")
    return res


def cmd_team_add(a):
    usr = usrdir(a.get('game'))
    if not usr:
        raise ValueError('adding a team needs the game folder')
    res = team_grid.add_custom_team(
        Path(a['pack']),
        usr,
        team_id=a.get('team_id', ''),
        team_name=a.get('team_name', ''),
        full_name=a.get('full_name', ''),
        donor_id=a.get('donor_id', 'Midland'),
        d1_id=a.get('d1_id', ''),
        d1_first=a.get('d1_first', ''),
        d1_last=a.get('d1_last', ''),
        d1_abbr=a.get('d1_abbr', ''),
        d2_id=a.get('d2_id', ''),
        d2_first=a.get('d2_first', ''),
        d2_last=a.get('d2_last', ''),
        d2_abbr=a.get('d2_abbr', ''),
    )
    print(f"added custom team {res['name']} ({res['team']}) with drivers {', '.join(res['drivers'])} "
          f"-> {res['team_count']} teams / {res['driver_count']} cars")
    return res


COMMANDS = {'open': cmd_open, 'rims': cmd_rims, 'own_rims': cmd_own_rims, 'new_maker': cmd_new_maker, 'backdrop': cmd_backdrop,
            'helmet_model': cmd_helmet_model, 'driver_model': cmd_driver_model, 'commentary': cmd_commentary,
            'clip_play': cmd_clip_play, 'engine_play': cmd_engine_play, 'engine_decode': cmd_engine_decode, 'music': cmd_music, 'play': cmd_play, 'stop': cmd_stop,
            'track_import': cmd_track_import, 'track_revert': cmd_track_revert,
            'team_remove': cmd_team_remove, 'team_restore': cmd_team_restore, 'team_add': cmd_team_add,
            'ping': lambda a: 'pong'}


def reply(msg):
    line = json.dumps(msg, ensure_ascii=False)
    with OUT_LOCK:
        PROTOCOL.write(line + '\n')
        PROTOCOL.flush()


class Capture(io.TextIOBase):
    """What the tools print, per thread (it goes into that request's reply)."""

    def __init__(self):
        self.local = threading.local()

    def lines(self):
        if not hasattr(self.local, 'buf'):
            self.local.buf = []
        return self.local.buf

    def write(self, s):
        self.lines().append(s)
        return len(s)


CAPTURE = Capture()


def run(req):
    buf = CAPTURE.lines()
    buf.clear()
    msg = {'id': req.get('id')}
    try:
        result = COMMANDS[req['cmd']](req)
        msg.update(ok=True, result=result)
    except KeyError as e:
        msg.update(ok=False, error=f'unknown command or missing value: {e}')
    except Exception as e:      # noqa: BLE001 - the window shows it
        msg.update(ok=False, error=str(e) or type(e).__name__, trace=traceback.format_exc())
    printed = [x for x in ''.join(buf).splitlines() if x.strip()]
    if isinstance(msg.get('result'), dict) and 'log' in msg['result']:
        printed = msg['result'].pop('log') + printed
    msg['log'] = printed
    reply(msg)


def main():
    sys.stdin.reconfigure(encoding='utf-8')
    PROTOCOL.reconfigure(encoding='utf-8', newline='\n')
    sys.stdout = CAPTURE
    with contextlib.suppress(KeyboardInterrupt):
        for line in sys.stdin:
            if not line.strip():
                continue
            try:
                req = json.loads(line)
            except ValueError as e:
                reply({'id': None, 'ok': False, 'error': f'bad request: {e}', 'log': []})
                continue
            if req.get('cmd') in ('backdrop', 'helmet_model', 'driver_model'):
                threading.Thread(target=run, args=(req,), daemon=True).start()
            else:
                run(req)
    return 0


if __name__ == '__main__':
    sys.exit(main())
