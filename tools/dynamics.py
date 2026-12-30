"""F1 Championship Edition dynamics.bin: per-team car performance, handling, brakes, tyres, and collision geometry.

  python -I tools/dynamics.py list <dynamics.bin>                       sections, record keys, and tail blocks
  python -I tools/dynamics.py export <dynamics.bin> <out.json>          all decoded sections and tail blocks as JSON
  python -I tools/dynamics.py import <dynamics.bin> <edited.json> <out.bin>

dynamics.bin is in offline.wad (read by 0x1A43C8, loaded once by 0x1A4824); update.wad's copy differs only in padding
bytes and update.wad is not opened.

Format (big endian): u32 30, then the record size of each of the 10 sections; then the sections, each
{u32 count, count x {u32 key, record}} (keys: tools/wad.py name_hash of a lower-case name), followed by two trailing
geometry/damage blocks:
  section 0  0x80  1 record "offline": global surface bump frequencies, grip losses, rolling drags, dirt rates
  section 1  0x70  per team (11 of 2006, 8 classics, "ai", "safety", "online") -> car + 0x560: chassis & aero
                   (words 7-8 front/rear grip scales [0x1122A0/0x11B0DC], 12-14 CoG offset [0x11CF6C], 16-18 inv
                   inertia, 19 dry mass kg [0x10B86C], 20-23 brake grip shift gain/attack/decay/rear bias [0x113F90],
                   24 drag, 25 downforce [0x11CF6C], 26 grip multiplier [0x1122A0/0x11B0DC])
  section 2  0x90  per team -> car + 0x1028: engine (words 0-7 upshift RPM table & 8-15 downshift RPM table indexed by
                   gear [0x1097EC], 16 idle rad/s [0x108978], 17 rev limit rad/s [0x108978/0x116D38], 18 peak torque Nm
                   [0x116D38], 19 peak torque rad/s, 21/23/24/25 thermal model, 26 launch clutch rad/s, 28 gear count
                   int32 [0x1097EC], 29-34 failure rates)
  section 3  0x50  per team -> car + 0x760: gearbox (word 0 reverse ratio, words 2-8 forward ratios, word 9 and
                   words 11-17 their reciprocals, recomputed automatically on import [0x109654])
  section 4  0x10  per team -> car + 0x10B8: default wing setup (front wing, rear wing, aero balance scale [0x11CF6C])
  section 5  0x80  per team -> car + 0x6C0: suspension (springs, bump/rebound dampers, camber [0x109654/0x113F90],
                   anti-roll bars, min/max travel [0x1177F4], uniform ride height [0x10B86C], static front toe
                   [0x112818/0x11B0DC])
  section 6  0x20  6 records ("wheel", "analog", "sensor", "psp", "ai", "safety") -> car + 0x5D0: steering
                   (word 0 max steer angle rad [0x11B0DC], words 1-7 lock & rate model [0x112818])
  section 7  0x20  21 records (19 tracks, "ai", "safety") -> global physics + 0x3380: surface bump amplitudes,
                   fuel consumption multiplier, pit steering lock
  section 8  0x10  11 records ("carbon_thick", "ai", "safety", 8 classics) -> car + 0x1018: brakes
                   (max torque Nm, max temp C, cool rate, heat rate [0x117ED0/0x113F90])
  section 9  0xb0  18 records (8 Bridgestone/Michelin compounds, 8 classics, "ai", "safety") -> car + 0x2F0: tyres
  tail 0     0xE8A420E3  19 records x 964 bytes (0x1A2BA4 -> 0x19EFDC/0x19EDFC): per-car collision sub-hulls
                         (chassis 19v, front_wing/rear_wing/nose 8v + AABBs), wing/nose centers, 4 wheel bounds,
                         and 4 sub-hull hashes
  tail 1     0x8E951C4A  19 records x 144 bytes (0x1A2530): per-car damage AABBs (chassis, front/rear wing, nose)

Which record a car uses (0x10FC74, measured 2026-11-22 with F1CE_CAR_LOG): a car driven by a human uses its team's
records; a car driven by the AI uses its team's engine (2), gearbox (3) and drag (section 1 word 24, put back by
0x10926C) and the "ai" record for the rest of section 1 and sections 4, 5, 6, 8, 9.
AI cars drive to a target speed: worse values slow them, better ones than the original change nothing on their own.
Import changes only the decoded fields named below; unedited values and padding words retain their exact original bytes.
"""
import json
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import wad  # noqa: E402

