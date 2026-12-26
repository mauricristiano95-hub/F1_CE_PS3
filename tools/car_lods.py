"""Low-detail (LOD) versions of a car model made from its close-up one (season_pack.py genlods, the Content Manager's
"Generate LODs" button): lod1 = every part decimated to 30 % of its triangles, lod2 = lod1 decimated to 30 % again;
parts and new materials named <name>_LOD, the new materials' pictures at a quarter of the width and height.

The decimation is the usual quadric error edge collapse (Garland & Heckbert 1997; what Blender's Decimate > Collapse is
built on), written for this tool: Blender is not needed. Besides the shape it keeps the pictures in place: a vertex on
a UV seam or a material border slides along it, not across it, unless nothing else is left to remove.

Only the standard library is used (the Content Manager runs it on its bundled Python).
"""
import concurrent.futures
import contextlib
import heapq
import io
import json
import math
import re
import struct
from pathlib import Path

import gtf
import sg

RATIO = 0.3             # triangles kept per step (lod0 -> lod1 -> lod2), as Blender's Decimate ratio
SUFFIX = '_LOD'
TEXTURE_HALVINGS = 2    # 4 times smaller each way
MIN_TRIS = 12           # parts are not taken below this (sponsor and number quads would lose their picture)
# every face's plane counts the same whatever its size, as in Blender (weighted by area, thin parts and details went
# first: twice the error on the Williams FW29)
SEAM_WEIGHT = 0.1       # planes standing on UV seams / material borders
BORDER_WEIGHT = 1.0     # planes standing on open edges
CROSS_SEAM = 0.01       # cost of moving a vertex off its seam (per squared length and face around it)


# ---------------------------------------------------------------- decimation
def _sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def _unit(a):
    n = math.sqrt(_dot(a, a))
    return (a[0] / n, a[1] / n, a[2] / n) if n > 1e-20 else (0.0, 0.0, 0.0)


def _plane_quadric(n, p, w):
    """The quadric (xx xy xz x yy yz y zz z 1) of the plane through p with unit normal n, weight w."""
    a, b, c = n
    d = -_dot(n, p)
    return (w * a * a, w * a * b, w * a * c, w * a * d, w * b * b, w * b * c, w * b * d, w * c * c, w * c * d, w * d * d)


def _quadric_error(q, p):
    x, y, z = p
    return (q[0] * x * x + q[4] * y * y + q[7] * z * z + 2 * (q[1] * x * y + q[2] * x * z + q[5] * y * z) +
            2 * (q[3] * x + q[6] * y + q[8] * z) + q[9])


def _quadric_minimum(q):
    """The point of least error, or None when it is not well defined (flat or straight surroundings)."""
    a, b, c, d, e, f, g, h, i, _ = q
    c00, c01, c02 = e * h - f * f, c * f - b * h, b * f - c * e
    det = a * c00 + b * c01 + c * c02
    scale = a + e + h
    if abs(det) <= 1e-4 * scale * scale * scale:
        return None
    c11, c12, c22 = a * h - c * c, b * c - a * f, a * e - b * b
    return (-(c00 * d + c01 * g + c02 * i) / det, -(c01 * d + c11 * g + c12 * i) / det,
            -(c02 * d + c12 * g + c22 * i) / det)


def _lerp(a, b, t):
    return tuple(x + (y - x) * t for x, y in zip(a, b))


