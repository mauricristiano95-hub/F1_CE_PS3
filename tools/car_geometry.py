"""Per-team car wheelbase & track width patching for F1 CE season packs (DATABASE/car_geometry.json).

Shifts all geometry files the engine reads for a car's wheel positions together so visual hubs,
steering/suspension pivots, skeleton bones, collision wheel bounds, and garage preview match:
  - AttachPoints.sg      (frontwheelbasel/r, rearwheelbasel/r, brake* nodes; optional rear aero)
  - CarParts.skel        (binary skeleton bone rest matrices)
  - CarParts.sgskel      (scene-graph skeleton node matrices)
  - Suspension{FL,FR,RL,RR}.anim  (animation root + front root-level track pivots)
  - <Model>_fe.sg        (driver-select garage model suspension/wheel/hook nodes)
  - dynamics.bin         (collision_hulls wheel_bounds, optional rear wing box, Section 1 inv_inertia_xyz)

DATABASE/car_geometry.json format (deltas in cm relative to stock 2006 car geometry):
  {
    "Ferrari": {
      "front_z_cm": 0.0,
      "rear_z_cm": 0.0,
      "front_track_cm": 0.0,
      "rear_track_cm": 0.0,
      "auto_inertia": true,
      "shift_rear_aero": false
    },
    ...
  }
Optional "inv_inertia_xyz": [ix, iy, iz] overrides auto_inertia when present and non-null.
"""
import json
import math
import struct
from pathlib import Path

import dynamics
import sg
import suspension_anim

CAR_GEOMETRY_JSON = 'DATABASE/car_geometry.json'
STOCK_WHEELBASE_M = 3.0921   # 1.2759 - (-1.8162)
STOCK_TRACK_M = 1.4737       # 2 * 0.73685
GEOM_KEYS = ('front_z_cm', 'rear_z_cm', 'front_track_cm', 'rear_track_cm')

# Front root bones/nodes that live directly under suspensionfull_{fl,fr} (world-space origins)
_FRONT_ROOT_FL = (
    'wheelandscoopfl', 'sockfl0', 'suspensionfl0',
    'lowwishbonefl', 'pushrodfl', 'steerbarfl', 'steerbarrl',
)
_FRONT_ROOT_FR = (
    'wheelandscoopfr', 'sockfr0', 'suspensionfr0',
    'lowwishbonefr', 'pushrodfr', 'steerbarfr', 'steerbarrr',
)
_ANIM_ROOT_TRACKS = {
    'fl': {'suspensionfl0', 'lowwishbonefl', 'pushrodfl', 'steerbarfl', 'steerbarrl', 'wheelandscoopfl'},
    'fr': {'suspensionfr0', 'lowwishbonefr', 'pushrodfr', 'steerbarfr', 'steerbarrr', 'wheelandscoopfr'},
    'rl': set(),
    'rr': set(),
}
_REAR_AERO_ATTACH = ('diffuserbase', 'taillighttl', 'taillightbr', 'rwing_vortexl', 'rwing_vortexr')
_REAR_AERO_SKEL = ('pitsjack', 'rwing')


def load_car_geometry(pack):
    """Returns {team: entry} from DATABASE/car_geometry.json, or {} if absent."""
    p = Path(pack) / CAR_GEOMETRY_JSON
    if not p.exists():
        return {}
    data = json.loads(p.read_text(encoding='utf-8'))
    return data if isinstance(data, dict) else {}


def starter_json(teams):
    """Starter DATABASE/car_geometry.json dict with zero deltas for each team."""
    return {
        team: {
            'front_z_cm': 0.0,
            'rear_z_cm': 0.0,
            'front_track_cm': 0.0,
            'rear_track_cm': 0.0,
            'auto_inertia': True,
            'shift_rear_aero': False,
        }
        for team in teams
    }


