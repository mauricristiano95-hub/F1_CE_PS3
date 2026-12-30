"""F1 Championship Edition entities.bin: the drivers, teams, cars, tracks and countries database.

  python -I tools/entities.py list <entities.bin>                       sections and record ids
  python -I tools/entities.py export <entities.bin> <out.json>          editable JSON (names, texts, numbers)
  python -I tools/entities.py import <entities.bin> <edited.json> <out.bin>

entities.bin is in offline.wad and, with a few changed numbers, in update.wad (the game's patch).

Format (big endian): sections, each {u32 version, u32 record size, u32 count} then count records:
  record   <record size> bytes of fields, u32 pool size, pool (NUL-terminated strings), u32 string count, u32 0
  fields   drivers/teams/tracks: u32 id hash, u32 0, u32 nationality hash (tools/wad.py name_hash of lower-case text),
           then string fields (byte offsets into the pool, -1 = none) and numbers; cars/countries have string field at
           word 2 ('era' / 'demonym'); the pool's first string (offset 0) is the id
  sections drivers (33 records, 168 bytes), teams (22, 148), cars (19, 312), tracks (19, 272), countries (27, 20)
String fields are recognised per section: the word positions (>= 2) that hold a pool string start (or -1) in every
record.
Pool texts are UTF-8 (the game draws accented names such as Räikkönen from them).
Import rewrites the strings and numbers given in the JSON; the record ids (id, key) stay.

Order (arrange): the game lists the first 11 team records and the first 22 driver records in record order (menus,
pit lane, standings before the first race), so import moves those records into the order of the JSON rows. With them:
  teams    word 23 = the record position: the pit lane slot of a team is word 23 (0xCD42C) or the position (0xCC8CC)
  cars     the garage shows team record n with car record n: the first 11 cars move with their teams
  drivers  word 29 'order' = the driver's slot (0-21) on the entry list (0x1C15B0: of two drivers with one order the
           second overwrites the first) and the radio's "better / worse than expected" limit (0x662514). The JSON
           rows decide when they were moved, else the 'order' numbers; the original has three pairs swapped.
           The game also takes the engine sound (order / 2) and the spoken names from it: runtime/lineup.cpp keeps
           those with their team and driver.
Every one of the 22 drivers needs exactly one seat (teams driver1 / driver2): lineup_problems, repair.
"""
import json
import struct
import sys
import zlib
from pathlib import Path

SECTION_NAMES = ['drivers', 'teams', 'cars', 'tracks', 'countries']

TYRE_SUPPLIERS = {0: 'bridgestone', 1: 'michelin'}
TYRE_SUPPLIER_CODES = {v: k for k, v in TYRE_SUPPLIERS.items()}

# Names of known fields, by word index in the record:
#   str                        -> pool string field (detected in Section.string_fields)
#   (kind, name[, count])      -> numeric/hash/colour field, where kind in {'i', 'f', 'c', 'd', 't', 'tyre', 'rgba'}
DRIVER_FIELDS = {
    2: ('c', 'nationality'),    # a countries record id (Spain, Britain...); the record stores its name hash
    3: 'first_name', 4: 'last_name', 5: 'short_name', 6: 'abbreviation', 7: 'display_name', 8: 'abbreviation2',
    9: 'birth_date', 10: 'birth_place', 11: 'debut', 12: 'first_win', 13: 'titles', 14: 'races', 15: 'best_grid',
    16: 'best_finish', 17: 'points', 18: 'folder', 19: 'key',
    21: ('f', 'unknown21'), 22: ('f', 'unknown22'),
    23: ('i', 'helmet_icon_u'), 24: ('i', 'helmet_icon_v'),     # 25x25 helmet icon atlas U/V
    25: ('i', 'helmet_model'), 26: ('i', 'helmet_vent'),        # Animations/Driver/Helmet/Helmet<n>.sg, Vent<n>.sg (-1 none)
    27: ('f', 'height_m'), 28: ('i', 'car_number'), 29: ('i', 'order'),
    # 0-100; the race copies them x 0.01 into the AI driver's skill block (0x104AD4), where pairs of them size six
    # random driving errors (runtime/ai_skill.cpp): 1+4 braking point, 1+3 room around other cars, 2+4 corner speed
    # (the one that sets the pace), 3+4 line offset, 4+6 a decision margin, 5+6 braking deceleration. Lower = slower
    30: ('f', 'rating1'), 31: ('f', 'rating2'), 32: ('f', 'rating3'), 33: ('f', 'rating4'), 34: ('f', 'rating5'),
    35: ('f', 'rating6'),
    # finishing positions the driver is expected to reach, best / typical / worst (Alonso 1 / 2.75 / 6, Monteiro
    # 14 / 17 / 22; read from the values, use not traced)
    36: ('f', 'position_best'), 37: ('f', 'position_typical'), 38: ('f', 'position_worst'),
    # 0 -> <team>/Overalls/Torso.pct, 1 -> custom driver overalls (0x3402C8: driver + 0x178)
    40: ('i', 'has_custom_overalls'),
}

