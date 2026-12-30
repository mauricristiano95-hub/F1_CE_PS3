"""Dynamic 10..12 team grid management for F1CE Content Manager season packs.

Supports removing teams down to 10 teams (20 cars), restoring removed teams
(with archived editable files preserved in .removed_teams/<TeamId>/), and adding
new custom teams up to 12 teams (24 cars) cloned from any stock 2006 chassis.
"""
from __future__ import annotations

import copy
import hashlib
import json
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import dynamics  # noqa: E402
import entities  # noqa: E402
import season_pack  # noqa: E402
import track_merge  # noqa: E402
import wad  # noqa: E402

MIN_TEAMS = 10
MAX_TEAMS = 12
STOCK_TEAMS = [
    'Renault', 'McLaren', 'Ferrari', 'Toyota', 'Williams', 'Honda',
    'RedBull', 'BMW', 'Midland', 'ToroRosso', 'SuperAguri',
]
_DONOR_TEX_PREFIXES = {
    'Renault': ['textures/renault06_', 'textures/renault_'],
    'McLaren': ['textures/mclaren06_', 'textures/mclaren_'],
    'Ferrari': ['textures/ferrari06_'],
    'Toyota': ['textures/toyota06_'],
    'Williams': ['textures/williams06_'],
    'Honda': ['textures/honda06_', 'textures/honda_'],
    'RedBull': ['textures/redbull06_', 'textures/redbull_'],
    'BMW': ['textures/bmwsauber06_', 'textures/bmwsauber_'],
    'Midland': ['textures/midland06_'],
    'ToroRosso': ['textures/tororosso_'],
    'SuperAguri': ['textures/superaguri06_', 'textures/superaguri_06_', 'textures/superaguri_'],
}
_DONOR_STEER_TEX_PREFIXES = {
    'Renault': ['Textures/RenaultWheel_'],
    'McLaren': ['Textures/Mclaren_SteeringWheel_'],
    'Ferrari': ['Textures/FerrariWheel_'],
    'Toyota': ['Textures/ToyotaSteeringWheel_'],
    'Williams': ['Textures/WilliamsWheel_'],
    'Honda': ['Textures/HondaWheel_'],
    'RedBull': ['Textures/RedBullWheel_'],
    'BMW': ['Textures/BMW_SteeringWheel_'],
    'Midland': ['Textures/MidlandWheel_'],
    'ToroRosso': ['Textures/ToroRossoWheel_'],
    'SuperAguri': ['Textures/SuperAguriWheel_'],
}
ARCHIVE_DIR = '.removed_teams'
_ID_RE = re.compile(r'^[A-Za-z][A-Za-z0-9_]{1,23}$')
_ABBR_RE = re.compile(r'^[A-Za-z]{3}$')


def _read_json(path: Path):
    return json.loads(path.read_text(encoding='utf-8')) if path.is_file() else None


def _write_json(path: Path, obj):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, indent=1, ensure_ascii=False), encoding='utf-8', newline='\n')


def _load_base_sections(pack: Path, game: season_pack.Game):
    seed = pack / 'DATABASE' / 'grid_base.bin'
    if seed.is_file():
        data = seed.read_bytes()
    else:
        built = pack / 'DATABASE' / 'offline.wad' / 'entities.bin'
        if built.is_file() and not (pack / 'DATABASE' / 'entities.json').is_file():
            data = built.read_bytes()
        else:
            data = game.get('offline.wad', 'entities.bin')
    sections = entities.parse(data)
    return sections, entities.export(sections)


def _stock_sections(game: season_pack.Game):
    sections = entities.parse(game.get('offline.wad', 'entities.bin'))
    return sections, entities.export(sections)


def _record_index(records, rid: str) -> int:
    for i, r in enumerate(records):
        if r.id == rid:
            return i
    return -1


def _row_index(rows, rid: str) -> int:
    for i, r in enumerate(rows):
        if r.get('id') == rid:
            return i
    return -1


def _reindex_modern_orders(sections, ents_json: dict | None, n_teams: int):
    teams_sec = sections[entities.SECTION_NAMES.index('teams')]
    drivers_sec = sections[entities.SECTION_NAMES.index('drivers')]
    for i in range(min(n_teams, len(teams_sec.records))):
        teams_sec.records[i].words[entities.TEAM_ORDER_WORD] = i
    for i in range(min(2 * n_teams, len(drivers_sec.records))):
        drivers_sec.records[i].words[entities.DRIVER_ORDER_WORD] = i
    if ents_json is not None:
        race_t_ids = {r.id for r in teams_sec.records[:n_teams]}
        race_d_ids = {r.id for r in drivers_sec.records[:2 * n_teams]}
        ti = 0
        for row in ents_json.get('teams', []):
            if row.get('id') in race_t_ids:
                row['order'] = ti
                ti += 1
        di = 0
        for row in ents_json.get('drivers', []):
            if row.get('id') in race_d_ids:
                row['order'] = di
                di += 1


def _apply_alias_map(rel_after_group: str, amap: dict[str, str]) -> str:
    """Single-pass longest-match case-preserving alias substitution (safe when new contains old, e.g. Renault -> NotRenault)."""
    items = sorted(((k, v) for k, v in amap.items() if k), key=lambda kv: -len(kv[0]))
    if not items:
        return rel_after_group
    pat = re.compile('|'.join(re.escape(k) for k, _ in items), flags=re.I)
    by_lo = {k.lower(): v for k, v in items}

    def _repl(m: re.Match) -> str:
        s = m.group(0)
        new = by_lo[s.lower()]
        return new.lower() if s.islower() else new

    return pat.sub(_repl, rel_after_group)


def _apply_tex_rewrites(rel: str, data: bytes, tex_rewrites: dict) -> bytes:
    grp = season_pack.group_of(rel)
    rules = tex_rewrites.get(grp)
    if not rules:
        return data
    lo = rel.lower()
    if lo.endswith('/carparts.sg') or lo.endswith('_fe.sg') or lo.endswith('steeringwheel.sg'):
        patched = data
        for old_s, new_s in rules:
            ob, nb = old_s.encode('ascii'), new_s.encode('ascii')
            if len(ob) == len(nb):
                patched = patched.replace(ob, nb)
        return patched
    return data


def _unique_tex_tag(team_id: str, donor_model: str, used_tags: set[str]) -> str:
    """Create a lowercase alphanumeric tag of exact length len(donor_model) for in-place .sg texture key isolation."""
    target_len = len(donor_model)
    slug = re.sub(r'[^a-z0-9]', '', team_id.lower()) or 'team'
    digest = hashlib.sha1(f'{team_id}:{donor_model}'.encode('utf-8')).hexdigest()
    for salt in range(32):
        h = digest if salt == 0 else hashlib.sha1(f'{team_id}:{donor_model}:{salt}'.encode('utf-8')).hexdigest()
        suffix = h[:2]
        stem_len = max(1, target_len - len(suffix))
        stem = (slug + h[2:])[:stem_len]
        tag = (stem + suffix)[:target_len]
        if tag != donor_model.lower() and tag not in used_tags:
            return tag
    return digest[:target_len]


