"""Modular Track Manager diff/merge helpers for F1CE Content Manager.

Single Source of Truth rule:
  - No custom track inside a managed Season Pack ships its own offline.wad/entities.bin or update.wad/entities.bin.
  - Track metadata (names, laps, minimap float32 coordinates, etc.) is merged into DATABASE/entities.json (tracks
    section only) and compiled into DATABASE/offline.wad/entities.bin, preserving 100% of drivers, teams, cars,
    countries, and all other track slots.
  - Track assets (.tbf, .sg, .pvs, .bcam, .crowd, .fkt, .gtf) are isolated under TRACKS/<slot_folder>/.
"""
from __future__ import annotations

import configparser
import copy
import json
import re
import shutil
import struct
import tempfile
import zipfile
from pathlib import Path
from typing import Any

import calendar_mod
import dynamics
import entities
import wad

TRACKS_SECTION_IDX = entities.SECTION_NAMES.index('tracks')


def _u32_to_f32_exact(w: int) -> float:
    """Decode big-endian IEEE-754 float32 to Python float without 6-decimal rounding."""
    return struct.unpack('>f', struct.pack('>I', w & 0xFFFFFFFF))[0]


def _f32_to_u32(v: float) -> int:
    return struct.unpack('>I', struct.pack('>f', float(v)))[0]


def _covered_word_indices(sec_tracks) -> set[int]:
    covered = {0, 1} | set(sec_tracks.string_fields)
    for idx, spec in entities.TRACK_FIELDS.items():
        if isinstance(spec, tuple):
            cnt = spec[2] if len(spec) > 2 else 1
            for j in range(cnt):
                covered.add(idx + j)
        else:
            covered.add(idx)
    return covered


def _record_strings(sec, rec) -> dict[int, str | None]:
    out = {}
    for i in sec.string_fields:
        w = rec.words[i]
        out[i] = None if w == 0xFFFFFFFF else entities.decode_text(rec.starts[w])
    return out


def find_mod_entities_bin(mod_dir: Path) -> list[Path]:
    """Find any entities.bin inside offline.wad/ or update.wad/ markers of a folder."""
    found = []
    for p in sorted(mod_dir.rglob('entities.bin')):
        if not p.is_file():
            continue
        parts_low = [c.lower() for c in p.relative_to(mod_dir).parts[:-1]]
        if any(c in ('offline.wad', 'update.wad') for c in parts_low):
            found.append(p)
    return found


def find_stray_entities_bins(pack: Path) -> list[str]:
    """Return pack-relative paths of any entities.bin inside a .wad marker OUTSIDE DATABASE/."""
    pack = Path(pack)
    stray = []
    for p in find_mod_entities_bin(pack):
        rel = p.relative_to(pack).as_posix()
        if not rel.lower().startswith('database/'):
            stray.append(rel)
    return stray


def diff_track_entities(stock_bin: bytes, mod_bin: bytes) -> dict[str, dict[str, Any]]:
    """Compare stock entities.bin vs mod entities.bin and extract ONLY changed track records."""
    stock_secs = entities.parse(stock_bin)
    mod_secs = entities.parse(mod_bin)

    s_tracks = stock_secs[TRACKS_SECTION_IDX]
    m_tracks = mod_secs[TRACKS_SECTION_IDX]

    stock_by_id = {r.id: r for r in s_tracks.records}
    hash_maps = {
        'c': entities._id_map(mod_secs, 'countries'),
        'd': entities._id_map(mod_secs, 'drivers'),
        't': entities._id_map(mod_secs, 'teams'),
    }
    covered = _covered_word_indices(m_tracks)

    diffs: dict[str, dict[str, Any]] = {}
    for m_rec in m_tracks.records:
        s_rec = stock_by_id.get(m_rec.id)
        if s_rec is None:
            continue

        patch: dict[str, Any] = {}
        raw_words: dict[str, str] = {}

        s_str = _record_strings(s_tracks, s_rec)
        m_str = _record_strings(m_tracks, m_rec)
        for i in m_tracks.string_fields:
            fname = entities.field_name('tracks', i)
            if fname in ('id', 'key'):
                continue
            if m_str[i] != s_str[i]:
                patch[fname] = m_str[i]

        for i, spec in entities.TRACK_FIELDS.items():
            if not isinstance(spec, tuple):
                continue
            kind, fname = spec[0], spec[1]
            cnt = spec[2] if len(spec) > 2 else 1
            s_slice = s_rec.words[i:i + cnt]
            m_slice = m_rec.words[i:i + cnt]
            if s_slice == m_slice:
                continue
            if kind in hash_maps:
                v = m_slice[0]
                patch[fname] = hash_maps[kind].get(v, f'#{v:08x}')
            elif kind == 'f':
                vals = [_u32_to_f32_exact(w) for w in m_slice]
                patch[fname] = vals[0] if cnt == 1 else vals
            else:
                vals = [w - (1 << 32) if w & 0x80000000 else w for w in m_slice]
                patch[fname] = vals[0] if cnt == 1 else vals

        for idx in range(len(m_rec.words)):
            if idx in covered:
                continue
            if m_rec.words[idx] != s_rec.words[idx]:
                raw_words[str(idx)] = f'0x{m_rec.words[idx]:08x}'

        if patch or raw_words:
            diffs[m_rec.id] = {'entity_patch': patch, 'raw_words': raw_words}

    return diffs


def _slot_folder_from_row(row: dict[str, Any], slot_id: str) -> str:
    raw = (row.get('folder') or slot_id).replace('\\', '/').strip('/')
    return raw.split('/')[-1].lower()


def extract_legacy_track_manifest(
    mod_dir: Path,
    stock_bin: bytes,
    *,
    mod_id: str | None = None,
    name: str | None = None,
    version: str = 'legacy',
    author: str = '',
) -> dict[str, Any]:
    """Generate a v1 track.json manifest from a legacy track mod folder."""
    ent_files = find_mod_entities_bin(mod_dir)
    offline_ent = next(
        (p for p in ent_files if 'offline.wad' in [c.lower() for c in p.parts]),
        ent_files[0] if ent_files else None,
    )
    if offline_ent is None:
        raise ValueError(f'no track.json and no offline.wad/entities.bin found in {mod_dir.name}')

    diffs = diff_track_entities(stock_bin, offline_ent.read_bytes())
    if len(diffs) != 1:
        raise ValueError(f'expected 1 modified track slot in {mod_dir.name}, found {list(diffs.keys())}')

    slot_id, diff = next(iter(diffs.items()))
    stock_tracks = entities.export(entities.parse(stock_bin))['tracks']
    stock_row = next(r for r in stock_tracks if r['id'] == slot_id)
    slot_folder = _slot_folder_from_row(stock_row, slot_id)

    return {
        'format_version': 1,
        'id': mod_id or mod_dir.name,
        'name': name or diff['entity_patch'].get('circuit_name') or mod_dir.name,
        'version': version,
        'author': author,
        'slot': slot_id,
        'slot_folder': slot_folder,
        'entity_patch': diff['entity_patch'],
        'raw_words': diff['raw_words'],
    }