HULL_BLOCK_TAG = 0xE8A420E3
HULL_RECORD_SIZE = 964
# Sub-hull layout within each 964-byte collision_hulls record (sub_0019EFDC -> sub_0019EDFC):
#   +0    u32 key_hash
#   +4    chassis    : u32 nverts (19) + 19 x vec4f + 32 B unused/uninit AABB slot (preserved verbatim)
#   +344  front_wing : u32 nverts (8)  +  8 x vec4f + vec4f aabb_min + vec4f aabb_max
#   +508  rear_wing  : u32 nverts (8)  +  8 x vec4f + vec4f aabb_min + vec4f aabb_max
#   +672  nose       : u32 nverts (8)  +  8 x vec4f + vec4f aabb_min + vec4f aabb_max
#   +836  3 x vec4f  : front_wing_center, nose_center, rear_wing_center
#   +884  4 x vec4f  : wheel_bounds (fl, fr, rr, rl)
#   +948  4 x u32    : sub_hull_hashes ({car}_chassis, {car}_frontwing, {car}_nose, {car}_rearwing)
HULL_SUB_SPECS = (
    ('chassis', 19, False),
    ('front_wing', 8, True),
    ('rear_wing', 8, True),
    ('nose', 8, True),
)
HULL_CENTER_NAMES = ('front_wing_center', 'nose_center', 'rear_wing_center')
HULL_WHEEL_NAMES = ('fl', 'fr', 'rr', 'rl')
DAMAGE_BLOCK_TAG = 0x8E951C4A
DAMAGE_RECORD_SIZE = 144
DAMAGE_BOX_NAMES = ('chassis', 'front_wing', 'rear_wing', 'nose')

SECTION_LABELS = [
    'global_offline', 'aero', 'engine', 'gearbox', 'wing_setup',
    'suspension', 'steering', 'track_physics', 'brakes', 'tyres',
]

NAMES = [
    # 2006 teams (11)
    'renault', 'mclaren', 'ferrari', 'toyota', 'williams', 'honda', 'redbull', 'bmw', 'midland', 'tororosso',
    'superaguri',
    # Classic cars (8)
    'lotus72e', 'cooperclimax', 'renaultrs01', 'hondara272', 'lotus49c', 'williamsfw18', 'williamsfw06', 'alfa158',
    # Global / AI / controllers / brakes
    'ai', 'offline', 'online', 'safety', 'wheel', 'analog', 'sensor', 'psp', 'carbon_thick',
    # Tracks (19)
    'imola', 'melbourne', 'bahrain', 'hockenheim', 'silverstone', 'shanghai', 'sepang', 'montreal', 'interlagos',
    'monza', 'istanbul', 'magnycours', 'hungaroring', 'suzuka', 'montecarlo', 'barcelona', 'indy', 'nurburgring',
    'jerez',
    # Tyre compounds (8)
    'bs_hard', 'bs_soft', 'bs_inter', 'bs_wet', 'ml_hard', 'ml_soft', 'ml_inter', 'ml_wet',
]
KEY_NAMES = {wad.name_hash(n): n for n in NAMES}

# Per-team values (sections 1..5): JSON group -> {field: (section, first word, word count, dtype)}
FIELDS = {
    'aero': {
        'front_grip_scale': (1, 7, 1, 'f'),
        'rear_grip_scale': (1, 8, 1, 'f'),
        'cog_offset_xyz': (1, 12, 3, 'f'),
        'inv_inertia_xyz': (1, 16, 3, 'f'),
        'dry_mass_kg': (1, 19, 1, 'f'),
        'brake_grip_shift_gain': (1, 20, 1, 'f'),
        'brake_grip_shift_attack_rate': (1, 21, 1, 'f'),
        'brake_grip_shift_decay_rate': (1, 22, 1, 'f'),
        'brake_grip_shift_rear_bias': (1, 23, 1, 'f'),
        'drag': (1, 24, 1, 'f'),
        'downforce': (1, 25, 1, 'f'),
        'grip_multiplier': (1, 26, 1, 'f'),
    },
    'engine': {
        'upshift_rad_s': (2, 0, 8, 'f'),
        'downshift_rad_s': (2, 8, 8, 'f'),
        'idle_rad_s': (2, 16, 1, 'f'),
        'rev_limit_rad_s': (2, 17, 1, 'f'),
        'peak_torque_nm': (2, 18, 1, 'f'),
        'peak_torque_rad_s': (2, 19, 1, 'f'),
        'nominal_temp_c': (2, 21, 1, 'f'),
        'heat_rate': (2, 23, 1, 'f'),
        'cool_rate': (2, 24, 1, 'f'),
        'overheat_temp_c': (2, 25, 1, 'f'),
        'launch_clutch_rpm_rad_s': (2, 26, 1, 'f'),
        'gear_count': (2, 28, 1, 'i'),
        'failure_rates': (2, 29, 6, 'f'),
    },
    'gearbox': {
        'reverse_ratio': (3, 0, 1, 'f'),
        'ratios': (3, 2, 7, 'f'),
    },
    'wing_setup': {
        'front_wing_default': (4, 0, 1, 'f'),
        'rear_wing_default': (4, 1, 1, 'f'),
        'aero_balance_scale': (4, 2, 1, 'f'),
    },
    'suspension': {
        'spring_rates_n_m': (5, 0, 4, 'f'),
        'bump_damping_ns_m': (5, 4, 4, 'f'),
        'rebound_damping_ns_m': (5, 8, 4, 'f'),
        'camber_rad': (5, 12, 4, 'f'),
        'antiroll_bar_n_m': (5, 16, 4, 'f'),
        'min_travel_m': (5, 20, 4, 'f'),
        'travel_m': (5, 24, 4, 'f'),
        'ride_height_m': (5, 28, 1, 'f'),
        'front_toe_rad': (5, 30, 1, 'f'),
    },
}

