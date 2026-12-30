"""Synthesize 12th-team pitbox and 23rd/24th garage splines in F1CE .tbf files.

Pure Python stdlib port of the pit geometry math from F1CE Track Porting Kit
(tbf_layout.Layout, track.Surface, pit_profile.adapt) so it runs inside Content
Manager's embeddable Python with zero third-party packages.

What this module adds to a track's .tbf when building a 12-team pack:
  1. Ensures object table 0x519933B8 (pit crews) has 12 valid paved entries and
     0xD11B3F57 (garages) has 24 valid paved entries (18 of 19 stock tracks
     already ship real 12th pitbox & 23/24 garage coordinates; Monaco, Canada,
     Nurburgring, and custom tracks like Fuji/Spa are completed/nudged onto
     paved 0x23/0x26 collision faces).
  2. Appends 3 real named splines to the .tbf spline table (loaded natively by
     sub_001E0798):
       - "pitstop12"  (adapted from pitstop11 to crew[11])
       - "ingarage23" (adapted from ingarage21 to gar[22])
       - "ingarage24" (adapted from ingarage22 to gar[23])
  3. Appends a 4-point (64-byte) metadata spline "pit12meta" carrying the exact
     48-byte PitBox[11] struct, garage_spline_idx[22..23], car_grid_field[22..23],
     and magic b"PT12" for track_tbf_alias_probe (extra_cars.cpp) with zero
     sidecar files and full compatibility with stock .tbf tools.
"""
from collections import defaultdict
import math
from pathlib import Path
from struct import pack, pack_into, unpack_from

import wad

KEY_GRID = 0xF09BF9D4
KEY_GARAGE = 0xD11B3F57
KEY_CREW = 0x519933B8

HASH_MAIN = wad.name_hash('raceline')
HASH_PIT = wad.name_hash('pitline')  # 0xC06E5CA3
HASH_PITSTOP11 = wad.name_hash('pitstop11')
HASH_PITSTOP12 = wad.name_hash('pitstop12')
HASH_INGARAGE21 = wad.name_hash('ingarage21')
HASH_INGARAGE22 = wad.name_hash('ingarage22')
HASH_INGARAGE23 = wad.name_hash('ingarage23')
HASH_INGARAGE24 = wad.name_hash('ingarage24')
HASH_PIT12META = wad.name_hash('pit12meta')
MANAGED_EXTRA_HASHES = {HASH_PITSTOP12, HASH_INGARAGE23, HASH_INGARAGE24, HASH_PIT12META}

# Low byte of F1CE collision surface flags (see PortKit pit_builder.py / tbf_compile.py)
PAVED_LOW = {0x01, 0x0A, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28}
PIT_OR_GARAGE_LOW = {0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28}
SERVICE_ELIGIBLE_LOW = PAVED_LOW | {0x11}


def _f32(x):
    return unpack_from('>f', pack('>f', float(x)), 0)[0]


def _f32_pt4(row):
    return [_f32(row[0]), _f32(row[1]), _f32(row[2]), _f32(row[3])]


def _v2_sub(a, b):
    return (a[0] - b[0], a[1] - b[1])


def _v2_len(v):
    return math.hypot(v[0], v[1])


def _v2_unit(v):
    n = math.hypot(v[0], v[1])
    if n < 1e-9:
        return (1.0, 0.0)
    return (v[0] / n, v[1] / n)


def _v2_dot(a, b):
    return a[0] * b[0] + a[1] * b[1]


def _v2_side(u):
    # Matches PortKit: tangent[::-1] * [1, -1] -> (tz, -tx)
    return (u[1], -u[0])


def _dist2d(a, b):
    return math.hypot(a[0] - b[0], a[2] - b[2])


def _sample_3d(pts, count):
    """Arc-length resample a 3D polyline to `count` points."""
    if len(pts) < 2 or count < 2:
        return [list(pts[0]) for _ in range(max(count, 1))]
    cum = [0.0]
    clean = [pts[0]]
    for p in pts[1:]:
        d = math.sqrt((p[0] - clean[-1][0]) ** 2 + (p[1] - clean[-1][1]) ** 2 + (p[2] - clean[-1][2]) ** 2)
        if d > 1e-4:
            clean.append(p)
            cum.append(cum[-1] + d)
    if len(clean) < 2:
        return [list(clean[0]) for _ in range(count)]
    total = cum[-1]
    out = []
    seg = 0
    for i in range(count):
        target = total * i / (count - 1)
        while seg < len(cum) - 2 and cum[seg + 1] < target:
            seg += 1
        d0, d1 = cum[seg], cum[seg + 1]
        t = 0.0 if d1 <= d0 else (target - d0) / (d1 - d0)
        p0, p1 = clean[seg], clean[seg + 1]
        out.append([
            p0[0] + (p1[0] - p0[0]) * t,
            p0[1] + (p1[1] - p0[1]) * t,
            p0[2] + (p1[2] - p0[2]) * t,
        ])
    return out


class PitSurface:
    """Fast XZ spatial-grid triangle lookup covering the pit area of a .tbf."""

    def __init__(self, vertices, faces, bounds_xz, cell_size=8.0):
        self.vertices = vertices
        self.faces = faces
        self.cell = cell_size
        self.grid = defaultdict(list)
        min_x, max_x, min_z, max_z = bounds_xz
        inv = 1.0 / cell_size
        for fi, f in enumerate(faces):
            v0 = vertices[f[0]]
            v1 = vertices[f[1]]
            v2 = vertices[f[2]]
            x0 = min(v0[0], v1[0], v2[0])
            x1 = max(v0[0], v1[0], v2[0])
            if x1 < min_x or x0 > max_x:
                continue
            z0 = min(v0[2], v1[2], v2[2])
            z1 = max(v0[2], v1[2], v2[2])
            if z1 < min_z or z0 > max_z:
                continue
            # Precompute barycentric denominator in XZ
            ax, ay, az = v0[0], v0[1], v0[2]
            bx, by, bz = v1[0] - ax, v1[1] - ay, v1[2] - az
            cx, cy, cz = v2[0] - ax, v2[1] - ay, v2[2] - az
            det = bx * cz - bz * cx
            if abs(det) < 1e-8:
                continue
            rec = (fi, ax, ay, az, bx, by, bz, cx, cy, cz, 1.0 / det, f[7])
            gx0 = int(math.floor(x0 * inv))
            gx1 = int(math.floor(x1 * inv))
            gz0 = int(math.floor(z0 * inv))
            gz1 = int(math.floor(z1 * inv))
            for gx in range(gx0, gx1 + 1):
                for gz in range(gz0, gz1 + 1):
                    self.grid[(gx, gz)].append(rec)

    def hit(self, pt, max_dy=4.0, prefer_paved=True):
        """Return (dy, face_idx, y, code) or None."""
        px, py, pz = pt[0], pt[1], pt[2]
        gx = int(math.floor(px / self.cell))
        gz = int(math.floor(pz / self.cell))
        cands = self.grid.get((gx, gz))
        if not cands:
            return None
        best = None
        best_paved = None
        eps = -1e-4
        for fi, ax, ay, az, bx, by, bz, cx, cy, cz, inv_det, code in cands:
            dx = px - ax
            dz = pz - az
            u = (dx * cz - dz * cx) * inv_det
            if u < eps or u > 1.0001:
                continue
            v = (bx * dz - bz * dx) * inv_det
            if v < eps or u + v > 1.0001:
                continue
            y = ay + u * by + v * cy
            dy = abs(y - py)
            if dy > max_dy:
                continue
            if best is None or dy < best[0]:
                best = (dy, fi, y, code)
            if prefer_paved and (code & 0xFF) in PAVED_LOW:
                if best_paved is None or dy < best_paved[0]:
                    best_paved = (dy, fi, y, code)
        if prefer_paved and best_paved is not None and best is not None and best_paved[0] <= best[0] + 0.5:
            return best_paved
        return best