TEAM_FIELDS = {
    2: ('c', 'nationality'),    # as for the drivers
    3: 'full_name', 4: 'name', 5: 'name_with_engine', 6: 'era', 7: 'driver1', 8: 'driver2', 9: 'test_drivers',
    10: 'base', 11: 'first_race', 12: 'first_win', 13: 'drivers_titles', 14: 'constructors_titles',
    15: 'wins', 16: 'races', 17: 'points', 18: 'note', 19: 'folder', 20: 'key',
    23: ('i', 'order'),
    24: ('tyre', 'tyre_supplier'),  # 0 = bridgestone, 1 = michelin
    # not the track map dots, whatever the names say (2026-12-06: changing them leaves the dots as they are); use not
    # traced
    25: ('f', 'minimap_dot_u'), 26: ('f', 'minimap_dot_v'),
    27: ('f', 'minimap_dot_small_u'), 28: ('f', 'minimap_dot_small_v'),
    # the team's dot on the track maps: the 16 x 16 cell at (u, v) of HUD/Textures/MapTeamIcon06.gtf, in pixels of the
    # upright picture (measured 2026-12-06 with a coordinate-coloured sheet; the HUD map, 0x240978, reads them at +152 /
    # +156 of the car's team record in memory). 31 / 32 hold the same values in every team (a copy, use not traced)
    29: ('f', 'map_icon_u'), 30: ('f', 'map_icon_v'),
    31: ('f', 'map_icon2_u'), 32: ('f', 'map_icon2_v'),
}

CAR_FIELDS = {
    2: 'era', 3: 'engine', 4: 'chassis', 5: 'folder', 6: 'model_key',
    # 0 -> Effects/Skids_Treds.gtf (grooved), 1 -> Effects/Skids_Slicks.gtf (slicks) (0x311A78 -> 0x320F6C)
    7: ('i', 'use_slick_skidmarks'),
    # 1 -> loads driveshaftrr.anim & driveshaftrl.anim (0x30D974@0x30EAA4 -> L_310630)
    11: ('i', 'has_driveshaft_anims'),
    14: 'dynamics_key',
    15: ('i', 'use_generic_body_shadow'),   # 1 -> Effects/GroundShadowGenericBody.gtf (0x30F9A0)
    # Front / rear tyre skidmark trail widths in meters (0x3118E8@0x311B60 / 0x311A6C -> foaTrail::SetWidth)
    16: ('f', 'front_skidmark_width_m'), 17: ('f', 'rear_skidmark_width_m'),
    # Steering wheel LCD RGBA8888 colour palette (foaSteeringWheelLCDDisplay: 0x2F6E58, 0x2F75DC, 0x2F8CDC)
    19: ('rgba', 'lcd_primary_colour'),
    20: ('rgba', 'lcd_secondary_colour'),
    21: ('rgba', 'lcd_gear_colour'),
    22: ('rgba', 'lcd_rev_bar_dim_colour'),
    23: ('rgba', 'lcd_rev_bar_bright_colour'),
    24: ('rgba', 'lcd_indicator_colours', 8),    # 4 active/dim indicator pairs (0x2F75DC)
    32: ('rgba', 'lcd_status_colours', 4),       # neutral / bright-green / dark-green / yellow (0x2F6E58)
    36: ('rgba', 'lcd_bg_colour'),               # LCD background clear colour (0x2F93F8)
    38: ('rgba', 'lcd_shift_light_colours', 16), # 8 shift-light LEDs x (lit, unlit) (0x2F97A8..0x2F97C8)
    54: 'driver_wad',
    55: 'steering_wheel_dir',               # <steering_wheel_dir>SteeringWheel.sg (0x2ECCD0)
    56: ('i', 'use_long_steer_anim'),       # 1 -> Animations/Driver/Body/SteerLong.anim (0x2EDE1C)
    60: 'dash_model',                       # dash model stem + .sg (0x2EC7A8 / 0x2EDF04)
    61: 'shadow_texture',
    62: 'rim_colour_texture',
    63: 'rim_normal_texture',
    64: 'model_dir',                        # base car model directory (0x311AF4 / 0x313004)
    65: 'wheels_wad',                       # race wheels archive (0x30EB74)
    67: 'tyre_tread_texture',
    68: 'tyre_sidewall_texture',
    72: 'frontend_model',                   # garage car model (0x234048)
    73: 'frontend_wheels_model',            # garage wheels model (0x234094)
    77: 'collision_file',
}