# names of packs made before the full decode (2026-11-29): renamed fields, and lists that cover other words than
# their new names (applied before the new names, so a new name in the same group wins); migrate() renames the first
LEGACY_RENAMES = {
    'aero': {'aero_w20': 'brake_grip_shift_gain', 'aero_w26': 'grip_multiplier'},
    'engine': {'engine_w16': 'idle_rad_s', 'max_speed_rad_s': 'rev_limit_rad_s', 'engine_w18': 'peak_torque_nm'},
}
LEGACY_FIELDS = {
    'engine': {'speeds_rad_s': (2, 1, 6, 'f'),          # = upshift_rad_s[1:7]
               'speed_table_rad_s': (2, 10, 6, 'f')},   # = downshift_rad_s[2:8]
}

# Standalone keyed sections (0, 6, 7, 8, 9): top-level JSON key -> (section, {field: (first word, count, dtype)})
STANDALONE_SECTIONS = {
    'global_offline': (0, {
        'tarmac_bump_freq': (0, 1, 'f'),
        'kerb_bump_freq': (1, 1, 'f'),
        'grass_bump_freq': (2, 1, 'f'),
        'gravel_bump_freq': (3, 1, 'f'),
        'runoff_bump_freq': (4, 1, 'f'),
        'kerb_dry_grip_loss': (5, 1, 'f'),
        'kerb_wet_grip_loss': (6, 1, 'f'),
        'grass_tyre_dirt_front_grip_loss': (7, 1, 'f'),
        'grass_tyre_dirt_rear_grip_loss': (8, 1, 'f'),
        'grass_tyre_dirt_wet_grip_loss': (9, 1, 'f'),
        'gravel_tyre_dirt_front_grip_loss': (10, 1, 'f'),
        'gravel_tyre_dirt_rear_grip_loss': (11, 1, 'f'),
        'gravel_tyre_dirt_wet_grip_loss': (12, 1, 'f'),
        'runoff_dry_grip_loss': (13, 1, 'f'),
        'runoff_wet_grip_loss': (14, 1, 'f'),
        'tarmac_mat3_dry_grip_loss': (15, 1, 'f'),
        'tarmac_mat3_wet_grip_loss': (16, 1, 'f'),
        'tarmac_mat6_dry_grip_loss': (17, 1, 'f'),
        'tarmac_mat6_wet_grip_loss': (18, 1, 'f'),
        'wet_track_front_grip_loss': (19, 1, 'f'),
        'wet_track_rear_grip_loss': (20, 1, 'f'),
        'grass_rolling_drag': (21, 1, 'f'),
        'gravel_rolling_drag': (22, 1, 'f'),
        'runoff_rolling_drag': (23, 1, 'f'),
        'tarmac_mat3_rolling_drag': (24, 1, 'f'),
        'tarmac_mat6_rolling_drag': (25, 1, 'f'),
        'tyre_dirt_clean_rate': (26, 1, 'f'),
        'tyre_dirt_pickup_rate': (27, 1, 'f'),
        'wet_tyre_front_loss_scale': (28, 1, 'f'),
    }),
    'steering': (6, {
        'max_steer_angle_rad': (0, 1, 'f'),
        'min_lock': (1, 1, 'f'),
        'max_lock': (2, 1, 'f'),
        'lock_loss_per_ms': (3, 1, 'f'),
        'min_rate': (4, 1, 'f'),
        'rate_at_rest': (5, 1, 'f'),
        'rate_loss_per_ms': (6, 1, 'f'),
        'centring_rate': (7, 1, 'f'),
    }),
    'track_physics': (7, {
        'bumpiness': (0, 1, 'f'),
        'kerb_bump_amp_m': (1, 1, 'f'),
        'grass_bump_amp_m': (2, 1, 'f'),
        'gravel_bump_amp_m': (3, 1, 'f'),
        'runoff_bump_amp_m': (4, 1, 'f'),
        'fuel_consumption_multiplier': (5, 1, 'f'),
        'pit_steering_lock': (6, 1, 'f'),
    }),
    'brakes': (8, {
        'max_brake_torque_nm': (0, 1, 'f'),
        'max_temp_c': (1, 1, 'f'),
        'cool_rate': (2, 1, 'f'),
        'heat_rate': (3, 1, 'f'),
    }),
    'tyres': (9, {
        'wheel_width_m': (0, 4, 'f'),
        'wheel_radius_m': (4, 4, 'f'),
        'tyre_spring_rate_n_m': (12, 4, 'f'),
        'tyre_damper_rate_ns_m': (16, 4, 'f'),
        'tyre_damper_force_limit_n': (20, 4, 'f'),
        'rolling_drag_load_coeff': (26, 1, 'f'),
        'wet_grip_multiplier': (28, 1, 'f'),
        'dry_heating_rate': (30, 1, 'f'),
        'wet_heating_rate': (31, 1, 'f'),
        'cooling_rate': (32, 1, 'f'),
        'optimal_temp_c': (33, 1, 'f'),
        'cold_tyre_grip_loss': (34, 1, 'f'),
        'high_speed_wear_rate': (35, 1, 'f'),
        'base_wear_rate': (36, 1, 'f'),
        'wear_grip_cliff_threshold': (37, 1, 'f'),
        'worn_tyre_grip_loss': (38, 1, 'f'),
        'wheel_slip_scale': (39, 1, 'f'),
        'inv_wheel_slip_scale': (40, 1, 'f'),
        'peak_grip_mu': (41, 1, 'f'),
    }),
}