def team_deltas(entry):
    """Returns (dx_f, dz_f, dx_r, dz_r) in metres from a car_geometry entry.
    dx is per-side outward shift (track_cm / 200.0); dz is longitudinal shift (z_cm / 100.0)."""
    dx_f = float(entry.get('front_track_cm', 0.0) or 0.0) / 200.0
    dz_f = float(entry.get('front_z_cm', 0.0) or 0.0) / 100.0
    dx_r = float(entry.get('rear_track_cm', 0.0) or 0.0) / 200.0
    dz_r = float(entry.get('rear_z_cm', 0.0) or 0.0) / 100.0
    return dx_f, dz_f, dx_r, dz_r


def has_spatial_edit(entry):
    if not isinstance(entry, dict):
        return False
    return any(abs(d) >= 1e-5 for d in team_deltas(entry))


def has_inertia_override(entry):
    if not isinstance(entry, dict):
        return False
    inv = entry.get('inv_inertia_xyz')
    return isinstance(inv, list) and len(inv) == 3 and all(v is not None for v in inv)


def has_suspension_edit(entry):
    if not isinstance(entry, dict):
        return False
    susp = entry.get('suspension')
    return isinstance(susp, dict) and bool(susp)


def has_geom_edit(entry):
    return has_spatial_edit(entry) or has_inertia_override(entry) or has_suspension_edit(entry)


def _bone_shifts(dx_f, dz_f, dx_r, dz_r, shift_rear_aero=False):
    shifts = {
        'rlhook': (dx_r, dz_r),
        'rrhook': (-dx_r, dz_r),
    }
    for nm in _FRONT_ROOT_FL:
        shifts[nm] = (dx_f, dz_f)
    for nm in _FRONT_ROOT_FR:
        shifts[nm] = (-dx_f, dz_f)
    if shift_rear_aero:
        for nm in _REAR_AERO_SKEL:
            shifts[nm] = (0.0, dz_r)
    return shifts


def patch_sg_transforms(data: bytes, node_shifts: dict) -> bytes:
    """In-place shift of Transform node local (tx, tz) inside any .sg / .sgskel buffer.
    Matches exact (packed node name + 12-float matrix) bytes and skips descendants of already-shifted
    nodes so nothing is double-shifted."""
    if not node_shifts:
        return data
    scene = sg.SceneGraph(data)
    out = bytearray(data)
    lower_shifts = {k.lower(): v for k, v in node_shifts.items()}
    seen_hits = set()
    for node, _world, _depth, path in scene.walk():
        if node.kind != 'Transform':
            continue
        low = node.name.lower()
        if low not in lower_shifts:
            continue
        if any(p.lower() in lower_shifts for p in path):
            continue
        dx, dz = lower_shifts[low]
        if abs(dx) < 1e-9 and abs(dz) < 1e-9:
            continue
        needle = sg.pack_string(node.name) + struct.pack('>12f', *node.matrix)
        pos = data.find(needle)
        while pos in seen_hits and pos >= 0:
            pos = data.find(needle, pos + 1)
        if pos < 0:
            raise ValueError(f'could not locate Transform {node.name!r} matrix in scene graph')
        seen_hits.add(pos)
        mat_off = pos + len(sg.pack_string(node.name))
        m = list(node.matrix)
        m[9] += dx
        m[11] += dz
        struct.pack_into('>12f', out, mat_off, *m)
    return bytes(out)