TRACK_FIELDS = {
    2: ('c', 'nationality'),
    3: 'circuit_name', 4: 'short_name', 5: 'city', 6: 'official_gp_name', 7: 'gp_name',
    8: ('i', 'first_gp_year'), 9: ('f', 'length_km'), 10: ('i', 'laps'),
    11: ('f', 'pit_speed_limit_ms'), 12: ('i', 'pit_lane_side'),
    16: 'map512_sec1', 17: 'map512_sec2', 18: 'map512_sec3',
    19: 'map128_sec1', 20: 'map128_sec2', 21: 'map128_sec3',
    22: ('f', 'map512_sector1_x'), 23: ('f', 'map512_sector2_x'), 24: ('f', 'map512_sector3_x'),
    25: ('f', 'map512_sector1_y'), 26: ('f', 'map512_sector2_y'), 27: ('f', 'map512_sector3_y'),
    28: 'map512',
    # w29..30: 512px menu & HUD big map origin (0x35B2D0 / 0x241650)
    # w31..32: 720p HD HUD minimap origin, scaled by 2.15 / 1.72 (0x35B298)
    29: ('f', 'map512_origin_x'), 30: ('f', 'map512_origin_y'),
    31: ('f', 'map_hud_origin_x'), 32: ('f', 'map_hud_origin_y'),
    33: ('f', 'map512_rotation_rad'),
    34: ('f', 'map512_scale_x'), 35: ('f', 'map512_scale_y'),
    36: ('f', 'map128_scale_x'), 37: ('f', 'map128_scale_y'),
    38: ('f', 'map_overlay_x'), 39: ('f', 'map_overlay_y'),
    40: ('f', 'map_overlay_rotation_rad'), 41: ('f', 'map_overlay_scale'),
    42: ('f', 'rain_probability_1'), 43: ('f', 'rain_probability_2'),
    44: ('f', 'ambient_temp_c'), 45: ('i', 'weather_climate_zone'),
    46: ('f', 'reference_lap_times_s', 7),
    # Fraction of lap before S/F line where AI hands control to player on flying laps (1.0 - w53; 0x614C7C)
    53: ('f', 'flying_lap_start_offset'),
    56: 'folder', 57: 'display_name',
    61: ('d', 'pole_2005_driver'), 62: ('d', 'lap_record_driver'),
    63: ('d', 'winner_2005_driver'), 64: ('t', 'winner_2005_team'),
    65: ('f', 'pole_2005_time_s'), 66: ('f', 'track_length_m'), 67: ('f', 'lap_record_s'),
}