class _Mesh:
    """A triangle mesh joined by position: faces of 3 vertices, each corner with a wedge (uv0, uv1, material: the
    corners of a vertex with the same one move together) and a normal."""

    def __init__(self, obj):
        pos, uv0, uv1, nrm, tris, mats = obj
        self.pos, ids = [], {}
        self.wedges, wedge_ids = [], {}
        self.faces, self.corner_wedge, self.corner_normal, self.mats = [], [], [], []
        seen = {}
        key = [tuple(round(c, 6) for c in p) for p in pos]
        for t, mat in zip(tris, mats):
            k = [key[i] for i in t]
            if k[0] == k[1] or k[1] == k[2] or k[0] == k[2]:
                continue
            # a face lying on another one the other way round is the back of a two-sided sheet: a layer of its own
            lo = k.index(min(k))
            turn = (k[lo], k[(lo + 1) % 3], k[(lo + 2) % 3])
            layer = 1 if seen.get((turn[0], turn[2], turn[1])) == 0 else 0
            seen.setdefault(turn, layer)
            face, wedge = [], []
            for i, kk in zip(t, k):
                v = ids.get((kk, layer))
                if v is None:
                    v = ids[(kk, layer)] = len(self.pos)
                    self.pos.append(tuple(pos[i][:3]))
                u1 = uv1[i] if uv1 else None
                wk = (v, round(uv0[i][0], 5), round(uv0[i][1], 5), u1 and (round(u1[0], 5), round(u1[1], 5)), mat)
                w = wedge_ids.get(wk)
                if w is None:
                    w = wedge_ids[wk] = len(self.wedges)
                    self.wedges.append((tuple(uv0[i][:2]), u1 and tuple(u1[:2])))
                face.append(v)
                wedge.append(w)
            self.faces.append(face)
            self.corner_wedge.append(wedge)
            self.corner_normal.append([_unit(nrm[i]) for i in t] if nrm else None)
            self.mats.append(mat)
        self.around = [set() for _ in self.pos]
        for f, face in enumerate(self.faces):
            for v in face:
                self.around[v].add(f)
        self.alive = len(self.faces)
        self.version = [0] * len(self.pos)
        self._quadrics()

    def _quadrics(self):
        q = [[0.0] * 10 for _ in self.pos]
        self.size = [0] * len(self.pos)      # faces whose planes a vertex's quadric holds
        edges = {}

        def put(v, k):
            for j, c in enumerate(k):
                q[v][j] += c
        for f, (a, b, c) in enumerate(self.faces):
            pa, pb, pc = self.pos[a], self.pos[b], self.pos[c]
            n = _cross(_sub(pb, pa), _sub(pc, pa))
            if _dot(n, n) > 1e-24:
                k = _plane_quadric(_unit(n), pa, 1.0)
                for v in (a, b, c):
                    put(v, k)
                    self.size[v] += 1
            for i in range(3):
                u, v = self.faces[f][i], self.faces[f][(i + 1) % 3]
                wu, wv = self.corner_wedge[f][i], self.corner_wedge[f][(i + 1) % 3]
                edges.setdefault((min(u, v), max(u, v)), []).append((f, (wu, wv) if u < v else (wv, wu)))
        for (u, v), users in edges.items():
            weight = BORDER_WEIGHT if len(users) == 1 else SEAM_WEIGHT if len({w for _, w in users}) > 1 else 0
            if not weight:
                continue
            e = _sub(self.pos[v], self.pos[u])
            for f, _ in users:
                a, b, c = self.faces[f]
                n = _cross(_sub(self.pos[b], self.pos[a]), _sub(self.pos[c], self.pos[a]))
                side = _unit(_cross(e, n))
                if side != (0.0, 0.0, 0.0):
                    k = _plane_quadric(side, self.pos[u], weight / len(users))
                    put(u, k)
                    put(v, k)
        self.q = [tuple(x) for x in q]

    def _wedge_maps(self, u, v):
        """The wedges of u and v joined by the faces on edge u-v: ({wedge of u: wedge of v or None when it meets
        two}, the same from v), and those faces."""
        shared = self.around[u] & self.around[v]
        to_v, to_u = {}, {}
        for f in shared:
            face, wedge = self.faces[f], self.corner_wedge[f]
            a, b = wedge[face.index(u)], wedge[face.index(v)]
            to_v[a] = b if to_v.get(a, b) == b else None
            to_u[b] = a if to_u.get(b, a) == a else None
        return to_v, to_u, shared

    def _follows(self, u, mapped):
        """Whether every wedge of u goes along when u moves over the edge that gives mapped."""
        return all(mapped.get(self.corner_wedge[f][self.faces[f].index(u)]) is not None for f in self.around[u])

    def plan(self, u, v):
        """(cost, new position, how far along u -> v) of joining u and v, or None when they share no face."""
        to_v, to_u, shared = self._wedge_maps(u, v)
        if not shared:
            return None
        pu, pv = self.pos[u], self.pos[v]
        q = tuple(map(float.__add__, self.q[u], self.q[v]))
        e = _sub(pv, pu)
        len2 = _dot(e, e)
        u_free, v_free = self._follows(u, to_v), self._follows(v, to_u)
        tries = []
        if u_free and v_free:
            best = _quadric_minimum(q)
            if best is not None:
                d = _sub(best, pu)
                t = _dot(d, e) / len2 if len2 > 0 else 0.5
                off = _sub(d, (e[0] * t, e[1] * t, e[2] * t))
                if -0.25 <= t <= 1.25 and _dot(off, off) <= 0.25 * len2:
                    tries.append((best, min(max(t, 0.0), 1.0), 0.0))
            if not tries:
                tries = [(_lerp(pu, pv, 0.5), 0.5, 0.0), (pu, 0.0, 0.0), (pv, 1.0, 0.0)]
        else:
            tries = [(pu, 0.0, 0.0 if v_free else CROSS_SEAM * len2 * self.size[v]),
                     (pv, 1.0, 0.0 if u_free else CROSS_SEAM * len2 * self.size[u])]
        # (a small share for the length: on flat surfaces, where the error is 0, short edges go first)
        extra = 1e-5 * len2 * (self.size[u] + self.size[v])
        return min(((max(_quadric_error(q, p), 0.0) + more + extra, p, t) for p, t, more in tries),
                   key=lambda c: c[0])

    def allowed(self, u, v, p, strict):
        """Whether joining u and v at p keeps the surface: no face turns over or becomes a sliver and (strict) the
        two share no neighbour but the corners of the faces that go (no fold, no hole closed)."""
        shared = self.around[u] & self.around[v]
        if strict:
            ends = {c for f in shared for c in self.faces[f]} - {u, v}
            near_u = {c for f in self.around[u] for c in self.faces[f]}
            near_v = {c for f in self.around[v] for c in self.faces[f]}
            if (near_u & near_v) - {u, v} != ends:
                return False
        for x in (u, v):
            for f in self.around[x] - shared:
                a, b, c = self.faces[f]
                old = [self.pos[a], self.pos[b], self.pos[c]]
                new = [p if k == x else self.pos[k] for k in (a, b, c)]
                n0 = _cross(_sub(old[1], old[0]), _sub(old[2], old[0]))
                e1, e2 = _sub(new[1], new[0]), _sub(new[2], new[0])
                n1 = _cross(e1, e2)
                l0, l1 = _dot(n0, n0), _dot(n1, n1)
                if l0 <= 1e-24:
                    continue
                e3 = _sub(new[2], new[1])
                longest = max(_dot(e1, e1), _dot(e2, e2), _dot(e3, e3))
                if l1 <= 1e-6 * longest * longest and l1 < l0:
                    return False
                if _dot(n0, n1) <= 0.3 * math.sqrt(l0 * l1):
                    return False
        return True

    def join(self, u, v, p, t):
        """v and its faces go into u, which moves to p (t along u -> v)."""
        to_v, to_u, shared = self._wedge_maps(u, v)
        normals_u, normals_v = [], []
        for f in shared:
            if self.corner_normal[f]:
                normals_u.append(self.corner_normal[f][self.faces[f].index(u)])
                normals_v.append(self.corner_normal[f][self.faces[f].index(v)])
        moved = {}
        for a, b in to_v.items():
            if b is not None and to_u.get(b) == a:
                (a0, a1), (b0, b1) = self.wedges[a], self.wedges[b]
                self.wedges[a] = (_lerp(a0, b0, t), a1 and _lerp(a1, b1, t))
                moved[b] = a
        if t == 1.0:        # u's corners take v's wedges where the way there is clear
            for a, b in to_v.items():
                if b is not None and to_u.get(b) != a:
                    moved[a] = moved.get(b, b)
        elif t == 0.0:
            for b, a in to_u.items():
                if a is not None and to_v.get(a) != b:
                    moved[b] = moved.get(a, a)

        def blend(n, others, share):
            m = max(others, key=lambda o: _dot(n, o), default=None)
            return _unit(_lerp(n, m, share)) if m is not None and _dot(n, m) > 0.5 else n
        for f in shared:
            for x in self.faces[f]:
                self.around[x].discard(f)
            self.faces[f] = None
        self.alive -= len(shared)
        for x, others, share in ((u, normals_v, t), (v, normals_u, 1.0 - t)):
            for f in self.around[x]:
                i = self.faces[f].index(x)
                self.faces[f][i] = u
                w = self.corner_wedge[f][i]
                self.corner_wedge[f][i] = moved.get(w, w)
                if self.corner_normal[f]:
                    self.corner_normal[f][i] = blend(self.corner_normal[f][i], others, share)
        self.around[u] |= self.around[v]
        self.around[v] = set()
        self.pos[u] = p
        self.q[u] = tuple(map(float.__add__, self.q[u], self.q[v]))
        self.size[u] += self.size[v]
        self.version[u] += 1
        self.version[v] += 1

    def neighbours(self, u):
        return {c for f in self.around[u] for c in self.faces[f]} - {u}

    def run(self, target):
        for strict in (True, False):
            heap = []

            def push(u, v):
                c = self.plan(u, v)
                if c is not None:
                    heapq.heappush(heap, (c[0], u, v, self.version[u], self.version[v], c[1], c[2]))
            for u in range(len(self.pos)):
                for v in self.neighbours(u):
                    if u < v:
                        push(u, v)
            while heap and self.alive > target:
                _, u, v, nu, nv, p, t = heapq.heappop(heap)
                if self.version[u] != nu or self.version[v] != nv or not self.allowed(u, v, p, strict):
                    continue
                self.join(u, v, p, t)
                for x in self.neighbours(u):
                    push(u, x)
            if self.alive <= target:
                break

    def result(self, with_uv1, with_normals):
        """The mesh as sg.obj_meshes gives one: vertices split where the wedge or the normal differs."""
        pos, uv0, uv1, nrm, tris, mats = [], [], [], [], [], []
        ids = {}
        for f, face in enumerate(self.faces):
            if face is None:
                continue
            tri = []
            for i, v in enumerate(face):
                w = self.corner_wedge[f][i]
                n = self.corner_normal[f][i] if with_normals else None
                same = ids.setdefault((v, w), [])
                at = next((k for k, m in same if n is None or _dot(n, m) > 0.99), None)
                if at is None:
                    at = len(pos)
                    same.append((at, n))
                    pos.append(self.pos[v])
                    uv0.append(self.wedges[w][0])
                    uv1.append(self.wedges[w][1])
                    nrm.append(n)
                tri.append(at)
            tris.append(tuple(tri))
            mats.append(self.mats[f])
        return pos, uv0, uv1 if with_uv1 else None, nrm if with_normals else None, tris, mats