class TbfParsed:
    """Exact binary parse of an F1CE v1006 .tbf file."""

    def __init__(self, raw: bytes):
        self.raw = raw
        ver, hdr_u1, nf, nv, nn = unpack_from('>5I', raw, 0)
        if ver != 1006:
            raise ValueError(f'Unsupported TBF version {ver}')
        self.hdr_u1 = hdr_u1
        self.nf, self.nv, self.nn = nf, nv, nn
        vo = 20 + 16 * nf
        no = vo + 16 * nv
        ex = no + 16 * nn
        self.vo, self.no, self.ex = vo, no, ex
        self.faces = [unpack_from('>8H', raw, 20 + 16 * i) for i in range(nf)]
        self.vertices = [unpack_from('>4f', raw, vo + 16 * i) for i in range(nv)]
        self.normals = [unpack_from('>4f', raw, no + 16 * i) for i in range(nn)]
        pad, count = unpack_from('>2I', raw, ex)
        if count != nf:
            raise ValueError(f'Expanded collision count mismatch ({count} != {nf})')
        self.pad = pad
        self.spline_hdr_off = ex + 8 + 48 * (nf + 2 * pad)
        self.spline_magic, self.spline_count = unpack_from('>2I', raw, self.spline_hdr_off)
        if self.spline_magic != 0x1122 or self.spline_count < 35:
            raise ValueError(f'Unexpected spline header magic={self.spline_magic:#x} count={self.spline_count}')

        # Parse all splines starting at spline_hdr_off + 8
        p = self.spline_hdr_off + 8
        self.splines = []
        for _ in range(self.spline_count):
            n, f1, f2, n2, h, inv = unpack_from('>5If', raw, p)
            if n <= 0 or n != n2:
                raise ValueError(f'Corrupt spline header at {p:#x}: n={n} n2={n2}')
            pts = [unpack_from('>4f', raw, p + 24 + 16 * j) for j in range(n)]
            end = p + 24 + 16 * n
            self.splines.append({
                'start': p,
                'end': end,
                'n': n,
                'f1': f1,
                'f2': f2,
                'hash': h,
                'inv': inv,
                'pts': pts,
                'raw': raw[p:end],
            })
            p = end
        self.splines_end = p
        self.n_main = self.splines[0]['n']
        if unpack_from('>I', raw, len(raw) - 4)[0] != 1006:
            raise ValueError('Missing trailing 1006 sentinel')

        # Parse events block (just to locate objects block accurately)
        self.events_off = p
        groups = unpack_from('>I', raw, p)[0]
        p += 4
        for _ in range(groups):
            _, count = unpack_from('>2I', raw, p)
            p += 8
            for _ in range(count):
                _, num, size = unpack_from('>3I', raw, p)
                if size != 4 * num:
                    raise ValueError(f'Corrupt event row at {p:#x}')
                p += 12 + size
        self.events_end = p

        # Parse objects block: u32 pad_or_ver, u32 n_groups, then for each group: u32 key, u32 count, count * 16B
        self.objects_off = p
        self.obj_prefix, self.obj_group_count = unpack_from('>2I', raw, p)
        p += 8
        self.obj_groups = []
        for _ in range(self.obj_group_count):
            key, cnt = unpack_from('>2I', raw, p)
            p += 8
            items = [list(unpack_from('>4f', raw, p + 16 * j)) for j in range(cnt)]
            p += 16 * cnt
            self.obj_groups.append([key, items])
        self.objects_end = p

        # Fixed 0x17B0 TrackTbf tail struct (loaded into TrackTbf + 0x120 by sub_001D6D70)
        # Followed by sub_001D5E04 (8 + 18 * n_main bytes) + 4-byte 1006 sentinel = 12 + 18 * n_main bytes.
        self.blob_end = len(raw) - 12 - 18 * self.n_main
        self.blob_start = self.blob_end - 0x17B0
        if self.blob_start < self.objects_end:
            raise ValueError(f'Blob start {self.blob_start:#x} overlaps objects end {self.objects_end:#x}')
        self.pb0_off = self.blob_start + (0x15E0 - 0x120)
        self.gs0_off = self.blob_start + (0x17F0 - 0x120)
        self.gf0_off = self.blob_start + (0x181C - 0x120)

    def spline_by_hash(self, h):
        for s in self.splines:
            if s['hash'] == h:
                return s
        return None

    def obj_list(self, key):
        for k, items in self.obj_groups:
            if k == key:
                return items
        return None


def _pit_arc_lengths(pit_pts):
    s = [0.0]
    for i in range(1, len(pit_pts)):
        s.append(s[-1] + _dist2d(pit_pts[i], pit_pts[i - 1]))
    return s


def _nearest_idx(pts, q):
    qx, qz = q[0], q[2]
    best_i = 0
    best_d2 = 1e30
    for i, p in enumerate(pts):
        dx = p[0] - qx
        dz = p[2] - qz
        d2 = dx * dx + dz * dz
        if d2 < best_d2:
            best_d2 = d2
            best_i = i
    return best_i, math.sqrt(best_d2)


def _pit_frame(pit_pts, idx):
    i0 = max(0, idx - 4)
    i1 = min(len(pit_pts) - 1, idx + 4)
    if i1 == i0:
        i0, i1 = max(0, idx - 1), min(len(pit_pts) - 1, idx + 1)
    u = _v2_unit((pit_pts[i1][0] - pit_pts[i0][0], pit_pts[i1][2] - pit_pts[i0][2]))
    return u, _v2_side(u)


def _project_path(surf, pts, eligible_low=PAVED_LOW, offset=0.10):
    out = []
    hits = []
    for p in pts:
        h = surf.hit(p, max_dy=4.0, prefer_paved=True)
        if not h or (h[3] & 0xFF) not in eligible_low:
            return None, None
        out.append([p[0], h[2] + offset, p[2]])
        hits.append(h)
    return out, hits


def _check_midpoints(surf, pts, eligible_low=PAVED_LOW):
    for i in range(len(pts) - 1):
        mid = [
            0.5 * (pts[i][0] + pts[i + 1][0]),
            0.5 * (pts[i][1] + pts[i + 1][1]),
            0.5 * (pts[i][2] + pts[i + 1][2]),
        ]
        h = surf.hit(mid, max_dy=4.0, prefer_paved=True)
        if not h or (h[3] & 0xFF) not in eligible_low:
            return False
    return True


def _build_spline_bytes(name_hash, pts_3d, w_values=None):
    n = len(pts_3d)
    f1 = (1 << 32) // n
    f2 = f1 // 2
    inv = 1.0 / n
    out = bytearray(pack('>5If', n, f1, f2, n, name_hash, inv))
    for i, p in enumerate(pts_3d):
        w = w_values[i] if w_values is not None else 1.0
        out.extend(pack('>4f', float(p[0]), float(p[1]), float(p[2]), float(w)))
    return bytes(out)