def apply_track_patch_to_json(
    entities_json: dict[str, Any],
    slot_id: str,
    entity_patch: dict[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Merge entity_patch into entities_json['tracks'] for slot_id ONLY.

    Returns (updated_entities_json, previous_track_row_snapshot).
    """
    updated = copy.deepcopy(entities_json)
    tracks = updated.get('tracks', [])
    for idx, row in enumerate(tracks):
        if row.get('id') == slot_id:
            snapshot = copy.deepcopy(row)
            merged_row = dict(row)
            for k, v in entity_patch.items():
                if k in ('id', 'key'):
                    continue
                merged_row[k] = copy.deepcopy(v)
            tracks[idx] = merged_row
            return updated, snapshot
    raise KeyError(f"track slot '{slot_id}' not found in DATABASE/entities.json")


def apply_track_patch_to_bin(
    base_bin: bytes,
    slot_id: str,
    entity_patch: dict[str, Any],
    raw_words: dict[str, str] | None = None,
) -> bytes:
    """Apply a track-only patch directly to an entities.bin (bit-exact IEEE-754 float32).

    Preserves 100% of drivers, teams, cars, countries, and all other tracks byte-for-byte.
    """
    sections = entities.parse(base_bin)
    sec = sections[TRACKS_SECTION_IDX]
    rec = next((r for r in sec.records if r.id == slot_id), None)
    if rec is None:
        raise KeyError(f"track slot '{slot_id}' not found in entities.bin")

    hash_maps = {
        'c': ('country', entities._id_map(sections, 'countries')),
        'd': ('driver', entities._id_map(sections, 'drivers')),
        't': ('team', entities._id_map(sections, 'teams')),
    }

    cur_strings = {i: (None if rec.words[i] == 0xFFFFFFFF else rec.starts[rec.words[i]]) for i in sec.string_fields}
    new_strings = dict(cur_strings)
    for i in sec.string_fields:
        fname = entities.field_name('tracks', i)
        if fname in entity_patch and fname not in ('id', 'key'):
            v = entity_patch[fname]
            new_strings[i] = None if v is None else entities.encode_text(v)

    if new_strings != cur_strings:
        pool = bytearray(rec.starts[0] + b'\0')
        starts = {0: rec.starts[0]}
        nstr = 1
        for i in sec.string_fields:
            v = new_strings[i]
            if v is None:
                rec.words[i] = 0xFFFFFFFF
            else:
                rec.words[i] = len(pool)
                starts[len(pool)] = v
                pool += v + b'\0'
                nstr += 1
        rec.pool, rec.nstrings, rec.starts = bytes(pool), nstr, starts

    for i, spec in entities.TRACK_FIELDS.items():
        if not isinstance(spec, tuple):
            continue
        kind, fname = spec[0], spec[1]
        cnt = spec[2] if len(spec) > 2 else 1
        if fname not in entity_patch or entity_patch[fname] is None:
            continue
        v = entity_patch[fname]
        if kind in hash_maps:
            label, hmap = hash_maps[kind]
            nw = entities.name_hash(v)
            if nw not in hmap and not str(v).startswith('#'):
                if fname in ('pole_2005_driver', 'lap_record_driver',
                             'winner_2005_driver', 'winner_2005_team') and hmap:
                    nw = next(iter(hmap))
                else:
                    raise ValueError(f"{rec.id}: {fname} '{v}' is not a valid {label}")
            rec.words[i] = nw
        elif kind == 'f':
            vals = [v] if cnt == 1 else list(v)[:cnt]
            for j, fv in enumerate(vals):
                rec.words[i + j] = _f32_to_u32(float(fv))
        else:
            vals = [v] if cnt == 1 else list(v)[:cnt]
            for j, iv in enumerate(vals):
                rec.words[i + j] = int(iv) & 0xFFFFFFFF

    for idx_str, hex_val in (raw_words or {}).items():
        rec.words[int(idx_str)] = int(hex_val, 16) & 0xFFFFFFFF

    return entities.build(sections)


def _unwrap_mod_root(root: Path) -> Path:
    """If an extracted ZIP has a single top-level folder (and no root files), step into it."""
    entries = [p for p in root.iterdir() if p.name != '__MACOSX']
    if len(entries) == 1 and entries[0].is_dir():
        return entries[0]
    return root


def _track_dir(pack: Path, slot_folder: str) -> Path:
    """pack/TRACKS/<slot_folder>. The name comes from a downloaded track.json or a shared pack's TRACKS/tracks.json and
    the folder is deleted on import and revert: only one plain folder name is accepted."""
    name = str(slot_folder or '')
    if not name or name in ('.', '..') or any(c in name for c in '/\\:') or Path(name).name != name:
        raise ValueError(f"invalid track slot folder '{slot_folder}'")
    return pack / 'TRACKS' / name


def _is_stripped_wad_file(parts_low: list[str]) -> bool:
    """Return True for archive entries that must never be copied from a track mod into TRACKS/."""
    if len(parts_low) < 2:
        return False
    fname = parts_low[-1]
    parents = parts_low[:-1]
    if 'offline.wad' in parents or 'update.wad' in parents:
        if fname in ('entities.bin', 'dynamics.bin'):
            return True
    if 'offline.wad' in parents:
        sub = '/'.join(parts_low[parts_low.index('offline.wad') + 1:])
        if sub in (
            '_unknown/b6c4f36c.bin',
            'frontend/graph/offline.luc',
            '_unknown/d01fd9ad.bin',
            'frontend/graph/pausemenu/customrace1p.luc',
        ):
            return True
    return False


def find_mod_dynamics_bin(mod_dir: Path) -> Path | None:
    """Find offline.wad/dynamics.bin inside a mod folder, if present."""
    for p in sorted(mod_dir.rglob('dynamics.bin')):
        if not p.is_file():
            continue
        parts_low = [c.lower() for c in p.relative_to(mod_dir).parts[:-1]]
        if 'offline.wad' in parts_low:
            return p
    return None


def _extract_full_record_patch(sec, rec, hash_maps, base_rec=None) -> tuple[dict[str, Any], dict[str, str]]:
    """Extract all string + known fields of a track record, plus uncovered raw words differing from base_rec."""
    covered = _covered_word_indices(sec)
    patch: dict[str, Any] = {}
    raw_words: dict[str, str] = {}

    strs = _record_strings(sec, rec)
    for i in sec.string_fields:
        fname = entities.field_name('tracks', i)
        if fname in ('id', 'key'):
            continue
        patch[fname] = strs[i]

    for i, spec in entities.TRACK_FIELDS.items():
        if not isinstance(spec, tuple):
            continue
        kind, fname = spec[0], spec[1]
        cnt = spec[2] if len(spec) > 2 else 1
        sl = rec.words[i:i + cnt]
        if kind in hash_maps:
            v = sl[0]
            patch[fname] = hash_maps[kind].get(v, f'#{v:08x}')
        elif kind == 'f':
            vals = [_u32_to_f32_exact(w) for w in sl]
            patch[fname] = vals[0] if cnt == 1 else vals
        else:
            vals = [w - (1 << 32) if w & 0x80000000 else w for w in sl]
            patch[fname] = vals[0] if cnt == 1 else vals

    if base_rec is not None:
        for idx in range(len(rec.words)):
            if idx in covered:
                continue
            if rec.words[idx] != base_rec.words[idx]:
                raw_words[str(idx)] = f'0x{rec.words[idx]:08x}'

    return patch, raw_words


def diff_all_track_entities(stock_bin: bytes, mod_bin: bytes) -> tuple[dict[str, dict[str, Any]], list[dict[str, Any]]]:
    """Return (modified_stock_diffs, appended_extra_records) comparing stock vs mod entities.bin."""
    modified = diff_track_entities(stock_bin, mod_bin)
    stock_secs = entities.parse(stock_bin)
    mod_secs = entities.parse(mod_bin)
    s_tracks = stock_secs[TRACKS_SECTION_IDX]
    m_tracks = mod_secs[TRACKS_SECTION_IDX]
    stock_by_id = {r.id for r in s_tracks.records}
    base_rec = next((r for r in s_tracks.records if r.id.lower() == 'suzuka'), s_tracks.records[-1])
    hash_maps = {
        'c': entities._id_map(mod_secs, 'countries'),
        'd': entities._id_map(mod_secs, 'drivers'),
        't': entities._id_map(mod_secs, 'teams'),
    }
    appended: list[dict[str, Any]] = []
    for m_rec in m_tracks.records:
        if m_rec.id in stock_by_id:
            continue
        patch, raw_words = _extract_full_record_patch(m_tracks, m_rec, hash_maps, base_rec)
        appended.append({'id': m_rec.id, 'entity_patch': patch, 'raw_words': raw_words})
    return modified, appended


def _sanitize_slot_id(raw: str, existing_ids: set[str], existing_folders: set[str]) -> tuple[str, str]:
    """Build a unique ASCII alphanumeric CamelCase slot id (<= 16 chars) and lower-case folder name."""
    tokens = [t for t in re.split(r'[^A-Za-z0-9]+', str(raw or '').strip()) if t]
    if not tokens:
        base = 'ExtraTrack'
    elif len(tokens) == 1:
        tok = tokens[0]
        base = tok[:1].upper() + tok[1:]
    else:
        base = ''.join(t[:1].upper() + t[1:].lower() for t in tokens)
    base = base[:16] or 'ExtraTrack'

    ids_low = {s.lower() for s in existing_ids}
    flds_low = {s.lower() for s in existing_folders}
    cand = base
    n = 2
    while cand.lower() in ids_low or cand.lower() in flds_low:
        suffix = str(n)
        cand = base[:max(1, 16 - len(suffix))] + suffix
        n += 1
    return cand, cand.lower()


def _old_map_stem(base_row: dict[str, Any], base_id: str) -> str:
    m = re.search(r'Map(.+?)512', str(base_row.get('map512') or ''), re.IGNORECASE)
    if m:
        return m.group(1)
    return str(base_row.get('display_name') or base_id)


def _rewrite_prefix_ci(name: str, old_prefix: str, new_prefix: str, valid_next: str) -> str | None:
    nl, ol = name.lower(), old_prefix.lower()
    if nl.startswith(ol) and len(name) > len(old_prefix) and name[len(old_prefix)] in valid_next:
        return new_prefix + name[len(old_prefix):]
    return None


def _remap_extra_asset_path(
    marker: str,
    sub_parts: list[str],
    old_folder: str,
    old_disp: str,
    old_id: str,
    old_map: str,
    new_id: str,
    new_folder: str,
) -> str | None:
    """Remap a replace-slot track mod's asset path to a standalone extra slot folder/id."""
    if not sub_parts:
        return None
    m_low = marker.lower()
    sub_low = [c.lower() for c in sub_parts]

    if m_low == 'usrdir':
        if len(sub_low) >= 3 and sub_low[0] == 'tracks' and sub_low[1] == old_folder.lower():
            out_parts = list(sub_parts)
            out_parts[1] = new_folder
            fname = out_parts[-1]
            rewritten = _rewrite_prefix_ci(fname, old_folder, new_folder, '._')
            if rewritten is not None:
                out_parts[-1] = rewritten
            return 'USRDIR/' + '/'.join(out_parts)
        if len(sub_low) == 2 and sub_low[0] == 'tvoverlays' and sub_low[1].endswith('.gtf'):
            return f'USRDIR/tvoverlays/{new_folder}.gtf'
        if len(sub_low) >= 3 and sub_low[0] == 'frontend' and sub_low[1] == 'textures':
            out_parts = list(sub_parts)
            fname = out_parts[-1]
            fl = fname.lower()
            if fl.endswith('.gtf'):
                stem = fname[:-4]
                sl = stem.lower()
                for cand in (old_disp, old_id):
                    if sl == cand.lower():
                        out_parts[-1] = f'{new_folder}.gtf'
                        break
                    if sl == f'j_{cand.lower()}':
                        out_parts[-1] = f'j_{new_folder}.gtf'
                        break
            return 'USRDIR/' + '/'.join(out_parts)
        return 'USRDIR/' + '/'.join(sub_parts)

    if m_low == 'offline.wad':
        if _is_stripped_wad_file(['offline.wad'] + sub_low):
            return None
        out_parts = list(sub_parts)
        fname = out_parts[-1]
        fl = fname.lower()
        top = sub_low[0]
        if top == 'faketimes' and len(out_parts) == 2:
            for cand in (old_disp, old_id):
                rw = _rewrite_prefix_ci(fname, cand, new_id, '_')
                if rw is not None:
                    out_parts[-1] = rw
                    break
        elif top == 'frontend' and len(sub_low) >= 3 and sub_low[1] == 'textures' and fl.endswith('.gtf'):
            stem = fname[:-4]
            sl = stem.lower()
            for cand in (old_disp, old_id):
                if sl == cand.lower():
                    out_parts[-1] = f'{new_id}.gtf'
                    break
                if sl == f'j_{cand.lower()}':
                    out_parts[-1] = f'J_{new_id}.gtf'
                    break
        elif top == 'hud' and len(sub_low) >= 3 and sub_low[1] == 'textures' and fl.startswith('map'):
            for cand in (old_map, old_disp, old_id):
                if cand and fl.startswith('map' + cand.lower()):
                    out_parts[-1] = 'Map' + new_id + fname[3 + len(cand):]
                    break
        elif top == 'racestrategies' and len(out_parts) == 2:
            for cand in (old_disp, old_id):
                rw = _rewrite_prefix_ci(fname, cand, new_id, '_')
                if rw is not None:
                    out_parts[-1] = rw
                    break
        elif top == 'tvoverlays' and len(out_parts) == 2 and fl.endswith('.gtf'):
            out_parts[-1] = f'{new_id}.gtf'
        return 'offline.wad/' + '/'.join(out_parts)

    return None


def _copy_track_assets(mod_root: Path, pack: Path, slot_folder: str) -> tuple[list[str], list[str]]:
    """Copy non-entities.bin track assets into pack/TRACKS/<slot_folder>/."""
    dst_base = _track_dir(pack, slot_folder)
    if dst_base.exists():
        shutil.rmtree(dst_base)
    installed: list[str] = []
    stripped: list[str] = []
    seen: set[str] = set()
    files = sorted(
        (p for p in mod_root.rglob('*') if p.is_file()),
        key=lambda p: (
            1 if any(c.lower() == 'mods' for c in p.relative_to(mod_root).parts[:-1]) else 0,
            p.relative_to(mod_root).as_posix().lower(),
        ),
    )
    for p in files:
        rel = p.relative_to(mod_root).as_posix()
        parts = rel.split('/')
        parts_low = [c.lower() for c in parts]
        if _is_stripped_wad_file(parts_low):
            stripped.append(rel)
            continue
        marker_idx = next((i for i, c in enumerate(parts_low[:-1]) if c.endswith('.wad') or c == 'usrdir'), None)
        if marker_idx is None:
            continue
        sub_rel = '/'.join(parts[marker_idx:])
        dst = dst_base / sub_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p, dst)
        out_rel = dst.relative_to(pack).as_posix()
        if out_rel not in seen:
            seen.add(out_rel)
            installed.append(out_rel)
    return installed, stripped


def _copy_extra_track_assets(
    mod_root: Path,
    pack: Path,
    slot_id: str,
    slot_folder: str,
    remap_from: dict[str, str] | None,
) -> tuple[list[str], list[str]]:
    """Copy extra-slot track assets into pack/TRACKS/<slot_folder>/ (ps3_game first so MODS overrides win)."""
    dst_base = _track_dir(pack, slot_folder)
    if dst_base.exists():
        shutil.rmtree(dst_base)
    installed: list[str] = []
    stripped: list[str] = []
    seen: set[str] = set()
    files = sorted(
        (p for p in mod_root.rglob('*') if p.is_file()),
        key=lambda p: (
            1 if any(c.lower() == 'mods' for c in p.relative_to(mod_root).parts[:-1]) else 0,
            p.relative_to(mod_root).as_posix().lower(),
        ),
    )
    for p in files:
        rel = p.relative_to(mod_root).as_posix()
        parts = rel.split('/')
        parts_low = [c.lower() for c in parts]
        if _is_stripped_wad_file(parts_low):
            stripped.append(rel)
            continue
        marker_idx = next((i for i, c in enumerate(parts_low[:-1]) if c.endswith('.wad') or c == 'usrdir'), None)
        if marker_idx is None:
            continue
        marker = parts[marker_idx]
        m_low = marker.lower()
        sub_parts = parts[marker_idx + 1:]
        if m_low not in ('offline.wad', 'usrdir'):
            stripped.append(rel)
            continue
        if remap_from is not None:
            sub_rel = _remap_extra_asset_path(
                marker,
                sub_parts,
                remap_from['old_folder'],
                remap_from['old_disp'],
                remap_from['old_id'],
                remap_from['old_map'],
                slot_id,
                slot_folder,
            )
            if sub_rel is None:
                stripped.append(rel)
                continue
        else:
            canonical_marker = 'USRDIR' if m_low == 'usrdir' else 'offline.wad'
            sub_rel = canonical_marker + '/' + '/'.join(sub_parts)
        dst = dst_base / sub_rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p, dst)
        out_rel = dst.relative_to(pack).as_posix()
        if out_rel not in seen:
            seen.add(out_rel)
            installed.append(out_rel)
    return installed, stripped