def _parse_tail(tail: bytes):
    """Decode the two big-endian trailing collision-hull and damage-AABB blocks when present."""
    pos = 0
    collision_hulls = None
    damage_aabbs = None

    if pos + 8 <= len(tail) and struct.unpack_from('>I', tail, pos)[0] == HULL_BLOCK_TAG:
        _, count = struct.unpack_from('>II', tail, pos)
        need = 8 + count * HULL_RECORD_SIZE
        if pos + need <= len(tail):
            pos += 8
            collision_hulls = []
            for _ in range(count):
                rec = tail[pos:pos + HULL_RECORD_SIZE]
                pos += HULL_RECORD_SIZE
                (kh,) = struct.unpack_from('>I', rec, 0)
                off = 4
                sub_hulls = {}
                for sname, expected_nv, has_aabb in HULL_SUB_SPECS:
                    (nv,) = struct.unpack_from('>I', rec, off)
                    off += 4
                    if nv != expected_nv or off + nv * 16 + 32 > HULL_RECORD_SIZE:
                        raise ValueError(
                            f'invalid {sname} collision hull nverts={nv} (expected {expected_nv}) for {key_name(kh)}'
                        )
                    verts = [list(struct.unpack_from('>4f', rec, off + 16 * vi)) for vi in range(nv)]
                    off += nv * 16
                    if has_aabb:
                        aabb_min = list(struct.unpack_from('>4f', rec, off))
                        aabb_max = list(struct.unpack_from('>4f', rec, off + 16))
                        sub_hulls[sname] = {'vertices': verts, 'aabb_min': aabb_min, 'aabb_max': aabb_max}
                    else:
                        # Chassis trailing 32-byte AABB slot is uninitialized in retail; preserve verbatim.
                        sub_hulls[sname] = {'vertices': verts, 'aabb_raw': rec[off:off + 32]}
                    off += 32
                centers = {
                    cname: list(struct.unpack_from('>4f', rec, off + 16 * ci))
                    for ci, cname in enumerate(HULL_CENTER_NAMES)
                }
                off += 16 * len(HULL_CENTER_NAMES)
                wheel_bounds = {
                    wname: list(struct.unpack_from('>4f', rec, off + 16 * wi))
                    for wi, wname in enumerate(HULL_WHEEL_NAMES)
                }
                off += 16 * len(HULL_WHEEL_NAMES)
                sub_hull_hashes = list(struct.unpack_from('>4I', rec, off))
                off += 16
                if off != HULL_RECORD_SIZE:
                    raise ValueError(f'collision hull parse size {off} != {HULL_RECORD_SIZE}')
                collision_hulls.append({
                    'key_hash': kh,
                    'sub_hulls': sub_hulls,
                    'centers': centers,
                    'wheel_bounds': wheel_bounds,
                    'sub_hull_hashes': sub_hull_hashes,
                })

    if pos + 8 <= len(tail) and struct.unpack_from('>I', tail, pos)[0] == DAMAGE_BLOCK_TAG:
        _, count = struct.unpack_from('>II', tail, pos)
        need = 8 + count * DAMAGE_RECORD_SIZE
        if pos + need <= len(tail):
            pos += 8
            damage_aabbs = []
            for _ in range(count):
                rec = tail[pos:pos + DAMAGE_RECORD_SIZE]
                pos += DAMAGE_RECORD_SIZE
                kh, m0, m1, m2 = struct.unpack_from('>4I', rec, 0)
                vecs = [list(struct.unpack_from('>4f', rec, 16 + 16 * bi)) for bi in range(8)]
                damage_aabbs.append({
                    'key_hash': kh,
                    'meta_hashes': [m0, m1, m2],
                    'vecs': vecs,
                })

    return collision_hulls, damage_aabbs, tail[pos:]