def patch_attach_points(data: bytes, dx_f, dz_f, dx_r, dz_r, shift_rear_aero=False) -> bytes:
    """Shifts wheel, brake (including Renault06/BMWSauber06 brakefr1/brakefr2), and optional rear aero
    nodes inside AttachPoints.sg."""
    scene = sg.SceneGraph(data)
    shifts = {
        'frontwheelbasel': (dx_f, dz_f),
        'brakefl': (dx_f, dz_f),
        'frontwheelbaser': (-dx_f, dz_f),
        'brakefr': (-dx_f, dz_f),
        'rearwheelbasel': (dx_r, dz_r),
        'rearwheelbaser': (-dx_r, dz_r),
        'brakerl': (dx_r, dz_r),
        'brakerr': (-dx_r, dz_r),
    }
    # Renault06 & BMWSauber06 name rear brakes brakefr1 / brakefr2; determine side from X sign
    for node, _world, _depth, _path in scene.walk():
        low = node.name.lower()
        if low in ('brakefr1', 'brakefr2'):
            sx = dx_r if node.matrix[9] >= 0.0 else -dx_r
            shifts[low] = (sx, dz_r)
    if shift_rear_aero:
        for nm in _REAR_AERO_ATTACH:
            shifts[nm] = (0.0, dz_r)
    return patch_sg_transforms(data, shifts)


def patch_skel(data: bytes, dx_f, dz_f, dx_r, dz_r, shift_rear_aero=False) -> bytes:
    """Shifts bone rest-pose (mat[12]=X, mat[14]=Z) inside CarParts.skel."""
    shifts = _bone_shifts(dx_f, dz_f, dx_r, dz_r, shift_rear_aero)
    ver, _u1, _u2, _u3, count = struct.unpack_from('>5I', data, 0)
    if ver != 101:
        raise ValueError(f'unexpected CarParts.skel version {ver}')
    out = bytearray(data)
    p = 20
    for _ in range(count):
        nul = data.index(b'\x00', p)
        name = data[p:nul].decode('ascii').lower()
        p = nul + 1
        _parent = struct.unpack_from('>i', data, p)[0]
        p += 4
        if name in shifts:
            dx, dz = shifts[name]
            x = struct.unpack_from('>f', out, p + 12 * 4)[0]
            z = struct.unpack_from('>f', out, p + 14 * 4)[0]
            struct.pack_into('>f', out, p + 12 * 4, x + dx)
            struct.pack_into('>f', out, p + 14 * 4, z + dz)
        p += 64
    return bytes(out)


def patch_sgskel(data: bytes, dx_f, dz_f, dx_r, dz_r, shift_rear_aero=False) -> bytes:
    """Shifts matching bone nodes inside CarParts.sgskel."""
    return patch_sg_transforms(data, _bone_shifts(dx_f, dz_f, dx_r, dz_r, shift_rear_aero))


def patch_garage_model(data: bytes, dx_f, dz_f, dx_r, dz_r, shift_rear_aero=False) -> bytes:
    """Shifts suspension/wheel/hook nodes (and optional rwing) inside <Model>_fe.sg."""
    shifts = _bone_shifts(dx_f, dz_f, dx_r, dz_r, shift_rear_aero)
    return patch_sg_transforms(data, shifts)


def set_sg_transform_positions(data: bytes, abs_positions: dict) -> bytes:
    """Sets absolute local (tx, ty, tz) on matching Transform nodes inside any .sg / .sgskel buffer."""
    if not abs_positions:
        return data
    scene = sg.SceneGraph(data)
    out = bytearray(data)
    lower_pos = {k.lower(): tuple(float(c) for c in v) for k, v in abs_positions.items()}
    seen_hits = set()
    for node, _world, _depth, _path in scene.walk():
        if node.kind != 'Transform':
            continue
        low = node.name.lower()
        if low not in lower_pos:
            continue
        needle = sg.pack_string(node.name) + struct.pack('>12f', *node.matrix)
        pos = data.find(needle)
        while pos in seen_hits and pos >= 0:
            pos = data.find(needle, pos + 1)
        if pos < 0:
            raise ValueError(f'could not locate Transform {node.name!r} matrix in scene graph')
        seen_hits.add(pos)
        mat_off = pos + len(sg.pack_string(node.name))
        m = list(node.matrix)
        m[9], m[10], m[11] = lower_pos[low]
        struct.pack_into('>12f', out, mat_off, *m)
    return bytes(out)