def _read_pack_ini(mod_root: Path) -> dict[str, str]:
    """Read [pack] name/version/author from pack.ini at mod_root or one level down (e.g. MODS/<name>/pack.ini)."""
    candidates = [mod_root / 'pack.ini']
    candidates.extend(sorted(mod_root.glob('*/pack.ini')))
    candidates.extend(sorted(mod_root.glob('MODS/*/pack.ini')))
    for p in candidates:
        if not p.is_file():
            continue
        try:
            cp = configparser.ConfigParser(interpolation=None)
            cp.read(p, encoding='utf-8-sig')
            if cp.has_section('pack'):
                return {
                    'name': cp.get('pack', 'name', fallback='').strip(),
                    'version': cp.get('pack', 'version', fallback='').strip(),
                    'author': cp.get('pack', 'author', fallback='').strip(),
                }
        except Exception:
            continue
    return {'name': '', 'version': '', 'author': ''}


def _clean_display_label(raw: str) -> str:
    """Strip parenthetical suffixes (e.g. '(Beta)', '(replaces ...)') and prettify underscores."""
    s = re.sub(r'\s*\([^)]*\)\s*', ' ', str(raw or '')).strip()
    s = re.sub(r'[_\-]+', ' ', s)
    s = re.sub(r'\s+', ' ', s).strip()
    return s