def _build_tail(d) -> bytes:
    out = bytearray()
    hulls = d.get('collision_hulls')
    if hulls is not None:
        out += struct.pack('>II', HULL_BLOCK_TAG, len(hulls))
        for h in hulls:
            rec = bytearray(struct.pack('>I', h['key_hash']))
            for sname, _, has_aabb in HULL_SUB_SPECS:
                sh = h['sub_hulls'][sname]
                verts = sh['vertices']
                rec += struct.pack('>I', len(verts))
                for v in verts:
                    rec += struct.pack('>4f', *v)
                if has_aabb:
                    rec += struct.pack('>4f', *sh['aabb_min'])
                    rec += struct.pack('>4f', *sh['aabb_max'])
                else:
                    rec += sh['aabb_raw']
            for cname in HULL_CENTER_NAMES:
                rec += struct.pack('>4f', *h['centers'][cname])
            for wname in HULL_WHEEL_NAMES:
                rec += struct.pack('>4f', *h['wheel_bounds'][wname])
            rec += struct.pack('>4I', *h['sub_hull_hashes'])
            if len(rec) != HULL_RECORD_SIZE:
                raise ValueError(f'collision hull record size {len(rec)} != {HULL_RECORD_SIZE}')
            out += rec
    damages = d.get('damage_aabbs')
    if damages is not None:
        out += struct.pack('>II', DAMAGE_BLOCK_TAG, len(damages))
        for dmg in damages:
            out += struct.pack('>4I', dmg['key_hash'], *dmg['meta_hashes'])
            for vec in dmg['vecs']:
                out += struct.pack('>4f', *vec)
    out += d.get('tail_extra', b'')
    return bytes(out)


def parse(data: bytes):
    """Parse big-endian dynamics.bin into 10 keyed sections + decoded collision/damage tail blocks."""
    head = struct.unpack_from('>11I', data, 0)
    p, sections = 44, []
    for size in head[1:]:
        (count,) = struct.unpack_from('>I', data, p)
        p += 4
        recs = {}
        for _ in range(count):
            (k,) = struct.unpack_from('>I', data, p)
            recs[k] = bytearray(data[p + 4:p + 4 + size])
            p += 4 + size
        sections.append({'size': size, 'records': recs})
    raw_tail = data[p:]
    hulls, damages, tail_extra = _parse_tail(raw_tail)
    return {
        'head': head,
        'sections': sections,
        'collision_hulls': hulls,
        'damage_aabbs': damages,
        'tail_extra': tail_extra,
        'tail': raw_tail,
    }


def build(d) -> bytes:
    out = bytearray(struct.pack('>11I', *d['head']))
    for s in d['sections']:
        out += struct.pack('>I', len(s['records']))
        for k, rec in s['records'].items():
            out += struct.pack('>I', k) + rec
    if d.get('collision_hulls') is not None or d.get('damage_aabbs') is not None:
        out += _build_tail(d)
    else:
        out += d['tail']
    return bytes(out)


def key_name(k):
    return KEY_NAMES.get(k, f'#{k:08X}')


def name_key(n):
    return int(n[1:], 16) if n.startswith('#') else wad.name_hash(n)


def _unpack_field(rec: bytearray, w: int, n: int, dtype: str):
    vals = struct.unpack_from(f'>{n}{dtype}', rec, 4 * w)
    out = [round(v, 6) for v in vals] if dtype == 'f' else list(vals)
    return out[0] if n == 1 else out


