"""F1 CE CompressFlagsFixed (.anim) codec and front suspension kinematics solver.

  python -I tools/suspension_anim.py inspect <USRDIR> <Team>

Decodes and re-encodes the game's CompressFlagsFixed animation format (magic 0xBCE870BE,
verified against EBOOT sub_002C3E4C & sub_002C403C), and generates rigid 3D 9-frame
suspension arm animations from inboard/outboard pickup coordinates in car_geometry.json.
"""
import math
import struct
import sys
from pathlib import Path

ANIM_MAGIC = 0xBCE870BE
ANIM_TAG = 0x204FF69D
SEC_TRACKS = 0x07EA3891
SEC_STREAM = 0x6A3FDC18
SEC_OFFSETS = 0xB9AE6FE3
QSCALE = 1.0 / 8191.0

# Logical arm key -> (FL track/bone name, FR track/bone name)
ARM_NAMES = {
    'lowwishbone': ('lowwishbonefl', 'lowwishbonefr'),
    'pushrod': ('pushrodfl', 'pushrodfr'),
    'steerbar_f': ('steerbarfl', 'steerbarfr'),
    'steerbar_r': ('steerbarrl', 'steerbarrr'),
}

# Upright / moving tracks scaled when travel_cm is adjusted (excludes static wheelandscoop*)
_UPRIGHT_TRACKS = {
    'fl': {'flhook', 'scoopfl', 'sockfl0'},
    'fr': {'frhook', 'scoopfr', 'sockfr0'},
}