COUNTRY_FIELDS = {
    1: ('i', 'index'),
    2: 'demonym',
    3: 'folder',
}

KNOWN = {
    'drivers': DRIVER_FIELDS,
    'teams': TEAM_FIELDS,
    'cars': CAR_FIELDS,
    'tracks': TRACK_FIELDS,
    'countries': COUNTRY_FIELDS,
}

# names of packs made before the full decode (2026-11-29): the cars / tracks / countries strings were field<n>
LEGACY_RENAMES = {
    'drivers': {'unknown23': 'helmet_icon_u', 'unknown24': 'helmet_icon_v'},
    'teams': {'stat_a': 'wins', 'stat_b': 'races'},
    **{sec: {f'field{i}': k for i, k in KNOWN[sec].items() if isinstance(k, str)}
       for sec in ('cars', 'tracks', 'countries')},
}

RACE_TEAMS, RACE_DRIVERS = 11, 22   # the season's teams / drivers: the first records (fixed counts in the game)
TEAM_ORDER_WORD, DRIVER_ORDER_WORD = 23, 29


def decode_text(b: bytes) -> str:
    return b.decode('utf-8')


def encode_text(s: str) -> bytes:
    return s.encode('utf-8')


class Record:
    def __init__(self, fields: bytes, pool: bytes, nstrings: int):
        self.words = list(struct.unpack(f'>{len(fields) // 4}I', fields))
        self.pool = pool
        self.nstrings = nstrings
        self.starts = {}            # pool offset -> string
        p = 0
        while p < len(pool):
            e = pool.index(b'\0', p)
            self.starts[p] = pool[p:e]
            p = e + 1

    @property
    def id(self):
        return decode_text(self.starts.get(0, b''))


class Section:
    def __init__(self, version, size, records):
        self.version, self.size, self.records = version, size, records
        n = size // 4
        # string fields: positions from word 2 onward where every record has -1 or a non-zero pool string start
        # (and at least one has a string); catches cars word 2 ('era') and countries word 2 ('demonym') while
        # skipping drivers/teams/tracks word 2 (country CRC32 hash)
        self.string_fields = [i for i in range(2, n)
                              if all(r.words[i] == 0xFFFFFFFF or (r.words[i] in r.starts and r.words[i] != 0)
                                     for r in records)
                              and any(r.words[i] != 0xFFFFFFFF for r in records)]


def parse(data: bytes):
    sections = []
    p = 0
    while p + 12 <= len(data):
        version, size, count = struct.unpack_from('>III', data, p)
        p += 12
        recs = []
        for _ in range(count):
            fields = data[p:p + size]
            n = struct.unpack_from('>I', data, p + size)[0]
            pool = data[p + size + 4:p + size + 4 + n]
            p += size + 4 + n
            nstr, zero = struct.unpack_from('>II', data, p)
            p += 8
            if zero != 0 or len(pool) != n or (n and pool[-1] != 0):
                raise ValueError(f'unexpected record layout at {p:#x}')
            recs.append(Record(fields, pool, nstr))
        sections.append(Section(version, size, recs))
    if p != len(data):
        raise ValueError(f'{len(data) - p} bytes left after the last section')
    return sections


def build(sections) -> bytes:
    out = bytearray()
    for s in sections:
        out += struct.pack('>III', s.version, s.size, len(s.records))
        for r in s.records:
            out += struct.pack(f'>{len(r.words)}I', *r.words)
            out += struct.pack('>I', len(r.pool)) + r.pool + struct.pack('>II', r.nstrings, 0)
    return bytes(out)


def section_name(i):
    return SECTION_NAMES[i] if i < len(SECTION_NAMES) else f'section{i}'


def field_name(sec_name, i):
    k = KNOWN.get(sec_name, {}).get(i)
    if isinstance(k, tuple):
        return k[1]
    return k or f'field{i}'


def name_hash(text):
    """tools/wad.py name_hash of an entity id ('#xxxxxxxx' = a hash no id matches)."""
    if len(text) == 9 and text[0] == '#':
        return int(text[1:], 16)
    return zlib.crc32(text.lower().encode('utf-8'), 0xFFFFFFFF)