def _apply_field(rec: bytearray, w: int, n: int, dtype: str, val) -> int:
    changed = 0
    vals = [val] if n == 1 else list(val)[:n]
    for i, v in enumerate(vals):
        off = 4 * (w + i)
        if dtype == 'f':
            fv = float(v)
            (old_f,) = struct.unpack_from('>f', rec, off)
            # unchanged values keep their exact bytes (JSON rounding)
            if round(old_f, 6) != round(fv, 6):
                struct.pack_into('>f', rec, off, fv)
                changed += 1
        else:
            iv = int(v) & 0xFFFFFFFF
            (old_i,) = struct.unpack_from('>I', rec, off)
            if old_i != iv:
                struct.pack_into('>I', rec, off, iv)
                changed += 1
    return changed


def _apply_gearbox_with_inverses(rec: bytearray, w: int, n: int, val) -> int:
    vals = [val] if n == 1 else list(val)[:n]
    changed = 0
    for i, v in enumerate(vals):
        wi = w + i
        c = _apply_field(rec, wi, 1, 'f', v)
        if c:
            changed += c
            fv = float(v)
            inv = (1.0 / fv) if fv != 0.0 else 0.0
            if wi == 0:
                struct.pack_into('>f', rec, 4 * 9, inv)
            elif 2 <= wi <= 8:
                struct.pack_into('>f', rec, 4 * (wi + 9), inv)
    return changed


def export(d):
    sections = d['sections']
    out = {}

    # Section 0: global offline parameters
    sec0_idx, sec0_fields = STANDALONE_SECTIONS['global_offline']
    off_obj = {}
    for k, rec in sections[sec0_idx]['records'].items():
        off_obj = {'key': key_name(k)}
        for name, (w, n, dt) in sec0_fields.items():
            off_obj[name] = _unpack_field(rec, w, n, dt)
        break
    out['global_offline'] = off_obj

    # Sections 1..5: per-team records
    teams = {}
    for k in sections[1]['records']:
        t = {}
        for group, fields in FIELDS.items():
            g = t.setdefault(group, {})
            for name, (sec, w, n, dt) in fields.items():
                rec = sections[sec]['records'].get(k)
                if rec is None:
                    continue
                g[name] = _unpack_field(rec, w, n, dt)
        teams[key_name(k)] = t
    out['teams'] = teams

    # Sections 6..9: standalone keyed sections
    for top_key in ('steering', 'track_physics', 'brakes', 'tyres'):
        sec_idx, fields = STANDALONE_SECTIONS[top_key]
        out[top_key] = {
            key_name(k): {name: _unpack_field(rec, w, n, dt) for name, (w, n, dt) in fields.items()}
            for k, rec in sections[sec_idx]['records'].items()
        }

    # Tail Block 0: collision hulls (all 4 sub-hulls + AABBs + wing/nose centers + wheel bounds)
    if d.get('collision_hulls') is not None:
        hulls_out = {}
        for h in d['collision_hulls']:
            entry = {}
            for sname, _, has_aabb in HULL_SUB_SPECS:
                sh = h['sub_hulls'][sname]
                sobj = {'vertices': [[round(c, 6) for c in v] for v in sh['vertices']]}
                if has_aabb:
                    sobj['aabb_min'] = [round(c, 6) for c in sh['aabb_min']]
                    sobj['aabb_max'] = [round(c, 6) for c in sh['aabb_max']]
                entry[sname] = sobj
            for cname in HULL_CENTER_NAMES:
                entry[cname] = [round(c, 6) for c in h['centers'][cname]]
            entry['wheel_bounds'] = {
                wname: [round(c, 6) for c in h['wheel_bounds'][wname]]
                for wname in HULL_WHEEL_NAMES
            }
            hulls_out[key_name(h['key_hash'])] = entry
        out['collision_hulls'] = hulls_out

    # Tail Block 1: damage AABBs
    if d.get('damage_aabbs') is not None:
        dab_out = {}
        for dmg in d['damage_aabbs']:
            vecs = dmg['vecs']
            dab_out[key_name(dmg['key_hash'])] = {
                bname: {
                    'min': [round(c, 6) for c in vecs[2 * bi]],
                    'max': [round(c, 6) for c in vecs[2 * bi + 1]],
                }
                for bi, bname in enumerate(DAMAGE_BOX_NAMES)
            }
        out['damage_aabbs'] = dab_out

    return out