def _v_sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _v_add(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def _v_dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _v_cross(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def _v_len(a):
    return math.sqrt(_v_dot(a, a))


def _v_norm(a):
    n = _v_len(a)
    if n < 1e-12:
        return (0.0, 0.0, 0.0)
    return (a[0] / n, a[1] / n, a[2] / n)


def _q_norm(q):
    n = math.sqrt(sum(c * c for c in q))
    if n < 1e-12:
        return (0.0, 0.0, 0.0, 1.0)
    return (q[0] / n, q[1] / n, q[2] / n, q[3] / n)


def quat_rotate(q, v):
    """Rotates vector v by unit quaternion q = (x, y, z, w)."""
    qx, qy, qz, qw = q
    t = _v_cross((qx, qy, qz), v)
    t = (2.0 * t[0], 2.0 * t[1], 2.0 * t[2])
    c = _v_cross((qx, qy, qz), t)
    return (
        v[0] + qw * t[0] + c[0],
        v[1] + qw * t[1] + c[1],
        v[2] + qw * t[2] + c[2],
    )


def quat_from_to(u, v):
    """Shortest-arc unit quaternion (x, y, z, w) rotating direction u to direction v."""
    un = _v_norm(u)
    vn = _v_norm(v)
    if _v_len(un) < 1e-8 or _v_len(vn) < 1e-8:
        return (0.0, 0.0, 0.0, 1.0)
    dot = _v_dot(un, vn)
    if dot > 0.9999999:
        return (0.0, 0.0, 0.0, 1.0)
    if dot < -0.9999999:
        ortho = _v_cross((1.0, 0.0, 0.0), un)
        if _v_len(ortho) < 1e-6:
            ortho = _v_cross((0.0, 1.0, 0.0), un)
        axis = _v_norm(ortho)
        return (axis[0], axis[1], axis[2], 0.0)
    c = _v_cross(un, vn)
    return _q_norm((c[0], c[1], c[2], 1.0 + dot))


def decode_anim(data: bytes) -> dict:
    """Decodes a CompressFlagsFixed (.anim) file into a mutable dict."""
    magic, _body_sz, h1, path_len = struct.unpack_from('>4I', data, 0)
    if magic != ANIM_MAGIC:
        raise ValueError(f'unexpected .anim magic {magic:#x} (expected {ANIM_MAGIC:#x})')
    path = data[16:16 + path_len].rstrip(b'\x00').decode('ascii')
    p = (16 + path_len + 3) & ~3
    tag, hdr_sz, ver, ntracks, nframes, flags, dur = struct.unpack_from('>IIHHHHf', data, p)
    if tag != ANIM_TAG:
        raise ValueError(f'unexpected .anim header tag {tag:#x}')
    q = p + 20
    u_a = struct.unpack_from('>I', data, q)[0]
    root_xyz = struct.unpack_from('>3f', data, q + 4)
    u_b, u_c = struct.unpack_from('>2I', data, q + 16)
    str_len_off = q + 24
    str_len = struct.unpack_from('>I', data, str_len_off)[0]
    names = [s.decode('ascii') for s in data[str_len_off + 4:str_len_off + 4 + str_len].split(b'\x00') if s]
    if len(names) != ntracks:
        raise ValueError(f'.anim track name count mismatch: {len(names)} != {ntracks}')
    cur = (str_len_off + 4 + str_len + 3) & ~3
    secs = {}
    while cur + 8 <= len(data):
        sh, ssz = struct.unpack_from('>II', data, cur)
        secs[sh] = data[cur + 8:cur + 8 + ssz]
        cur = (cur + 8 + ssz + 3) & ~3
    s0 = secs[SEC_TRACKS]
    s1 = secs[SEC_STREAM]
    s2 = secs[SEC_OFFSETS]
    s2_offs = list(struct.unpack(f'>{len(s2) // 4}I', s2))
    s2_idx = 0
    tracks = []
    for i in range(ntracks):
        rec = s0[i * 52:(i + 1) * 52]
        nf, fl = struct.unpack_from('>HH', rec, 0)
        sc_fac = struct.unpack_from('>f', rec, 4)[0]
        ts = struct.unpack_from('>3f', rec, 8)
        to = struct.unpack_from('>3f', rec, 20)
        sq = struct.unpack_from('>4h', rec, 32)
        ss = struct.unpack_from('>3h', rec, 40)
        st = struct.unpack_from('>3h', rec, 46)
        has_s2 = (fl & 0x54) != 0x54
        frame_offs = s2_offs[s2_idx:s2_idx + nframes] if has_s2 else None
        if has_s2:
            s2_idx += nframes
        frames = []
        for f in range(nframes):
            if has_s2:
                o = frame_offs[f]
                bf = s1[o]
                o += 1
            else:
                bf = fl
                o = None
            if bf & 0x02:
                quat = (0.0, 0.0, 0.0, 1.0)
            elif bf & 0x04:
                quat = tuple(c * QSCALE for c in sq)
            else:
                q_raw = struct.unpack_from('<4h', s1, o)
                o += 8
                quat = tuple(c * QSCALE for c in q_raw)
            if bf & 0x08:
                scale = (1.0, 1.0, 1.0)
            elif bf & 0x10:
                scale = tuple(c * sc_fac for c in ss)
            else:
                s_raw = struct.unpack_from('<3h', s1, o)
                o += 6
                scale = tuple(c * sc_fac for c in s_raw)
            if bf & 0x20:
                trans = (0.0, 0.0, 0.0)
            elif bf & 0x40:
                trans = tuple(ts[k] * st[k] + to[k] for k in range(3))
            else:
                t_raw = struct.unpack_from('<3h', s1, o)
                o += 6
                trans = tuple(ts[k] * t_raw[k] + to[k] for k in range(3))
            frames.append((quat, scale, trans))
        tracks.append({
            'name': names[i],
            'nf': nf,
            'root_flag': fl & 0x0100,
            'frames': frames,
        })
    if s2_idx != len(s2_offs):
        raise ValueError(f'.anim offset table mismatch: consumed {s2_idx} != {len(s2_offs)}')
    return {
        'h1': h1,
        'path': path,
        'hdr_sz': hdr_sz,
        'ver': ver,
        'nframes': nframes,
        'flags': flags,
        'dur': dur,
        'u_a': u_a,
        'root_xyz': root_xyz,
        'u_b': u_b,
        'u_c': u_c,
        'tracks': tracks,
    }


def _clamp_s16(val, lo=-32767, hi=32767):
    iv = int(round(val))
    return lo if iv < lo else (hi if iv > hi else iv)


def encode_anim(anim: dict) -> bytes:
    """Encodes a decoded .anim dict back into CompressFlagsFixed binary format."""
    tracks = anim['tracks']
    ntracks = len(tracks)
    nframes = anim['nframes']

    s0 = bytearray()
    s1 = bytearray()
    s1_dedup = {}
    s2_offs = []

    for tr in tracks:
        frames = tr['frames']
        assert len(frames) == nframes
        # 1. Rotation: normalize & keep consistent hemisphere sign
        qs = [_q_norm(f[0]) for f in frames]
        ref_q = qs[0]
        aligned_qs = []
        for q in qs:
            if sum(a * b for a, b in zip(q, ref_q)) < 0.0:
                q = (-q[0], -q[1], -q[2], -q[3])
            aligned_qs.append(q)
        q_ints = [tuple(_clamp_s16(c * 8191.0, -8191, 8191) for c in q) for q in aligned_qs]
        rot_id = all(abs(q[0]) < 1e-4 and abs(q[1]) < 1e-4 and abs(q[2]) < 1e-4 and abs(abs(q[3]) - 1.0) < 1e-4
                     for q in aligned_qs)
        rot_const = rot_id or all(qi == q_ints[0] for qi in q_ints)
        sq = (0, 0, 0, 0) if rot_id else q_ints[0]

        # 2. Scale
        scs = [f[1] for f in frames]
        sc_unit = all(all(abs(c - 1.0) < 1e-4 for c in sc) for sc in scs)
        sc_max = max(max(abs(c) for c in sc) for sc in scs)
        if sc_unit:
            sc_fac = 0.0
            sc_ints = [(0, 0, 0)] * nframes
            sc_const = True
            ss = (0, 0, 0)
        else:
            sc_fac = sc_max / 32767.0 if sc_max > 1e-9 else 0.0
            sc_ints = [
                tuple(_clamp_s16(c / sc_fac) if sc_fac > 0.0 else 0 for c in sc)
                for sc in scs
            ]
            sc_const = all(si == sc_ints[0] for si in sc_ints)
            ss = sc_ints[0]

        # 3. Translation
        trs = [f[2] for f in frames]
        tr_zero = all(all(abs(c) < 1e-6 for c in t) for t in trs)
        if tr_zero:
            ts = (0.0, 0.0, 0.0)
            to = (0.0, 0.0, 0.0)
            tr_ints = [(0, 0, 0)] * nframes
            tr_const = True
            st = (0, 0, 0)
        else:
            lo = [min(t[k] for t in trs) for k in range(3)]
            hi = [max(t[k] for t in trs) for k in range(3)]
            tr_const = all((hi[k] - lo[k]) < 1e-6 for k in range(3))
            if tr_const:
                ts = (0.0, 0.0, 0.0)
                to = (lo[0], lo[1], lo[2])
                tr_ints = [(0, 0, 0)] * nframes
                st = (0, 0, 0)
            else:
                mid = [0.5 * (lo[k] + hi[k]) for k in range(3)]
                half = [0.5 * (hi[k] - lo[k]) for k in range(3)]
                ts = tuple(half[k] / 32767.0 if half[k] >= 1e-7 else 0.0 for k in range(3))
                to = tuple(mid)
                tr_ints = [
                    tuple(_clamp_s16((t[k] - to[k]) / ts[k]) if ts[k] > 0.0 else 0 for k in range(3))
                    for t in trs
                ]
                st = (0, 0, 0)

        # Build track flags (sub_002C3E4C treats (fl & 0x54) == 0x54 as fully static)
        fl = tr.get('root_flag', 0)
        if rot_id:
            fl |= 0x06
        elif rot_const:
            fl |= 0x04
        if sc_unit:
            fl |= 0x18
        elif sc_const:
            fl |= 0x10
        if tr_zero:
            fl |= 0x60
        elif tr_const:
            fl |= 0x40

        s0 += struct.pack('>HHf3f3f4h3h3h', tr.get('nf', nframes), fl, sc_fac, *ts, *to, *sq, *ss, *st)

        if (fl & 0x54) == 0x54:
            continue

        for fi in range(nframes):
            bf = 0
            payload = bytearray()
            if rot_id:
                bf |= 0x02
            else:
                payload += struct.pack('<4h', *q_ints[fi])
            if sc_unit:
                bf |= 0x08
            else:
                payload += struct.pack('<3h', *sc_ints[fi])
            if tr_zero:
                bf |= 0x20
            else:
                payload += struct.pack('<3h', *tr_ints[fi])
            blob = bytes([bf]) + bytes(payload)
            off = s1_dedup.get(blob)
            if off is None:
                off = len(s1)
                s1_dedup[blob] = off
                s1 += blob
            s2_offs.append(off)

    # Assemble full binary
    path_bytes = anim['path'].encode('ascii') + b'\x00'
    out = bytearray()
    out += struct.pack('>4I', ANIM_MAGIC, 0, anim['h1'], len(path_bytes))
    out += path_bytes
    out += b'\x00' * ((-len(out)) & 3)
    out += struct.pack(
        '>IIHHHHfI3f2I',
        ANIM_TAG, anim['hdr_sz'], anim['ver'], ntracks, nframes, anim['flags'], anim['dur'],
        anim['u_a'], *anim['root_xyz'], anim['u_b'], anim['u_c'],
    )
    str_blob = b'\x00'.join(t['name'].encode('ascii') for t in tracks) + b'\x00'
    out += struct.pack('>I', len(str_blob)) + str_blob
    out += b'\x00' * ((-len(out)) & 3)
    # Section 0: tracks
    out += struct.pack('>II', SEC_TRACKS, len(s0)) + s0
    # Section 1: stream (ssz is unpadded byte count, followed by 0..3 pad bytes for alignment)
    out += struct.pack('>II', SEC_STREAM, len(s1)) + s1
    out += b'\x00' * ((-len(out)) & 3)
    # Section 2: offsets
    s2_bytes = struct.pack(f'>{len(s2_offs)}I', *s2_offs) if s2_offs else b''
    out += struct.pack('>II', SEC_OFFSETS, len(s2_bytes)) + s2_bytes
    struct.pack_into('>I', out, 4, len(out) - 8)
    return bytes(out)


def solve_arm_frames(inboard, outboard, dy_list, pivot_mode='outboard'):
    """Computes nframes of (quat, scale, trans) for a rigid suspension arm pivoting between
    inboard and outboard as the outboard hub moves vertically by dy_list[f]."""
    inb = tuple(float(c) for c in inboard)
    outb = tuple(float(c) for c in outboard)
    frames = []
    if pivot_mode == 'inboard':
        v0 = _v_sub(outb, inb)
        for dy in dy_list:
            p_out = (outb[0], outb[1] + dy, outb[2])
            vf = _v_sub(p_out, inb)
            q = quat_from_to(v0, vf)
            frames.append((q, (1.0, 1.0, 1.0), inb))
        neutral_pivot = inb
    else:
        v0 = _v_sub(inb, outb)
        for dy in dy_list:
            p_out = (outb[0], outb[1] + dy, outb[2])
            vf = _v_sub(inb, p_out)
            q = quat_from_to(v0, vf)
            frames.append((q, (1.0, 1.0, 1.0), p_out))
        neutral_pivot = outb
    return frames, neutral_pivot


def _mirror_x(pt):
    return (-float(pt[0]), float(pt[1]), float(pt[2]))


def apply_suspension_layout(anim_bytes: bytes, side: str, susp_cfg: dict) -> tuple[bytes, dict]:
    """Applies optional travel_cm scaling and custom rigid arm kinematics to a front
    Suspension{FL,FR}.anim buffer. Returns (new_anim_bytes, {bone_name: (x, y, z)})."""
    side = side.lower()
    if side not in ('fl', 'fr') or not susp_cfg:
        return anim_bytes, {}
    anim = decode_anim(anim_bytes)
    nframes = anim['nframes']
    mid = nframes // 2
    by_name = {t['name'].lower(): t for t in anim['tracks']}

    hook_name = 'flhook' if side == 'fl' else 'frhook'
    hook_tr = by_name.get(hook_name)
    if hook_tr is None:
        raise ValueError(f'Suspension{side.upper()}.anim missing {hook_name} track')

    # Determine which arm keys are overridden for this side
    arm_overrides = {}
    for key, (fl_nm, fr_nm) in ARM_NAMES.items():
        tr_nm = fl_nm if side == 'fl' else fr_nm
        if side == 'fr' and isinstance(susp_cfg.get(f'{key}_fr'), dict):
            arm_overrides[tr_nm] = susp_cfg[f'{key}_fr']
        elif isinstance(susp_cfg.get(key), dict):
            cfg = susp_cfg[key]
            if side == 'fr':
                cfg = {
                    'inboard': _mirror_x(cfg['inboard']),
                    'outboard': _mirror_x(cfg['outboard']),
                    'pivot': cfg.get('pivot', 'auto'),
                }
            arm_overrides[tr_nm] = cfg

    # Scale vertical travel if travel_cm is specified
    hook_y_mid = hook_tr['frames'][mid][2][1]
    stock_half_travel = hook_tr['frames'][0][2][1] - hook_y_mid
    travel_cm = susp_cfg.get('travel_cm')
    if travel_cm is not None and abs(stock_half_travel) > 1e-6:
        scale = (float(travel_cm) / 100.0) / stock_half_travel
        if abs(scale - 1.0) > 1e-4:
            for tr in anim['tracks']:
                nm = tr['name'].lower()
                if nm in _UPRIGHT_TRACKS[side]:
                    ym = tr['frames'][mid][2][1]
                    tr['frames'] = [
                        (q, sc, (tx, ym + (ty - ym) * scale, tz))
                        for q, sc, (tx, ty, tz) in tr['frames']
                    ]
                elif nm not in arm_overrides and nm in {v[0 if side == 'fl' else 1] for v in ARM_NAMES.values()}:
                    ym = tr['frames'][mid][2][1]
                    tr['frames'] = [
                        (q, sc, (tx, ym + (ty - ym) * scale, tz))
                        for q, sc, (tx, ty, tz) in tr['frames']
                    ]

    # Compute per-frame vertical hub travel relative to neutral frame
    hook_y_mid = hook_tr['frames'][mid][2][1]
    dy_list = [f[2][1] - hook_y_mid for f in hook_tr['frames']]

    pivot_overrides = {}
    for tr_nm, cfg in arm_overrides.items():
        tr = by_name.get(tr_nm)
        if tr is None:
            continue
        mode = str(cfg.get('pivot', 'auto')).lower()
        if mode == 'auto':
            stock_x = tr['frames'][mid][2][0]
            mode = 'inboard' if abs(stock_x) < 0.30 else 'outboard'
        if mode not in ('inboard', 'outboard'):
            raise ValueError(f'invalid pivot mode {mode!r} for {tr_nm}')
        frames, neutral_pivot = solve_arm_frames(cfg['inboard'], cfg['outboard'], dy_list, mode)
        tr['frames'] = frames
        pivot_overrides[tr_nm] = neutral_pivot

    return encode_anim(anim), pivot_overrides


def cmd_inspect(usrdir: str, team: str):
    if str(Path(__file__).parent) not in sys.path:
        sys.path.insert(0, str(Path(__file__).parent))
    import season_pack
    import wad
    if team not in season_pack.TEAMS:
        raise SystemExit(f'unknown team {team!r} (valid: {", ".join(season_pack.WHEEL_TEAMS)})')
    model = season_pack.TEAMS[team]
    off = wad.Wad(Path(usrdir) / 'offline.wad')
    for tag, side in (('FL', 'fl'), ('FR', 'fr')):
        raw = off.get(f'Models/{model}/Suspension{tag}.anim')
        if not raw:
            print(f'Models/{model}/Suspension{tag}.anim: missing')
            continue
        anim = decode_anim(raw)
        mid = anim['nframes'] // 2
        by_name = {t['name'].lower(): t for t in anim['tracks']}
        hook = by_name['flhook' if side == 'fl' else 'frhook']
        dy0 = (hook['frames'][0][2][1] - hook['frames'][mid][2][1]) * 100.0
        dy8 = (hook['frames'][-1][2][1] - hook['frames'][mid][2][1]) * 100.0
        print(f'=== {team} ({model}) Suspension{tag}.anim: {len(anim["tracks"])} tracks, '
              f'{anim["nframes"]} frames, travel bump={dy0:+.2f}cm droop={dy8:+.2f}cm ===')
        for key, (fl_nm, fr_nm) in ARM_NAMES.items():
            nm = fl_nm if side == 'fl' else fr_nm
            tr = by_name.get(nm)
            if tr is None:
                continue
            tx, ty, tz = tr['frames'][mid][2]
            mode = 'inboard' if abs(tx) < 0.30 else 'outboard'
            print(f'  {key:12s} ({nm:14s}): neutral=({tx:+.4f}, {ty:+.4f}, {tz:+.4f})  pivot_mode={mode}')


def main(argv):
    if len(argv) >= 3 and argv[0] == 'inspect':
        cmd_inspect(argv[1], argv[2])
        return 0
    print(__doc__)
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