def _id_map(sections, sec_name):
    i = SECTION_NAMES.index(sec_name)
    return {name_hash(r.id): r.id for r in sections[i].records} if i < len(sections) else {}


def countries(sections):
    """Country name hash -> country id."""
    return _id_map(sections, 'countries')


def _u32_to_f32(w: int) -> float:
    return struct.unpack('>f', struct.pack('>I', w))[0]


def _f32_to_u32(f: float) -> int:
    return struct.unpack('>I', struct.pack('>f', float(f)))[0]


def _u32_to_rgba(w: int) -> str:
    return f'#{w:08X}'


def _rgba_to_u32(v) -> int:
    if isinstance(v, int):
        return v & 0xFFFFFFFF
    s = str(v).strip()
    if s.startswith('#'):
        s = s[1:]
    elif s.lower().startswith('0x'):
        s = s[2:]
    if len(s) != 8:
        raise ValueError(f'expected 8-hex-digit RGBA8888 colour, got "{v}"')
    return int(s, 16) & 0xFFFFFFFF


def export(sections):
    out = {}
    hash_maps = {
        'c': _id_map(sections, 'countries'),
        'd': _id_map(sections, 'drivers'),
        't': _id_map(sections, 'teams'),
    }
    for si, s in enumerate(sections):
        name = section_name(si)
        known = KNOWN.get(name, {})
        rows = []
        for r in s.records:
            row = {'id': r.id}
            for i in s.string_fields:
                w = r.words[i]
                row[field_name(name, i)] = None if w == 0xFFFFFFFF else decode_text(r.starts[w])
            for i, k in known.items():
                if not isinstance(k, tuple):
                    continue
                kind, fname = k[0], k[1]
                cnt = k[2] if len(k) > 2 else 1
                if kind in hash_maps:
                    v = r.words[i]
                    row[fname] = hash_maps[kind].get(v, f'#{v:08x}')
                elif kind == 'tyre':
                    v = r.words[i]
                    row[fname] = TYRE_SUPPLIERS.get(v, v)
                elif kind == 'rgba':
                    vals = [_u32_to_rgba(r.words[i + j]) for j in range(cnt)]
                    row[fname] = vals[0] if cnt == 1 else vals
                elif kind == 'f':
                    vals = [round(_u32_to_f32(r.words[i + j]), 6) for j in range(cnt)]
                    row[fname] = vals[0] if cnt == 1 else vals
                else:
                    vals = [r.words[i + j] - (1 << 32) if r.words[i + j] & 0x80000000 else r.words[i + j]
                            for j in range(cnt)]
                    row[fname] = vals[0] if cnt == 1 else vals
            rows.append(row)
        out[name] = rows
    return out


def migrate(edits) -> int:
    """Renames the fields of an older pack's entities.json in place (LEGACY_RENAMES; the new name wins when a row
    has both). Returns the number of renamed fields."""
    n = 0
    for sec, names in LEGACY_RENAMES.items():
        for row in edits.get(sec, []):
            for old, new in names.items():
                if old in row:
                    v = row.pop(old)
                    row.setdefault(new, v)
                    n += 1
    return n


def clone_record(rec: Record, new_id: str, string_fields: list[int]) -> Record:
    """Clone a Record under a new id, updating word[0] hash and rebuilding the string pool."""
    new_words = list(rec.words)
    new_words[0] = name_hash(new_id)
    new_id_bytes = encode_text(new_id)
    pool = bytearray(new_id_bytes + b'\0')
    starts = {0: new_id_bytes}
    nstr = 1
    for i in string_fields:
        w = rec.words[i]
        if w == 0xFFFFFFFF:
            new_words[i] = 0xFFFFFFFF
        else:
            sbytes = rec.starts[w]
            new_words[i] = len(pool)
            starts[len(pool)] = sbytes
            pool += sbytes + b'\0'
            nstr += 1
    new_rec = Record(struct.pack(f'>{len(new_words)}I', *new_words), bytes(pool), nstr)
    return new_rec