def _fill_extra_track_support_files(
    pack: Path,
    slot_id: str,
    slot_folder: str,
    base_row: dict[str, Any],
    stock_usrdir: Path,
    installed: list[str],
) -> None:
    """Populate missing support/core files (core track, TT fallback, skies, *.txt, baudio, crowd, UI, HUD maps)."""
    dst_base = _track_dir(pack, slot_folder)
    seen = set(installed)

    def _record(path: Path) -> None:
        out_rel = path.relative_to(pack).as_posix()
        if out_rel not in seen:
            seen.add(out_rel)
            installed.append(out_rel)

    base_folder = _slot_folder_from_row(base_row, base_row['id'])
    # Stock folder on disk is lower-case except Jerez (handled by case-insensitive lookup on Windows / fallback).
    src_track_dir = stock_usrdir / 'tracks' / base_folder
    if not src_track_dir.exists():
        cand = stock_usrdir / 'tracks' / base_row['id']
        if cand.exists():
            src_track_dir = cand

    dst_track_dir = dst_base / 'USRDIR' / 'tracks' / slot_folder
    if src_track_dir.is_dir():
        # *.txt config files
        for txt in sorted(src_track_dir.glob('*.txt')):
            dst = dst_track_dir / txt.name
            if not dst.exists():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(txt, dst)
                _record(dst)
        # skies/*.ddsn
        skies_dir = src_track_dir / 'skies'
        if skies_dir.is_dir():
            for sky in sorted(skies_dir.glob('*.ddsn')):
                dst = dst_track_dir / 'skies' / sky.name
                if not dst.exists():
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(sky, dst)
                    _record(dst)
        # core track files + baudio + crowd files (preserves any modded file already copied)
        core_and_support = (
            '.bcam', '.tbf', '_normal.sg', '_normal.pvs', '_lod.sg', '_lod.pvs', '_racingline.sg',
            '.baudio', '_normal_crowd.crowd', '_qualifying_crowd.crowd',
        )
        for suffix in core_and_support:
            src = src_track_dir / (src_track_dir.name + suffix)
            if not src.exists():
                src = src_track_dir / (base_folder + suffix)
            dst = dst_track_dir / (slot_folder + suffix)
            if src.exists() and not dst.exists():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
                _record(dst)

    # Time Trial files: prefer the slot's own _normal/_lod so partial mods (Suzuka East, Indy Oval) use their
    # modded layout in Time Trial instead of stock, falling back to stock _timetest*.
    tt_pairs = (
        ('_timetest.sg', '_normal.sg'),
        ('_timetest.pvs', '_normal.pvs'),
        ('_timetest_lod.sg', '_lod.sg'),
        ('_timetest_lod.pvs', '_lod.pvs'),
    )
    for tt_sfx, local_sfx in tt_pairs:
        dst = dst_track_dir / (slot_folder + tt_sfx)
        if dst.exists():
            continue
        local_src = dst_track_dir / (slot_folder + local_sfx)
        if local_src.exists():
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(local_src, dst)
            _record(dst)
        elif src_track_dir.is_dir():
            stk_src = src_track_dir / (src_track_dir.name + tt_sfx)
            if not stk_src.exists():
                stk_src = src_track_dir / (base_folder + tt_sfx)
            if stk_src.exists():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(stk_src, dst)
                _record(dst)

    # Fill missing offline.wad entries from the base track in stock offline.wad
    base_disp = str(base_row.get('display_name') or base_row['id'])
    base_map = _old_map_stem(base_row, base_row['id'])
    base_city = str(base_row.get('city') or '').strip().replace(' ', '_')
    w = wad.Wad(stock_usrdir / 'offline.wad')

    def _fill_wad(dst_sub: str, src_candidates: list[str]) -> None:
        dst = dst_base / 'offline.wad' / dst_sub
        if dst.exists():
            return
        for cand in src_candidates:
            if not cand:
                continue
            data = w.get(cand)
            if data is not None:
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
                _record(dst)
                return

    for diff in ('easy', 'hard'):
        _fill_wad(f'FakeTimes/{slot_id}_{diff}.fkt', [f'FakeTimes/{base_disp}_{diff}.fkt', f'FakeTimes/{base_row["id"]}_{diff}.fkt'])
    _fill_wad(f'RaceStrategies/{slot_id}_100.bin', [f'RaceStrategies/{base_disp}_100.bin', f'RaceStrategies/{base_row["id"]}_100.bin'])
    _fill_wad(f'TVOverlays/{slot_id}.gtf', [f'TVOverlays/{base_disp}.gtf', f'TVOverlays/{base_row["id"]}.gtf'])
    for prefix in ('Overview/Tracks', 'PreRace/Tracks'):
        _fill_wad(
            f'Frontend/Textures/{prefix}/{slot_id}.gtf',
            [f'Frontend/Textures/{prefix}/{base_disp}.gtf', f'Frontend/Textures/{prefix}/{base_row["id"]}.gtf'],
        )
    _fill_wad(
        f'Frontend/Textures/Track_Select/{slot_id}.gtf',
        [
            f'Frontend/Textures/Track_Select/{base_disp}.gtf',
            f'Frontend/Textures/Track_Select/{base_row["id"]}.gtf',
            f'Frontend/Textures/Track_Select/{base_city}.gtf' if base_city else '',
            f'Frontend/Textures/PreRace/Tracks/{base_disp}.gtf',
            f'Frontend/Textures/PreRace/Tracks/{base_row["id"]}.gtf',
        ],
    )
    _fill_wad(
        f'Frontend/Textures/PreRace/Tracks/J_{slot_id}.gtf',
        [f'Frontend/Textures/PreRace/Tracks/J_{base_disp}.gtf', f'Frontend/Textures/PreRace/Tracks/J_{base_row["id"]}.gtf'],
    )
    map_suffixes = ('512.gtf', '512_sec1.gtf', '512_sec2.gtf', '512_sec3.gtf', '128_sec1.gtf', '128_sec2.gtf', '128_sec3.gtf')
    for sfx in map_suffixes:
        _fill_wad(
            f'HUD/Textures/Map{slot_id}{sfx}',
            [f'HUD/Textures/Map{base_map}{sfx}', f'HUD/Textures/Map{base_disp}{sfx}', f'HUD/Textures/Map{base_row["id"]}{sfx}'],
        )

    # Ensure USRDIR/tvoverlays/<slot_folder>.gtf (after offline.wad/TVOverlays is guaranteed populated)
    dst_tv = dst_base / 'USRDIR' / 'tvoverlays' / f'{slot_folder}.gtf'
    if not dst_tv.exists():
        off_tv = dst_base / 'offline.wad' / 'TVOverlays' / f'{slot_id}.gtf'
        stk_tv = stock_usrdir / 'tvoverlays' / f'{base_folder}.gtf'
        if off_tv.exists():
            dst_tv.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(off_tv, dst_tv)
            _record(dst_tv)
        elif stk_tv.exists():
            dst_tv.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(stk_tv, dst_tv)
            _record(dst_tv)