def lod_steps(obj, steps=2, ratio=RATIO):
    """[lod1, lod2] of an object (positions, uv0, uv1 or None, normals or None, triangles, triangle materials:
    sg.obj_meshes, sg.gltf_meshes): ratio of its triangles, then ratio of those, not under MIN_TRIS. The second goes
    on from the first with the errors still measured against the close-up part."""
    out, count, mesh = [], len(obj[4]), None
    for _ in range(steps):
        target = max(MIN_TRIS, int(count * ratio))
        if count > target:
            mesh = mesh or _Mesh(obj)
            if mesh.alive > target:
                mesh.run(target)
            if mesh.alive:
                obj = mesh.result(obj[2] is not None, obj[3] is not None)
        count = len(obj[4])
        out.append(obj)
    return out


# ---------------------------------------------------------------- names, pictures
def lod_names(names):
    """{object name: its LOD name}: the last name of the path without Blender's .001 suffix, plus _LOD."""
    out, used = {}, set()
    for name in names:
        base = re.sub(r'\.\d{3}$', '', name or 'part')
        n, new = 1, base + SUFFIX
        while new.lower() in used:
            n += 1
            new = f'{base}_{n}{SUFFIX}'
        used.add(new.lower())
        out[name] = new
    return out


def small_png(job):
    """Worker: writes the picture job[0] (a path or its bytes) at a quarter of its size to job[1]; returns
    (bytes of the file written, width, height, new width, new height)."""
    src, dst = job
    w, h, px = gtf.read_image(src)
    nw, nh, npx = w, h, px
    for _ in range(TEXTURE_HALVINGS):
        if min(nw, nh) > 8:
            nw, nh, npx = gtf.half(nw, nh, npx)
    Path(dst).parent.mkdir(parents=True, exist_ok=True)
    gtf.write_png(dst, nw, nh, npx)
    return Path(dst).read_bytes(), w, h, nw, nh