def set_skel_positions(data: bytes, abs_positions: dict) -> bytes:
    """Sets absolute bone rest-pose (mat[12..14] = X, Y, Z) inside CarParts.skel."""
    if not abs_positions:
        return data
    lower_pos = {k.lower(): tuple(float(c) for c in v) for k, v in abs_positions.items()}
    ver, _u1, _u2, _u3, count = struct.unpack_from('>5I', data, 0)
    if ver != 101:
        raise ValueError(f'unexpected CarParts.skel version {ver}')
    out = bytearray(data)
    p = 20
    for _ in range(count):
        nul = data.index(b'\x00', p)
        name = data[p:nul].decode('ascii').lower()
        p = nul + 1 + 4
        if name in lower_pos:
            x, y, z = lower_pos[name]
            struct.pack_into('>3f', out, p + 12 * 4, x, y, z)
        p += 64
    return bytes(out)


def patch_suspension_anim(data: bytes, side: str, dx: float, dz: float, susp_cfg=None):
    """Shifts root_xyz (and root-level front track origins on fl/fr) inside Suspension{FL,FR,RL,RR}.anim.
    dx must already be signed (+dx for left, -dx for right).
    When susp_cfg is provided (and side in ('fl', 'fr')), regenerates kinematics via suspension_anim
    and returns (patched_bytes, pivot_overrides); otherwise returns patched_bytes."""
    side = side.lower()
    if side not in _ANIM_ROOT_TRACKS:
        raise ValueError(f'invalid suspension anim side {side!r}')
    out = bytearray(data)
    if abs(dx) >= 1e-9 or abs(dz) >= 1e-9:
        _magic, _body_sz, _h1, path_len = struct.unpack_from('>4I', data, 0)
        p = (16 + path_len + 3) & ~3
        _tag, _hdr_sz, _ver, ntracks, _nframes, _flags, _dur = struct.unpack_from('>IIHHHHf', data, p)
        q = p + 20
        root_xyz_off = q + 4
        rx, ry, rz = struct.unpack_from('>3f', out, root_xyz_off)
        struct.pack_into('>3f', out, root_xyz_off, rx + dx, ry, rz + dz)
        root_tracks = _ANIM_ROOT_TRACKS[side]
        if root_tracks:
            str_len_off = q + 24
            str_len = struct.unpack_from('>I', data, str_len_off)[0]
            names = [s.decode('ascii').lower() for s in data[str_len_off + 4:str_len_off + 4 + str_len].split(b'\x00') if s]
            sec0 = (str_len_off + 4 + str_len + 3) & ~3
            h0, sz0 = struct.unpack_from('>II', data, sec0)
            if h0 != 0x07EA3891 or sz0 != ntracks * 52:
                raise ValueError(f'unexpected Suspension{side.upper()}.anim section header {h0:#x}, size {sz0}')
            for i in range(ntracks):
                if i < len(names) and names[i] in root_tracks:
                    off = sec0 + 8 + i * 52
                    tx = struct.unpack_from('>f', out, off + 20)[0]
                    tz = struct.unpack_from('>f', out, off + 28)[0]
                    struct.pack_into('>f', out, off + 20, tx + dx)
                    struct.pack_into('>f', out, off + 28, tz + dz)
    shifted = bytes(out)
    if susp_cfg is not None:
        if side in ('fl', 'fr') and susp_cfg:
            return suspension_anim.apply_suspension_layout(shifted, side, susp_cfg)
        return shifted, {}
    return shifted


def team_suspension_pivots(game, team: str, model: str, entry: dict) -> dict:
    """Computes {bone_name: (x, y, z)} neutral suspension pivots for a team with a 'suspension' block."""
    if not has_suspension_edit(entry):
        return {}
    dx_f, dz_f, _dx_r, _dz_r = team_deltas(entry)
    susp_cfg = entry['suspension']
    pivots = {}
    for tag, side, dx in (('FL', 'fl', dx_f), ('FR', 'fr', -dx_f)):
        raw = game.get('offline.wad', f'Models/{model}/Suspension{tag}.anim')
        if raw is not None:
            _bytes, pv = patch_suspension_anim(raw, side, dx, dz_f, susp_cfg=susp_cfg)
            pivots.update(pv)
    return pivots