def apply_extra_track_to_bin(
    base_bin: bytes,
    slot_id: str,
    base_slot_id: str,
    entity_patch: dict[str, Any] | None = None,
    raw_words: dict[str, str] | None = None,
) -> bytes:
    """Ensure slot_id exists in base_bin (cloning base_slot_id if missing) and apply its patch cleanly."""
    sections = entities.parse(base_bin)
    sec = sections[TRACKS_SECTION_IDX]
    rec = next((r for r in sec.records if r.id == slot_id), None)
    if rec is None:
        base_rec = next((r for r in sec.records if r.id.lower() == str(base_slot_id or '').lower()), None)
        if base_rec is None:
            base_rec = next((r for r in sec.records if r.id.lower() == 'suzuka'), sec.records[-1])
        rec = entities.clone_record(base_rec, slot_id, sec.string_fields)
        sec.records.append(rec)
        base_bin = entities.build(sections)

    slot_folder = slot_id.lower()
    effective_patch = dict(entity_patch or {})
    # Guarantee slot-isolated asset paths unless the patch already explicitly references slot_id/slot_folder.
    expected_paths = {
        'folder': f'tracks/{slot_folder}/{slot_folder}',
        'display_name': slot_id,
        'map512': f'HUD/Textures/Map{slot_id}512.pct',
        'map512_sec1': f'HUD/Textures/Map{slot_id}512_sec1.pct',
        'map512_sec2': f'HUD/Textures/Map{slot_id}512_sec2.pct',
        'map512_sec3': f'HUD/Textures/Map{slot_id}512_sec3.pct',
        'map128_sec1': f'HUD/Textures/Map{slot_id}128_sec1.pct',
        'map128_sec2': f'HUD/Textures/Map{slot_id}128_sec2.pct',
        'map128_sec3': f'HUD/Textures/Map{slot_id}128_sec3.pct',
    }
    for k, default_val in expected_paths.items():
        cur_val = str(effective_patch.get(k) or '')
        if not cur_val or slot_folder not in cur_val.lower():
            effective_patch[k] = default_val

    return apply_track_patch_to_bin(base_bin, slot_id, effective_patch, raw_words)


TRACKS_META_REL = Path('TRACKS') / 'tracks.json'


def load_tracks_state(pack: Path) -> dict[str, Any]:
    """Load TRACKS/tracks.json (falls back to legacy template.json['tracks'] if present)."""
    pack = Path(pack)
    p = pack / TRACKS_META_REL
    if p.exists():
        return json.loads(p.read_text(encoding='utf-8'))
    tmpl = pack / 'template.json'
    if tmpl.exists():
        m = json.loads(tmpl.read_text(encoding='utf-8'))
        if m.get('tracks'):
            return {'tracks': m['tracks']}
    return {'tracks': {}}