def migrate(js) -> int:
    """Renames the fields of an older pack's dynamics.json in place (LEGACY_RENAMES; the new name wins when a team
    has both). The LEGACY_FIELDS lists stay: apply() still reads them. Returns the number of renamed fields."""
    n = 0
    for t in js.get('teams', {}).values():
        for group, names in LEGACY_RENAMES.items():
            gvals = t.get(group) if isinstance(t, dict) else None
            if not isinstance(gvals, dict):
                continue
            for old, new in names.items():
                if old in gvals:
                    v = gvals.pop(old)
                    gvals.setdefault(new, v)
                    n += 1
    return n


def apply(d, js) -> int:
    changed = 0
    sections = d['sections']

    # 1. Section 0: global_offline
    goff = js.get('global_offline')
    if isinstance(goff, dict):
        k = name_key(str(goff.get('key', 'offline')))
        rec = sections[0]['records'].get(k)
        if rec is not None:
            sec0_fields = STANDALONE_SECTIONS['global_offline'][1]
            for name, v in goff.items():
                if name == 'key' or v is None:
                    continue
                spec = sec0_fields.get(name)
                if spec is None:
                    continue
                w, n, dt = spec
                changed += _apply_field(rec, w, n, dt, v)

    # 2. Sections 1..5: per-team records
    for tname, t in js.get('teams', {}).items():
        if not isinstance(t, dict):
            continue
        k = name_key(tname)
        for group, fields in LEGACY_FIELDS.items():
            gvals = t.get(group)
            if not isinstance(gvals, dict):
                continue
            for name, (sec, w, n, dt) in fields.items():
                rec = sections[sec]['records'].get(k)
                if rec is not None and gvals.get(name) is not None:
                    changed += _apply_field(rec, w, n, dt, gvals[name])
        for group, fields in FIELDS.items():
            gvals = t.get(group)
            if not isinstance(gvals, dict):
                continue
            old_names = {new: old for old, new in LEGACY_RENAMES.get(group, {}).items()}
            for name, (sec, w, n, dt) in fields.items():
                v = gvals.get(name)
                if v is None and name in old_names:
                    v = gvals.get(old_names[name])
                rec = sections[sec]['records'].get(k)
                if rec is None or v is None:
                    continue
                if sec == 3 and w in (0, 2):
                    changed += _apply_gearbox_with_inverses(rec, w, n, v)
                else:
                    changed += _apply_field(rec, w, n, dt, v)

    # 3. Sections 6..9: standalone sections
    for top_key in ('steering', 'track_physics', 'brakes', 'tyres'):
        sec_obj = js.get(top_key)
        if not isinstance(sec_obj, dict):
            continue
        sec_idx, fields = STANDALONE_SECTIONS[top_key]
        for kname, fvals in sec_obj.items():
            if not isinstance(fvals, dict):
                continue
            k = name_key(kname)
            rec = sections[sec_idx]['records'].get(k)
            if rec is None:
                if top_key == 'track_physics' and sections[sec_idx]['records']:
                    tmpl = sections[sec_idx]['records'].get(name_key('suzuka')) or next(
                        iter(sections[sec_idx]['records'].values())
                    )
                    rec = bytearray(tmpl)
                    sections[sec_idx]['records'][k] = rec
                    changed += 1
                else:
                    continue
            for name, (w, n, dt) in fields.items():
                v = fvals.get(name)
                if v is None:
                    continue
                changed += _apply_field(rec, w, n, dt, v)

    # 4. Tail Block 0: collision_hulls
    def _update_vec4(dst, src) -> int:
        if not isinstance(src, list) or len(src) < 4:
            return 0
        c = 0
        for ci in range(4):
            new_f = float(src[ci])
            if round(dst[ci], 6) != round(new_f, 6):
                dst[ci] = new_f
                c += 1
        return c

    hulls = d.get('collision_hulls')
    hulls_obj = js.get('collision_hulls')
    tail_changed = 0
    if hulls is not None and isinstance(hulls_obj, dict):
        hull_by_hash = {h['key_hash']: h for h in hulls}
        for kname, hvals in hulls_obj.items():
            target = hull_by_hash.get(name_key(kname))
            if target is None or not isinstance(hvals, dict):
                continue
            for sname, _, has_aabb in HULL_SUB_SPECS:
                sobj = hvals.get(sname)
                if not isinstance(sobj, dict):
                    continue
                tsh = target['sub_hulls'][sname]
                new_verts = sobj.get('vertices')
                if isinstance(new_verts, list):
                    for vi in range(min(len(tsh['vertices']), len(new_verts))):
                        tail_changed += _update_vec4(tsh['vertices'][vi], new_verts[vi])
                if has_aabb:
                    tail_changed += _update_vec4(tsh['aabb_min'], sobj.get('aabb_min'))
                    tail_changed += _update_vec4(tsh['aabb_max'], sobj.get('aabb_max'))
            for cname in HULL_CENTER_NAMES:
                tail_changed += _update_vec4(target['centers'][cname], hvals.get(cname))
            wobj = hvals.get('wheel_bounds')
            if isinstance(wobj, dict):
                for wname in HULL_WHEEL_NAMES:
                    tail_changed += _update_vec4(target['wheel_bounds'][wname], wobj.get(wname))

    # 5. Tail Block 1: damage_aabbs
    damages = d.get('damage_aabbs')
    dam_obj = js.get('damage_aabbs')
    if damages is not None and isinstance(dam_obj, dict):
        dam_by_hash = {dmg['key_hash']: dmg for dmg in damages}
        for kname, dvals in dam_obj.items():
            target = dam_by_hash.get(name_key(kname))
            if target is None or not isinstance(dvals, dict):
                continue
            for bi, bname in enumerate(DAMAGE_BOX_NAMES):
                box = dvals.get(bname)
                if not isinstance(box, dict):
                    continue
                for sub_off, bound_key in ((0, 'min'), (1, 'max')):
                    vec = box.get(bound_key)
                    if not isinstance(vec, list) or len(vec) < 4:
                        continue
                    vidx = 2 * bi + sub_off
                    for ci in range(4):
                        old_f = target['vecs'][vidx][ci]
                        new_f = float(vec[ci])
                        if round(old_f, 6) != round(new_f, 6):
                            target['vecs'][vidx][ci] = new_f
                            tail_changed += 1

    if tail_changed:
        d['tail'] = _build_tail(d)
        changed += tail_changed

    return changed