# ---------------------------------------------------------------- OBJ
def write_obj(path, objects, names, mtl_name, materials):
    """An OBJ of objects (game UVs, v down: written 1 - v, as sg.obj_meshes reads them). materials: {name: new}."""
    out = [f'# F1 CE car_lods.py\nmtllib {mtl_name}\n']
    nv = nt = nn = 1
    for name, (pos, uv0, _, nrm, tris, mats) in objects.items():
        out.append(f'o {names[name]}\n')
        out += [f'v {p[0]:.6f} {p[1]:.6f} {p[2]:.6f}\n' for p in pos]
        out += [f'vt {u[0]:.6f} {1.0 - u[1]:.6f}\n' for u in uv0]
        if nrm:
            out += [f'vn {n[0]:.4f} {n[1]:.4f} {n[2]:.4f}\n' for n in nrm]
        order = {}
        for t, m in zip(tris, mats):
            order.setdefault(m, []).append(t)
        for m, group in order.items():
            out.append(f'usemtl {materials.get(m, m) if m else "(null)"}\n')
            for t in group:
                out.append('f ' + ' '.join(f'{i + nv}/{i + nt}/{i + nn}' if nrm else f'{i + nv}/{i + nt}'
                                           for i in t) + '\n')
        nv += len(pos)
        nt += len(uv0)
        nn += len(nrm) if nrm else 0
    path.write_text(''.join(out), encoding='utf-8', newline='\n')