def _apply_record(s, r, row, name, known, hash_maps):
    changed = 0
    strings = {}            # field index -> bytes or None
    for i in s.string_fields:
        w = r.words[i]
        strings[i] = None if w == 0xFFFFFFFF else r.starts[w]
    new_strings = dict(strings)
    for i in s.string_fields:
        fname = field_name(name, i)
        if fname in row and fname not in ('id', 'key'):
            v = row[fname]
            new_strings[i] = None if v is None else encode_text(v)
    if new_strings != strings:
        # rebuild the pool: the id first, then each string field in order (each field has its own string)
        pool = bytearray(r.starts[0] + b'\0')
        starts = {0: r.starts[0]}
        n = 1
        for i in s.string_fields:
            v = new_strings[i]
            if v is None:
                r.words[i] = 0xFFFFFFFF
            else:
                r.words[i] = len(pool)
                starts[len(pool)] = v
                pool += v + b'\0'
                n += 1
        r.pool, r.nstrings, r.starts = bytes(pool), n, starts
        changed += 1
    for i, k in known.items():
        if not isinstance(k, tuple):
            continue
        kind, fname = k[0], k[1]
        cnt = k[2] if len(k) > 2 else 1
        if fname not in row or row[fname] is None:
            continue
        v = row[fname]
        if kind in hash_maps:
            label, hmap = hash_maps[kind]
            nw = name_hash(v)
            if nw not in hmap and not v.startswith('#'):
                raise ValueError(f'{r.id}: {fname} "{v}" is not a {label} ({", ".join(hmap.values())})')
            if nw != r.words[i]:
                r.words[i] = nw
                changed += 1
        elif kind == 'tyre':
            if isinstance(v, str):
                lv = v.lower()
                if lv not in TYRE_SUPPLIER_CODES:
                    raise ValueError(f'{r.id}: {fname} "{v}" is not a tyre supplier '
                                     f'({", ".join(TYRE_SUPPLIERS.values())})')
                nw = TYRE_SUPPLIER_CODES[lv]
            else:
                nw = int(v) & 0xFFFFFFFF
            if nw != r.words[i]:
                r.words[i] = nw
                changed += 1
        elif kind == 'rgba':
            vals = [v] if cnt == 1 else list(v)[:cnt]
            for j, rv in enumerate(vals):
                nw = _rgba_to_u32(rv)
                if nw != r.words[i + j]:
                    r.words[i + j] = nw
                    changed += 1
        elif kind == 'f':
            vals = [v] if cnt == 1 else list(v)[:cnt]
            for j, fv in enumerate(vals):
                fv = float(fv)
                old_f = _u32_to_f32(r.words[i + j])
                # unchanged values keep their exact bytes (JSON rounding)
                if round(old_f, 6) != round(fv, 6):
                    r.words[i + j] = _f32_to_u32(fv)
                    changed += 1
        else:
            vals = [v] if cnt == 1 else list(v)[:cnt]
            for j, iv in enumerate(vals):
                nw = int(iv) & 0xFFFFFFFF
                if nw != r.words[i + j]:
                    r.words[i + j] = nw
                    changed += 1
    return changed


def apply(sections, edits):
    """Set the string and number fields named in edits (export's layout; rows matched by id; older field names are
    read too, see migrate). For tracks, unknown row ids are cloned and appended dynamically."""
    edits = {sec: [dict(row) for row in rows] if isinstance(rows, list) else rows for sec, rows in edits.items()}
    migrate(edits)
    changed = 0
    hash_maps = {
        'c': ('country', _id_map(sections, 'countries')),
        'd': ('driver', _id_map(sections, 'drivers')),
        't': ('team', _id_map(sections, 'teams')),
    }
    for si, s in enumerate(sections):
        name = section_name(si)
        edit_list = edits.get(name, [])
        rows = {row['id']: row for row in edit_list}
        known = KNOWN.get(name, {})
        for r in s.records:
            row = rows.get(r.id)
            if row is None:
                continue
            changed += _apply_record(s, r, row, name, known, hash_maps)
        if name == 'tracks' and edit_list:
            existing_ids = {r.id for r in s.records}
            by_id_lower = {r.id.lower(): r for r in s.records}
            for row in edit_list:
                rid = row.get('id')
                if not rid or rid in existing_ids:
                    continue
                base_id = row.get('_base_slot') or 'Suzuka'
                tmpl = by_id_lower.get(str(base_id).lower()) or by_id_lower.get('suzuka') or s.records[-1]
                new_rec = clone_record(tmpl, rid, s.string_fields)
                s.records.append(new_rec)
                existing_ids.add(rid)
                by_id_lower[rid.lower()] = new_rec
                changed += 1
                changed += _apply_record(s, new_rec, row, name, known, hash_maps)
    return changed