def _adapt_donor_curve(donor_pts, anchor, pit_pts, pit_s, target, surf, is_garage):
    """Port of PortKit pit_profile.adapt() in pure Python.

    Clones donor_pts' local (forward, lateral) shape relative to the pit lane and
    re-anchors it onto `target`, checking every sample + midpoint on paved mesh.
    Returns (join_idx, path_3d, reversed_flag) or None if donor shape can't fit.
    """
    pts = [list(p[:3]) for p in donor_pts]
    d0 = _nearest_idx(pit_pts, pts[0])[1]
    d1 = _nearest_idx(pit_pts, pts[-1])[1]
    rev = d0 > d1
    if rev:
        pts.reverse()
        anchor = len(pts) - 1 - anchor
    if anchor <= 0 or anchor >= len(pts):
        return None

    start_idx, _ = _nearest_idx(pit_pts, pts[0])
    i1 = min(start_idx + 8, len(pit_pts) - 1)
    if i1 == start_idx:
        return None
    u_old = _v2_unit((pit_pts[i1][0] - pit_pts[start_idx][0], pit_pts[i1][2] - pit_pts[start_idx][2]))
    s_old = _v2_side(u_old)

    xs = []
    zs = []
    q0x, q0z = pts[0][0], pts[0][2]
    for p in pts:
        dv = (p[0] - q0x, p[2] - q0z)
        xs.append(_v2_dot(dv, u_old))
        zs.append(_v2_dot(dv, s_old))

    if abs(zs[anchor]) < 0.1 or xs[anchor] < 0.1:
        return None

    j, _ = _nearest_idx(pit_pts, target)
    u_new, s_new = _pit_frame(pit_pts, j)
    pos_rel = (target[0] - pit_pts[j][0], target[2] - pit_pts[j][2])
    want_s = pit_s[j] + _v2_dot(pos_rel, u_new) - xs[anchor]
    join = min(range(len(pit_s)), key=lambda k: abs(pit_s[k] - want_s))
    origin = pit_pts[join]
    orig_to_pos = (target[0] - origin[0], target[2] - origin[2])
    dx_scale = _v2_dot(orig_to_pos, u_new) / xs[anchor]
    dz_scale = _v2_dot(orig_to_pos, s_new) / zs[anchor]
    if dx_scale <= 0.05:
        return None

    dxs = [x * dx_scale for x in xs]
    dzs = [z * dz_scale for z in zs]
    if is_garage:
        za = dzs[anchor]
        xa = dxs[anchor]
        for i in range(len(dxs)):
            ramp = 1.0 if i >= anchor else max(0.0, min(1.0, 1.0 - abs(dzs[i] - za) / 6.0))
            dxs[i] += ramp * (xa - dxs[i])
    else:
        for i in range(max(0, anchor - 1), len(dzs)):
            dzs[i] = dzs[anchor]

    for scale in (1.0, 0.75, 0.5, 0.25):
        cand = []
        for i in range(len(pts)):
            px = origin[0] + dxs[i] * u_new[0] + dzs[i] * s_new[0]
            pz = origin[2] + dxs[i] * u_new[1] + dzs[i] * s_new[1]
            if i >= anchor:
                px = target[0] + (px - target[0]) * scale
                pz = target[2] + (pz - target[2]) * scale
            cand.append([px, target[1], pz])
        cand[0] = [origin[0], origin[1], origin[2]]
        proj, _ = _project_path(surf, cand, PAVED_LOW, offset=0.10)
        if proj is None:
            continue
        proj[0] = [pit_pts[join][0], pit_pts[join][1], pit_pts[join][2]]
        proj[anchor] = [target[0], target[1], target[2]]
        if not _check_midpoints(surf, proj, PAVED_LOW):
            continue
        if not is_garage:
            hi, _ = _nearest_idx(pit_pts, proj[-1])
            if not (join < j < hi):
                continue
        if rev:
            proj.reverse()
        return join, proj, rev
    return None


def _synthesize_garage_fallback(n_pts, pit_pts, target, surf, rev=False):
    """Smooth straight paved garage approach fallback (mirrors tbf_compile.py:362)."""
    j, _ = _nearest_idx(pit_pts, target)
    deltas = [0]
    for d in range(3, 34, 3):
        deltas.extend((-d, d))
    for eligible in (PAVED_LOW, SERVICE_ELIGIBLE_LOW):
        for delta in deltas:
            join = max(0, min(len(pit_pts) - 1, j + delta))
            motion = _sample_3d([pit_pts[join][:3], target[:3]], n_pts)
            proj, _ = _project_path(surf, motion, eligible, offset=0.10)
            if proj is None:
                continue
            proj[0] = list(pit_pts[join][:3])
            proj[-1] = list(target[:3])
            if _check_midpoints(surf, proj, eligible):
                if rev:
                    proj.reverse()
                return join, proj
    return None