def _rebuild_database_bins(pack: Path, game: season_pack.Game, sections, ents_json: dict | None,
                           dyn_json: dict | None, manifest: dict | None):
    """Write grid_base.bin, entities.json, dynamics.json, and immediately emit runtime entities.bin / dynamics.bin / grid.txt."""
    db_dir = pack / 'DATABASE'
    db_dir.mkdir(parents=True, exist_ok=True)
    grid_base_bytes = entities.build(sections)
    (db_dir / 'grid_base.bin').write_bytes(grid_base_bytes)

    if ents_json is not None:
        _write_json(db_dir / 'entities.json', ents_json)
        season_pack.write_grid(pack, ents_json)

    # Build runtime DATABASE/offline.wad/entities.bin now so the pack is playable immediately
    work_secs = entities.parse(grid_base_bytes)
    original = entities.export(work_secs)
    edits = copy.deepcopy(ents_json) if ents_json is not None else copy.deepcopy(original)
    entities.apply(work_secs, edits)
    entities.arrange(work_secs, edits, original)
    built_bin = entities.build(work_secs)

    tracks_meta = track_merge.load_tracks_state(pack).get('tracks') or {}
    if tracks_meta:
        rows_by_id = {r.get('id'): r for r in edits.get('tracks', []) if r.get('id')}
        ordered_meta = []
        seen_meta = set()
        for r in edits.get('tracks', []):
            sid = r.get('id')
            if sid in tracks_meta and sid not in seen_meta:
                ordered_meta.append((sid, tracks_meta[sid]))
                seen_meta.add(sid)
        for sid, tinfo in tracks_meta.items():
            if sid not in seen_meta:
                ordered_meta.append((sid, tinfo))
        for slot_id, tinfo in ordered_meta:
            row = rows_by_id.get(slot_id)
            if row:
                built_bin = track_merge.apply_track_patch_to_bin(built_bin, slot_id, row, tinfo.get('raw_words'))

    ent_out = db_dir / 'offline.wad' / 'entities.bin'
    ent_out.parent.mkdir(parents=True, exist_ok=True)
    ent_out.write_bytes(built_bin)

    built_set = set((manifest or {}).get('built', []))
    built_set.add('DATABASE/offline.wad/entities.bin')

    if dyn_json is not None:
        _write_json(db_dir / 'dynamics.json', dyn_json)
        stock_dyn_bin = game.get('offline.wad', 'dynamics.bin')
        existing_dyn_path = db_dir / 'offline.wad' / 'dynamics.bin'
        existing_dyn_bin = existing_dyn_path.read_bytes() if existing_dyn_path.is_file() else None
        dyn_obj = dynamics.parse(stock_dyn_bin)
        n_dyn = dynamics.apply(dyn_obj, dyn_json)
        built_dyn = dynamics.build(dyn_obj)
        if n_dyn > 0:
            existing_dyn_path.parent.mkdir(parents=True, exist_ok=True)
            existing_dyn_path.write_bytes(built_dyn)
            built_set.add('DATABASE/offline.wad/dynamics.bin')

    if manifest is not None:
        manifest['built'] = sorted(built_set)
        _write_json(pack / 'template.json', manifest)


def _copy_tree_filtered(src: Path, dst: Path, skip_names: set[str] | None = None):
    if not src.is_dir():
        return
    skip = {s.lower() for s in (skip_names or set())}
    for p in src.rglob('*'):
        rel = p.relative_to(src)
        if any(part.lower() in skip for part in rel.parts):
            continue
        target = dst / rel
        if p.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        elif p.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, target)


def _remove_dir_if_exists(p: Path):
    if p.is_dir():
        def _onerror(func, path, exc_info):
            try:
                Path(path).chmod(0o666)
                func(path)
            except OSError:
                pass
        shutil.rmtree(p, onerror=_onerror)
        if p.is_dir():
            shutil.rmtree(p, ignore_errors=True)
    elif p.is_file():
        p.unlink(missing_ok=True)


def _donor_wad_assets(game: season_pack.Game, donor_id: str, donor_car: dict,
                      donor_d1: dict, donor_d2: dict):
    """Collect (group, archive, wad_path) tuples for all stock donor car, crew, steering, and driver assets."""
    donor_model = season_pack.TEAMS[donor_id]
    car_assets: list[tuple[str, str]] = []

    def add_if_present(lst, archive, path):
        if not path:
            return
        w = game.wads.get(archive)
        if w and wad.name_hash(path) in w.by_hash:
            if (archive, path) not in lst:
                lst.append((archive, path))

    # Car camera, logos, and 3D Frontend Garage Select backboards/desks
    add_if_present(car_assets, 'offline.wad', f'CarCameras/{donor_id}2006.bcarcam')
    add_if_present(car_assets, 'offline.wad', f'Frontend/Textures/TeamLogos/Big/{donor_id}.gtf')
    add_if_present(car_assets, 'offline.wad', f'Frontend/Textures/TeamLogos/Small/{donor_id}.gtf')
    add_if_present(car_assets, 'offline.wad', f'Frontend/Textures/DriverSelect/{donor_id}.gtf')
    for arch in ('offline.wad', 'stream.wad'):
        add_if_present(car_assets, arch, f'Models/TextureSwaps/GarageScreen_Backboards_{donor_id}.gtf')
        add_if_present(car_assets, arch, f'Models/TextureSwaps/GarageScreen_Desks_{donor_id}.gtf')

    # Car model files in Models/<donor_model>/
    for fname in (
        'AttachPoints.sg', 'CarParts.sg', 'CarParts.sgskel', 'CarParts.skel', 'Collision.col',
        'SkinnedSuspensionLeft.sg', 'SkinnedSuspensionRight.sg',
        'SteerFL.anim', 'SteerFR.anim',
        'suspensionfl.anim', 'suspensionfr.anim', 'suspensionrl.anim', 'suspensionrr.anim',
    ):
        add_if_present(car_assets, 'offline.wad', f'Models/{donor_model}/{fname}')
    add_if_present(car_assets, 'stream.wad', f'Models/{donor_model}/{donor_model}_fe.sg')

    # Driver branding texswaps referenced by car record
    for fld in ('field69', 'field70', 'field71'):
        p = donor_car.get(fld)
        if p:
            add_if_present(car_assets, 'offline.wad', p)
            add_if_present(car_assets, 'stream.wad', p)

    # In-car arms & overalls
    for fname in ('InCarArms.gtf', 'InCarArmsHiRes.gtf', 'InCarOveralls.gtf', 'InCarOverallsHiRes.gtf'):
        add_if_present(car_assets, 'offline.wad', f'teams/{donor_id}/{fname}')

    # Pit crew
    crew_assets: list[tuple[str, str]] = []
    for fname in ('MechanicOverall_C.gtf', 'MechanicOverall_CLowRes.gtf',
                  'PitcrewTextures_C.gtf', 'PitcrewTextures_CLowRes.gtf'):
        add_if_present(crew_assets, 'offline.wad', f'teams/{donor_id}/Pitcrew/{fname}')

    # Steering wheel
    steer_assets: list[tuple[str, str]] = []
    for arch, spath, _ in season_pack.STEERING_MODELS.get(donor_id, []):
        if spath.lower().endswith('steeringwheel.sg'):
            add_if_present(steer_assets, arch, spath)

    # Driver assets (helmets, portraits, podium & driver-select figures)
    def driver_assets(drow: dict) -> list[tuple[str, str]]:
        did = drow['id']
        abbr = drow['abbreviation']
        out: list[tuple[str, str]] = []
        add_if_present(out, 'offline.wad', f'drivers/{did}/Helmet/Colour.gtf')
        add_if_present(out, 'offline.wad', f'drivers/{did}/Helmet/Specular.gtf')
        add_if_present(out, 'offline.wad', f'Frontend/Textures/PreRace/Driver_Select/{did.upper()}.gtf')
        add_if_present(out, 'offline.wad', f'Frontend/Textures/PreRace/Drivers/{did.upper()}.gtf')
        add_if_present(out, 'offline.wad', f'Frontend/Textures/Drivers/{did.upper()}.gtf')
        for fpath in season_pack.figure_files(abbr):
            for arch in ('offline.wad', 'stream.wad'):
                add_if_present(out, arch, fpath)
        return out

    return car_assets, crew_assets, steer_assets, driver_assets(donor_d1), driver_assets(donor_d2)