def write_mtl(path, source_text, materials, pictures):
    """The .mtl of a LOD: the source's materials, the renamed ones under their new name with their small pictures.
    pictures: {(material, 'map_Kd' or 'map_Ks'): the small picture's path relative to the .mtl}."""
    out, cur, new = ['# F1 CE car_lods.py'], None, False
    for line in source_text.splitlines():
        w = line.strip().split(None, 1)
        if w and w[0] == 'newmtl':
            raw = w[1] if len(w) > 1 else ''
            cur = re.sub(r'\.\d{3}$', '', raw)
            new = raw in materials or cur in materials
            out.append(f'\nnewmtl {materials.get(raw) or materials.get(cur) or raw}')
        elif cur is None or not w:
            continue
        elif new and w[0].startswith('map_'):
            pic = pictures.get((cur, 'map_Kd' if w[0] == 'map_d' else w[0]))
            if pic:
                out.append(f'{w[0]} {pic}')
        else:
            out.append(line.strip())
    path.write_text('\n'.join(out) + '\n', encoding='utf-8', newline='\n')


# ---------------------------------------------------------------- glTF
def write_glb(path, objects, names, materials, source, shrunk):
    """A .glb of objects (world space), a node per name of their paths so they keep the parts above them. materials:
    {name: new name}. source = (document, buffers, folder) of the close-up .glb: its materials are copied; shrunk:
    {image index: PNG bytes} of the pictures of the renamed materials."""
    src, buffers, folder = source
    blob = bytearray()
    views, accessors, images, textures, mats_out, meshes, nodes = [], [], [], [], [], [], []

    def view(data, target=None):
        blob.extend(bytes(-len(blob) % 4))
        views.append({'buffer': 0, 'byteOffset': len(blob), 'byteLength': len(data),
                      **({'target': target} if target else {})})
        blob.extend(data)
        return len(views) - 1

    def add(fmt, values, width, typ, target):
        flat = [c for v in values for c in v] if width > 1 else values
        acc = {'bufferView': view(struct.pack(f'<{len(flat)}{fmt}', *flat), target),
               'componentType': {'f': 5126, 'I': 5125}[fmt], 'count': len(values), 'type': typ}
        if typ == 'VEC3' and target == 34962:
            packed = struct.unpack(f'<{len(flat)}f', struct.pack(f'<{len(flat)}f', *flat))
            acc['min'] = [min(packed[i::3]) for i in range(3)]
            acc['max'] = [max(packed[i::3]) for i in range(3)]
        accessors.append(acc)
        return len(accessors) - 1

    image_ids, texture_ids = {}, {}

    def image(i, small):
        if (i, small) not in image_ids:
            img = dict(src['images'][i])
            data = shrunk.get(i) if small else None
            if data is None and 'bufferView' in img:
                bv = src['bufferViews'][img['bufferView']]
                at = bv.get('byteOffset', 0)
                data = buffers[bv['buffer']][at:at + bv['byteLength']]
            if data is not None:
                img.pop('uri', None)
                img['bufferView'] = view(data)
                img['mimeType'] = 'image/png' if small and i in shrunk else img.get('mimeType', 'image/png')
            if small:
                img['name'] = img.get('name', f'image{i}') + SUFFIX
            images.append(img)
            image_ids[(i, small)] = len(images) - 1
        return image_ids[(i, small)]

    def texture(i, small):
        if (i, small) not in texture_ids:
            tex = dict(src['textures'][i])
            if 'source' in tex:
                tex['source'] = image(tex['source'], small)
            textures.append(tex)
            texture_ids[(i, small)] = len(textures) - 1
        return texture_ids[(i, small)]

    def copied(x, small):
        """A material's JSON with its texture references renumbered."""
        if isinstance(x, dict):
            return {k: {**copied(v, small), 'index': texture(v['index'], small)}
                    if k.endswith('Texture') and isinstance(v, dict) and 'index' in v else copied(v, small)
                    for k, v in x.items()}
        return [copied(v, small) for v in x] if isinstance(x, list) else x

    by_name = {}
    for m in src.get('materials', []):
        by_name.setdefault(re.sub(r'\.\d{3}$', '', m.get('name') or ''), m)
    mat_ids = {}

    def material(name):
        if name not in mat_ids:
            mats_out.append({**copied(by_name.get(name, {'doubleSided': True}), name in materials),
                             'name': materials.get(name, name)})
            mat_ids[name] = len(mats_out) - 1
        return mat_ids[name]

    tree, roots = {}, []

    def holder(parts):
        """The node of a path of names (no transform), made on first use."""
        if parts not in tree:
            nodes.append({'name': parts[-1]})
            tree[parts] = len(nodes) - 1
            attach(parts[:-1], tree[parts])
        return tree[parts]

    def attach(parent, child):
        if parent:
            nodes[holder(parent)].setdefault('children', []).append(child)
        else:
            roots.append(child)

    for name, (pos, uv0, uv1, nrm, tris, mats) in objects.items():
        attrs = {'POSITION': add('f', pos, 3, 'VEC3', 34962)}
        if nrm:
            attrs['NORMAL'] = add('f', nrm, 3, 'VEC3', 34962)
        for k, uv in enumerate((uv0, uv1)):
            if uv:
                attrs[f'TEXCOORD_{k}'] = add('f', [(u, 1.0 - v) for u, v in uv], 2, 'VEC2', 34962)
        groups = {}
        for t, m in zip(tris, mats):
            groups.setdefault(m, []).extend(t)
        parts = tuple(names[name].split('.'))
        meshes.append({'name': parts[-1], 'primitives': [
            {'attributes': attrs, 'indices': add('I', idx, 1, 'SCALAR', 34963), 'mode': 4,
             **({'material': material(m)} if m else {})} for m, idx in groups.items()]})
        nodes.append({'name': parts[-1], 'mesh': len(meshes) - 1})
        attach(parts[:-1], len(nodes) - 1)
    doc = {'asset': {'version': '2.0', 'generator': 'F1 CE tools/car_lods.py'}, 'scene': 0,
           'scenes': [{'nodes': roots}], 'nodes': nodes, 'meshes': meshes, 'materials': mats_out,
           'textures': textures, 'images': images, 'samplers': src.get('samplers', []), 'accessors': accessors,
           'bufferViews': views, 'extensionsUsed': src.get('extensionsUsed', []),
           'buffers': [{'byteLength': len(blob) + -len(blob) % 4}]}
    js = json.dumps({k: v for k, v in doc.items() if v != []}, separators=(',', ':')).encode()
    js += b' ' * (-len(js) % 4)
    blob.extend(bytes(-len(blob) % 4))
    path.write_bytes(struct.pack('<4sII', b'glTF', 2, 12 + 8 + len(js) + 8 + len(blob)) +
                     struct.pack('<I4s', len(js), b'JSON') + js + struct.pack('<I4s', len(blob), b'BIN\0') + blob)