def seats(teams, ids):
    """[(team row, 'driver1' or 'driver2')] of the season's teams, in the order of the rows."""
    return [(t, k) for t in teams if t['id'] in ids for k in ('driver1', 'driver2')]


def race_ids(original):
    """The ids of the season's teams and drivers, in the game's order."""
    return ([t['id'] for t in original['teams'][:RACE_TEAMS]], [d['id'] for d in original['drivers'][:RACE_DRIVERS]])


def lineup_problems(edits, original):
    """What keeps the rows from being a season: ids given twice or missing, drivers with two seats or none."""
    out = []
    if 'teams' not in edits or 'drivers' not in edits:
        return out
    team_ids, driver_ids = race_ids(original)
    for what, ids, rows in (('team', team_ids, edits['teams']), ('driver', driver_ids, edits['drivers'])):
        have = [r['id'] for r in rows]
        out += [f'{what} {i}: {have.count(i)} rows have this id' for i in dict.fromkeys(have) if have.count(i) > 1]
        out += [f'{what} {i}: no row has this id' for i in ids if i not in have]
    taken = {}
    for t, k in seats(edits['teams'], team_ids):
        taken.setdefault(t.get(k), []).append(f'{t["id"]} {k}')
    for d, where in taken.items():
        if d not in driver_ids:
            out.append(f'{", ".join(where)}: "{d}" is not one of the {RACE_DRIVERS} race drivers')
        elif len(where) > 1:
            out.append(f'driver {d} has {len(where)} seats: {", ".join(where)}')
    out += [f'driver {d} has no seat' for d in driver_ids if d not in taken]
    return out


def repair(edits, original):
    """Changes the rows so that lineup_problems finds nothing; returns what it did. A driver row with an id used
    twice (a copied row) gets a free race driver's id, and the seat nearest to its place in the list."""
    done = []
    team_ids, driver_ids = race_ids(original)
    for what, ids in (('teams', team_ids), ('drivers', driver_ids)):
        rows, by_id = edits[what], {r['id']: r for r in original[what]}
        name = 'last_name' if what == 'drivers' else 'name'
        have = [r['id'] for r in rows]
        free = [i for i in ids if i not in have]
        for i in [i for i in dict.fromkeys(have) if have.count(i) > 1]:
            same = [r for r in rows if r['id'] == i]
            keep = next((r for r in same if r.get(name) == by_id.get(i, {}).get(name)), same[-1])
            for r in [r for r in same if r is not keep]:
                label = f'{r.get("first_name") or ""} {r.get(name) or ""}'.strip()
                at = next(n for n, x in enumerate(rows) if x is r)
                if what == 'teams' or not free:
                    del rows[at]
                    done.append(f'{what[:-1]} {i}: the second row ({label}) is removed')
                    continue
                new = free.pop(0)
                # its seat: the one nearest to the row among the seats that name the id
                named = [(abs(n - at), n) for n, (t, k) in enumerate(seats(edits['teams'], team_ids)) if t.get(k) == i]
                r.update({k: by_id[new][k] for k in ('id', 'key', 'folder', 'field20') if k in by_id[new]})
                done.append(f'{label}: gets the free driver id {new} (was a second {i})')
                if len(named) > 1:
                    t, k = seats(edits['teams'], team_ids)[min(named)[1]]
                    t[k] = new
                    done.append(f'{t["id"]} {k}: {i} -> {new} ({label})')
        for i in [i for i in ids if i not in [r['id'] for r in rows]]:
            last = max([n for n, r in enumerate(rows) if r['id'] in ids], default=-1)
            rows.insert(last + 1, dict(by_id[i]))
            done.append(f'{what[:-1]} {i}: the row is added back from the game')
    taken, open_seats = set(), []
    for t, k in seats(edits['teams'], team_ids):
        if t.get(k) in driver_ids and t[k] not in taken:
            taken.add(t[k])
        else:
            open_seats.append((t, k))
    free = [r['id'] for r in edits['drivers'] if r['id'] in driver_ids and r['id'] not in taken]
    for (t, k), d in zip(open_seats, free):
        done.append(f'{t["id"]} {k}: {t.get(k)} -> {d}')
        t[k] = d
    return done