def _seed_and_emit_group(pack: Path, game: season_pack.Game, group: str,
                         assets: list[tuple[str, str]], amap: dict[str, str],
                         tex_rewrites: dict, grid_assets: dict, built_rels: set[str]):
    """Write donor WAD files into DATABASE/asset_base/<group>/ and emit aliased runtime files into <pack>/<group>/."""
    ab_root = pack / 'DATABASE' / 'asset_base'
    for arch, wpath in assets:
        seed_rel = f'{group}/{arch.replace(".wad", ".seed")}/{wpath}'
        data = game.get(arch, wpath)
        seed_file = ab_root / seed_rel
        seed_file.parent.mkdir(parents=True, exist_ok=True)
        seed_file.write_bytes(data)

        aliased_tail = _apply_alias_map(f'/{arch}/{wpath}', amap)
        out_rel = group + aliased_tail
        grid_assets[out_rel] = seed_rel

        out_data = _apply_tex_rewrites(out_rel, data, tex_rewrites)
        out_file = pack / out_rel
        out_file.parent.mkdir(parents=True, exist_ok=True)
        out_file.write_bytes(out_data)
        built_rels.add(out_rel)


def restorable_teams(pack: Path, usr: Path | None) -> list[dict]:
    """Teams that can be restored into this pack: archived removed teams plus any missing stock 2006 teams."""
    pack = Path(pack)
    game = season_pack.Game(usr) if usr else None
    cur_race_teams: list[str] = []
    if (pack / 'DATABASE' / 'grid_base.bin').is_file():
        cur_race_teams = entities.race_ids(
            entities.export(entities.parse((pack / 'DATABASE' / 'grid_base.bin').read_bytes()))
        )[0]
    elif (pack / 'DATABASE' / 'entities.json').is_file():
        cur_race_teams = entities.race_ids(_read_json(pack / 'DATABASE' / 'entities.json'))[0]
    elif (pack / 'DATABASE' / 'offline.wad' / 'entities.bin').is_file():
        cur_race_teams = entities.race_ids(
            entities.export(entities.parse((pack / 'DATABASE' / 'offline.wad' / 'entities.bin').read_bytes()))
        )[0]
    elif game:
        cur_race_teams = list(STOCK_TEAMS)

    active = set(cur_race_teams)
    out: list[dict] = []
    seen: set[str] = set()

    arch_root = pack / ARCHIVE_DIR
    if arch_root.is_dir():
        for d in sorted(arch_root.iterdir()):
            meta = _read_json(d / 'meta.json') if d.is_dir() else None
            if not meta:
                continue
            tid = meta.get('team_id')
            if not tid or tid in active or tid in seen:
                continue
            trow = meta.get('team_row') or {}
            out.append({
                'id': tid,
                'name': trow.get('name') or trow.get('full_name') or tid,
                'archived': True,
                'stock': tid in STOCK_TEAMS,
                'drivers': list(meta.get('drivers') or []),
            })
            seen.add(tid)

    if game:
        _, stock_exp = _stock_sections(game)
        stock_by_id = {t['id']: t for t in stock_exp['teams']}
        for tid in STOCK_TEAMS:
            if tid in active or tid in seen:
                continue
            trow = stock_by_id.get(tid) or {}
            out.append({
                'id': tid,
                'name': trow.get('name') or trow.get('full_name') or tid,
                'archived': False,
                'stock': True,
                'drivers': [trow.get('driver1', ''), trow.get('driver2', '')],
            })
            seen.add(tid)
    return out