# ---------------------------------------------------------------- a car
def _count(objects):
    return sum(len(o[4]) for o in objects.values())


def _game_objects(scene, folder):
    """The game's own lod0 parts as sg.gltf_meshes gives them ({node path: object})."""
    tmp = Path(folder) / 'lod0.glb'
    with contextlib.redirect_stdout(io.StringIO()):     # (its report of the temporary file)
        sg.cmd_gltf(scene, tmp, {'lod0'}, texture_file=lambda t: None)
    return sg.gltf_meshes(tmp.read_bytes(), folder)


def generate(source, stem, scene, livery, keep_missing, setup, progress=lambda i, n, what: None, log=print):
    """Makes <stem>_lod1 and <stem>_lod2 (paths without extension) from the close-up model file source, in its format
    (.obj with .mtl, or .glb). scene: the car's race model in the game (sg.SceneGraph): the materials it has keep
    their names, they are the game's (its pictures, the driver number swaps); keep_missing: the close-up parts the
    file lacks stay the game's (pack.ini remove_deleted_parts=0), so the LODs get them too. livery: the folder of the
    small pictures. setup(paths): called before the files are written (the caller puts older ones away). Returns the
    paths written. ValueError: the model cannot be used, with the reason."""
    import tempfile
    glb = source.suffix.lower() == '.glb'
    folder = source.parent
    own = {sg.safe(m.name): m for m in scene.materials}
    if glb:
        data = source.read_bytes()
        objects = sg.gltf_meshes(data, folder)
    else:
        text = source.read_text(encoding='utf-8', errors='replace')
        objects = sg.obj_meshes(text)
    objects = {n: (*o[:5], [re.sub(r'\.\d{3}$', '', m) if m else m for m in o[5]]) for n, o in objects.items() if o[4]}
    if not objects:
        raise ValueError(f'{source.name}: no mesh in it')
    exported = sg.simple_car_parts(scene.data, objects, 'lod0', log=lambda m: None) is None
    used = {m for o in objects.values() for m in o[5] if m}
    if exported and not glb and any('BaseColour2' in own[sg.safe(m)].samplers for m in used if sg.safe(m) in own):
        raise ValueError(f'{source.name}: made from the exported car, whose sponsor decals use a second UV map that an '
                         f'OBJ cannot hold. Edit {source.stem}.glb instead: its LODs keep the decals')
    if exported and keep_missing:
        have = {n.split('.')[-1] for n in objects}
        with tempfile.TemporaryDirectory() as tmp:
            extra = {n: o for n, o in _game_objects(scene, tmp).items() if n.split('.')[-1] not in have}
        if extra and glb:
            log(f'{len(extra)} parts of the original car that the file does not have are added')
            objects.update(extra)
        elif extra:
            log(f'WARNING: {len(extra)} parts of the original car are not in {source.name}: they stay in the close-up '
                f'car but not in the LODs (edit the .glb to keep them)')

    if glb:
        doc, buffers = sg._gltf_doc(data, folder)
        defs = {re.sub(r'\.\d{3}$', '', m.get('name') or ''): m for m in doc.get('materials', [])}
    else:
        defs = sg.obj_materials(text, folder)
    # (a name with no definition is no material of its own: build draws it with the part's)
    materials = {m: m + SUFFIX for m in used if sg.safe(m) not in own and m in defs}
    names = lod_names(objects)
    ext = '.glb' if glb else '.obj'
    outs = [stem.with_name(f'{stem.name}_lod{n}{ext}') for n in (1, 2)]

    jobs = {}           # key -> small_png job
    if glb:
        def refs(x):
            if isinstance(x, dict):
                for k, v in x.items():
                    if k.endswith('Texture') and isinstance(v, dict) and 'index' in v:
                        yield doc['textures'][v['index']].get('source')
                    yield from refs(v)
        wanted = {i for m in materials for i in refs(defs[m]) if i is not None}
    else:
        for m in materials:
            info = defs[m]
            for kind, f in (('map_Kd', info.get('file')), ('map_Ks', info.get('spec_file')),
                            ('refl', info.get('refl_file'))):
                if f is not None:
                    # the maps found by the picture's name keep their ending: <picture>_LOD_s.png
                    base = Path(info['file']).stem if info.get('file') else ''
                    end = f.stem[len(base):] if base and f.stem.startswith(base) else None
                    dst = f'{base}{SUFFIX}{end}.png' if end is not None else f'{f.stem}{SUFFIX}.png'
                    jobs[(m, kind)] = (f, livery / dst)
    mtls = [] if glb else [o.with_suffix('.mtl') for o in outs]
    steps = len(objects) + len(jobs) + 1
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ProcessPoolExecutor() as pool:
        if glb:
            for i in wanted:
                img = doc['images'][i]
                if 'bufferView' in img:
                    bv = doc['bufferViews'][img['bufferView']]
                    raw = buffers[bv['buffer']][bv.get('byteOffset', 0):bv.get('byteOffset', 0) + bv['byteLength']]
                else:
                    raw = sg._uri_bytes(img['uri'], folder)
                if raw.startswith(sg.IMAGE_KINDS):
                    jobs[i] = (raw, Path(tmp) / f'{i}.png')
                else:
                    log(f'picture {img.get("name", i)}: not a PNG, kept at its size')
            steps = len(objects) + len(jobs) + 1
        setup([o for o in outs + mtls] + [d for _, d in jobs.values() if not glb])
        # the biggest parts first, so no core is left waiting for one started last
        order = sorted(objects, key=lambda n: -len(objects[n][4]))
        parts = {pool.submit(lod_steps, objects[n]): n for n in order}
        by_dst = {}     # one job per picture (materials can share one)
        for key, job in jobs.items():
            by_dst.setdefault(str(job[1]).lower(), (job, []))[1].append(key)
        pics = {pool.submit(small_png, job): keys for job, keys in by_dst.values()}
        lods, small = {}, {}
        for i, done in enumerate(concurrent.futures.as_completed([*parts, *pics])):
            if done in parts:
                lods[parts[done]] = done.result()
            else:
                for key in pics[done]:
                    small[key] = done.result()
            progress(min(i + 1, steps), steps, 'making the LODs')
    for key, (_, w, h, nw, nh) in small.items():
        log(f'  {Path(jobs[key][1]).name if not glb else doc["images"][key].get("name", key)}: {w}x{h} -> {nw}x{nh}')
    for n, out in enumerate(outs):
        level = {name: lods[name][n] for name in objects}
        if glb:
            write_glb(out, level, names, materials, (doc, buffers, folder), {i: s[0] for i, s in small.items()})
        else:
            write_obj(out, level, names, mtls[n].name, materials)
            source_mtl = '\n'.join((folder / lib).read_text(encoding='utf-8', errors='replace')
                                   for lib in re.findall(r'^mtllib\s+(.+?)\s*$', text, re.M) if (folder / lib).exists())
            up = Path('..') / livery.name if livery.parent == folder.parent else livery
            write_mtl(mtls[n], source_mtl, materials,
                      {key: (up / Path(jobs[key][1]).name).as_posix() for key in jobs})
        log(f'{out.name}: {len(level)} parts, {_count(objects)} -> {_count(level)} triangles')
    kept = sorted(used - set(materials))
    log(f'new materials: {", ".join(sorted(materials.values())) or "none"}' +
        (f'; the game\'s own keep their names: {", ".join(kept)}' if kept else ''))
    return outs + mtls + ([] if glb else sorted({d for _, d in jobs.values()}))