def _synthesize_service_fallback(n_pts, spot, pit_pts, target, surf, prev_lo_span, prev_hi_span):
    """Two-segment smooth pitstop spline fallback (mirrors tbf_compile.py:424)."""
    j, _ = _nearest_idx(pit_pts, target)
    last = len(pit_pts) - 1
    for eligible in (PAVED_LOW, SERVICE_ELIGIBLE_LOW):
        for lo_s, hi_s in (
            (prev_lo_span, prev_hi_span),
            (max(8, prev_lo_span // 2), max(6, prev_hi_span // 2)),
            (13, 13),
            (8, 8),
            (5, 5),
        ):
            lo = max(0, j - lo_s)
            hi = min(last, j + hi_s)
            if not (lo < j < hi):
                continue
            seg_in = _sample_3d([pit_pts[lo][:3], target[:3]], spot + 1)[:-1]
            seg_out = _sample_3d([target[:3], pit_pts[hi][:3]], n_pts - spot)
            raw_path = seg_in + seg_out
            proj, _ = _project_path(surf, raw_path, eligible, offset=0.10)
            if proj is None:
                continue
            proj[0] = list(pit_pts[lo][:3])
            proj[spot] = list(target[:3])
            proj[-1] = list(pit_pts[hi][:3])
            if _check_midpoints(surf, proj, eligible):
                return lo, j, hi, proj
    return None


def _build_expanded_bytes(faces, vertices, pad):
    """Exact pure-Python equivalent of PortKit tbf_layout.Layout.expanded()."""
    n = len(faces)
    loc = defaultdict(list)
    for r in range(n + 2 * pad):
        loc[(r - pad) % n].append(r)
    out = bytearray(pack('>2I', pad, n))
    for r in range(n + 2 * pad):
        face = faces[(r - pad) % n]
        code = face[7]
        for v, h in ((face[0], face[4]), (face[1], face[5]), (face[2], face[6])):
            if h != 65535:
                h = min(loc[h], key=lambda k: abs(k - r))
            vx, vy, vz = vertices[v][0], vertices[v][1], vertices[v][2]
            out.extend(pack('>3f2H', vx, vy, vz, code, h))
    return bytes(out)


# Stock Monaco annex seam: 4 consecutive open -x boundary edges on 0xFF23 apron directly
# in front of the unused 2-bay annex building at the start of the pitlane (z = -356..-339).
# The 16 new annex faces are inserted RIGHT at index 5433 (immediately after 5432) so every
# neighbor index jump stays <= 58 (well inside F1CE's 512-face SPU collision DMA window!).
_MONACO_SEAM_FACES = (5375, 5393, 5406, 5432)
_MONACO_SEAM_VERTS = (3944, 3949, 3951, 3953, 3912)
_MONACO_INSERT_AT = 5433
_MONACO_NEW_FACE_COUNT = 16
_MONACO_ANNEX_R1 = (
    (-477.80, -66.81, -355.60),
    (-478.40, -66.86, -352.40),
    (-479.20, -66.91, -349.00),
    (-480.00, -66.96, -345.20),
    (-481.20, -67.08, -340.80),
)
_MONACO_ANNEX_R2 = (
    (-487.50, -66.81, -356.20),
    (-488.00, -66.86, -353.00),
    (-488.80, -66.91, -349.60),
    (-489.60, -66.96, -345.80),
    (-490.50, -67.08, -341.40),
)


def _is_monaco_tbf(tbf: TbfParsed):
    """Return ('stock' | 'patched' | None) if tbf is Monaco (unpatched or already annex-patched)."""
    if tbf.nf not in (6232, 6232 + _MONACO_NEW_FACE_COUNT) or tbf.nv < 4100:
        return None
    for idx, fi in enumerate(_MONACO_SEAM_FACES):
        f = tbf.faces[fi]
        if f[7] != 0xFF23:
            return None
        # Slot 2 edge must be R0[idx+1] -> R0[idx]
        if f[2] != _MONACO_SEAM_VERTS[idx + 1] or f[0] != _MONACO_SEAM_VERTS[idx]:
            return None
    if tbf.nf == 6232:
        if all(tbf.faces[fi][6] == 65535 for fi in _MONACO_SEAM_FACES):
            return 'stock'
        return None
    # Already has 16 inserted annex faces at 5433..5448
    if (
        tbf.faces[_MONACO_INSERT_AT][7] == 0xFF23
        and tbf.faces[_MONACO_INSERT_AT + _MONACO_NEW_FACE_COUNT - 1][7] == 0xFF26
    ):
        return 'patched'
    return None


def _build_monaco_annex_geometry(tbf: TbfParsed):
    """Stitch 16 triangles (8 x 0xFF23 apron + 8 x 0xFF26 garage floor) into Monaco's annex.

    Inserts the 16 new faces directly at index 5433 (right beside seam faces 5375..5432) so
    the maximum neighbor jump across the seam is only 58 (inside F1CE's 512-face SPU collision
    window), remaps all shifted face indices >= 5433 by +16, copies exact track phase w from
    the matching seam vertices, and wires reciprocal edge adjacency.
    """
    ins = _MONACO_INSERT_AT
    shift = _MONACO_NEW_FACE_COUNT

    def remap(idx):
        return idx + shift if idx != 65535 and idx >= ins else idx

    old_faces = [
        [f[0], f[1], f[2], f[3], remap(f[4]), remap(f[5]), remap(f[6]), f[7]]
        for f in tbf.faces
    ]
    verts = [tuple(v) for v in tbf.vertices]
    norms = [tuple(n) for n in tbf.normals]

    r0 = list(_MONACO_SEAM_VERTS)
    r0_ws = [tbf.vertices[vi][3] for vi in r0]
    v_r1_base = len(verts)
    verts.extend(_f32_pt4((p[0], p[1], p[2], w)) for p, w in zip(_MONACO_ANNEX_R1, r0_ws))
    v_r2_base = len(verts)
    verts.extend(_f32_pt4((p[0], p[1], p[2], w)) for p, w in zip(_MONACO_ANNEX_R2, r0_ws))
    n_up = len(norms)
    norms.append(_f32_pt4((0.0, 1.0, 0.0, 0.0)))

    r1 = [v_r1_base + i for i in range(5)]
    r2 = [v_r2_base + i for i in range(5)]

    new_faces = []
    # Strip 1 (0xFF23 apron extension): 4 quads = 8 triangles
    for k in range(4):
        a0, a1, b0, b1 = r0[k], r0[k + 1], r1[k], r1[k + 1]
        new_faces.append([a0, a1, b0, n_up, 65535, 65535, 65535, 0xFF23])
        new_faces.append([a1, b1, b0, n_up, 65535, 65535, 65535, 0xFF23])
    # Strip 2 (0xFF26 annex garage floor): 4 quads = 8 triangles
    for k in range(4):
        a0, a1, b0, b1 = r1[k], r1[k + 1], r2[k], r2[k + 1]
        new_faces.append([a0, a1, b0, n_up, 65535, 65535, 65535, 0xFF26])
        new_faces.append([a1, b1, b0, n_up, 65535, 65535, 65535, 0xFF26])

    faces = old_faces[:ins] + new_faces + old_faces[ins:]

    # Wire reciprocal edge adjacency across the 4 seam faces + 16 newly inserted faces
    edge_owner = {}
    affected = list(_MONACO_SEAM_FACES) + list(range(ins, ins + shift))
    for fi in affected:
        f = faces[fi]
        for slot in range(3):
            if f[4 + slot] != 65535:
                continue
            u, v = f[slot], f[(slot + 1) % 3]
            opp = edge_owner.get((v, u))
            if opp is not None:
                ofi, oslot = opp
                f[4 + slot] = ofi
                faces[ofi][4 + oslot] = fi
            else:
                edge_owner[(u, v)] = (fi, slot)

    return [tuple(f) for f in faces], verts, norms


def _hermite_pt(p0, t0, p1, t1, u):
    u2 = u * u
    u3 = u2 * u
    h00 = 2.0 * u3 - 3.0 * u2 + 1.0
    h10 = u3 - 2.0 * u2 + u
    h01 = -2.0 * u3 + 3.0 * u2
    h11 = u3 - u2
    return [
        h00 * p0[0] + h10 * t0[0] + h01 * p1[0] + h11 * t1[0],
        p0[1] + (p1[1] - p0[1]) * u,
        h00 * p0[2] + h10 * t0[2] + h01 * p1[2] + h11 * t1[2],
    ]


def _build_pitstop12_curve(ps11_pts, spot, pit_pts, pit_s, target_crew, surf, release_s):
    """Build a C1 tangent-matched pitstop12 spline with straight pitbox runout.

    F1CE's PitCrewManager derives the pit crew's rotation from ps[-1] - ps[-2], and
    the car pit autopilot expects a smooth approach arriving parallel to crew.yaw
    followed by a straight ~8-10m runout along crew.yaw (not bending back to pitline).
    Returns (lo, near, hi, pts_3d) or None.
    """
    n_pts = len(ps11_pts)
    near, _ = _nearest_idx(pit_pts, target_crew)
    s_near = pit_s[near]

    entry_len = max(14.0, min(42.0, _dist2d(ps11_pts[0], ps11_pts[spot])))
    runout_len = max(6.0, min(14.0, _dist2d(ps11_pts[spot], ps11_pts[-1])))

    # Pitbox driving heading:
    # 1. If crew[11].yaw agrees with the local pitlane direction (dot >= 0.80 — Indy, Bahrain,
    #    Monaco annex, Fuji, Spa, etc.), align strictly with crew[11].yaw (0 deg rotation).
    # 2. Otherwise (tracks like Canada/Istanbul/Malaysia where crew.yaw is stored perpendicular
    #    to the pitlane), inherit ps11's straight pitwall heading (or local pitlane tangent).
    u_near, _ = _pit_frame(pit_pts, near)
    yaw_dir = _v2_unit((math.sin(float(target_crew[3])), math.cos(float(target_crew[3]))))
    ps11_dir = _v2_unit((ps11_pts[-1][0] - ps11_pts[-2][0], ps11_pts[-1][2] - ps11_pts[-2][2]))
    if _v2_dot(yaw_dir, u_near) >= 0.80:
        dir_box = yaw_dir
    elif _v2_dot(ps11_dir, u_near) >= 0.90:
        dir_box = ps11_dir
    else:
        dir_box = u_near

    # Cap runout length so exit never crosses pit release line
    max_run = max(3.0, release_s - s_near - 2.0)
    runout_len = min(runout_len, max_run)

    for eligible in (PAVED_LOW, SERVICE_ELIGIBLE_LOW):
        for r_scale in (1.0, 0.85, 0.70, 0.55, 0.40, 0.28):
            rlen = max(2.5, runout_len * r_scale)
            end_pt = [
                target_crew[0] + dir_box[0] * rlen,
                target_crew[1],
                target_crew[2] + dir_box[1] * rlen,
            ]
            seg_out_raw = _sample_3d([target_crew[:3], end_pt], n_pts - spot)
            seg_out, _ = _project_path(surf, seg_out_raw, eligible, offset=0.10)
            if seg_out is None:
                continue
            seg_out[0] = list(target_crew[:3])
            if not _check_midpoints(surf, seg_out, eligible):
                continue

            for e_scale in (1.0, 0.85, 0.70, 0.55, 0.42, 0.30, 0.20):
                want_lo_s = s_near - entry_len * e_scale
                if want_lo_s < 2.0:
                    continue
                lo = min(range(len(pit_s)), key=lambda k: abs(pit_s[k] - want_lo_s))
                if lo >= near - 3:
                    continue
                p0 = pit_pts[lo][:3]
                p1 = target_crew[:3]
                dist_in = _dist2d(p0, p1)
                if dist_in < 6.0:
                    continue
                u_lo, _ = _pit_frame(pit_pts, lo)
                t0 = (u_lo[0] * dist_in, 0.0, u_lo[1] * dist_in)
                t1 = (dir_box[0] * dist_in, 0.0, dir_box[1] * dist_in)
                # Sample densely then arc-length resample to spot+1 evenly spaced points
                dense = [_hermite_pt(p0, t0, p1, t1, i / 40.0) for i in range(41)]
                seg_in_raw = _sample_3d(dense, spot + 1)
                seg_in, _ = _project_path(surf, seg_in_raw, eligible, offset=0.10)
                if seg_in is None:
                    continue
                seg_in[0] = list(p0)
                seg_in[-1] = list(p1)
                if not _check_midpoints(surf, seg_in, eligible):
                    continue

                full = seg_in[:-1] + seg_out
                hi, _ = _nearest_idx(pit_pts, full[-1])
                if lo < near < hi:
                    return lo, near, hi, full
    return None


def _find_pit_release_s(pit_pts, pit_s, surf):
    """Return arc-length station of the first pit-exit release strip (0x25/0x27/0x28), or pit end."""
    n = len(pit_pts)
    start_i = int(n * 0.40)
    for i in range(start_i, n):
        h = surf.hit(pit_pts[i], max_dy=4.0, prefer_paved=True)
        if h and (h[3] & 0xFF) in (0x25, 0x27, 0x28):
            return pit_s[i]
    return pit_s[-1] - 20.0


def _ensure_valid_crew12(crews, pb_stops, pb10_stop, ps11_yaw, gar22, gar23, pit_pts, pit_s, surf, release_s, runout_len):
    """Ensure crews has 12 valid paved pitbox entries before pit exit; return (crews, synthesized_flag)."""
    j10, _ = _nearest_idx(pit_pts, pb10_stop)
    j9, _ = _nearest_idx(pit_pts, pb_stops[9])
    s10 = pit_s[j10]
    step_s = max(10.0, min(28.0, s10 - pit_s[j9])) if s10 > pit_s[j9] + 4.0 else 16.0
    max_stop_s = release_s - max(6.0, runout_len) - 2.0

    # Check if existing crew[11] is already valid (paved, downstream of PitBox[10], strictly before pit exit)
    if len(crews) >= 12:
        c11 = crews[11]
        j11, d11 = _nearest_idx(pit_pts, c11)
        h11 = surf.hit(c11, max_dy=4.0, prefer_paved=True)
        if (
            h11 is not None
            and (h11[3] & 0xFF) in PAVED_LOW
            and d11 < 25.0
            and pit_s[j11] >= s10 + 5.0
            and pit_s[j11] <= max_stop_s
        ):
            return crews, False

    u10, s10_side = _pit_frame(pit_pts, j10)
    lat10 = _v2_dot((pb10_stop[0] - pit_pts[j10][0], pb10_stop[2] - pit_pts[j10][2]), s10_side)

    def clear_of_others(x, z):
        return all(math.hypot(x - p[0], z - p[2]) >= 12.0 for p in pb_stops)

    # Priority 1: directly in front of the midpoint of gar[22] and gar[23] (e.g. Fuji, Monaco annex)
    gmid = ((gar22[0] + gar23[0]) * 0.5, (gar22[1] + gar23[1]) * 0.5, (gar22[2] + gar23[2]) * 0.5)
    j_mid, _ = _nearest_idx(pit_pts, gmid)
    if pit_s[j_mid] <= max_stop_s:
        u_mid, s_mid = _pit_frame(pit_pts, j_mid)
        for lat_mul in (1.0, 0.90, 0.80, 0.70):
            cx = pit_pts[j_mid][0] + s_mid[0] * (lat10 * lat_mul)
            cz = pit_pts[j_mid][2] + s_mid[1] * (lat10 * lat_mul)
            if not clear_of_others(cx, cz):
                continue
            h = surf.hit((cx, gmid[1], cz), max_dy=4.0, prefer_paved=True)
            if h is not None and (h[3] & 0xFF) in PAVED_LOW:
                # If pitlane is straight here (close to ps11 heading), use exact pit tangent yaw
                yaw = math.atan2(u_mid[0], u_mid[1])
                new_c11 = _f32_pt4([cx, h[2] + 0.035, cz, yaw])
                if len(crews) >= 12:
                    crews[11] = new_c11
                else:
                    crews.append(new_c11)
                return crews, True

    # Priority 2: step forward from PitBox[10] while staying strictly before pit exit
    for frac in (1.0, 0.85, 0.72, 0.60, 0.48):
        want_s = s10 + step_s * frac
        if want_s > max_stop_s:
            continue
        k = min(range(len(pit_s)), key=lambda idx: abs(pit_s[idx] - want_s))
        uk, sk = _pit_frame(pit_pts, k)
        for lat_mul in (1.0, 0.85, 0.70, 0.50):
            cx = pit_pts[k][0] + sk[0] * (lat10 * lat_mul)
            cz = pit_pts[k][2] + sk[1] * (lat10 * lat_mul)
            if not clear_of_others(cx, cz):
                continue
            h = surf.hit((cx, pb10_stop[1], cz), max_dy=4.0, prefer_paved=True)
            if h is not None and (h[3] & 0xFF) in PAVED_LOW:
                yaw = math.atan2(uk[0], uk[1])
                new_c11 = _f32_pt4([cx, h[2] + 0.035, cz, yaw])
                if len(crews) >= 12:
                    crews[11] = new_c11
                else:
                    crews.append(new_c11)
                return crews, True

    # Ultimate fallback: right at pb10_stop shifted +8 m along pit tangent (clamped before release_s)
    shift = max(4.0, min(8.0, max_stop_s - s10))
    cx = pb10_stop[0] + u10[0] * shift
    cz = pb10_stop[2] + u10[1] * shift
    h = surf.hit((cx, pb10_stop[1], cz), max_dy=4.0, prefer_paved=True)
    cy = (h[2] + 0.035) if h else pb10_stop[1]
    new_c11 = _f32_pt4([cx, cy, cz, ps11_yaw])
    if len(crews) >= 12:
        crews[11] = new_c11
    else:
        crews.append(new_c11)
    return crews, True


def _nudge_garage_onto_surface(pt, others, pit_pts, surf):
    """If a garage placement misses paved floor, pull toward pit lane or along pit axis."""
    j, _ = _nearest_idx(pit_pts, pt)
    u, _ = _pit_frame(pit_pts, j)
    toward = _v2_unit((pit_pts[j][0] - pt[0], pit_pts[j][2] - pt[2]))

    def min_other_dist(x, z):
        return min(math.hypot(x - o[0], z - o[2]) for o in others) if others else 999.0

    # Prefer real garage (0x26) / pit-apron (0x21..0x28) surfaces so we never jump across a pit wall
    # onto the main track (0x01). Keep lateral clearance >= 4.5m from fast pit lane first.
    tiers = (
        (4.5, {0x26}),
        (4.5, PIT_OR_GARAGE_LOW),
        (2.5, {0x26}),
        (2.5, PIT_OR_GARAGE_LOW),
        (0.5, PIT_OR_GARAGE_LOW),
        (2.5, PAVED_LOW),
    )
    for min_pit_clear, allowed in tiers:
        for back in (0.0, -1.5, -3.0, -4.5, -6.0, -8.0, 1.5, 3.0, -10.0, -12.0):
            for dist in (0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 8.0):
                cx = pt[0] + toward[0] * dist + u[0] * back
                cz = pt[2] + toward[1] * dist + u[1] * back
                if min_other_dist(cx, cz) < 3.4:
                    continue
                jc, dc = _nearest_idx(pit_pts, (cx, pt[1], cz))
                if dc < min_pit_clear:
                    continue
                h = surf.hit((cx, pt[1], cz), max_dy=4.0, prefer_paved=True)
                if h is None or (h[3] & 0xFF) not in allowed:
                    continue
                heading = (pit_pts[jc][0] - cx, pit_pts[jc][2] - cz)
                yaw = math.atan2(heading[0], heading[1])
                return _f32_pt4([cx, h[2] + 0.035, cz, yaw]), h[1]
    return None, None


def _ensure_valid_garages24(gars, crew11, pit_pts, pit_s, surf):
    """Ensure gars has 24 valid paved garage placements; return (gars, face_ids_22_23, modified)."""
    modified = False
    j20, _ = _nearest_idx(pit_pts, gars[20])
    j21, d21 = _nearest_idx(pit_pts, gars[21])
    s21 = pit_s[j21]
    min_ok_dg = min(4.0, max(0.4, d21 * 0.5))
    u21, s21_side = _pit_frame(pit_pts, j21)
    lat21 = _v2_dot((gars[21][0] - pit_pts[j21][0], gars[21][2] - pit_pts[j21][2]), s21_side)
    pair_step = max(3.8, min(14.0, _dist2d(gars[21], gars[20])))
    team_step_v = (gars[21][0] - gars[20][0], gars[21][2] - gars[20][2])
    # If g20..g21 vector looks degenerate, fall back to pit tangent * 6 m
    if _v2_len(team_step_v) < 3.0 or _v2_len(team_step_v) > 20.0:
        team_step_v = (u21[0] * 6.0, u21[1] * 6.0)
    else:
        tu = _v2_unit(team_step_v)
        team_step_v = (tu[0] * pair_step, tu[1] * pair_step)

    # Grow to 24 entries if track only shipped 22 (e.g. Monaco)
    while len(gars) < 24:
        prev = gars[-1]
        gars.append([prev[0] + team_step_v[0], prev[1], prev[2] + team_step_v[1], prev[3]])
        modified = True

    # Validate gar[22] and gar[23] against paved surface and non-overlap with gars[0..21]
    j_c11, _ = _nearest_idx(pit_pts, crew11)
    s_c11 = pit_s[j_c11]
    face_ids = [0, 0]
    for slot_off, idx in enumerate((22, 23)):
        g = gars[idx]
        others = [gars[i] for i in range(idx)]
        min_d = min(_dist2d(g, o) for o in others)
        h = surf.hit(g, max_dy=4.0, prefer_paved=True)
        jg, dg = _nearest_idx(pit_pts, g)
        # Check if existing garage is valid: paved floor, non-overlapping, off fast lane, near/downstream of gar[21]
        ok = (
            h is not None
            and (h[3] & 0xFF) in PAVED_LOW
            and min_d >= 3.0
            and min_ok_dg <= dg < 45.0
            and (pit_s[jg] >= s21 - 15.0 and pit_s[jg] <= s21 + 85.0)
        )
        if ok:
            face_ids[slot_off] = h[1]
            continue

        # If existing g[idx] is close to the right area (just slightly inside a wall, e.g. Canada/Nurburgring),
        # nudge it in place; otherwise seed cleanly downstream of gar[21] (keeping line with gar[20..21]).
        in_zone = (dg < 45.0 and pit_s[jg] >= s21 - 2.0 and pit_s[jg] <= s21 + 85.0 and min_d >= 3.0)
        if in_zone:
            seed = list(g)
        else:
            seed = [
                gars[21][0] + team_step_v[0] * (slot_off + 1),
                gars[21][1],
                gars[21][2] + team_step_v[1] * (slot_off + 1),
                gars[21][3],
            ]

        nudged, fi = _nudge_garage_onto_surface(seed, others, pit_pts, surf)
        if nudged is None:
            # Fallback: seed opposite crew[11] at gar[21]'s lateral offset
            want_s = s_c11 + (-0.5 * pair_step if slot_off == 0 else 0.5 * pair_step)
            k = min(range(len(pit_s)), key=lambda i: abs(pit_s[i] - want_s))
            _, sk = _pit_frame(pit_pts, k)
            seed2 = [
                pit_pts[k][0] + sk[0] * lat21,
                gars[21][1],
                pit_pts[k][2] + sk[1] * lat21,
                gars[21][3],
            ]
            nudged, fi = _nudge_garage_onto_surface(seed2, others, pit_pts, surf)
        if nudged is None:
            raise ValueError(f'Could not place garage {idx + 1} on paved collision surface')
        gars[idx] = nudged
        face_ids[slot_off] = fi
        modified = True

    return gars, face_ids, modified


def patch_tbf_bytes(raw: bytes, track_name: str = '?'):
    """Return (patched_bytes, report_dict) with real 12th-team pitbox & garages."""
    tbf = TbfParsed(raw)

    pit_sp = tbf.spline_by_hash(HASH_PIT)
    if pit_sp is None:
        raise ValueError(f'{track_name}: missing pit spline')
    pit_pts = [list(p[:3]) for p in pit_sp['pts']]
    pit_s = _pit_arc_lengths(pit_pts)

    # Check if this is Monaco: stitch 0xFF23 apron + 0xFF26 garage floor into the unused annex
    # at the start of the pitlane (before Garage 1) so Team 12 gets two real 0x26 garage bays!
    monaco_state = _is_monaco_tbf(tbf)
    geom_modified = False
    faces = tbf.faces
    vertices = tbf.vertices
    normals = tbf.normals
    if monaco_state == 'stock':
        faces, vertices, normals = _build_monaco_annex_geometry(tbf)
        geom_modified = True

    # Bounding box around pit lane (+-70m) for fast spatial-grid collision raycasting
    xs = [p[0] for p in pit_pts]
    zs = [p[2] for p in pit_pts]
    bounds_xz = (min(xs) - 70.0, max(xs) + 70.0, min(zs) - 70.0, max(zs) + 70.0)
    surf = PitSurface(vertices, faces, bounds_xz)

    crews = tbf.obj_list(KEY_CREW)
    gars = tbf.obj_list(KEY_GARAGE)
    if not crews or len(crews) < 11:
        raise ValueError(f'{track_name}: fewer than 11 crew placements')
    if not gars or len(gars) < 22:
        raise ValueError(f'{track_name}: fewer than 22 garage placements')

    # Read all 11 stock PitBox stop positions (pb[0..10].v1) and template pb[10]
    pb_stops = [unpack_from('>4f', raw, tbf.pb0_off + i * 48 + 16)[:3] for i in range(11)]
    pb10_off = tbf.pb0_off + 10 * 48
    pb10_raw = raw[pb10_off:pb10_off + 48]
    pb10_v0 = unpack_from('>4f', pb10_raw, 0)
    pb10_stop = pb_stops[10]
    pb10_lo, pb10_hi, pb10_spot, pb10_near = unpack_from('>4H', pb10_raw, 32)

    # Donor splines: pitstop11, ingarage21, ingarage22 (plus ingarage1/2 for Monaco annex)
    ps11_sp = tbf.spline_by_hash(HASH_PITSTOP11)
    ig21_sp = tbf.spline_by_hash(HASH_INGARAGE21)
    ig22_sp = tbf.spline_by_hash(HASH_INGARAGE22)
    if not ps11_sp or not ig21_sp or not ig22_sp:
        raise ValueError(f'{track_name}: missing stock pitstop11 or ingarage21/22 splines')

    ps11_end_dir = _v2_unit((
        ps11_sp['pts'][-1][0] - ps11_sp['pts'][-2][0],
        ps11_sp['pts'][-1][2] - ps11_sp['pts'][-2][2],
    ))
    ps11_yaw = math.atan2(ps11_end_dir[0], ps11_end_dir[1])
    ps11_runout = _dist2d(ps11_sp['pts'][pb10_spot], ps11_sp['pts'][-1])

    release_s = _find_pit_release_s(pit_pts, pit_s, surf)

    if monaco_state is not None:
        # Place Team 12 cleanly inside Monaco's wide-open unused annex bay (z = -354..-346)
        # on our newly stitched 0xFF26 garage floor, with Pit Box 12 directly in front on 0xFF23!
        annex_gar_targets = ((-483.20, -66.87, -352.40), (-484.20, -66.93, -348.20))
        while len(gars) < 24:
            gars.append([0.0, 0.0, 0.0, 0.0])
        gar_faces = [0, 0]
        for slot_off, idx in enumerate((22, 23)):
            tx, ty, tz = annex_gar_targets[slot_off]
            h = surf.hit((tx, ty, tz), max_dy=4.0, prefer_paved=True)
            if h is None or (h[3] & 0xFF) != 0x26:
                raise ValueError(f'monaco: annex garage {idx + 1} missed 0x26 floor')
            jg, _ = _nearest_idx(pit_pts, (tx, ty, tz))
            heading = (pit_pts[jg][0] - tx, pit_pts[jg][2] - tz)
            yaw = math.atan2(heading[0], heading[1])
            gars[idx] = _f32_pt4([tx, h[2] + 0.035, tz, yaw])
            gar_faces[slot_off] = h[1]
        gar_mod = True

        # Pit Box 12 right in front of the annex on our stitched 0xFF23 apron
        cx, cy, cz = -475.80, -66.88, -350.00
        h_c = surf.hit((cx, cy, cz), max_dy=4.0, prefer_paved=True)
        if h_c is None or (h_c[3] & 0xFF) not in PAVED_LOW:
            raise ValueError('monaco: annex pitbox missed paved apron')
        j_c, _ = _nearest_idx(pit_pts, (cx, cy, cz))
        u_c, _ = _pit_frame(pit_pts, j_c)
        c11_monaco = _f32_pt4([cx, h_c[2] + 0.035, cz, math.atan2(u_c[0], u_c[1])])
        if len(crews) >= 12:
            crews[11] = c11_monaco
        else:
            crews.append(c11_monaco)
        crew_mod = True

        # Use ingarage1 & ingarage2 (right next door at Garage 1) as donor splines for the annex!
        ig_donor_pairs = (
            (tbf.spline_by_hash(wad.name_hash('ingarage1')), gars[0], gars[22]),
            (tbf.spline_by_hash(wad.name_hash('ingarage2')), gars[1], gars[23]),
        )
    else:
        # Place/validate gar[22..23] first, then place/validate crew[11] aligned with gar[22..23] & before pit exit
        gars, gar_faces, gar_mod = _ensure_valid_garages24(gars, pb10_stop, pit_pts, pit_s, surf)
        crews, crew_mod = _ensure_valid_crew12(
            crews, pb_stops, pb10_stop, ps11_yaw, gars[22], gars[23], pit_pts, pit_s, surf, release_s, ps11_runout
        )
        ig_donor_pairs = (
            (ig21_sp, gars[20], gars[22]),
            (ig22_sp, gars[21], gars[23]),
        )

    # Build pitstop12 spline with C1 Hermite entry + straight runout strictly aligned with crew[11].yaw
    ps12_res = _build_pitstop12_curve(
        ps11_sp['pts'], pb10_spot, pit_pts, pit_s, crews[11], surf, release_s
    )
    if ps12_res is None:
        raise ValueError(f'{track_name}: could not build paved pitstop12 spline')
    ps12_lo, ps12_near, ps12_hi, ps12_pts = ps12_res
    ps12_spot = pb10_spot
    ps12_method = 'hermite'

    # Build ingarage23 & ingarage24 splines
    ig_out = []
    ig_joins = []
    ig_methods = []
    ig_ws_list = []
    for donor_sp, donor_gar, target_gar in ig_donor_pairs:
        anchor, _ = _nearest_idx(donor_sp['pts'], donor_gar)
        d_start = _nearest_idx(pit_pts, donor_sp['pts'][0])[1]
        d_end = _nearest_idx(pit_pts, donor_sp['pts'][-1])[1]
        is_rev = d_start > d_end
        adapted_ig = _adapt_donor_curve(
            donor_sp['pts'], anchor, pit_pts, pit_s, target_gar[:3], surf, is_garage=True
        )
        if adapted_ig is not None:
            join_idx, ig_pts, _ = adapted_ig
            ig_methods.append('adapt')
        else:
            fb_ig = _synthesize_garage_fallback(donor_sp['n'], pit_pts, target_gar[:3], surf, rev=is_rev)
            if fb_ig is None:
                raise ValueError(f'{track_name}: could not synthesize paved ingarage spline')
            join_idx, ig_pts = fb_ig
            ig_methods.append('fallback')
        ig_joins.append(join_idx)
        ig_out.append(ig_pts)
        ig_ws_list.append([p[3] for p in donor_sp['pts']])

    # Assemble 48-byte PitBox[11] struct (clone pitbox[10], rotate v0 XZ by yaw delta, update stop pos & indices)
    pb11 = bytearray(pb10_raw)
    ps12_end_dir = _v2_unit((ps12_pts[-1][0] - ps12_pts[-2][0], ps12_pts[-1][2] - ps12_pts[-2][2]))
    ps12_yaw = math.atan2(ps12_end_dir[0], ps12_end_dir[1])
    dyaw = ps12_yaw - ps11_yaw
    cd, sd = math.cos(dyaw), math.sin(dyaw)
    nv0x = pb10_v0[0] * cd + pb10_v0[2] * sd
    nv0z = -pb10_v0[0] * sd + pb10_v0[2] * cd
    pack_into('>4f', pb11, 0, float(nv0x), float(pb10_v0[1]), float(nv0z), float(pb10_v0[3]))
    stop_pt = ps12_pts[ps12_spot]
    pack_into('>4f', pb11, 16, float(stop_pt[0]), float(stop_pt[1]), float(stop_pt[2]), 1.0)
    pack_into('>4H', pb11, 32, int(ps12_lo), int(ps12_hi), int(ps12_spot), int(ps12_near))

    # Assemble 64-byte pit12meta payload (4 x 16-byte spline points):
    #   [0..47]  48 B  PitBox[11]
    #   [48..51]  4 B  >2H garage_spline_idx[22], garage_spline_idx[23]
    #   [52..59]  8 B  >2I car_grid_field[22], car_grid_field[23]
    #   [60..63]  4 B  b"PT12" magic
    meta_payload = bytes(pb11) + pack('>2H2I4s', ig_joins[0], ig_joins[1], gar_faces[0], gar_faces[1], b'PT12')
    assert len(meta_payload) == 64

    # Rebuild spline block: keep all non-managed existing splines + append the 4 new splines
    kept_splines = [s['raw'] for s in tbf.splines if s['hash'] not in MANAGED_EXTRA_HASHES]
    ps11_ws = [p[3] for p in ps11_sp['pts']]
    new_splines = [
        _build_spline_bytes(HASH_PITSTOP12, ps12_pts, ps11_ws),
        _build_spline_bytes(HASH_INGARAGE23, ig_out[0], ig_ws_list[0]),
        _build_spline_bytes(HASH_INGARAGE24, ig_out[1], ig_ws_list[1]),
        pack('>5If', 4, (1 << 32) // 4, (1 << 32) // 8, 4, HASH_PIT12META, 0.25) + meta_payload,
    ]
    total_splines = len(kept_splines) + len(new_splines)
    spline_block = bytearray(pack('>2I', tbf.spline_magic, total_splines))
    for sb in kept_splines:
        spline_block.extend(sb)
    for sb in new_splines:
        spline_block.extend(sb)

    # Rebuild objects block (preserving exact group order & any modified/grown crew/garage entries)
    obj_block = bytearray(pack('>2I', tbf.obj_prefix, len(tbf.obj_groups)))
    for key, items in tbf.obj_groups:
        obj_block.extend(pack('>2I', key, len(items)))
        for row in items:
            obj_block.extend(pack('>4f', float(row[0]), float(row[1]), float(row[2]), float(row[3])))

    if geom_modified:
        geom_prefix = bytearray(pack('>5I', 1006, tbf.hdr_u1, len(faces), len(vertices), len(normals)))
        for f in faces:
            geom_prefix.extend(pack('>8H', *f))
        for v in vertices:
            geom_prefix.extend(pack('>4f', *v))
        for n in normals:
            geom_prefix.extend(pack('>4f', *n))
        geom_prefix.extend(_build_expanded_bytes(faces, vertices, tbf.pad))
        prefix_bytes = bytes(geom_prefix)
        # Shift stock car_grid_field[0..21] (22I at gf0_off) and grid_refs[0..21] (22H at timing-44)
        # for any face index >= _MONACO_INSERT_AT (matching PortKit collision_order.py:242-251).
        tail_bytes = bytearray(raw[tbf.objects_end:])
        ins = _MONACO_INSERT_AT
        sh = _MONACO_NEW_FACE_COUNT
        gf_rel = tbf.gf0_off - tbf.objects_end
        stock_gfs = list(unpack_from('>22I', tail_bytes, gf_rel))
        pack_into('>22I', tail_bytes, gf_rel, *(g + sh if g >= ins else g for g in stock_gfs))
        grid_ref_rel = (tbf.pb0_off - 0x34 - 44) - tbf.objects_end
        stock_grs = list(unpack_from('>22H', tail_bytes, grid_ref_rel))
        if all(g < tbf.nf for g in stock_grs):
            pack_into('>22H', tail_bytes, grid_ref_rel, *(g + sh if g >= ins else g for g in stock_grs))
        tail_after_obj = bytes(tail_bytes)
    else:
        prefix_bytes = raw[:tbf.spline_hdr_off]
        tail_after_obj = raw[tbf.objects_end:]

    out = (
        prefix_bytes
        + bytes(spline_block)
        + raw[tbf.events_off:tbf.events_end]
        + bytes(obj_block)
        + tail_after_obj
    )

    report = {
        'track': track_name,
        'splines': total_splines,
        'crew12_synthesized': crew_mod,
        'garages_modified': gar_mod,
        'pitstop12': {
            'method': ps12_method,
            'n': len(ps12_pts),
            'lo': ps12_lo,
            'near': ps12_near,
            'hi': ps12_hi,
            'spot': ps12_spot,
            'stop': [round(stop_pt[0], 2), round(stop_pt[1], 2), round(stop_pt[2], 2)],
        },
        'ingarage23': {'method': ig_methods[0], 'join': ig_joins[0], 'face': gar_faces[0]},
        'ingarage24': {'method': ig_methods[1], 'join': ig_joins[1], 'face': gar_faces[1]},
    }
    return out, report


def patch_tbf_file(src_path, dst_path=None, track_name=None):
    src = Path(src_path)
    dst = Path(dst_path) if dst_path else src
    name = track_name or src.stem
    raw = src.read_bytes()
    patched, report = patch_tbf_bytes(raw, track_name=name)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(patched)
    return report


def is_patched_tbf(raw: bytes) -> bool:
    """Quick check whether a .tbf already carries pit12meta + pitstop12 + ingarage23/24."""
    try:
        tbf = TbfParsed(raw)
        hashes = {s['hash'] for s in tbf.splines}
        return MANAGED_EXTRA_HASHES.issubset(hashes)
    except Exception:
        return False


if __name__ == '__main__':
    import json
    import sys
    if len(sys.argv) < 2:
        print('Usage: python pit12.py <in.tbf> [out.tbf]')
        raise SystemExit(1)
    src_p = sys.argv[1]
    dst_p = sys.argv[2] if len(sys.argv) >= 3 else None
    if dst_p:
        rep = patch_tbf_file(src_p, dst_p)
    else:
        _, rep = patch_tbf_bytes(Path(src_p).read_bytes(), track_name=Path(src_p).stem)
    print(json.dumps(rep, indent=2))