def remove_team(pack: Path, team_id: str, usr: Path) -> dict:
    """Remove an active race team (and its car + 2 drivers) from the pack, archiving its editable files."""
    pack = Path(pack)
    game = season_pack.Game(usr)
    sections, base_exp = _load_base_sections(pack, game)
    race_teams, race_drivers = entities.race_ids(base_exp)
    if len(race_teams) <= MIN_TEAMS:
        raise ValueError(f'Cannot remove team: minimum grid size is {MIN_TEAMS} teams ({MIN_TEAMS * 2} cars).')
    if team_id not in race_teams:
        raise ValueError(f'Team "{team_id}" is not an active race team in this pack.')

    ents_path = pack / 'DATABASE' / 'entities.json'
    ents_json = _read_json(ents_path)
    dyn_path = pack / 'DATABASE' / 'dynamics.json'
    dyn_json = _read_json(dyn_path)
    tmpl_path = pack / 'template.json'
    manifest = _read_json(tmpl_path)

    # Locate team, car, and its 2 seated drivers (preferring entities.json if edited)
    teams_sec = sections[entities.SECTION_NAMES.index('teams')]
    cars_sec = sections[entities.SECTION_NAMES.index('cars')]
    drivers_sec = sections[entities.SECTION_NAMES.index('drivers')]

    t_idx = _record_index(teams_sec.records, team_id)
    if t_idx < 0 or t_idx >= len(race_teams):
        raise ValueError(f'Team "{team_id}" not found in modern team slots.')

    t_row_src = (next((r for r in ents_json['teams'] if r.get('id') == team_id), None)
                 if ents_json else None) or base_exp['teams'][t_idx]
    d1_id = t_row_src.get('driver1')
    d2_id = t_row_src.get('driver2')
    if not d1_id or not d2_id or d1_id == d2_id:
        base_t = base_exp['teams'][t_idx]
        d1_id, d2_id = base_t['driver1'], base_t['driver2']
    if d1_id not in race_drivers or d2_id not in race_drivers:
        raise ValueError(f'Team "{team_id}" drivers ({d1_id}, {d2_id}) are not valid race drivers.')

    c_idx = _record_index(cars_sec.records, f'{team_id}2006')
    if c_idx < 0:
        c_idx = _record_index(cars_sec.records, team_id)
    if c_idx < 0:
        c_idx = t_idx
    car_id = cars_sec.records[c_idx].id

    # Snapshot rows for archival
    arch_dir = pack / ARCHIVE_DIR / team_id
    _remove_dir_if_exists(arch_dir)
    arch_dir.mkdir(parents=True, exist_ok=True)

    team_row = copy.deepcopy(t_row_src)
    car_row = copy.deepcopy(
        (next((r for r in ents_json['cars'] if r.get('id') == car_id), None) if ents_json else None)
        or base_exp['cars'][c_idx]
    )
    driver_rows = []
    for did in (d1_id, d2_id):
        drow = (next((r for r in ents_json['drivers'] if r.get('id') == did), None) if ents_json else None)
        if drow is None:
            di = _record_index(drivers_sec.records, did)
            drow = base_exp['drivers'][di]
        driver_rows.append(copy.deepcopy(drow))

    dyn_key = str(car_row.get('dynamics_key') or team_id.lower()).lower()
    dyn_row = copy.deepcopy((dyn_json or {}).get('teams', {}).get(dyn_key)) if dyn_json else None

    # Determine pack folder groups owned by this team & its 2 drivers
    groups = [f'CARS/{team_id}', f'CREW/{team_id}', f'STEERING/{team_id}', f'DRIVERS/{d1_id}', f'DRIVERS/{d2_id}']
    manifest_files = {}
    manifest_models = {}
    manifest_ref_models = {}
    manifest_team_roles = None
    saved_aliases = {}
    saved_assets = {}
    saved_rewrites = {}
    saved_built = []
    donor_id = None

    if manifest is not None:
        mfiles = manifest.get('files') or {}
        for rel in list(mfiles):
            if any(rel == g or rel.startswith(g + '/') for g in groups):
                manifest_files[rel] = mfiles.pop(rel)
        mmodels = manifest.get('models') or {}
        for rel in list(mmodels):
            if any(rel == g or rel.startswith(g + '/') for g in groups):
                manifest_models[rel] = mmodels.pop(rel)
        mrefmodels = manifest.get('reference_models') or {}
        for rel in list(mrefmodels):
            if any(rel == g or rel.startswith(g + '/') for g in groups):
                manifest_ref_models[rel] = mrefmodels.pop(rel)
        mteams = manifest.get('teams') or {}
        if team_id in mteams:
            manifest_team_roles = mteams.pop(team_id)
        maliases = manifest.get('grid_aliases') or {}
        for g in groups:
            if g in maliases:
                saved_aliases[g] = maliases.pop(g)
                if g == f'CARS/{team_id}':
                    donor_id = next((k for k in saved_aliases[g] if k in STOCK_TEAMS), donor_id)
        massets = manifest.get('grid_assets') or {}
        for rel in list(massets):
            if any(rel.startswith(g + '/') for g in groups):
                saved_assets[rel] = massets.pop(rel)
        mrewrites = manifest.get('grid_tex_rewrites') or {}
        if f'CARS/{team_id}' in mrewrites:
            saved_rewrites[f'CARS/{team_id}'] = mrewrites.pop(f'CARS/{team_id}')
        mbuilt = manifest.get('built') or []
        keep_built = []
        for rel in mbuilt:
            if any(rel.startswith(g + '/') for g in groups):
                saved_built.append(rel)
                (pack / rel).unlink(missing_ok=True)
            else:
                keep_built.append(rel)
        manifest['built'] = keep_built

    # Archive editable folders (excluding built *.wad dirs) and asset_base seed dirs
    for g in groups:
        src = pack / g
        if src.is_dir():
            _copy_tree_filtered(src, arch_dir / 'editable' / g, skip_names={'offline.wad', 'stream.wad'})
            _remove_dir_if_exists(src)
        ab_src = pack / 'DATABASE' / 'asset_base' / g
        if ab_src.is_dir():
            _copy_tree_filtered(ab_src, arch_dir / 'asset_base' / g)
            _remove_dir_if_exists(ab_src)

    meta = {
        'team_id': team_id,
        'car_id': car_id,
        'drivers': [d1_id, d2_id],
        'stock': team_id in STOCK_TEAMS,
        'donor_id': donor_id or (dyn_row.get('_donor') if isinstance(dyn_row, dict) else None),
        'team_row': team_row,
        'car_row': car_row,
        'driver_rows': driver_rows,
        'dyn_key': dyn_key,
        'dyn_row': dyn_row,
        'manifest_files': manifest_files,
        'manifest_models': manifest_models,
        'manifest_ref_models': manifest_ref_models,
        'manifest_team_roles': manifest_team_roles,
        'grid_aliases': saved_aliases,
        'grid_assets': saved_assets,
        'grid_tex_rewrites': saved_rewrites,
        'built_rels': saved_built,
    }
    _write_json(arch_dir / 'meta.json', meta)

    # Remove records from sections (grid_base.bin)
    del teams_sec.records[t_idx]
    del cars_sec.records[c_idx]
    for did in (d1_id, d2_id):
        di = _record_index(drivers_sec.records, did)
        if di >= 0:
            del drivers_sec.records[di]

    # Remove rows from entities.json
    if ents_json is not None:
        ents_json['teams'] = [r for r in ents_json['teams'] if r.get('id') != team_id]
        ents_json['cars'] = [r for r in ents_json['cars'] if r.get('id') != car_id]
        ents_json['drivers'] = [r for r in ents_json['drivers'] if r.get('id') not in (d1_id, d2_id)]

    # Re-point any track historical 2005 stat fields referencing the removed team or its 2 drivers
    # so both Build and in-game track/Career UIs stay valid (saving originals for restore_team).
    fallback_team = teams_sec.records[0].id
    fallback_drv = drivers_sec.records[0].id
    removed_team_h = entities.name_hash(team_id)
    removed_drv_hs = {entities.name_hash(d1_id), entities.name_hash(d2_id)}
    fallback_team_h = entities.name_hash(fallback_team)
    fallback_drv_h = entities.name_hash(fallback_drv)
    tracks_sec = sections[entities.SECTION_NAMES.index('tracks')]
    saved_track_refs = {}
    for tr in tracks_sec.records:
        for wi in (61, 62, 63):
            if tr.words[wi] in removed_drv_hs:
                tr.words[wi] = fallback_drv_h
        if tr.words[64] == removed_team_h:
            tr.words[64] = fallback_team_h
    if ents_json is not None:
        for trow in ents_json.get('tracks', []):
            tid = trow.get('id')
            for fk in ('pole_2005_driver', 'lap_record_driver', 'winner_2005_driver'):
                if trow.get(fk) in (d1_id, d2_id):
                    saved_track_refs.setdefault(tid, {})[fk] = trow[fk]
                    trow[fk] = fallback_drv
            if trow.get('winner_2005_team') == team_id:
                saved_track_refs.setdefault(tid, {})['winner_2005_team'] = trow['winner_2005_team']
                trow['winner_2005_team'] = fallback_team
    if saved_track_refs:
        meta['track_refs'] = saved_track_refs
        _write_json(arch_dir / 'meta.json', meta)

    # Remove custom team entry from dynamics.json (keep stock team entries untouched)
    if dyn_json is not None and team_id not in STOCK_TEAMS:
        (dyn_json.get('teams') or {}).pop(dyn_key, None)

    n_after = len(race_teams) - 1
    _reindex_modern_orders(sections, ents_json, n_after)
    _rebuild_database_bins(pack, game, sections, ents_json, dyn_json, manifest)

    return {
        'team': team_id,
        'name': team_row.get('name') or team_id,
        'drivers': [d1_id, d2_id],
        'team_count': n_after,
        'driver_count': n_after * 2,
    }