def wanted_drivers(edits, original):
    """The race driver ids in the order the rows ask for, or None when they ask for the game's order."""
    ids, game = race_ids(original)[1], {d['id']: d['order'] for d in original['drivers']}
    rows = [r for r in edits.get('drivers', []) if r['id'] in ids]
    listed = [r['id'] for r in rows]
    if listed != ids:
        return listed
    orders = [r.get('order', game[r['id']]) for r in rows]
    if orders == [game[i] for i in ids]:
        return None
    return [ids[n] for n in sorted(range(len(ids)), key=lambda n: (orders[n], n))]


def arrange(sections, edits, original):
    """Moves the season's team, car and driver records into the order of the edits (see the top). original = export
    of the unedited sections."""
    if 'teams' not in edits or 'drivers' not in edits:
        return 0
    problems = lineup_problems(edits, original)
    if problems:
        raise ValueError('the season line-up is not valid:\n  ' + '\n  '.join(problems))
    teams, cars, drivers = (sections[SECTION_NAMES.index(n)].records for n in ('teams', 'cars', 'drivers'))
    changed = 0
    team_ids = race_ids(original)[0]
    want = [t['id'] for t in edits['teams'] if t['id'] in team_ids]
    if want != team_ids:
        pick = [team_ids.index(i) for i in want]
        teams[:RACE_TEAMS] = [teams[n] for n in pick]
        cars[:RACE_TEAMS] = [cars[n] for n in pick]
        for n, r in enumerate(teams[:RACE_TEAMS]):
            r.words[TEAM_ORDER_WORD] = n
        changed += 1
    want = wanted_drivers(edits, original)
    if want:
        by_id = {r.id: r for r in drivers[:RACE_DRIVERS]}
        drivers[:RACE_DRIVERS] = [by_id[i] for i in want]
        for n, r in enumerate(drivers[:RACE_DRIVERS]):
            r.words[DRIVER_ORDER_WORD] = n
        changed += 1
    return changed


def main(argv):
    if len(argv) < 2:
        print(__doc__); return 1
    data = Path(argv[1]).read_bytes()
    sections = parse(data)
    if build(sections) != data:
        raise ValueError('rebuild check failed')
    if argv[0] == 'list':
        for si, s in enumerate(sections):
            print(f'{section_name(si)}: version {s.version}, {len(s.records)} records of {s.size} bytes, '
                  f'string fields {s.string_fields}')
            print('  ' + ' '.join(r.id for r in s.records))
    elif argv[0] == 'export' and len(argv) > 2:
        Path(argv[2]).write_text(json.dumps(export(sections), indent=1, ensure_ascii=False), encoding='utf-8')
    elif argv[0] == 'import' and len(argv) > 3:
        edits, original = json.loads(Path(argv[2]).read_text(encoding='utf-8')), export(sections)
        n = apply(sections, edits) + arrange(sections, edits, original)
        new = build(sections)
        parse(new)
        Path(argv[3]).write_bytes(new)
        print(f'{argv[3]}: {n} change(s)')
    else:
        print(__doc__); return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