def upsert_track_physics(base_bin: bytes, track_key: str, base_key: str = 'suzuka',
                         donor_bin: bytes | None = None) -> bytes:
    """Ensure section 7 (track_physics) contains track_key, copying from donor_bin if present, else cloning base_key."""
    d = parse(base_bin)
    recs = d['sections'][7]['records']
    k = name_key(track_key)
    donor_rec = None
    if donor_bin is not None:
        dd = parse(donor_bin)
        drecs = dd['sections'][7]['records']
        if k in drecs:
            donor_rec = bytearray(drecs[k])
    if donor_rec is not None:
        recs[k] = donor_rec
    elif k not in recs:
        tmpl = recs.get(name_key(base_key)) or recs.get(name_key('suzuka')) or next(iter(recs.values()))
        recs[k] = bytearray(tmpl)
    return build(d)


def remove_track_physics(base_bin: bytes, track_key: str) -> bytes:
    """Remove track_key from section 7 (track_physics) if present."""
    d = parse(base_bin)
    d['sections'][7]['records'].pop(name_key(track_key), None)
    return build(d)


def main(argv):
    if len(argv) < 2:
        print(__doc__); return 1
    data = Path(argv[1]).read_bytes()
    d = parse(data)
    if build(d) != data:
        raise ValueError('rebuild check failed')
    if argv[0] == 'list':
        for i, s in enumerate(d['sections']):
            lbl = SECTION_LABELS[i] if i < len(SECTION_LABELS) else f'section{i}'
            print(f'section {i} {lbl} ({s["size"]:#x} bytes, {len(s["records"])}): '
                  + ' '.join(key_name(k) for k in s['records']))
        if d.get('collision_hulls') is not None:
            print(f'collision_hulls ({len(d["collision_hulls"])} x {HULL_RECORD_SIZE} bytes): '
                  + ' '.join(key_name(h['key_hash']) for h in d['collision_hulls']))
        if d.get('damage_aabbs') is not None:
            print(f'damage_aabbs ({len(d["damage_aabbs"])} x {DAMAGE_RECORD_SIZE} bytes): '
                  + ' '.join(key_name(dmg['key_hash']) for dmg in d['damage_aabbs']))
        if d.get('tail_extra'):
            print(f'{len(d["tail_extra"])} undecoded trailing bytes')
    elif argv[0] == 'export' and len(argv) > 2:
        Path(argv[2]).write_text(json.dumps(export(d), indent=1), encoding='utf-8', newline='\n')
    elif argv[0] == 'import' and len(argv) > 3:
        n = apply(d, json.loads(Path(argv[2]).read_text(encoding='utf-8')))
        Path(argv[3]).write_bytes(build(d))
        print(f'{argv[3]}: {n} value(s) changed')
    else:
        print(__doc__); return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