def restore_team(pack: Path, team_id: str, usr: Path) -> dict:
    """Restore a previously removed team (from .removed_teams/) or a missing stock 2006 team."""
    pack = Path(pack)
    game = season_pack.Game(usr)
    sections, base_exp = _load_base_sections(pack, game)
    race_teams, race_drivers = entities.race_ids(base_exp)
    if len(race_teams) >= MAX_TEAMS:
        raise ValueError(f'Cannot restore team: maximum grid size is {MAX_TEAMS} teams ({MAX_TEAMS * 2} cars).')
    if team_id in race_teams:
        raise ValueError(f'Team "{team_id}" is already in this pack.')

    stock_secs, stock_exp = _stock_sections(game)
    ents_path = pack / 'DATABASE' / 'entities.json'
    ents_json = _read_json(ents_path)
    dyn_path = pack / 'DATABASE' / 'dynamics.json'
    dyn_json = _read_json(dyn_path)
    tmpl_path = pack / 'template.json'
    manifest = _read_json(tmpl_path)

    teams_sec = sections[entities.SECTION_NAMES.index('teams')]
    cars_sec = sections[entities.SECTION_NAMES.index('cars')]
    drivers_sec = sections[entities.SECTION_NAMES.index('drivers')]
    n_cur = len(race_teams)

    arch_dir = pack / ARCHIVE_DIR / team_id
    meta = _read_json(arch_dir / 'meta.json') if arch_dir.is_dir() else None

    if meta:
        car_id = meta['car_id']
        d1_id, d2_id = meta['drivers']
        if d1_id in race_drivers or d2_id in race_drivers:
            raise ValueError(f'Cannot restore "{team_id}": driver id ({d1_id} or {d2_id}) is already in use.')
        team_row = meta['team_row']
        car_row = meta['car_row']
        driver_rows = meta['driver_rows']

        if team_id in STOCK_TEAMS:
            st_ti = _record_index(stock_secs[1].records, team_id)
            st_ci = _record_index(stock_secs[2].records, car_id)
            if st_ci < 0:
                st_ci = st_ti
            st_d1i = _record_index(stock_secs[0].records, d1_id)
            st_d2i = _record_index(stock_secs[0].records, d2_id)
            t_rec = copy.deepcopy(stock_secs[1].records[st_ti])
            c_rec = copy.deepcopy(stock_secs[2].records[st_ci])
            d1_rec = copy.deepcopy(stock_secs[0].records[st_d1i])
            d2_rec = copy.deepcopy(stock_secs[0].records[st_d2i])
        else:
            donor = meta.get('donor_id') or 'Midland'
            donor_match = next((t for t in STOCK_TEAMS if t.lower() == str(donor).lower()), 'Midland')
            st_ti = _record_index(stock_secs[1].records, donor_match)
            st_ci = st_ti
            st_d1_id = stock_exp['teams'][st_ti]['driver1']
            st_d2_id = stock_exp['teams'][st_ti]['driver2']
            st_d1i = _record_index(stock_secs[0].records, st_d1_id)
            st_d2i = _record_index(stock_secs[0].records, st_d2_id)
            t_rec = entities.clone_record(stock_secs[1].records[st_ti], team_id, teams_sec.string_fields)
            c_rec = entities.clone_record(stock_secs[2].records[st_ci], car_id, cars_sec.string_fields)
            d1_rec = entities.clone_record(stock_secs[0].records[st_d1i], d1_id, drivers_sec.string_fields)
            d2_rec = entities.clone_record(stock_secs[0].records[st_d2i], d2_id, drivers_sec.string_fields)

        teams_sec.records.insert(n_cur, t_rec)
        cars_sec.records.insert(n_cur, c_rec)
        drivers_sec.records.insert(2 * n_cur, d1_rec)
        drivers_sec.records.insert(2 * n_cur + 1, d2_rec)

        # Apply saved row values onto the inserted binary records so grid_base.bin is self-consistent
        entities.apply(sections, {'teams': [team_row], 'cars': [car_row], 'drivers': driver_rows})

        if ents_json is not None:
            ents_json['teams'].insert(n_cur, copy.deepcopy(team_row))
            ents_json['cars'].insert(n_cur, copy.deepcopy(car_row))
            ents_json['drivers'].insert(2 * n_cur, copy.deepcopy(driver_rows[0]))
            ents_json['drivers'].insert(2 * n_cur + 1, copy.deepcopy(driver_rows[1]))
            saved_trefs = meta.get('track_refs') or {}
            if saved_trefs:
                for trow in ents_json.get('tracks', []):
                    patch = saved_trefs.get(trow.get('id'))
                    if patch:
                        trow.update(patch)
                entities.apply(sections, {'tracks': ents_json['tracks']})

        if dyn_json is not None and meta.get('dyn_row') is not None:
            dyn_json.setdefault('teams', {})[meta['dyn_key']] = copy.deepcopy(meta['dyn_row'])

        # Restore archived editable files and asset_base seed files
        _copy_tree_filtered(arch_dir / 'editable', pack)
        _copy_tree_filtered(arch_dir / 'asset_base', pack / 'DATABASE' / 'asset_base')

        if manifest is not None:
            manifest.setdefault('files', {}).update(meta.get('manifest_files') or {})
            if meta.get('manifest_models'):
                manifest.setdefault('models', {}).update(meta['manifest_models'])
            if meta.get('manifest_ref_models'):
                manifest.setdefault('reference_models', {}).update(meta['manifest_ref_models'])
            if meta.get('manifest_team_roles') is not None:
                manifest.setdefault('teams', {})[team_id] = meta['manifest_team_roles']
            if meta.get('grid_aliases'):
                manifest.setdefault('grid_aliases', {}).update(meta['grid_aliases'])
            if meta.get('grid_assets'):
                manifest.setdefault('grid_assets', {}).update(meta['grid_assets'])
            if meta.get('grid_tex_rewrites'):
                manifest.setdefault('grid_tex_rewrites', {}).update(meta['grid_tex_rewrites'])

            # Re-emit runtime files for grid_assets so custom restored teams are immediately playable
            tex_rewrites = dict(manifest.get('grid_tex_rewrites') or {})
            if 'CARS/ForceIndia' not in tex_rewrites and 'CARS/ForceIndia' in (manifest.get('grid_aliases') or {}):
                tex_rewrites['CARS/ForceIndia'] = [['textures/midland06_', 'textures/vjm01fi08_']]
            built_set = set(manifest.get('built') or [])
            for out_rel, seed_rel in (meta.get('grid_assets') or {}).items():
                sf = pack / 'DATABASE' / 'asset_base' / seed_rel
                if sf.is_file():
                    data = _apply_tex_rewrites(out_rel, sf.read_bytes(), tex_rewrites)
                    of = pack / out_rel
                    of.parent.mkdir(parents=True, exist_ok=True)
                    of.write_bytes(data)
                    built_set.add(out_rel)
            manifest['built'] = sorted(built_set)

        _remove_dir_if_exists(arch_dir)
        restored_name = team_row.get('name') or team_id
    else:
        if team_id not in STOCK_TEAMS:
            raise ValueError(f'No archived data found for team "{team_id}".')
        st_ti = _record_index(stock_secs[1].records, team_id)
        st_ci = st_ti
        team_row = copy.deepcopy(stock_exp['teams'][st_ti])
        car_row = copy.deepcopy(stock_exp['cars'][st_ci])
        d1_id, d2_id = team_row['driver1'], team_row['driver2']
        if d1_id in race_drivers or d2_id in race_drivers:
            raise ValueError(f'Cannot restore "{team_id}": stock drivers ({d1_id}, {d2_id}) already exist in pack.')
        st_d1i = _record_index(stock_secs[0].records, d1_id)
        st_d2i = _record_index(stock_secs[0].records, d2_id)
        d1_row = copy.deepcopy(stock_exp['drivers'][st_d1i])
        d2_row = copy.deepcopy(stock_exp['drivers'][st_d2i])
        team_row.setdefault('grid_group', season_pack.GRID_GROUPS.get(team_id, 4.0))
        d1_row.setdefault('grid_pace', 50.0)
        d2_row.setdefault('grid_pace', 50.0)

        teams_sec.records.insert(n_cur, copy.deepcopy(stock_secs[1].records[st_ti]))
        cars_sec.records.insert(n_cur, copy.deepcopy(stock_secs[2].records[st_ci]))
        drivers_sec.records.insert(2 * n_cur, copy.deepcopy(stock_secs[0].records[st_d1i]))
        drivers_sec.records.insert(2 * n_cur + 1, copy.deepcopy(stock_secs[0].records[st_d2i]))

        if ents_json is not None:
            ents_json['teams'].insert(n_cur, team_row)
            ents_json['cars'].insert(n_cur, car_row)
            ents_json['drivers'].insert(2 * n_cur, d1_row)
            ents_json['drivers'].insert(2 * n_cur + 1, d2_row)

        if dyn_json is not None:
            dk = str(car_row.get('dynamics_key') or team_id.lower()).lower()
            if dk not in (dyn_json.get('teams') or {}):
                stock_dyn = dynamics.export(dynamics.parse(game.get('offline.wad', 'dynamics.bin')))
                if dk in stock_dyn.get('teams', {}):
                    dyn_json.setdefault('teams', {})[dk] = stock_dyn['teams'][dk]

        restored_name = team_row.get('name') or team_id

    n_after = n_cur + 1
    _reindex_modern_orders(sections, ents_json, n_after)
    _rebuild_database_bins(pack, game, sections, ents_json, dyn_json, manifest)

    return {
        'team': team_id,
        'name': restored_name,
        'drivers': [d1_id, d2_id],
        'team_count': n_after,
        'driver_count': n_after * 2,
        'restored': True,
    }