def save_tracks_state(pack: Path, state: dict[str, Any]) -> None:
    pack = Path(pack)
    p = pack / TRACKS_META_REL
    if not state.get('tracks'):
        if p.exists():
            p.unlink()
        if p.parent.exists() and not any(p.parent.iterdir()):
            p.parent.rmdir()
        return
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(state, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n')


def _cleanup_bootstrapped_db(pack: Path, state: dict[str, Any], stock_usrdir: Path) -> None:
    """Remove DATABASE/ files created solely by Track Manager once no custom tracks remain and data is stock."""
    if not state.get('bootstrapped_db') or state.get('tracks'):
        return
    stock_bin = wad.Wad(stock_usrdir / 'offline.wad').get('entities.bin')
    db_json_path = pack / 'DATABASE' / 'entities.json'
    db_bin_path = pack / 'DATABASE' / 'offline.wad' / 'entities.bin'
    db_dyn_bin_path = pack / 'DATABASE' / 'offline.wad' / 'dynamics.bin'
    db_dyn_json_path = pack / 'DATABASE' / 'dynamics.json'
    updated_json = json.loads(db_json_path.read_text(encoding='utf-8')) if db_json_path.exists() else None
    if updated_json is None or updated_json == entities.export(entities.parse(stock_bin)):
        files_to_remove = [db_json_path, db_bin_path]
        if not db_dyn_json_path.exists() and db_dyn_bin_path.exists():
            stock_dyn = wad.Wad(stock_usrdir / 'offline.wad').get('dynamics.bin')
            if db_dyn_bin_path.read_bytes() == stock_dyn:
                files_to_remove.append(db_dyn_bin_path)
        for p in files_to_remove:
            if p.exists():
                p.unlink()
        for d in (db_bin_path.parent, db_json_path.parent):
            if d.exists() and not any(d.iterdir()):
                d.rmdir()
    state.pop('bootstrapped_db', None)


def import_track(
    pack: Path,
    src: Path,
    stock_usrdir: Path,
    *,
    mode: str = 'auto',
    target_slot: str | None = None,
) -> dict[str, Any]:
    """Import a custom track (folder or .zip; native track.json or legacy mod) into a season pack.

    mode:
      - 'auto': native extra-slot mods append as extra slots; replace-slot mods replace their stock slot.
      - 'extra': always install as a standalone extra slot (auto-converting replace-slot mods without touching stock).
    target_slot:
      - Optional existing extra slot id to replace when mode='extra'.
    """
    pack, src, stock_usrdir = Path(pack), Path(src), Path(stock_usrdir)
    if not src.exists():
        raise FileNotFoundError(f'track source not found: {src}')
    stock_wad = wad.Wad(stock_usrdir / 'offline.wad')
    stock_bin = stock_wad.get('entities.bin')
    stock_tracks = entities.export(entities.parse(stock_bin))['tracks']
    stock_by_id = {r['id']: r for r in stock_tracks}

    tmp_ctx = tempfile.TemporaryDirectory(prefix='f1ce_track_import_') if src.is_file() else None
    try:
        if tmp_ctx is not None:
            if not zipfile.is_zipfile(src):
                raise ValueError(f'{src.name}: expected a track folder or .zip archive')
            with zipfile.ZipFile(src) as z:
                z.extractall(tmp_ctx.name)
            mod_root = _unwrap_mod_root(Path(tmp_ctx.name))
            default_id = src.stem
        else:
            mod_root = src
            default_id = src.name

        state = load_tracks_state(pack)
        tracks_meta = state.setdefault('tracks', {})
        db_json_path = pack / 'DATABASE' / 'entities.json'
        db_bin_path = pack / 'DATABASE' / 'offline.wad' / 'entities.bin'
        db_dyn_json_path = pack / 'DATABASE' / 'dynamics.json'
        db_dyn_bin_path = pack / 'DATABASE' / 'offline.wad' / 'dynamics.bin'

        base_bin = db_bin_path.read_bytes() if db_bin_path.exists() else stock_bin
        cur_json = json.loads(db_json_path.read_text(encoding='utf-8')) if db_json_path.exists() else entities.export(entities.parse(base_bin))
        existing_ids = {r['id'] for r in cur_json.get('tracks', [])} | set(stock_by_id.keys())
        existing_folders = {
            _slot_folder_from_row(r, r['id']) for r in cur_json.get('tracks', [])
        } | {_slot_folder_from_row(r, r['id']) for r in stock_tracks}
        if target_slot:
            existing_ids.discard(target_slot)
            existing_folders.discard(str((tracks_meta.get(target_slot) or {}).get('slot_folder') or target_slot.lower()))

        is_extra = False
        base_slot = 'Suzuka'
        remap_from: dict[str, str] | None = None
        donor_dyn_path = find_mod_dynamics_bin(mod_root)

        track_json_path = mod_root / 'track.json'
        if track_json_path.exists():
            tmeta = json.loads(track_json_path.read_text(encoding='utf-8'))
            raw_slot = tmeta['slot']
            entity_patch = dict(tmeta.get('entity_patch') or {})
            raw_words = dict(tmeta.get('raw_words') or {})
            source_kind = 'track.json'
            if tmeta.get('extra_slot') or raw_slot not in stock_by_id:
                is_extra = True
                base_slot = tmeta.get('base_slot') or 'Suzuka'
                if target_slot:
                    slot_id, slot_folder = target_slot, target_slot.lower()
                else:
                    slot_id, slot_folder = _sanitize_slot_id(raw_slot, existing_ids, existing_folders)
                if raw_slot != slot_id:
                    remap_from = {
                        'old_folder': (tmeta.get('slot_folder') or raw_slot).lower(),
                        'old_disp': str(entity_patch.get('display_name') or raw_slot),
                        'old_id': raw_slot,
                        'old_map': _old_map_stem(entity_patch, raw_slot),
                    }
            elif mode == 'extra':
                is_extra = True
                base_slot = raw_slot
                base_row = stock_by_id[base_slot]
                if target_slot:
                    slot_id, slot_folder = target_slot, target_slot.lower()
                else:
                    name_src = entity_patch.get('short_name') or entity_patch.get('circuit_name') or default_id
                    slot_id, slot_folder = _sanitize_slot_id(name_src, existing_ids, existing_folders)
                remap_from = {
                    'old_folder': _slot_folder_from_row(base_row, base_slot),
                    'old_disp': str(base_row.get('display_name') or base_slot),
                    'old_id': base_slot,
                    'old_map': _old_map_stem(base_row, base_slot),
                }
            else:
                slot_id = raw_slot
                slot_folder = (tmeta.get('slot_folder') or _slot_folder_from_row(stock_by_id[slot_id], slot_id)).lower()
        else:
            ent_files = find_mod_entities_bin(mod_root)
            offline_ent = next(
                (p for p in ent_files if 'offline.wad' in [c.lower() for c in p.parts]),
                ent_files[0] if ent_files else None,
            )
            if offline_ent is None:
                raise ValueError(f'no track.json and no offline.wad/entities.bin found in {mod_root.name}')
            modified, appended = diff_all_track_entities(stock_bin, offline_ent.read_bytes())
            source_kind = 'legacy'
            if len(appended) == 1:
                is_extra = True
                app = appended[0]
                raw_slot = app['id']
                entity_patch = app['entity_patch']
                raw_words = app['raw_words']
                base_slot = 'Suzuka'
                if target_slot:
                    slot_id, slot_folder = target_slot, target_slot.lower()
                else:
                    slot_id, slot_folder = _sanitize_slot_id(raw_slot, existing_ids, existing_folders)
                if raw_slot != slot_id:
                    remap_from = {
                        'old_folder': _slot_folder_from_row(entity_patch, raw_slot),
                        'old_disp': str(entity_patch.get('display_name') or raw_slot),
                        'old_id': raw_slot,
                        'old_map': _old_map_stem(entity_patch, raw_slot),
                    }
                tmeta = {
                    'id': default_id,
                    'name': entity_patch.get('circuit_name') or entity_patch.get('short_name') or raw_slot,
                    'version': 'legacy',
                    'author': '',
                }
            elif len(modified) == 1:
                base_id, diff = next(iter(modified.items()))
                entity_patch = dict(diff['entity_patch'])
                raw_words = diff['raw_words']
                pack_ini = _read_pack_ini(mod_root)
                display_name = pack_ini['name'] or entity_patch.get('circuit_name') or entity_patch.get('short_name') or default_id
                tmeta = {
                    'id': default_id,
                    'name': display_name,
                    'version': pack_ini['version'] or 'legacy',
                    'author': pack_ini['author'],
                }
                if mode == 'extra':
                    is_extra = True
                    base_slot = base_id
                    base_row = stock_by_id[base_slot]
                    clean_label = _clean_display_label(pack_ini['name'] or default_id) or _clean_display_label(default_id)
                    if not entity_patch.get('circuit_name') and not entity_patch.get('short_name'):
                        entity_patch['circuit_name'] = clean_label
                        entity_patch['short_name'] = clean_label[:20].strip()
                    if target_slot:
                        slot_id, slot_folder = target_slot, target_slot.lower()
                    else:
                        name_src = entity_patch.get('short_name') or entity_patch.get('circuit_name') or clean_label or default_id
                        slot_id, slot_folder = _sanitize_slot_id(name_src, existing_ids, existing_folders)
                    remap_from = {
                        'old_folder': _slot_folder_from_row(base_row, base_slot),
                        'old_disp': str(base_row.get('display_name') or base_slot),
                        'old_id': base_slot,
                        'old_map': _old_map_stem(base_row, base_slot),
                    }
                else:
                    slot_id = base_id
                    slot_folder = _slot_folder_from_row(stock_by_id[slot_id], slot_id)
            else:
                raise ValueError(
                    f'expected 1 modified or appended track in {mod_root.name}, '
                    f'found modified={list(modified.keys())}, appended={[a["id"] for a in appended]}'
                )

        if is_extra:
            if target_slot and target_slot in tracks_meta:
                old_fld = tracks_meta[target_slot].get('slot_folder')
                if old_fld and old_fld != slot_folder:
                    old_dir = _track_dir(pack, old_fld)
                    if old_dir.exists():
                        shutil.rmtree(old_dir)
            installed, stripped = _copy_extra_track_assets(mod_root, pack, slot_id, slot_folder, remap_from)
            if not installed:
                raise ValueError(f'{src.name}: no track files (offline.wad or USRDIR) found to import')
            base_row = stock_by_id.get(base_slot) or stock_by_id.get('Suzuka') or stock_tracks[-1]
            _fill_extra_track_support_files(pack, slot_id, slot_folder, base_row, stock_usrdir, installed)
        else:
            installed, stripped = _copy_track_assets(mod_root, pack, slot_folder)
            if not installed:
                raise ValueError(f'{src.name}: no track files (.wad or USRDIR) found to import')

        had_db_before = db_json_path.exists() or db_bin_path.exists()
        if not had_db_before and 'bootstrapped_db' not in state:
            state['bootstrapped_db'] = True

        existing_entry = tracks_meta.get(slot_id)
        if is_extra:
            merged_bin = apply_extra_track_to_bin(base_bin, slot_id, base_slot, entity_patch, raw_words)
            exported_tracks = entities.export(entities.parse(merged_bin))['tracks']
            new_row = next(r for r in exported_tracks if r['id'] == slot_id)
            slot_number = next(i + 1 for i, r in enumerate(exported_tracks) if r['id'] == slot_id)

            updated_json = copy.deepcopy(cur_json)
            tlist = updated_json.setdefault('tracks', [])
            replaced = False
            for idx, r in enumerate(tlist):
                if r.get('id') == slot_id:
                    tlist[idx] = new_row
                    replaced = True
                    break
            if not replaced:
                tlist.append(new_row)

            db_json_path.parent.mkdir(parents=True, exist_ok=True)
            db_json_path.write_text(json.dumps(updated_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n')
            db_bin_path.parent.mkdir(parents=True, exist_ok=True)
            db_bin_path.write_bytes(merged_bin)

            stock_dyn_bin = stock_wad.get('dynamics.bin')
            base_dyn_bin = db_dyn_bin_path.read_bytes() if db_dyn_bin_path.exists() else stock_dyn_bin
            donor_dyn_bin = donor_dyn_path.read_bytes() if donor_dyn_path is not None else None
            merged_dyn_bin = dynamics.upsert_track_physics(base_dyn_bin, slot_folder, base_slot.lower(), donor_dyn_bin)
            db_dyn_bin_path.parent.mkdir(parents=True, exist_ok=True)
            db_dyn_bin_path.write_bytes(merged_dyn_bin)

            if db_dyn_json_path.exists():
                dyn_json = json.loads(db_dyn_json_path.read_text(encoding='utf-8'))
                tp = dynamics.export(dynamics.parse(merged_dyn_bin)).get('track_physics', {})
                key_resolved = dynamics.key_name(dynamics.name_key(slot_folder))
                if key_resolved in tp:
                    dyn_json.setdefault('track_physics', {})[slot_folder] = tp[key_resolved]
                    db_dyn_json_path.write_text(
                        json.dumps(dyn_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n'
                    )

            tracks_meta[slot_id] = {
                'id': tmeta.get('id') or default_id,
                'name': tmeta.get('name') or entity_patch.get('circuit_name') or slot_id,
                'version': str(tmeta.get('version') or ''),
                'author': str(tmeta.get('author') or ''),
                'slot_folder': slot_folder,
                'extra': True,
                'base_slot': base_slot,
                'files': installed,
                'raw_words': raw_words,
            }
        else:
            updated_json, prev_snapshot = apply_track_patch_to_json(cur_json, slot_id, entity_patch)
            stock_snapshot = (existing_entry or {}).get('stock_entity') or prev_snapshot
            merged_bin = apply_track_patch_to_bin(base_bin, slot_id, entity_patch, raw_words)
            slot_number = next(
                (i + 1 for i, r in enumerate(updated_json.get('tracks', [])) if r.get('id') == slot_id),
                0,
            )

            db_json_path.parent.mkdir(parents=True, exist_ok=True)
            db_json_path.write_text(json.dumps(updated_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n')
            db_bin_path.parent.mkdir(parents=True, exist_ok=True)
            db_bin_path.write_bytes(merged_bin)

            tracks_meta[slot_id] = {
                'id': tmeta.get('id') or default_id,
                'name': tmeta.get('name') or entity_patch.get('circuit_name') or default_id,
                'version': str(tmeta.get('version') or ''),
                'author': str(tmeta.get('author') or ''),
                'slot_folder': slot_folder,
                'files': installed,
                'raw_words': raw_words,
                'stock_entity': stock_snapshot,
            }

        save_tracks_state(pack, state)

        return {
            'slot': slot_id,
            'slot_number': slot_number,
            'slot_folder': slot_folder,
            'extra': is_extra,
            'name': tracks_meta[slot_id]['name'],
            'source': source_kind,
            'installed_count': len(installed),
            'stripped': stripped,
            'tracks_meta': tracks_meta,
            'stray_entities': find_stray_entities_bins(pack),
        }
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


def validate_track_inputs(pack: Path, stock_usrdir: Path):
    """Reject ambiguous sources before a build can discard working records."""
    cal = calendar_mod.load_calendar(pack, strict=True)
    db = pack / 'DATABASE/entities.json'
    managed = {k: v for k, v in (load_tracks_state(pack).get('tracks') or {}).items() if v.get('extra')}
    if not db.exists() and not managed and not cal:
        return
    stock = entities.export(entities.parse(wad.Wad(stock_usrdir / 'offline.wad').get('entities.bin')))['tracks']
    rows = json.loads(db.read_text(encoding='utf-8')).get('tracks', stock) if db.exists() else stock
    ids = [r['id'] for r in rows]
    original = [r['id'] for r in stock]
    if ids[:len(stock)] != original or len(set(map(str.lower, ids))) != len(ids):
        raise ValueError('Keep the stock track slots in order and use unique IDs. Reorder races in Calendar.')
    extras = set(ids[len(stock):])
    if extras != set(managed):
        raise ValueError(f'TRACKS/tracks.json mismatch: missing {sorted(extras - managed.keys())}, '
                         f'orphaned {sorted(managed.keys() - extras)}. Restore metadata before rebuilding.')
    keys = {dynamics.name_key(k.lower()) for k in original}
    folders = {_slot_folder_from_row(r, r['id']) for r in stock}
    binary = pack / 'DATABASE/offline.wad/dynamics.bin'
    editable = pack / 'DATABASE/dynamics.json'
    available = set()
    if extras and binary.is_file():
        available.update(dynamics.parse(binary.read_bytes())['sections'][7]['records'])
    if extras and editable.is_file():
        physics = json.loads(editable.read_text(encoding='utf-8')).get('track_physics') or {}
        available.update(dynamics.name_key(k.lower()) for k in physics)
    for row in rows[len(stock):]:
        sid = row['id']
        folder = (managed[sid].get('slot_folder') or sid).lower()
        _track_dir(pack, folder)
        key = dynamics.name_key(folder)
        if (folder != _slot_folder_from_row(row, sid) or folder in folders or key in keys
                or folder != sid.lower()):
            raise ValueError(f'{sid}: conflicting track folder or physics key {folder}')
        keys.add(key)
        folders.add(folder)
        if key not in available:
            raise ValueError(f'{sid}: no saved physics for {folder}. Restore from backup or reimport.')
    for n, sid in enumerate(cal or [], 1):
        if sid not in ids:
            raise ValueError(f'Calendar round {n}: unknown track {sid}')


def remove_extra_track(pack: Path, slot_id: str, stock_usrdir: Path) -> dict[str, Any]:
    """Generate replacement files off-pack and retain originals through commit."""
    pack, stock_usrdir = Path(pack).resolve(), Path(stock_usrdir)
    validate_track_inputs(pack, stock_usrdir)
    entry = load_tracks_state(pack)['tracks'].get(slot_id)
    if not entry or not entry.get('extra'):
        raise ValueError(f'{slot_id}: expected a managed extra circuit')
    paths = [TRACKS_META_REL, Path('DATABASE/entities.json'), Path('DATABASE/dynamics.json'),
             Path('DATABASE/offline.wad/entities.bin'), Path('DATABASE/offline.wad/dynamics.bin'),
             Path(calendar_mod.CALENDAR_JSON),
             Path(calendar_mod.CALENDAR_TXT), Path(calendar_mod.CAREER_BIN_REL)]
    work = Path(tempfile.mkdtemp(dir=pack.parent, prefix='.track-removal-'))
    stage = work / 'stage'
    saved = work / 'saved'
    changed = []
    try:
        for rel in paths + [Path('template.json')]:
            if (pack / rel).is_file():
                (stage / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(pack / rel, stage / rel)
        result = _remove_staged(stage, slot_id, stock_usrdir)
        validate_track_inputs(stage, stock_usrdir)
        result['stray_entities'] = find_stray_entities_bins(pack)
        for rel in paths:
            target = pack / rel
            if target.exists():
                (saved / rel).parent.mkdir(parents=True, exist_ok=True)
                target.replace(saved / rel)
            changed.append(rel)
            if (stage / rel).exists():
                target.parent.mkdir(parents=True, exist_ok=True)
                (stage / rel).replace(target)
        assets = _track_dir(pack, result['slot_folder'])
        if assets.exists():
            assets.replace(work / 'assets')
    except BaseException:
        if (work / 'assets').exists():
            (work / 'assets').replace(assets)
        for rel in reversed(changed):
            if (saved / rel).exists():
                (saved / rel).replace(pack / rel)
            else:
                (pack / rel).unlink(missing_ok=True)
        shutil.rmtree(work, ignore_errors=True)
        raise
    shutil.rmtree(work, ignore_errors=True)
    return result


def _remove_staged(pack: Path, slot_id: str, stock_usrdir: Path) -> dict[str, Any]:
    """Remove a dynamic extra track slot from TRACKS/, entities.json/bin, and dynamics.json/bin."""
    pack, stock_usrdir = Path(pack), Path(stock_usrdir)
    stock_bin = wad.Wad(stock_usrdir / 'offline.wad').get('entities.bin')
    stock_ids = {r['id'] for r in entities.export(entities.parse(stock_bin))['tracks']}
    if slot_id in stock_ids:
        raise ValueError(f"cannot remove stock track slot '{slot_id}'; use revert_track instead")

    state = load_tracks_state(pack)
    tracks_meta = state.setdefault('tracks', {})
    entry = tracks_meta.pop(slot_id, None)

    db_json_path = pack / 'DATABASE' / 'entities.json'
    db_bin_path = pack / 'DATABASE' / 'offline.wad' / 'entities.bin'
    db_dyn_json_path = pack / 'DATABASE' / 'dynamics.json'
    db_dyn_bin_path = pack / 'DATABASE' / 'offline.wad' / 'dynamics.bin'

    slot_folder = (entry or {}).get('slot_folder')
    if not slot_folder and db_json_path.exists():
        cur_json = json.loads(db_json_path.read_text(encoding='utf-8'))
        row = next((r for r in cur_json.get('tracks', []) if r.get('id') == slot_id), None)
        if row:
            slot_folder = _slot_folder_from_row(row, slot_id)
    if not slot_folder and db_bin_path.exists():
        exported = entities.export(entities.parse(db_bin_path.read_bytes()))['tracks']
        row = next((r for r in exported if r.get('id') == slot_id), None)
        if row:
            slot_folder = _slot_folder_from_row(row, slot_id)
    slot_folder = (slot_folder or slot_id).lower()

    slot_dir = _track_dir(pack, slot_folder)
    if slot_dir.exists():
        shutil.rmtree(slot_dir)

    if db_json_path.exists():
        cur_json = json.loads(db_json_path.read_text(encoding='utf-8'))
        cur_json['tracks'] = [r for r in cur_json.get('tracks', []) if r.get('id') != slot_id]
        db_json_path.write_text(json.dumps(cur_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n')

    if db_bin_path.exists():
        secs = entities.parse(db_bin_path.read_bytes())
        records = secs[TRACKS_SECTION_IDX].records
        if any(r.id == slot_id for r in records):
            secs[TRACKS_SECTION_IDX].records = [r for r in records if r.id != slot_id]
            db_bin_path.write_bytes(entities.build(secs))

    if db_dyn_json_path.exists():
        dyn_json = json.loads(db_dyn_json_path.read_text(encoding='utf-8'))
        tp = dyn_json.get('track_physics')
        if isinstance(tp, dict):
            target_keys = [k for k in list(tp.keys()) if k.lower() in (slot_folder, slot_id.lower())]
            if target_keys:
                for k in target_keys:
                    tp.pop(k, None)
                db_dyn_json_path.write_text(
                    json.dumps(dyn_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n'
                )

    if db_dyn_bin_path.exists():
        dyn_bin = dynamics.remove_track_physics(db_dyn_bin_path.read_bytes(), slot_folder)
        db_dyn_bin_path.write_bytes(dyn_bin)

    _cleanup_bootstrapped_db(pack, state, stock_usrdir)
    save_tracks_state(pack, state)

    if calendar_mod.sanitize_calendar_after_remove(pack, slot_id):
        print(f"calendar: restored rounds using removed track '{slot_id}' back to their stock tracks")
        cal = calendar_mod.load_calendar(pack)
        if calendar_mod.is_custom_calendar(cal):
            cal_txt_path = pack / calendar_mod.CALENDAR_TXT
            career_bin_path = pack / calendar_mod.CAREER_BIN_REL
            if len(cal) == 18:
                cal_txt_path.write_text(calendar_mod.build_calendar_txt(cal), encoding='utf-8', newline='\n')
            else:
                cal_txt_path.unlink(missing_ok=True)
            if career_bin_path.parent.exists():
                stock_wad = wad.Wad(stock_usrdir / 'offline.wad')
                stock_ent_export = entities.export(entities.parse(stock_wad.get('entities.bin')))
                ent_rows = (
                    json.loads(db_json_path.read_text(encoding='utf-8')).get('tracks', [])
                    if db_json_path.exists()
                    else stock_ent_export.get('tracks', [])
                )
                career_bytes = calendar_mod.patch_career_bin(
                    stock_wad.get('career.bin'), cal, ent_rows, stock_ent_export
                )
                career_bin_path.write_bytes(career_bytes)

    return {
        'slot': slot_id,
        'slot_folder': slot_folder,
        'tracks_meta': tracks_meta,
        'stray_entities': find_stray_entities_bins(pack),
    }


def revert_track(pack: Path, slot_id: str, stock_usrdir: Path) -> dict[str, Any]:
    """Revert a custom track slot back to stock (or remove it if it is a dynamic extra slot)."""
    pack, stock_usrdir = Path(pack), Path(stock_usrdir)
    stock_bin = wad.Wad(stock_usrdir / 'offline.wad').get('entities.bin')
    stock_tracks = {r['id']: r for r in entities.export(entities.parse(stock_bin))['tracks']}
    if slot_id not in stock_tracks:
        return remove_extra_track(pack, slot_id, stock_usrdir)

    state = load_tracks_state(pack)
    tracks_meta = state.setdefault('tracks', {})
    entry = tracks_meta.pop(slot_id, None)

    slot_folder = (entry or {}).get('slot_folder') or _slot_folder_from_row(stock_tracks[slot_id], slot_id)
    slot_dir = _track_dir(pack, slot_folder)
    if slot_dir.exists():
        shutil.rmtree(slot_dir)

    restore_row = (entry or {}).get('stock_entity') or stock_tracks[slot_id]

    db_json_path = pack / 'DATABASE' / 'entities.json'
    db_bin_path = pack / 'DATABASE' / 'offline.wad' / 'entities.bin'

    if db_json_path.exists():
        cur_json = json.loads(db_json_path.read_text(encoding='utf-8'))
        updated_json, _ = apply_track_patch_to_json(cur_json, slot_id, restore_row)
        db_json_path.write_text(
            json.dumps(updated_json, ensure_ascii=False, indent=1), encoding='utf-8', newline='\n'
        )
    if db_bin_path.exists():
        cur_secs = entities.parse(db_bin_path.read_bytes())
        stk_secs = entities.parse(stock_bin)
        stk_rec = next(r for r in stk_secs[TRACKS_SECTION_IDX].records if r.id == slot_id)
        for idx, r in enumerate(cur_secs[TRACKS_SECTION_IDX].records):
            if r.id == slot_id:
                cur_secs[TRACKS_SECTION_IDX].records[idx] = stk_rec
                break
        db_bin_path.write_bytes(entities.build(cur_secs))

    _cleanup_bootstrapped_db(pack, state, stock_usrdir)
    save_tracks_state(pack, state)

    if calendar_mod.sanitize_calendar_after_remove(pack, slot_id):
        print(f"calendar: restored rounds using removed track '{slot_id}' back to their stock tracks")
        cal = calendar_mod.load_calendar(pack)
        if calendar_mod.is_custom_calendar(cal):
            cal_txt_path = pack / calendar_mod.CALENDAR_TXT
            career_bin_path = pack / calendar_mod.CAREER_BIN_REL
            if cal_txt_path.exists():
                cal_txt_path.write_text(calendar_mod.build_calendar_txt(cal), encoding='utf-8', newline='\n')
            if career_bin_path.exists():
                stock_wad = wad.Wad(stock_usrdir / 'offline.wad')
                stock_ent_export = entities.export(entities.parse(stock_wad.get('entities.bin')))
                ent_rows = (
                    json.loads(db_json_path.read_text(encoding='utf-8')).get('tracks', [])
                    if db_json_path.exists()
                    else stock_ent_export.get('tracks', [])
                )
                career_bytes = calendar_mod.patch_career_bin(
                    stock_wad.get('career.bin'), cal, ent_rows, stock_ent_export
                )
                career_bin_path.write_bytes(career_bytes)

    return {
        'slot': slot_id,
        'slot_folder': slot_folder,
        'tracks_meta': tracks_meta,
        'stray_entities': find_stray_entities_bins(pack),
    }