def apply_dynamics_geometry(dyn_parsed, team_entries: dict) -> int:
    """Applies collision wheel_bounds, optional rear wing box shift, and Section 1 inv_inertia_xyz
    updates to a parsed dynamics.bin dict (from dynamics.parse). Returns count of changes made."""
    changed = 0
    tail_changed = 0
    hulls = dyn_parsed.get('collision_hulls') or []
    hull_by_hash = {h['key_hash']: h for h in hulls}
    damages = dyn_parsed.get('damage_aabbs') or []
    dam_by_hash = {dmg['key_hash']: dmg for dmg in damages}
    sec1_recs = dyn_parsed['sections'][1]['records']

    for team, entry in team_entries.items():
        if not has_geom_edit(entry):
            continue
        k = dynamics.name_key(team.lower())
        dx_f, dz_f, dx_r, dz_r = team_deltas(entry)
        shift_rear = bool(entry.get('shift_rear_aero', False))
        spatial = abs(dx_f) >= 1e-5 or abs(dz_f) >= 1e-5 or abs(dx_r) >= 1e-5 or abs(dz_r) >= 1e-5

        if spatial and k in hull_by_hash:
            h = hull_by_hash[k]
            wb = h['wheel_bounds']
            for wname, dx, dz in (('fl', dx_f, dz_f), ('fr', dx_f, dz_f), ('rl', dx_r, dz_r), ('rr', dx_r, dz_r)):
                v = wb[wname]
                # wheel_bounds X is signed outward (fl/rl negative, fr/rr positive)
                new_x = math.copysign(abs(v[0]) + dx, v[0])
                new_z = v[2] + dz
                if round(new_x, 6) != round(v[0], 6):
                    v[0] = new_x
                    tail_changed += 1
                if round(new_z, 6) != round(v[2], 6):
                    v[2] = new_z
                    tail_changed += 1
            if shift_rear and abs(dz_r) >= 1e-5:
                h['centers']['rear_wing_center'][2] += dz_r
                rw = h['sub_hulls']['rear_wing']
                rw['aabb_min'][2] += dz_r
                rw['aabb_max'][2] += dz_r
                tail_changed += 3
                if k in dam_by_hash:
                    # rear_wing is box index 2 -> vecs[4] (min), vecs[5] (max)
                    vecs = dam_by_hash[k]['vecs']
                    vecs[4][2] += dz_r
                    vecs[5][2] += dz_r
                    tail_changed += 2

        if k in sec1_recs:
            rec = sec1_recs[k]
            cur_ix, cur_iy, cur_iz = struct.unpack_from('>3f', rec, 16 * 4)
            new_inv = None
            if has_inertia_override(entry):
                inv = entry['inv_inertia_xyz']
                new_inv = (float(inv[0]), float(inv[1]), float(inv[2]))
            elif entry.get('auto_inertia', True) and spatial:
                new_L = max(1.0, STOCK_WHEELBASE_M + dz_f - dz_r)
                new_W = max(0.5, STOCK_TRACK_M + dx_f + dx_r)
                rL = STOCK_WHEELBASE_M / new_L
                rW = STOCK_TRACK_M / new_W
                new_inv = (cur_ix * rL * rL, cur_iy * rL * rL, cur_iz * rW * rW)
            if new_inv is not None:
                if any(abs(a - b) > 1e-9 for a, b in zip((cur_ix, cur_iy, cur_iz), new_inv)):
                    struct.pack_into('>3f', rec, 16 * 4, *new_inv)
                    changed += 3

    if tail_changed:
        dyn_parsed['tail'] = dynamics._build_tail(dyn_parsed)
        changed += tail_changed
    return changed