def add_custom_team(
    pack: Path,
    usr: Path,
    *,
    team_id: str,
    team_name: str,
    full_name: str,
    donor_id: str,
    d1_id: str,
    d1_first: str,
    d1_last: str,
    d1_abbr: str,
    d2_id: str,
    d2_first: str,
    d2_last: str,
    d2_abbr: str,
) -> dict:
    """Add a new custom race team (and its car + 2 drivers) cloned from a stock 2006 donor team."""
    pack = Path(pack)
    team_id = team_id.strip()
    team_name = team_name.strip() or team_id
    full_name = full_name.strip() or team_name
    d1_id, d2_id = d1_id.strip().lower(), d2_id.strip().lower()
    d1_first, d1_last = d1_first.strip() or 'Driver', d1_last.strip() or 'One'
    d2_first, d2_last = d2_first.strip() or 'Driver', d2_last.strip() or 'Two'
    d1_abbr, d2_abbr = d1_abbr.strip().upper(), d2_abbr.strip().upper()

    if not _ID_RE.match(team_id):
        raise ValueError('Team ID must start with a letter and use 2–24 letters, digits, or underscores.')
    if not _ID_RE.match(d1_id) or not _ID_RE.match(d2_id):
        raise ValueError('Driver IDs must start with a letter and use 2–24 letters, digits, or underscores.')
    if d1_id == d2_id:
        raise ValueError('Driver 1 and Driver 2 must have different IDs.')
    if not _ABBR_RE.match(d1_abbr) or not _ABBR_RE.match(d2_abbr):
        raise ValueError('Driver abbreviations must be exactly 3 letters (e.g. SUT, WIN).')
    if d1_abbr == d2_abbr:
        raise ValueError('Driver 1 and Driver 2 must have different 3-letter abbreviations.')
    if donor_id not in STOCK_TEAMS:
        raise ValueError(f'Donor team "{donor_id}" must be one of: {", ".join(STOCK_TEAMS)}.')

    game = season_pack.Game(usr)
    sections, base_exp = _load_base_sections(pack, game)
    race_teams, race_drivers = entities.race_ids(base_exp)
    if len(race_teams) >= MAX_TEAMS:
        raise ValueError(f'Cannot add team: maximum grid size is {MAX_TEAMS} teams ({MAX_TEAMS * 2} cars).')

    all_team_ids = {t['id'].lower() for t in base_exp['teams']}
    all_car_ids = {c['id'].lower() for c in base_exp['cars']}
    all_drv_ids = {d['id'].lower() for d in base_exp['drivers']}
    if team_id.lower() in all_team_ids or f'{team_id}2006'.lower() in all_car_ids:
        raise ValueError(f'Team ID "{team_id}" already exists in this pack.')
    if d1_id in all_drv_ids:
        raise ValueError(f'Driver ID "{d1_id}" already exists in this pack.')
    if d2_id in all_drv_ids:
        raise ValueError(f'Driver ID "{d2_id}" already exists in this pack.')

    stock_secs, stock_exp = _stock_sections(game)
    st_ti = _record_index(stock_secs[1].records, donor_id)
    st_ci = st_ti
    donor_team_exp = stock_exp['teams'][st_ti]
    donor_car_exp = stock_exp['cars'][st_ci]
    donor_d1_id, donor_d2_id = donor_team_exp['driver1'], donor_team_exp['driver2']
    st_d1i = _record_index(stock_secs[0].records, donor_d1_id)
    st_d2i = _record_index(stock_secs[0].records, donor_d2_id)
    donor_d1_exp = stock_exp['drivers'][st_d1i]
    donor_d2_exp = stock_exp['drivers'][st_d2i]
    donor_model = season_pack.TEAMS[donor_id]

    ents_path = pack / 'DATABASE' / 'entities.json'
    ents_json = _read_json(ents_path)
    dyn_path = pack / 'DATABASE' / 'dynamics.json'
    dyn_json = _read_json(dyn_path)
    tmpl_path = pack / 'template.json'
    manifest = _read_json(tmpl_path)

    # Pick next unused car numbers
    used_nums = {int(d.get('car_number') or 0) for d in (ents_json or base_exp)['drivers']}
    next_nums = []
    cand = 23
    while len(next_nums) < 2:
        if cand not in used_nums and cand != 13:
            next_nums.append(cand)
        cand += 1

    n_cur = len(race_teams)
    car_id = f'{team_id}2006'
    car_model = f'{team_id}06'
    dyn_key = team_id.lower()

    # Build exported JSON rows for the new team, car, and 2 drivers
    new_team_row = copy.deepcopy(donor_team_exp)
    new_team_row.update({
        'id': team_id,
        'full_name': full_name,
        'name': team_name,
        'name_with_engine': team_name,
        'driver1': d1_id,
        'driver2': d2_id,
        'folder': f'teams/{team_id}',
        'key': team_id,
        'order': n_cur,
        'grid_group': 4.0,
    })

    def _remap_car_path(val):
        if not isinstance(val, str):
            return val
        return _apply_alias_map(val, {donor_model: car_model, donor_id: team_id})

    new_car_row = copy.deepcopy(donor_car_exp)
    new_car_row.update({
        'id': car_id,
        'folder': f'vehicles/{car_id}',
        'model_key': f'{team_id}_06',
        'dynamics_key': dyn_key,
        'model_dir': f'Models/{car_model}/',
        'frontend_model': f'Models/{car_model}/{car_model}_fe.sg',
        'collision_file': f'Models/{car_model}/Collision.col',
        'field69': _remap_car_path(donor_car_exp.get('field69')),
        'field70': _remap_car_path(donor_car_exp.get('field70')),
        'field71': _remap_car_path(donor_car_exp.get('field71')),
    })

    def _make_driver_row(donor_d, did, first, last, abbr, num, order_idx):
        row = copy.deepcopy(donor_d)
        row.update({
            'id': did,
            'first_name': first,
            'last_name': last,
            'short_name': f'{first[0]}. {last}',
            'display_name': last,
            'abbreviation': abbr,
            'abbreviation2': abbr,
            'folder': f'drivers/{did}',
            'key': did,
            'car_number': num,
            'order': order_idx,
            'grid_pace': 50.0,
        })
        return row

    new_d1_row = _make_driver_row(donor_d1_exp, d1_id, d1_first, d1_last, d1_abbr, next_nums[0], 2 * n_cur)
    new_d2_row = _make_driver_row(donor_d2_exp, d2_id, d2_first, d2_last, d2_abbr, next_nums[1], 2 * n_cur + 1)

    # Clone binary records and insert into sections right before classic teams / playerdriver
    teams_sec = sections[entities.SECTION_NAMES.index('teams')]
    cars_sec = sections[entities.SECTION_NAMES.index('cars')]
    drivers_sec = sections[entities.SECTION_NAMES.index('drivers')]

    t_rec = entities.clone_record(stock_secs[1].records[st_ti], team_id, teams_sec.string_fields)
    c_rec = entities.clone_record(stock_secs[2].records[st_ci], car_id, cars_sec.string_fields)
    d1_rec = entities.clone_record(stock_secs[0].records[st_d1i], d1_id, drivers_sec.string_fields)
    d2_rec = entities.clone_record(stock_secs[0].records[st_d2i], d2_id, drivers_sec.string_fields)

    teams_sec.records.insert(n_cur, t_rec)
    cars_sec.records.insert(n_cur, c_rec)
    drivers_sec.records.insert(2 * n_cur, d1_rec)
    drivers_sec.records.insert(2 * n_cur + 1, d2_rec)
    entities.apply(sections, {'teams': [new_team_row], 'cars': [new_car_row], 'drivers': [new_d1_row, new_d2_row]})

    if ents_json is not None:
        ents_json['teams'].insert(n_cur, new_team_row)
        ents_json['cars'].insert(n_cur, new_car_row)
        ents_json['drivers'].insert(2 * n_cur, new_d1_row)
        ents_json['drivers'].insert(2 * n_cur + 1, new_d2_row)

    # Dynamics entry cloned from donor
    if dyn_json is not None:
        donor_dk = str(donor_car_exp.get('dynamics_key') or donor_id.lower()).lower()
        donor_dyn = (dyn_json.get('teams') or {}).get(donor_dk)
        if donor_dyn is None:
            stock_dyn = dynamics.export(dynamics.parse(game.get('offline.wad', 'dynamics.bin')))
            donor_dyn = stock_dyn.get('teams', {}).get(donor_dk)
        if donor_dyn is not None:
            cloned_dyn = copy.deepcopy(donor_dyn)
            cloned_dyn['_donor'] = donor_dk
            dyn_json.setdefault('teams', {})[dyn_key] = cloned_dyn

    # Seed binary assets, alias maps, texture namespace rewrite, and editable folders
    car_assets, crew_assets, steer_assets, d1_assets, d2_assets = _donor_wad_assets(
        game, donor_id, donor_car_exp, donor_d1_exp, donor_d2_exp
    )
    car_alias = {donor_id: team_id}
    if donor_model.lower() != f'{donor_id}06'.lower():
        car_alias[donor_model] = car_model
    steer_donor_key = str(donor_car_exp.get('dynamics_key') or donor_id.lower())
    steer_alias = {donor_id: team_id}
    if steer_donor_key.lower() != donor_id.lower():
        steer_alias[steer_donor_key] = dyn_key

    d1_alias = {donor_d1_id: d1_id, f'/{donor_d1_exp["abbreviation"].lower()}_': f'/{d1_abbr.lower()}_',
                f'/{donor_d1_exp["abbreviation"].lower()}.': f'/{d1_abbr.lower()}.'}
    d2_alias = {donor_d2_id: d2_id, f'/{donor_d2_exp["abbreviation"].lower()}_': f'/{d2_abbr.lower()}_',
                f'/{donor_d2_exp["abbreviation"].lower()}.': f'/{d2_abbr.lower()}.'}

    used_tags = set()
    if manifest is not None:
        for rules in (manifest.get('grid_tex_rewrites') or {}).values():
            for _, new_s in rules:
                used_tags.add(re.sub(r'^textures/', '', new_s, flags=re.I).removesuffix('_').lower())
    tex_rewrite_rule = []
    for old_pref in _DONOR_TEX_PREFIXES.get(donor_id, [f'textures/{donor_model.lower()}_']):
        old_stem = old_pref.removeprefix('textures/').removesuffix('_')
        tex_tag = _unique_tex_tag(team_id, old_stem, used_tags)
        used_tags.add(tex_tag.lower())
        tex_rewrite_rule.append([old_pref, f'textures/{tex_tag}_'])
    steer_rewrite_rule = []
    for old_pref in _DONOR_STEER_TEX_PREFIXES.get(donor_id, []):
        lead = old_pref[:len('Textures/')]
        old_stem = old_pref[len('Textures/'):].removesuffix('_')
        tex_tag = _unique_tex_tag(team_id, old_stem, used_tags)
        used_tags.add(tex_tag.lower())
        steer_rewrite_rule.append([old_pref, f'{lead}{tex_tag}_'])
    tex_rewrites = dict((manifest or {}).get('grid_tex_rewrites') or {})
    tex_rewrites[f'CARS/{team_id}'] = tex_rewrite_rule
    if steer_rewrite_rule:
        tex_rewrites[f'STEERING/{team_id}'] = steer_rewrite_rule

    grid_assets = dict((manifest or {}).get('grid_assets') or {})
    built_rels = set((manifest or {}).get('built') or [])

    _seed_and_emit_group(pack, game, f'CARS/{team_id}', car_assets, car_alias, tex_rewrites, grid_assets, built_rels)
    _seed_and_emit_group(pack, game, f'CREW/{team_id}', crew_assets, {donor_id: team_id}, tex_rewrites, grid_assets, built_rels)
    _seed_and_emit_group(pack, game, f'STEERING/{team_id}', steer_assets, steer_alias, tex_rewrites, grid_assets, built_rels)
    _seed_and_emit_group(pack, game, f'DRIVERS/{d1_id}', d1_assets, d1_alias, tex_rewrites, grid_assets, built_rels)
    _seed_and_emit_group(pack, game, f'DRIVERS/{d2_id}', d2_assets, d2_alias, tex_rewrites, grid_assets, built_rels)

    # Copy editable folders + template.json file/model entries from donor.
    # If the donor team was removed from the active grid, ALWAYS prefer its .removed_teams/<donor>/editable/
    # archive first so any locked/zombie leftover file in pack/<group> cannot mask the real donor assets.
    if manifest is not None:
        donor_active = donor_id in race_teams

        def _src_group_dir(g: str) -> Path | None:
            arch_cand = pack / ARCHIVE_DIR / donor_id / 'editable' / g
            live_cand = pack / g
            if not donor_active and arch_cand.is_dir():
                return arch_cand
            if live_cand.is_dir():
                # Guard against a leftover zombie dir (e.g. a single locked model file after removal)
                has_real = any(
                    p.is_file() and p.suffix.lower() == '.png'
                    for p in live_cand.rglob('*')
                )
                if has_real or not arch_cand.is_dir():
                    return live_cand
            return arch_cand if arch_cand.is_dir() else None

        donor_meta = _read_json(pack / ARCHIVE_DIR / donor_id / 'meta.json') or {}
        donor_mfiles = dict(manifest.get('files') or {})
        donor_mfiles.update(donor_meta.get('manifest_files') or {})
        donor_mmodels = dict(manifest.get('models') or {})
        donor_mmodels.update(donor_meta.get('manifest_models') or {})
        donor_mrefs = dict(manifest.get('reference_models') or {})
        donor_mrefs.update(donor_meta.get('manifest_ref_models') or {})

        group_pairs = [
            (f'CARS/{donor_id}', f'CARS/{team_id}'),
            (f'CREW/{donor_id}', f'CREW/{team_id}'),
            (f'STEERING/{donor_id}', f'STEERING/{team_id}'),
            (f'DRIVERS/{donor_d1_id}', f'DRIVERS/{d1_id}'),
            (f'DRIVERS/{donor_d2_id}', f'DRIVERS/{d2_id}'),
        ]
        mfiles = manifest.setdefault('files', {})
        mmodels = manifest.setdefault('models', {})
        mrefs = manifest.setdefault('reference_models', {})

        def _rename_model_files(model_dir: Path, old_prefix: str, new_prefix: str):
            """Rename <Donor>*.{glb,obj,mtl} -> <TeamId>*.{glb,obj,mtl} so 3D View and Build find them."""
            if not model_dir.is_dir():
                return
            for f in sorted(model_dir.iterdir()):
                if not f.is_file():
                    continue
                if f.name.startswith(old_prefix) and f.suffix.lower() in ('.glb', '.obj', '.mtl'):
                    new_name = new_prefix + f.name[len(old_prefix):]
                    dst_f = model_dir / new_name
                    if f.suffix.lower() == '.obj':
                        orig_st = f.stat()
                        txt = f.read_text(encoding='utf-8', errors='replace')
                        txt = re.sub(
                            rf'^(mtllib\s+){re.escape(old_prefix)}',
                            rf'\1{new_prefix}',
                            txt,
                            flags=re.M,
                        )
                        dst_f.write_text(txt, encoding='utf-8', newline='\n')
                        # Preserve original mtime so .obj does not appear newer than .glb to the 3D viewer / Build
                        os.utime(dst_f, (orig_st.st_atime, orig_st.st_mtime))
                        if dst_f != f:
                            f.unlink(missing_ok=True)
                    elif dst_f != f:
                        f.replace(dst_f)

        for src_g, dst_g in group_pairs:
            src_dir = _src_group_dir(src_g)
            if src_dir:
                _copy_tree_filtered(src_dir, pack / dst_g, skip_names={'offline.wad', 'stream.wad', 'MapIcon.png'})
                # Remove shared pit-garage sheet crops from custom team CREW folder (only 11 stock pit slots exist)
                if dst_g.startswith('CREW/'):
                    for gp in (pack / dst_g).glob('Garage_*.png'):
                        gp.unlink(missing_ok=True)
                elif dst_g.startswith('CARS/'):
                    _rename_model_files(pack / dst_g / 'model', donor_id, team_id)
                elif dst_g.startswith('STEERING/'):
                    _rename_model_files(pack / dst_g / 'model', f'{donor_id}_SteeringWheel', f'{team_id}_SteeringWheel')
            for rel, info in donor_mfiles.items():
                if not rel.startswith(src_g + '/'):
                    continue
                if info.get('map_icon') or info.get('garage'):
                    continue
                new_rel = dst_g + rel[len(src_g):]
                new_info = copy.deepcopy(info)
                if new_info.get('alpha_of') and new_info['alpha_of'].startswith(src_g + '/'):
                    new_info['alpha_of'] = dst_g + new_info['alpha_of'][len(src_g):]
                mfiles[new_rel] = new_info
            for rel, info in donor_mmodels.items():
                if not rel.startswith(src_g + '/'):
                    continue
                tail = rel[len(src_g):]
                if dst_g.startswith('CARS/'):
                    tail = re.sub(rf'^(/model/){re.escape(donor_id)}', rf'\1{team_id}', tail)
                elif dst_g.startswith('STEERING/'):
                    tail = re.sub(rf'^(/model/){re.escape(donor_id)}_SteeringWheel', rf'\1{team_id}_SteeringWheel', tail)
                new_rel = dst_g + tail
                if (pack / new_rel).is_file():
                    new_info = copy.deepcopy(info)
                    new_info['sha1'] = season_pack.sha1(pack / new_rel)
                    mmodels[new_rel] = new_info
            for rel, sha in donor_mrefs.items():
                if not rel.startswith(src_g + '/'):
                    continue
                new_rel = dst_g + rel[len(src_g):]
                if (pack / new_rel).is_file():
                    mrefs[new_rel] = sha

        donor_roles = (manifest.get('teams') or {}).get(donor_id) or donor_meta.get('manifest_team_roles')
        if donor_roles:
            new_roles = {}
            old_prefix = f'CARS/{donor_id}/'
            new_prefix = f'CARS/{team_id}/'
            for k, v in donor_roles.items():
                if isinstance(v, str) and v.startswith(old_prefix):
                    new_roles[k] = new_prefix + v[len(old_prefix):]
                elif isinstance(v, list):
                    new_roles[k] = [new_prefix + x[len(old_prefix):] if isinstance(x, str) and x.startswith(old_prefix) else x for x in v]
                else:
                    new_roles[k] = copy.deepcopy(v)
            manifest.setdefault('teams', {})[team_id] = new_roles

        aliases = manifest.setdefault('grid_aliases', {})
        aliases[f'CARS/{team_id}'] = car_alias
        aliases[f'CREW/{team_id}'] = {donor_id: team_id}
        aliases[f'STEERING/{team_id}'] = steer_alias
        aliases[f'DRIVERS/{d1_id}'] = d1_alias
        aliases[f'DRIVERS/{d2_id}'] = d2_alias
        manifest['grid_assets'] = grid_assets
        manifest['grid_tex_rewrites'] = tex_rewrites
        manifest['built'] = sorted(built_rels)

    n_after = n_cur + 1
    _reindex_modern_orders(sections, ents_json, n_after)
    _rebuild_database_bins(pack, game, sections, ents_json, dyn_json, manifest)

    return {
        'team': team_id,
        'name': team_name,
        'drivers': [d1_id, d2_id],
        'team_count': n_after,
        'driver_count': n_after * 2,
        'restored': False,
    }
