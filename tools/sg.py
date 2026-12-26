"""F1 Championship Edition scene graphs (.sg): cars, helmets, drivers, garage models.

  python -I tools/sg.py tree <file.sg>                 node tree, meshes (vertex/triangle counts, material), materials
  python -I tools/sg.py obj <file.sg> <out.obj> [--only lod0,suspensionskinsfl]
                                                       Wavefront OBJ + MTL for Blender (one object per mesh node,
                                                       named by its node path, world transforms applied); embedded
                                                       textures written as DDS next to the .obj, used by the MTL.
                                                       --only keeps the meshes under the named nodes
  python -I tools/sg.py gltf <file.sg> <out.glb> [--only lod0]
                                                       glTF binary for Blender, like obj but with both UV sets
                                                       (UVMap = paint, UVMap.001 = decal sheet) and the textures
                                                       as upright PNGs next to it; the decal sheet of each
                                                       material is named in its extras (f1ce_decals): run
                                                       tools/blender_decals.py in Blender to layer it on the paint
  python -I tools/sg.py gltfimport <file.sg> <edited.glb> <out.sg> [--ref <exported.sg>]
                                                       as objimport, from a glTF exported by Blender: the decal
                                                       UVs (second UV map) are imported too
  python -I tools/sg.py objimport <file.sg> <edited.obj> <out.sg> [--ref <exported.sg>]
                                                       replace the geometry of the meshes named in the OBJ (as obj
                                                       writes them; any vertex/triangle count, new UVs); decal UVs
                                                       (uv1) and occlusion come from the nearest original vertex,
                                                       tangents are computed. Skinned parts with many bones: no.
                                                       Faces given another of the model's materials become a new
                                                       <node>_subNN child mesh; objects with new names become new
                                                       mesh nodes (see import_meshes); materials the model does
                                                       not have (made in Blender: base colour PNG texture or
                                                       colour, alpha) become new materials (add_new_materials)
                                                       --ref: the OBJ was exported from another model with the same
                                                       parts (CarParts.sg for the garage <Team>06_fe.sg): its node
                                                       transforms place the geometry
                                                       --remove-missing [lod0,...]: the parts the file was exported
                                                       with (under these nodes, else all) that it no longer has
                                                       become empty placeholders (deleted bolts and details vanish)
  python -I tools/sg.py textures <file.sg> <outdir>    embedded GTF textures, under their original paths
  python -I tools/sg.py settex <file.sg> <texture> <new.png|.dds|.gtf> [<texture> <file> ...] <out.sg>
                                                       replace embedded textures (by node name, path or file name,
                                                       e.g. ferrari06_cb); DDS (DXT1/3/5 or BGRA) or PNG of any size

Format (big endian, no alignment):
  string   u32 length, chars, u32 hash (name_hash: CRC-32 without the final xor, case kept)
  matrix   12 floats: 3x3 rotation/scale rows, then translation (row vectors: p' = p * M + T)
  file     u16 1, u16 0x14, root (a Transform without its type string), then the resources (materials, textures)
  node     string type, then by type:
    Transform  string name, matrix, u16 1, u16 flags, u32 child count, children
    Mesh       u16 1, u16 3, <Transform body>, 42 bytes (... u32 index count, u16 primitive 4 = triangles),
               string material, 6 floats (bounds), u32 bone count, bones {string name, 16 floats bind matrix},
               u32 0, u32 n, n bytes image, u32 0
    Camera     u16 1, u16 0, u16 1, u16 0, <Transform body>, 24 bytes        Light   the same, 56 bytes
  mesh image (pointers are image offsets, listed in a relocation table {u32 count, count x u32} at the image end)
    +0x00 u32 size (relocation table not included)    +0x2a u16 batch count    +0x2c ptr vertex format
    +0x30 ptr table of batch pointers (meshes over 64k vertices or skinned with many bones are split in batches)
    batch +0x0 u16 stream count, u16 ?, u16 vertex count, u16 triangle count
          +0xc ptr stream table {u32 ptr data, u32 -1} per stream     +0x10 ptr u16 indices (triangle list)
    vertex format +0x2c ptr attributes, +0x31 u8 attribute count; attribute = {u32 name hash, u8 0xF0 | stream,
    u8 stride, u8 count << 4 | type (2 float, 3 half), u8 offset}
  The scene tree holds Transform and Mesh nodes (Camera and Light in some exported scenes); materials (UberShader),
  their ShaderObjects and the Texture nodes (original path + a complete GTF file) follow the tree.
"""
import json
import math
import os
import re
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import gtf  # noqa: E402

# vertex attribute name hashes (identified from the data: value ranges and component counts)
ATTR_NAMES = {0x6DAE4277: 'position', 0x5C8364F9: 'uv0', 0x2B84546F: 'uv1', 0xBB3C4621: 'normal',
              0x1D8C6B74: 'tangent', 0xB16BA86F: 'occlusion'}   # occlusion: baked grey (0.1-1) vertex colour


# node types made of u16 1, u16 0, u16 1, u16 0, <Transform body> and a fixed-size tail (camera: near/far planes ...; light: colours)
NODE_TAIL = {'Camera': 24, 'Light': 56}


class Reader:
    def __init__(self, data: bytes, pos=0):
        self.d = data
        self.p = pos

    def u8(self):
        v = self.d[self.p]; self.p += 1; return v

    def u16(self):
        v = struct.unpack_from('>H', self.d, self.p)[0]; self.p += 2; return v

    def u32(self):
        v = struct.unpack_from('>I', self.d, self.p)[0]; self.p += 4; return v

    def f32s(self, n):
        v = struct.unpack_from(f'>{n}f', self.d, self.p); self.p += 4 * n; return v

    def bytes(self, n):
        v = self.d[self.p:self.p + n]; self.p += n; return v

    def string(self):
        n = self.u32()
        if n > 4096:
            raise ValueError(f'bad string length {n} at {self.p - 4:#x}')
        s = self.bytes(n).decode('latin1')
        self.u32()      # hash (name_hash)
        return s


def name_hash(s):
    """The u32 after a string: CRC-32 without the final xor, case kept ('Mesh' -> 0xbea26a97)."""
    return zlib.crc32(s.encode('latin1')) ^ 0xFFFFFFFF


def pack_string(s):
    b = s.encode('latin1')
    return struct.pack('>I', len(b)) + b + struct.pack('>I', name_hash(s))


class Node:
    def __init__(self, kind, name, matrix, flags, offset):
        self.kind, self.name, self.matrix, self.flags, self.offset = kind, name, matrix, flags, offset
        self.children = []
        self.mesh = None


class Mesh:
    """Decoded geometry of one Mesh node: per-vertex attribute lists and the triangle list, all batches joined
    (self.batches = (first vertex, vertex count, first triangle, triangle count) per batch)."""

    def __init__(self, material, header, bounds, image):
        self.material = material
        self.header = header
        self.bounds = bounds
        self.image = image
        img = image
        rd = lambda o: struct.unpack_from('>I', img, o)[0]
        fmt = rd(0x2C)
        attrs, nattr = rd(fmt + 0x2C), img[fmt + 0x31]
        layout = []
        for i in range(nattr):
            h, sel, stride, ty, off = struct.unpack_from('>IBBBB', img, attrs + 8 * i)
            layout.append((ATTR_NAMES.get(h, f'attr_{h:08x}'), sel, stride, ty, off))
        self.layout = layout
        self.skinned = any(sel & 0xF0 != 0xF0 for _, sel, *_ in layout)
        self.attrs = {name: [] for name, *_ in layout}
        self.tris, self.batches = [], []
        self.nverts = self.ntris = 0
        nbatches = struct.unpack_from('>H', img, 0x2A)[0]
        for b in range(nbatches):
            bh = rd(rd(0x30) + 4 * b)
            nstreams, _, nv, nt = struct.unpack_from('>HHHH', img, bh)
            streams = [rd(rd(bh + 0xC) + 8 * i) for i in range(nstreams)]
            for name, sel, stride, ty, off in layout:
                # 0xF0 | n = stream n; skinned meshes mark the attributes the skinning transforms (1 position,
                # 2 normal, 3 ...) instead, all interleaved in stream 0
                stream = streams[sel & 15] if sel & 0xF0 == 0xF0 else streams[0]
                vals = self._read(stream, stride, ty >> 4, ty & 15, off, nv)
                if vals is None:
                    self.attrs[name] = None
                elif self.attrs[name] is not None:
                    self.attrs[name] += vals
            idx = struct.unpack_from(f'>{3 * nt}H', img, rd(bh + 0x10))
            base = self.nverts
            self.tris += [(idx[i] + base, idx[i + 1] + base, idx[i + 2] + base) for i in range(0, len(idx), 3)]
            self.batches.append((base, nv, self.ntris, nt))
            self.nverts += nv
            self.ntris += nt

    def _read(self, base, stride, count, ty, off, n):
        code = {2: 'f', 3: 'e', 1: 'B', 4: 'h', 5: 'H'}.get(ty)
        if code is None:
            return None
        return [struct.unpack_from(f'>{count}{code}', self.image, base + v * stride + off) for v in range(n)]


class Material:
    def __init__(self, name, offset):
        self.name, self.offset = name, offset
        self.samplers = {}      # slot (BaseColour, BaseColour2, Normal, Opacity, ...) -> texture node name


class Texture:
    def __init__(self, name, path, offset):
        self.name, self.path, self.offset = name, path, offset
        self.gtf = None         # gtf.Gtf when the node embeds the texture
        self.size_at = self.gtf_at = self.gtf_end = None


class SceneGraph:
    def __init__(self, data: bytes):
        self.data = data
        r = Reader(data)
        ver, _ = r.u16(), r.u16()
        if ver != 1:
            raise ValueError('not a scene graph')
        self.root = self._transform_body(r, 'Transform', 0)
        self.resources_at = r.p
        self.materials = self._find_materials()
        self.textures = self._find_textures()

    def _transform_body(self, r, kind, offset):
        name = r.string()
        m = r.f32s(12)
        _, flags = r.u16(), r.u16()
        count_at = r.p
        n = r.u32()
        node = Node(kind, name, m, flags, offset)
        for _ in range(n):
            node.children.append(self._node(r))
        node.count_at, node.children_end = count_at, r.p     # where a new child goes (a Mesh's geometry follows)
        return node

    def _node(self, r):
        at = r.p
        kind = r.string()
        if kind == 'Transform':
            return self._transform_body(r, kind, at)
        if kind == 'Mesh':
            r.u16(); r.u16()
            node = self._transform_body(r, kind, at)
            hdr_at = r.p
            header = r.bytes(42)
            if struct.unpack_from('>I', header, 28)[0] != 2:
                # 2 = prebuilt GPU image (every car, helmet, driver); the front-end avatar body (and the tracks?) use
                # another layout with an inline attribute list, not decoded yet
                raise ValueError(f'mesh {node.name} at {at:#x}: storage kind '
                                 f'{struct.unpack_from(">I", header, 28)[0]} not handled')
            material = r.string()
            bounds_at = r.p
            bounds = r.f32s(6)
            bones = [(r.string(), r.f32s(16)) for _ in range(r.u32())]
            r.u32()
            size_at = r.p
            n = r.u32()
            image = r.bytes(n)
            node.mesh_at = (hdr_at, bounds_at, size_at, r.p)      # for rewriting the geometry
            # morph targets (the front-end drivers' faces: LLipCornerPuller, ...): string name, u32 1, u32 attribute
            # hash (position), u32 n, n u32 vertex indices, u32 ?, n x 3 float offsets; kept as they are
            node.morphs = []
            for _ in range(r.u32()):
                name = r.string()
                r.u32(); r.u32()
                n = r.u32()
                node.morphs.append((name, n))
                r.bytes(16 * n + 4)
            try:
                node.mesh = Mesh(material, header, bounds, image)
                node.mesh.bones = bones
            except (struct.error, IndexError, KeyError) as e:
                print(f'warning: mesh {node.name} at {at:#x} not decoded ({e})', file=sys.stderr)
            return node
        if kind in NODE_TAIL:
            r.u16(); r.u16(); r.u16(); r.u16()
            node = self._transform_body(r, kind, at)
            node.extra = r.bytes(NODE_TAIL[kind])
            return node
        raise ValueError(f'node type {kind!r} at {at:#x} not handled')

    def _find_materials(self):
        """UberShader nodes: string 'UberShader', u16 1, u16 ?, string name, parameters. A sampler parameter is
        u32 length + texture node name, u32 length + "Sampler<Slot>Texture", u32 hash."""
        d = self.data
        starts = [self.resources_at + m.start() for m in
                  re.finditer(rb'\x00\x00\x00\x0aUberShader', d[self.resources_at:])]
        out = []
        for i, at in enumerate(starts):
            end = starts[i + 1] if i + 1 < len(starts) else len(d)
            r = Reader(d, at + 4 + 10 + 4)
            r.u16(); r.u16()
            mat = Material(r.string(), at)
            for m in re.finditer(rb'\x00\x00\x00[\x10-\x40](Sampler\w+?Texture)', d[at:end]):
                s = at + m.start()
                slot = m.group(1).decode()[7:-7]
                # the texture name ends right before it (u32 length, chars; neither string has a hash here)
                for ln in range(1, 64):
                    p = s - 4 - ln
                    if p >= 0 and struct.unpack_from('>I', d, p)[0] == ln:
                        mat.samplers.setdefault(slot, d[p + 4:p + 4 + ln].decode('latin1'))
                        break
            out.append(mat)
        return out

    def _find_textures(self):
        """Texture nodes: string 'Texture', u16 1, u16 1, string name, u32 length + path (no hash), u32 kind:
        0x25 = u32 size + a GTF file of that size follows, 6 = no data (placeholder)."""
        d = self.data
        out = []
        for m in re.finditer(rb'\x00\x00\x00\x07Texture', d[self.resources_at:]):
            at = self.resources_at + m.start()
            r = Reader(d, at + 4 + 7 + 4)
            try:
                r.u16(); r.u16()
                name = r.string()
                path = r.bytes(r.u32()).decode('latin1')
                kind = r.u32()
                tex = Texture(name, path, at)
                if kind == 0x25:
                    tex.size_at = r.p
                    n = r.u32()
                    tex.gtf_at, tex.gtf_end = r.p, r.p + n
                    tex.gtf = gtf.Gtf(d[r.p:r.p + n])
                out.append(tex)
            except (ValueError, struct.error, UnicodeDecodeError):
                continue
        return out

    def walk(self, node=None, parent=None, depth=0, path=()):
        """(node, world matrix, depth, names of the node's ancestors below the root) in file order."""
        node = node or self.root
        world = mat_mul(node.matrix, parent) if parent else node.matrix
        yield node, world, depth, path
        for c in node.children:
            yield from self.walk(c, world, depth + 1, path + (node.name,) if depth else path)


def mat_mul(a, b):
    """Row-vector affine matrices (12 floats: 3x3 then translation): a then b."""
    ra = [a[0:3], a[3:6], a[6:9]]
    rb = [b[0:3], b[3:6], b[6:9]]
    out = []
    for i in range(3):
        out += [sum(ra[i][k] * rb[k][j] for k in range(3)) for j in range(3)]
    t = a[9:12]
    out += [sum(t[k] * rb[k][j] for k in range(3)) + b[9 + j] for j in range(3)]
    return out


def xform(p, m):
    return [p[0] * m[0] + p[1] * m[3] + p[2] * m[6] + m[9],
            p[0] * m[1] + p[1] * m[4] + p[2] * m[7] + m[10],
            p[0] * m[2] + p[1] * m[5] + p[2] * m[8] + m[11]]


def xform_dir(n, m):
    v = [n[0] * m[0] + n[1] * m[3] + n[2] * m[6],
         n[0] * m[1] + n[1] * m[4] + n[2] * m[7],
         n[0] * m[2] + n[1] * m[5] + n[2] * m[8]]
    ln = math.sqrt(sum(c * c for c in v)) or 1.0
    return [c / ln for c in v]


def cmd_tree(sg):
    for node, world, depth, path in sg.walk():
        line ='  ' * depth + f'{node.kind} {node.name}'
        if node.mesh:
            m = node.mesh
            line += f'  [{m.nverts} verts, {m.ntris} tris, material {m.material}, attrs {",".join(m.attrs)}]'
        elif node.kind == 'Mesh':
            line += '  [not decoded]'
        print(line)
    print(f'\nmaterials ({len(sg.materials)}):')
    for m in sg.materials:
        print(f'  {m.name}: ' + ', '.join(f'{k}={v}' for k, v in m.samplers.items()))
    print(f'textures ({len(sg.textures)}):')
    for t in sg.textures:
        g = t.gtf
        print(f'  {t.name}: {t.path}  ' + (f'{g.kind} {g.w}x{g.h} mips {g.mips}' if g else '(not embedded)'))


def safe(s):
    return re.sub(r'[^\w.\-]', '_', s)


def cmd_textures(sg, outdir):
    out = Path(outdir)
    for t in sg.textures:
        if t.gtf:
            p = out / safe_path(t.path)
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(sg.data[t.gtf_at:t.gtf_end])
            print(p)


def safe_path(path):
    parts = [safe(x) for x in path.replace('\\', '/').split('/') if x not in ('', '.', '..')]
    return Path(*parts) if parts else Path('texture.gtf')


def cmd_obj(sg, out_obj, only=None):
    """only: node names; a mesh is exported when it or one of its ancestors has one of them (e.g. lod0)."""
    out_obj = Path(out_obj)
    tex_dir = out_obj.parent / (out_obj.stem + '_textures')
    mats = {m.name: m for m in sg.materials}
    lines = [f'# {sg.root.name} exported by tools/sg.py', f'mtllib {out_obj.stem}.mtl']
    vbase = tbase = nbase = 1
    used = {}
    for node, world, depth, path in sg.walk():
        m = node.mesh
        if not m or 'position' not in m.attrs:
            continue
        if only and not only.intersection(path + (node.name,)):
            continue
        # object name = node path below the root, so the parts of lod0, lod1, damage, ... stay apart in Blender
        lines.append(f'o {".".join(safe(n) for n in path + (node.name,))}')
        for p in m.attrs['position']:
            x, y, z = xform(p, world)
            lines.append(f'v {x:.6f} {y:.6f} {z:.6f}')
        # OBJ has one UV set: uv0 (base paint). Liveries also have uv1 for the decal sheet (BaseColour2)
        uv = m.attrs.get('uv0')
        if uv:
            lines += [f'vt {u:.6f} {1.0 - v:.6f}' for u, v in (t[:2] for t in uv)]
        nrm = m.attrs.get('normal')
        if nrm:
            for n in nrm:
                x, y, z = xform_dir(n, world)
                lines.append(f'vn {x:.5f} {y:.5f} {z:.5f}')
        mname = safe(m.material)
        used[mname] = m.material
        lines.append(f'usemtl {mname}')
        # v, vt and vn are numbered separately: meshes without UVs (windscreens) write no vt lines
        for tri in m.tris:
            lines.append('f ' + ' '.join(f'{k + vbase}/{k + tbase if uv else ""}/{k + nbase if nrm else ""}'
                                         .rstrip('/') for k in tri))
        vbase += m.nverts
        tbase += m.nverts if uv else 0
        nbase += m.nverts if nrm else 0
    out_obj.write_text('\n'.join(lines) + '\n', newline='\n')
    texs = {t.name: t for t in sg.textures}
    written = {}

    def tex_file(tname):
        t = texs.get(tname)
        if t is None or t.gtf is None:
            return None
        if t.path not in written:
            p = tex_dir / safe_path(t.path).with_suffix('.dds')
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(gtf.to_dds(t.gtf))
            written[t.path] = p.relative_to(out_obj.parent).as_posix()
        return written[t.path]

    mtl = []
    for mname, orig in used.items():
        mtl += [f'newmtl {mname}', 'Kd 0.8 0.8 0.8', 'Ks 0.2 0.2 0.2']
        smp = mats[orig].samplers if orig in mats else {}
        for slot, key in (('BaseColour', 'map_Kd'), ('Normal', 'map_Bump'), ('Opacity', 'map_d'),
                          ('SpecularIntensity', 'map_Ks'), ('EmissiveColour', 'map_Ke'), ('Reflectivity', 'map_refl')):
            f = tex_file(smp.get(slot))
            if f:
                mtl.append(f'{key} {f}')
        f = tex_file(smp.get('BaseColour2'))
        if f:
            mtl.append(f'# second colour layer (sponsor decals, second UV set, not in OBJ): {f}')
        mtl.append('')
    (out_obj.parent / (out_obj.stem + '.mtl')).write_text('\n'.join(mtl), newline='\n')
    print(f'{out_obj}: {vbase - 1} vertices, {len(used)} materials, {len(written)} textures')


def det3(m):
    return (m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
            m[2] * (m[3] * m[7] - m[4] * m[6]))


def skin_influences(img, bh, nv):
    """[(bone, weight)] of each vertex of a skinned batch (bone: index in the mesh's bones list), from its skinning
    block (the format the geometry job's op23 / op32 read, GEOMETRY_JOB.md). Block at batch +0x18: u16 groups (one
    per 4 vertices, + 1 for the end code), u16 bytes of shared bone halfwords, of per-vertex halfwords, of weights;
    u16 palette ranges, u16 0; ptr program (a code per group), ptr shared halfwords, ptr per-vertex halfwords, ptr
    weights, u32 0, ptr palette ((first bone, count) u16 pairs, joined: the batch's bones). Codes: 4 one shared bone;
    6 shared bones, each with a weight per vertex; 10 a bone per vertex (halfwords for vertices 1 0 3 2) with a weight
    per vertex, repeated; 2 the same without weights; 0 the previous group's bones; 8 the end. A bone halfword is the
    palette index * 0x30 (a 3x4 matrix), bit 2 set: another bone follows (code 10: vertex 2's halfword). Weights are
    bytes / 255, a vertex's adding up to 255."""
    rd = lambda o: struct.unpack_from('>I', img, o)[0]  # noqa: E731
    S = rd(bh + 0x18)
    groups = struct.unpack_from('>H', img, S)[0]
    nranges = struct.unpack_from('>H', img, S + 8)[0]
    prog, shared, per, weights = struct.unpack_from('>4I', img, S + 0xC)
    pal_at = rd(S + 0x20)
    palette = [first + k for i in range(nranges) for first, n in [struct.unpack_from('>HH', img, pal_at + 4 * i)]
               for k in range(n)]
    half = lambda at, i: struct.unpack_from('>H', img, at + 2 * i)[0]  # noqa: E731
    bone = lambda h: palette[h // 0x30]  # noqa: E731
    si = pi = wi = 0
    out, prev = [], [[] for _ in range(4)]
    for g in range(groups):
        code = img[prog + g]
        if code in (8, 12, 14):
            break
        cur = [[] for _ in range(4)]
        if code == 4:
            h = half(shared, si)
            si += 1
            for v in range(4):
                cur[v].append((bone(h), 1.0))
        elif code == 6:
            while True:
                h = half(shared, si)
                si += 1
                w = img[weights + wi:weights + wi + 4]
                wi += 4
                for v in range(4):
                    cur[v].append((bone(h), w[v] / 255))
                if not h & 4:
                    break
        elif code in (10, 2):
            while True:
                hs = [half(per, pi + k) for k in range(4)]
                pi += 4
                w = img[weights + wi:weights + wi + 4] if code == 10 else bytes([255] * 4)
                wi += 4 if code == 10 else 0
                for k, v in enumerate((1, 0, 3, 2)):
                    cur[v].append((bone(hs[k]), w[v] / 255))
                if code == 2 or not hs[2] & 4:     # (vertex 2's halfword: the third one)
                    break
        elif code == 0:
            cur = prev
        else:
            raise ValueError(f'skinning code {code} not handled')
        out += cur
        prev = cur
    return out[:nv]


def posed(sg):
    """{id(mesh node): (positions, normals)} in the scene's space with every skinned mesh skinned to the scene's own
    skeleton in its rest pose (the in-car driver files carry the seated skeleton: Body.sg, helmets on 'neck',
    steering wheels on 'wheel'); unskinned meshes by their node's world transform."""
    world, homes = {}, {}

    def walk(n, w):
        w = mat_mul(n.matrix, w)
        world[n.name] = w
        homes[id(n)] = w
        for c in n.children:
            walk(c, w)
    walk(sg.root, [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0])
    out = {}
    for node in mesh_nodes(sg.root):
        m = node.mesh
        P, N = m.attrs.get('position'), m.attrs.get('normal') or []
        if not P:
            continue
        if not (m.skinned and m.bones):
            w = homes[id(node)]
            out[id(node)] = ([xform(p, w) for p in P], [xform_dir(n, w) for n in N])
            continue
        mats = []
        for name, ib in m.bones:     # the node's place, bind -> bone (4x4, row vectors), the bone in the skeleton
            mats.append(mat_mul(homes[id(node)], mat_mul(list(ib[0:3]) + list(ib[4:7]) + list(ib[8:11]) +
                                                         list(ib[12:15]),
                                                         world.get(name, [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0]))))
        rd = lambda o: struct.unpack_from('>I', m.image, o)[0]  # noqa: E731
        pos, nrm = [], []
        for b, (first, nv, _, _) in enumerate(m.batches):
            inf = skin_influences(m.image, rd(rd(0x30) + 4 * b), nv)
            for v in range(nv):
                blend = [0.0] * 12
                for bi, w in inf[v] if v < len(inf) else [(0, 1.0)]:
                    for k in range(12):
                        blend[k] += w * mats[bi][k]
                pos.append(xform(P[first + v], blend))
                if N:
                    nrm.append(xform_dir(N[first + v], blend))
        out[id(node)] = (pos, nrm)
    return out


def mesh_nodes(node):
    if node.mesh:
        yield node
    for c in node.children:
        yield from mesh_nodes(c)


def cmd_gltf(sg, out_glb, only=None, texture_file=None, pose=False):
    """glTF 2.0 binary: the scene tree below the root (node names and local matrices; with only, the branches that
    lead to the exported meshes), a mesh per mesh node, TEXCOORD_0 = uv0 (paint), TEXCOORD_1 = uv1 (decal sheet),
    the textures as upright PNG files (glTF v = 1 - v).
    Materials: BaseColour as the base colour texture; the decal sheet (BaseColour2) has no glTF slot, so it is
    named in the material's extras (f1ce_decals: PNG path relative to the .glb, f1ce_base: the paint's), which
    Blender keeps as custom properties for tools/blender_decals.py.
    texture_file: optional function(Texture) -> Path of a shared or existing PNG to use (written only when missing),
    or None for the default <out>_textures/<original path>.png (always written).
    pose: the meshes skinned to the file's own skeleton (posed()), one root node each with no transform (the in-car
    driver seated, for the Content Manager's driver position preview)."""
    out_glb = Path(out_glb)
    poses = posed(sg) if pose else {}
    tex_dir = out_glb.parent / (out_glb.stem + '_textures')
    mats = {m.name: m for m in sg.materials}
    texs = {t.name: t for t in sg.textures}
    blob = bytearray()
    views, accessors, images, textures, materials, meshes, nodes = [], [], [], [], [], [], []
    pngs, gl_tex, mat_index = {}, {}, {}

    def add(fmt, values, count, typ, target, minmax=False):
        blob.extend(bytes(-len(blob) % 4))
        data = struct.pack(f'<{len(values)}{fmt}', *values)
        views.append({'buffer': 0, 'byteOffset': len(blob), 'byteLength': len(data), 'target': target})
        blob.extend(data)
        acc = {'bufferView': len(views) - 1, 'componentType': {'f': 5126, 'H': 5123, 'I': 5125}[fmt],
               'count': count, 'type': typ}
        if minmax:
            n = len(values) // count
            acc['min'] = [min(values[i::n]) for i in range(n)]
            acc['max'] = [max(values[i::n]) for i in range(n)]
        accessors.append(acc)
        return len(accessors) - 1

    def png(tname):
        """The PNG of a texture node (relative URI), written on first use; None when not embedded/decodable and
        texture_file has no existing PNG for it (the wheels name their swapped textures without embedding them)."""
        t = texs.get(tname)
        if t is None or (t.gtf is not None and t.gtf.cube):
            return None
        if t.path not in pngs:
            f = texture_file(t) if texture_file else None
            if f is None or not Path(f).exists():
                if t.gtf is None:
                    pngs[t.path] = None
                    return None
                f = Path(f or tex_dir / safe_path(t.path).with_suffix('.png'))
                try:
                    w, h, px = gtf.decode_level(t.gtf)
                except (KeyError, ValueError, IndexError):
                    pngs[t.path] = None
                    return None
                f.parent.mkdir(parents=True, exist_ok=True)
                gtf.write_png(f, w, h, gtf.flip_rows(w, h, px))
            pngs[t.path] = os.path.relpath(f, out_glb.parent).replace('\\', '/')
        return pngs[t.path]

    def texture(uri):
        if uri not in gl_tex:
            images.append({'uri': uri, 'name': uri.split('/')[-1].rsplit('.', 1)[0]})
            textures.append({'source': len(images) - 1})
            gl_tex[uri] = len(textures) - 1
        return gl_tex[uri]

    def material(name):
        if name not in mat_index:
            smp = mats[name].samplers if name in mats else {}
            pbr = {'metallicFactor': 0.0, 'roughnessFactor': 0.5}
            mat = {'name': name, 'pbrMetallicRoughness': pbr, 'doubleSided': True}
            extras = {}
            base = png(smp.get('BaseColour'))
            if base:
                pbr['baseColorTexture'] = {'index': texture(base)}
                extras['f1ce_base'] = base
            if 'Opacity' in smp:
                mat['alphaMode'] = 'BLEND'
            decals = png(smp.get('BaseColour2'))
            if decals:
                extras['f1ce_decals'] = decals
            if extras:
                mat['extras'] = extras
            materials.append(mat)
            mat_index[name] = len(materials) - 1
        return mat_index[name]

    def exported(node, path):
        m = node.mesh
        return bool(m and 'position' in m.attrs and (not only or only.intersection(path + (node.name,))))

    def wanted(node, path):
        return exported(node, path) or any(wanted(c, path + (node.name,)) for c in node.children)

    nverts = 0

    def visit(node, path):
        """glTF node of a scene node below the root (its local matrix; glTF turns the triangles of mirrored nodes
        itself), with the wanted children; returns its index."""
        nonlocal nverts
        gl = {'name': safe(node.name)}
        mx = node.matrix
        if list(mx) != [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0] and not pose:
            gl['matrix'] = [mx[0], mx[1], mx[2], 0, mx[3], mx[4], mx[5], 0, mx[6], mx[7], mx[8], 0,
                            mx[9], mx[10], mx[11], 1]
        if exported(node, path):
            m = node.mesh
            n = m.nverts
            P, N = poses[id(node)] if pose else (m.attrs['position'], m.attrs.get('normal'))
            attrs = {'POSITION': add('f', [c for p in P for c in p[:3]], n, 'VEC3', 34962, minmax=True)}
            if N:
                attrs['NORMAL'] = add('f', [c for v in N for c in _norm(v[:3])], n, 'VEC3', 34962)
            for k, uv in enumerate((m.attrs.get('uv0'), m.attrs.get('uv1'))):
                if uv:
                    attrs[f'TEXCOORD_{k}'] = add('f', [c for t in uv for c in (t[0], 1.0 - t[1])], n, 'VEC2', 34962)
            flat = [k for t in m.tris for k in t]
            prim = {'attributes': attrs, 'material': material(m.material), 'mode': 4,
                    'indices': add('H' if n <= 0xFFFF else 'I', flat, len(flat), 'SCALAR', 34963)}
            meshes.append({'name': gl['name'], 'primitives': [prim]})
            gl['mesh'] = len(meshes) - 1
            nverts += n
        nodes.append(gl)
        at = len(nodes) - 1
        if pose:
            return at
        kids = [visit(c, path + (node.name,)) for c in node.children if wanted(c, path + (node.name,))]
        if kids:
            gl['children'] = kids
        return at

    if pose:
        roots = [visit(n, ()) for n in mesh_nodes(sg.root) if id(n) in poses and exported(n, ())]
    else:
        roots = [visit(c, ()) for c in sg.root.children if wanted(c, ())]
    doc = {'asset': {'version': '2.0', 'generator': 'F1 CE tools/sg.py'}, 'scene': 0,
           'scenes': [{'name': sg.root.name, 'nodes': roots}], 'nodes': nodes, 'meshes': meshes,
           'materials': materials, 'textures': textures, 'images': images, 'samplers': [],
           'accessors': accessors, 'bufferViews': views, 'buffers': [{'byteLength': len(blob)}]}
    doc = {k: v for k, v in doc.items() if v != []}
    js = json.dumps(doc, separators=(',', ':')).encode()
    js += b' ' * (-len(js) % 4)
    blob.extend(bytes(-len(blob) % 4))
    out_glb.write_bytes(struct.pack('<4sII', b'glTF', 2, 12 + 8 + len(js) + 8 + len(blob)) +
                        struct.pack('<I4s', len(js), b'JSON') + js + struct.pack('<I4s', len(blob), b'BIN\0') + blob)
    print(f'{out_glb}: {nverts} vertices, {len(materials)} materials, {len(images)} textures')


def find_texture(sg, key):
    """A Texture node by node name (file195), path (textures/ferrari06_cb.gtf) or file name (ferrari06_cb)."""
    k = key.replace('\\', '/').lower()
    for t in sg.textures:
        p = t.path.replace('\\', '/').lower()
        if k in (t.name.lower(), p, p.split('/')[-1], p.split('/')[-1].rsplit('.', 1)[0]):
            return t
    raise ValueError(f'no texture {key!r}; textures: ' + ', '.join(f'{t.name} ({t.path})' for t in sg.textures))


def replace_textures(data: bytes, changes) -> bytes:
    """New .sg bytes with embedded textures replaced: changes = [(key, new GTF bytes)]. Any size or format:
    the Texture node's size field is rewritten and the rest of the file moves (nothing in it holds file offsets)."""
    sg = SceneGraph(data)
    edits = []
    for key, new in changes:
        t = find_texture(sg, key)
        if t.gtf is None:
            raise ValueError(f'texture {key!r} is not embedded in this model ({t.path})')
        gtf.Gtf(new)        # validates
        edits.append((t.size_at, t.gtf_end, struct.pack('>I', len(new)) + new))
    out = bytearray()
    pos = 0
    for start, end, repl in sorted(edits):
        out += data[pos:start] + repl
        pos = end
    out += data[pos:]
    return bytes(out)


REFLECTION_SLOTS = {'BaseColour', 'BaseColour2', 'Reflectivity'}


def resource_layout(sg):
    """Where the resource lists of a scene graph are: {'nmat_at', 'materials': [(Material, start, end)], 'ntex_at',
    'textures': [(name, start, end)], 'nshader_at', 'shaders': [(name, start, end)]}. Each list is a u32 count and
    its nodes, back to back; the file ends with zero padding after the last shader object.
      Texture       string type, u16 1, u16 1, string name, u32 length + path, u32 kind (0x25 / 0x21: u32 size,
                    GTF; 6: nothing)
      ShaderObject  string type, u16 1, u16 0, string name, twice {u32 length + program name, 16 bytes, u32 size,
                    compiled program of that size} (vertex program, fragment program)"""
    d = sg.data
    mats = sorted(sg.materials, key=lambda m: m.offset)
    r = Reader(d, sg.resources_at)
    if r.u32() != len(mats):
        raise ValueError('material list not understood')
    ntex_at = d.index(b'\x00\x00\x00\x07Texture', mats[-1].offset) - 4 if mats else r.p
    out = {'nmat_at': sg.resources_at, 'ntex_at': ntex_at, 'textures': [], 'shaders': [],
           'materials': [(m, m.offset, (mats[i + 1].offset if i + 1 < len(mats) else ntex_at))
                         for i, m in enumerate(mats)]}
    r = Reader(d, ntex_at)
    for _ in range(r.u32()):
        at = r.p
        if r.string() != 'Texture':
            raise ValueError(f'texture list not understood at {at:#x}')
        r.u16(); r.u16()
        name = r.string()
        r.bytes(r.u32())
        kind = r.u32()
        if kind in (0x21, 0x25):        # 0x21 (some garage textures): also u32 size + GTF
            r.bytes(r.u32())
        elif kind != 6:
            raise ValueError(f'texture {name}: kind {kind:#x} not handled')
        out['textures'].append((name, at, r.p))
    out['nshader_at'] = r.p
    for _ in range(r.u32()):
        at = r.p
        if r.string() != 'ShaderObject':
            raise ValueError(f'shader list not understood at {at:#x}')
        r.u16(); r.u16()
        name = r.string()
        for _ in range(2):
            r.bytes(r.u32() + 16)
            r.bytes(r.u32())
        out['shaders'].append((name, at, r.p))
    return out


def reflection_donor(sg):
    """The material of a model with a base paint, a decal sheet and a reflection mask (the LOD livery of the 2006
    cars), whose shaders a livery without a mask can borrow; None if it has none."""
    return next((m for m in sg.materials if set(m.samplers) == REFLECTION_SLOTS), None)


def add_reflection_map(data: bytes, material, tex_name, tex_path, new_gtf: bytes, donor: bytes = None) -> bytes:
    """New .sg bytes where `material` (a paint + decal sheet livery with one constant reflectivity, e.g. the
    Ferrari's carshader) reads a reflection mask texture: a new Texture node (tex_name, tex_path, new_gtf) and the
    material rebuilt from the model's own paint + decals + mask material (reflection_donor), which uses other
    compiled shaders (one more sampler, no reflectivity constant). Its own textures and constants are kept. A model
    without such a material (the garage models) takes it and its shader objects from `donor` (the race model)."""
    sg = SceneGraph(data)
    lay = resource_layout(sg)
    target = next((m for m in lay['materials'] if m[0].name == material), None)
    if target is None or set(target[0].samplers) != {'BaseColour', 'BaseColour2'}:
        raise ValueError(f'{material}: not a paint + decal sheet material without a reflection mask')
    src = sg if reflection_donor(sg) else SceneGraph(donor) if donor else None
    dm = src and reflection_donor(src)
    if dm is None:
        raise ValueError(f'{material}: no paint + decals + mask material to take the shaders from')
    src_lay = resource_layout(src) if src is not sg else lay
    block = _material_block(src, src_lay, dm, material, {
        dm.samplers['BaseColour']: target[0].samplers['BaseColour'],
        dm.samplers['BaseColour2']: target[0].samplers['BaseColour2'], dm.samplers['Reflectivity']: tex_name})
    mine = data[target[1]:target[2]]
    # its constants (16 bytes after each name) except the reflectivity, which the mask replaces; the constant
    # table at the end (fixed size, 0xa4 bytes) likewise, but with the donor's reflectivity and mask flag
    for mm in re.finditer(rb'\x00\x00\x00([\x10-\x30])Constant', mine):
        name = mine[mm.start():mm.start() + 4 + mm.group(1)[0]]
        if name[4:] == b'ConstantReflectivity':
            continue
        at = block.find(name)
        if at >= 0:
            block[at + len(name):at + len(name) + 16] = mine[mm.start() + len(name):mm.start() + len(name) + 16]
    tail, dtail = bytearray(mine[-0xA4:]), block[-0xA4:]
    tail[0:4], tail[0x80:0x84] = dtail[0:4], dtail[0x80:0x84]
    block[-0xA4:] = tail
    return _with_material(data, lay, src, src_lay, block, [(tex_name, tex_path, new_gtf)], (target[1], target[2]))


def _material_block(src, src_lay, donor, name, names):
    """The block of material `donor` (of the scene graph src) renamed `name`, its texture names {old: new} replaced
    (as u32 length + chars, and their hashes, which follow the sampler name and the names in the texture table near
    the end of the block)."""
    _, ds, de = next(m for m in src_lay['materials'] if m[0] is donor)
    block = bytearray(src.data[ds:de])
    nm = pack_string(donor.name)
    block[block.index(nm):block.index(nm) + len(nm)] = pack_string(name)
    subs = {}
    for old, new in names.items():
        o, n = old.encode('latin1'), new.encode('latin1')
        subs[struct.pack('>I', len(o)) + o] = struct.pack('>I', len(n)) + n
        subs[struct.pack('>I', name_hash(old))] = struct.pack('>I', name_hash(new))
    pat = re.compile(b'|'.join(re.escape(k) for k in sorted(subs, key=len, reverse=True)))
    return bytearray(pat.sub(lambda mm: subs[mm.group(0)], bytes(block)))


def _with_material(data, lay, src, src_lay, block, textures, replace=None):
    """data with a material block (in place of the span `replace` of a material, else after the last material), new
    embedded Texture nodes [(name, path, GTF bytes)] after the others, and the shader objects the block names that
    data lacks (from the scene graph src)."""
    have = {name for name, _, _ in lay['textures']}
    ty = lay['textures'][0][1]
    head = data[ty:ty + 4 + 7 + 4 + 4]      # string 'Texture' + u16 1, u16 1
    tex = b''
    for name, path, new in textures:
        if name in have:
            raise ValueError(f'{name}: this model already has a texture of that name')
        gtf.Gtf(new)        # validates
        p = path.encode('latin1')
        tex += head + pack_string(name) + struct.pack('>I', len(p)) + p + struct.pack('>II', 0x25, len(new)) + new
    have = {name for name, _, _ in lay['shaders']}
    missing = [(s, e) for name, s, e in src_lay['shaders'] if name not in have and pack_string(name) in block]
    shaders_end = lay['shaders'][-1][2] if lay['shaders'] else lay['nshader_at'] + 4
    textures_end = lay['textures'][-1][2]
    edits = [(lay['ntex_at'], lay['ntex_at'] + 4, struct.pack('>I', len(lay['textures']) + len(textures))),
             (textures_end, textures_end, tex),
             (lay['nshader_at'], lay['nshader_at'] + 4, struct.pack('>I', len(lay['shaders']) + len(missing))),
             (shaders_end, shaders_end, b''.join(src.data[s:e] for s, e in missing))]
    if replace:
        edits.append((replace[0], replace[1], bytes(block)))
    else:       # after the last material, before the texture count
        edits += [(lay['nmat_at'], lay['nmat_at'] + 4, struct.pack('>I', len(lay['materials']) + 1)),
                  (lay['ntex_at'], lay['ntex_at'], bytes(block))]
    out, pos = bytearray(), 0
    for start, end, repl in sorted(edits, key=lambda e: (e[0], e[1])):
        out += data[pos:start] + repl
        pos = end
    out += data[pos:]
    return bytes(out)


def material_donor(sg, alpha):
    """A material of a model that a new material can be made from: the colour + specular map of the common parts
    (BaseColour and SpecularIntensity samplers: common = common06_ca + common06_s), else a plain colour texture (one
    BaseColour sampler), or with alpha one whose texture is also its Opacity (floating decals, driverswap); only
    materials an unskinned mesh uses (it gives the vertex format). None when the model has none (some classic
    cars)."""
    used = {n.mesh.material for n, _, _, _ in sg.walk()
            if n.mesh and not n.mesh.skinned and 'position' in n.mesh.attrs}
    if alpha:
        cands = [m for m in sg.materials if set(m.samplers) == {'BaseColour', 'Opacity'} and
                 m.samplers['BaseColour'] == m.samplers['Opacity'] and m.name in used]
        return next((m for m in cands if 'float' in m.name), cands[0] if cands else None)
    tex = {t.name: t.path.lower() for t in sg.textures}
    for slots in ({'BaseColour', 'SpecularIntensity'}, {'BaseColour'}):
        cands = [m for m in sg.materials if set(m.samplers) == slots and m.name in used]
        if cands:
            return next((m for m in cands if 'common06' in tex.get(m.samplers['BaseColour'], '')), cands[0])
    return None


def add_material(data: bytes, name, alpha, tex_name, tex_path, new_gtf: bytes, donor: bytes = None,
                 extra=None) -> bytes:
    """New .sg bytes with a new material `name` drawing the texture new_gtf (a new Texture node tex_name, tex_path)
    with the model's uv0: a copy of a material (its constants and compiled shaders) with the textures swapped.
    Opaque: the car's reflective paint (reflection_donor: colour, decal sheet, reflection map, the way the
    bodywork shines and reflects the scene) when `extra` gives those textures, else material_donor's; with alpha
    material_donor's. extra = {sampler slot: (texture name, path, GTF bytes)} for the donor's other slots
    (BaseColour2, Reflectivity, SpecularIntensity; the slots it lacks are not used). A model without the material
    takes it and its shader objects from `donor` (the race model, for the garage model)."""
    sg = SceneGraph(data)
    if any(m.name == name for m in sg.materials):
        raise ValueError(f'{name}: this model already has a material of that name')
    lay = resource_layout(sg)
    extra = extra or {}
    dsg = SceneGraph(donor) if donor else None
    src = dm = None
    if not alpha and {'BaseColour2', 'Reflectivity'} <= set(extra):
        for cand in (sg, dsg):
            if cand is not None and reflection_donor(cand):
                src, dm = cand, reflection_donor(cand)
                break
    if dm is None:
        src = sg if material_donor(sg, alpha) else dsg
        dm = src and material_donor(src, alpha)
    if dm is None:
        raise ValueError(f'{name}: no material to make it from in this model')
    src_lay = resource_layout(src) if src is not sg else lay
    names, textures = {dm.samplers['BaseColour']: tex_name}, [(tex_name, tex_path, new_gtf)]
    for slot, tex in extra.items():
        if slot in dm.samplers and slot != 'BaseColour':
            names[dm.samplers[slot]] = tex[0]
            textures.append(tex)
    block = _material_block(src, src_lay, dm, name, names)
    return _with_material(data, lay, src, src_lay, block, textures)


def texture_from_file(path, like: gtf.Gtf, flip=False, limit=0):
    """GTF bytes from a .gtf, a .dds (any DXT1/3/5 or BGRA size/mips) or a .png (any size, encoded in the
    original's format with a new mip chain; flip: the PNG is upright, the game's textures are stored upside down;
    limit: a PNG is halved until no side is over it, gtf.shrink, a DDS loses the mip levels over it); the channel
    remap is taken from the original."""
    data = Path(path).read_bytes()
    if data[:4] == b'\x89PNG':
        w, h, px = gtf.shrink(*gtf.read_png(path), limit)
        return gtf.gtf_from_rgba(w, h, gtf.flip_rows(w, h, px) if flip else px, like)
    if data[:4] == b'DDS ':
        return gtf.build_from_dds(data, like.remap, limit)
    gtf.Gtf(data)
    return data


# ---------------------------------------------------------------------------------------------------- OBJ import
# A batch's vertices and indices must fit the budget of the game's biggest batches (77824 bytes, 1728 vertices),
# probably the SPU buffer the meshes are processed in. Dense batches fault the game at race load far below that
# (2026-12-05, Renault06: 1700 vertices with 1992-2369 triangles -> memcpy from 0x20 in 0x48b3e4; 1502 / 1795 and
# 1444 / 2080 load; the densest originals: 1400-1430 vertices, 2048-2165 triangles), so batches stay inside that.
BATCH_BYTES, BATCH_VERTS, BATCH_TRIS = 0x12000, 1400, 2048


def parse_obj(text):
    """{object name: [face = [(v, vt, vn) zero-based or None]]}, positions, uvs, normals, {object name: [material
    of each face (usemtl, None before the first)]}."""
    v, vt, vn, objects, mats = [], [], [], {}, {}
    cur = mtl = None
    have_o = any(line.startswith('o ') for line in text.splitlines())
    for line in text.splitlines():
        if line.startswith('v '):
            v.append(tuple(float(x) for x in line.split()[1:4]))
        elif line.startswith('vt '):
            p = line.split()
            vt.append((float(p[1]), float(p[2]) if len(p) > 2 else 0.0))
        elif line.startswith('vn '):
            vn.append(tuple(float(x) for x in line.split()[1:4]))
        elif line.startswith('o ') or (line.startswith('g ') and not have_o):
            cur = line[2:].strip()
        elif line.startswith('usemtl '):
            mtl = line[7:].strip()
            if mtl == '(null)':     # Blender: faces without a material
                mtl = None
        elif line.startswith('f '):
            face = []
            for tok in line.split()[1:]:
                a = (tok.split('/') + ['', ''])[:3]
                fix = lambda s, n: None if not s else (int(s) - 1 if int(s) > 0 else n + int(s))  # noqa: E731
                face.append((fix(a[0], len(v)), fix(a[1], len(vt)), fix(a[2], len(vn))))
            objects.setdefault(cur, []).append(face)
            mats.setdefault(cur, []).append(mtl)
    return objects, v, vt, vn, mats


def mat_inverse(m):
    a = [m[0:3], m[3:6], m[6:9]]
    det = (a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
           a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]))
    inv = [[(a[(j + 1) % 3][(i + 1) % 3] * a[(j + 2) % 3][(i + 2) % 3] -
             a[(j + 1) % 3][(i + 2) % 3] * a[(j + 2) % 3][(i + 1) % 3]) / det for j in range(3)] for i in range(3)]
    flat = inv[0] + inv[1] + inv[2]
    t = m[9:12]
    return flat + [-sum(t[k] * inv[k][j] for k in range(3)) for j in range(3)]


def _norm(v):
    ln = math.sqrt(sum(c * c for c in v)) or 1.0
    return [c / ln for c in v]


class _Nearest:
    """Nearest original vertex (position; among coincident ones the closest uv0, normal and uv1 when known) for the
    attributes the file does not carry (uv1 in OBJ, occlusion)."""

    def __init__(self, pos, uv, nrm=None, uv1=None):
        self.pos, self.uv, self.nrm, self.uv1 = pos, uv, nrm, uv1
        mn = [min(p[i] for p in pos) for i in range(3)]
        mx = [max(p[i] for p in pos) for i in range(3)]
        self.cell = max(max(mx[i] - mn[i] for i in range(3)) / 24, 1e-4)
        self.grid = {}
        for i, p in enumerate(pos):
            self.grid.setdefault(self._key(p), []).append(i)
        self.lo = [min(k[i] for k in self.grid) for i in range(3)]
        self.hi = [max(k[i] for k in self.grid) for i in range(3)]

    def _key(self, p):
        return tuple(int(math.floor(c / self.cell)) for c in p)

    def _ring(self, k, r):
        """The vertices in the cells at Chebyshev distance r from cell k (the shell only, in dx, dy, dz order)."""
        get = self.grid.get
        if r == 0:
            return list(get(k, ()))
        out = []
        for dx in range(-r, r + 1):
            for dy in range(-r, r + 1):
                for dz in (range(-r, r + 1) if abs(dx) == r or abs(dy) == r else (-r, r)):
                    c = get((k[0] + dx, k[1] + dy, k[2] + dz))
                    if c:
                        out += c
        return out

    def find(self, p, uv, n=None, uv1=None):
        k = self._key(p)
        # no vertex is nearer than the occupied cells' box; geometry far from the original part (a new, bigger
        # shape) would walk thousands of empty cells per ring: once a shell has more cells than there are
        # vertices, comparing them all is cheaper
        r = max(0, max(max(self.lo[i] - k[i], k[i] - self.hi[i]) for i in range(3)))
        cands = None
        while (2 * r + 3) ** 3 - (2 * r + 1) ** 3 < len(self.pos):
            cands = self._ring(k, r)
            if cands:
                cands += self._ring(k, r + 1)      # a closer vertex can sit in the next ring of cells
                break
            r += 1
        if not cands:
            cands = range(len(self.pos))
        d2 = {i: sum((self.pos[i][j] - p[j]) ** 2 for j in range(3)) for i in cands}
        best = min(d2.values())
        same = [i for i in cands if d2[i] <= best + 1e-10]      # coincident vertices (UV seams): closest UV
        if len(same) == 1:
            return same[0]
        # UV seams and hard edges: same position, different uv0, normal or decal uv1; the distance itself decides
        # between vertices only microns apart with the same attributes (BMW steering wheel display)
        return min(same, key=lambda i: d2[i] +
                   (sum((self.uv[i][j] - uv[j]) ** 2 for j in range(2)) if self.uv and uv else 0) +
                   (sum((self.nrm[i][j] - n[j]) ** 2 for j in range(3)) if self.nrm and n else 0) +
                   (sum((self.uv1[i][j] - uv1[j]) ** 2 for j in range(2)) if self.uv1 and uv1 else 0))


def obj_meshes(text, upright=()):
    """{object name: (positions, uv0, uv1, normals, triangles, triangle materials)} of an OBJ: world space, game UVs
    (v down: 1 - v, as the exported OBJ's UVs on the upside-down DDS copies of the textures), no uv1; normals None
    when some corner has none; the material of each triangle (usemtl) or None. upright: the materials whose UVs
    were made on an upright picture of a texture the game stores upside down (one of the car's own materials given
    a PNG in the .mtl): their v is kept as it is."""
    objects, v, vt, vn, mats = parse_obj(text)
    out = {}
    for name, faces in objects.items():
        verts, index, tris, tri_mats = [], {}, [], []
        for face, mtl in zip(faces, mats[name]):
            ids = []
            keep = mtl in upright
            for corner in face:
                if (corner, keep) not in index:
                    index[(corner, keep)] = len(verts)
                    verts.append((corner, keep))
                ids.append(index[(corner, keep)])
            tris += [(ids[0], ids[k], ids[k + 1]) for k in range(1, len(ids) - 1)]
            tri_mats += [mtl] * (len(ids) - 2)
        uv = [(vt[c[1]][0], vt[c[1]][1] if keep else 1.0 - vt[c[1]][1]) if c[1] is not None else (0.0, 0.0)
              for c, keep in verts]
        nrm = [vn[c[2]] for c, _ in verts] if all(c[2] is not None for c, _ in verts) else None
        out[name] = ([v[c[0]] for c, _ in verts], uv, None, nrm, tris, tri_mats)
    return out


def _quat_matrix(t, q, s):
    """glTF translation / rotation quaternion (x, y, z, w) / scale -> row-vector affine matrix (12 floats)."""
    x, y, z, w = q
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    # column vectors p' = R S p + t  ->  rows of (R S)^T
    return [r[j][i] * s[i] for i in range(3) for j in range(3)] + list(t)


def _uri_bytes(uri, base_dir):
    import base64
    from urllib.parse import unquote
    if uri.startswith('data:'):
        return base64.b64decode(uri.split(',', 1)[1])
    return (Path(base_dir or '.') / unquote(uri)).read_bytes()


def _gltf_doc(data: bytes, base_dir=None):
    """(JSON document, [buffer bytes]) of a .glb, or of a .gltf with its buffers as files in base_dir or data URIs."""
    bins = []
    if data[:4] == b'glTF':
        p, doc = 12, None
        while p < len(data):
            n, kind = struct.unpack_from('<I4s', data, p)
            chunk = data[p + 8:p + 8 + n]
            if kind == b'JSON':
                doc = json.loads(chunk)
            elif kind == b'BIN\0':
                bins.append(chunk)
            p += 8 + n
    else:
        doc = json.loads(data)
    buffers = [(bins[0] if bins else b'') if b.get('uri') is None else _uri_bytes(b['uri'], base_dir)
               for b in doc.get('buffers', [])]
    return doc, buffers


def _srgb(c):
    """A linear colour component (glTF factors, Blender) 0-1 -> sRGB byte."""
    c = min(max(c, 0.0), 1.0)
    return round(255 * (12.92 * c if c <= 0.0031308 else 1.055 * c ** (1 / 2.4) - 0.055))


def gltf_materials(data: bytes, base_dir=None):
    """{material name (.001 dropped): {'png': base colour image bytes or None, 'color': (r, g, b, a) sRGB bytes,
    'alpha': blend / mask mode, 'problem': why the image is not usable or None}} of a glTF."""
    doc, buffers = _gltf_doc(data, base_dir)
    out = {}
    for m in doc.get('materials', []):
        name = re.sub(r'\.\d{3}$', '', m.get('name') or '')
        if not name:
            continue
        pbr = m.get('pbrMetallicRoughness', {})
        f = pbr.get('baseColorFactor', [1, 1, 1, 1])
        info = {'png': None, 'color': tuple(_srgb(c) for c in f[:3]) + (round(255 * f[3]),),
                'alpha': m.get('alphaMode', 'OPAQUE') != 'OPAQUE', 'problem': None}
        def image(tex):
            img = doc['images'][doc['textures'][tex['index']]['source']]
            if 'bufferView' in img:
                bv = doc['bufferViews'][img['bufferView']]
                return buffers[bv['buffer']][bv.get('byteOffset', 0):bv.get('byteOffset', 0) + bv['byteLength']]
            return _uri_bytes(img['uri'], base_dir)
        tex = pbr.get('baseColorTexture')
        if tex is not None:
            raw = image(tex)
            if raw[:8] == b'\x89PNG\r\n\x1a\n':
                info['png'] = raw
            else:
                info['problem'] = 'its texture is not a PNG (in Blender: Save As PNG, or export with Images: PNG)'
        # the specular map (Blender exports the Principled BSDF's Specular as KHR_materials_specular): the colour
        # texture as it is, else the strength texture's alpha channel
        ks = m.get('extensions', {}).get('KHR_materials_specular', {})
        info['spec_level'] = round(255 * min(1.0, ks.get('specularFactor', 0.5)))
        for key, from_alpha in (('specularColorTexture', False), ('specularTexture', True)):
            if key in ks and image(ks[key])[:8] == b'\x89PNG\r\n\x1a\n':
                info['spec_png'], info['spec_from_alpha'] = image(ks[key]), from_alpha
                break
        out[name] = info
    return out


IMAGE_KINDS = (b'\x89PNG\r\n\x1a\n', b'BM')


def mtl_image(mtl_dir, ref):
    """The image file a .mtl map line names (rest of the line: options, then the path, which may hold spaces), or
    None: a PNG of that name in the pack first (next to the .mtl, in the team's livery/ folder, or the referenced
    path), then the referenced file itself or one of its name in those folders when it is a PNG or BMP (a model made
    elsewhere names its textures by paths on its author's PC)."""
    toks = ref.split()
    cands = [ref.strip()] + [' '.join(toks[i:]) for i in range(1, len(toks))]
    given = [Path(mtl_dir) / c.strip('"') for c in cands]
    name = Path(cands[-1].replace('\\', '/').strip('"')).name
    folders = [Path(mtl_dir), Path(mtl_dir).parent / 'livery'] + [g.parent for g in given if g.parent.is_dir()]
    stem = name.rsplit('.', 1)[0]
    for f in [d / f'{stem}.png' for d in folders] + given + [d / name for d in folders]:
        if f.is_file() and f.read_bytes()[:8].startswith(IMAGE_KINDS):
            return f
    return None


SPEC_SUFFIXES = ('_s', '_spec', '_specular')


def specular_file(base_file, mtl_dir, suffixes=SPEC_SUFFIXES):
    """The specular map PNG painted for a material's texture: <texture>_s.png (or _spec, _specular; or the given
    suffixes) next to the texture, next to the .mtl or in the team's livery/ folder; None when there is none."""
    stem = Path(base_file).stem
    for d in (Path(base_file).parent, Path(mtl_dir), Path(mtl_dir).parent / 'livery'):
        for sfx in suffixes:
            if (d / f'{stem}{sfx}.png').is_file():
                return d / f'{stem}{sfx}.png'
    return None


def obj_materials(text, base_dir=None):
    """gltf_materials for an OBJ: its .mtl files (mtllib, next to it): Kd (linear colour), d (alpha), map_Kd (a PNG
    or BMP, found by mtl_image; 'png' holds its bytes, 'file' its path); the specular map: map_Ks, else
    specular_file of the texture ('spec_png', 'spec_file'), else the grey of Ks ('spec_level')."""
    out = {}
    for lib in re.findall(r'^mtllib\s+(.+?)\s*$', text, re.M):
        path = Path(base_dir or '.') / lib
        if not path.exists():
            continue
        cur = None
        for line in path.read_text(encoding='utf-8', errors='replace').splitlines():
            w = line.strip().split(None, 1)
            if not w:
                continue
            key, rest = w[0], (w[1] if len(w) > 1 else '')
            if key == 'newmtl':
                cur = out[re.sub(r'\.\d{3}$', '', rest)] = {'png': None, 'color': (255, 255, 255, 255),
                                                            'alpha': False, 'problem': None,
                                                            'upright': True, 'file': None, 'spec_file': None,
                                                            'spec_level': 128, 'mtl_dir': path.parent}
            elif cur is None:
                continue
            elif key == 'Kd':
                cur['color'] = tuple(_srgb(float(c)) for c in rest.split()[:3]) + cur['color'][3:]
            elif key == 'd':
                cur['color'] = cur['color'][:3] + (round(255 * float(rest.split()[0])),)
                cur['alpha'] = float(rest.split()[0]) < 1
            elif key == 'Ks':
                cur['spec_level'] = round(255 * min(1.0, sum(float(c) for c in rest.split()[:3]) / 3))
            elif key == 'map_Ks':
                cur['spec_file'] = mtl_image(path.parent, rest)
            elif key in ('map_Kd', 'map_d'):
                if key == 'map_d':
                    cur['alpha'] = True
                elif (f := mtl_image(path.parent, rest)) is not None:
                    cur['png'], cur['file'] = f.read_bytes(), f
                    # the picture the UVs were made on: an upright one (PNG, BMP, ...), not the upside-down DDS
                    # copy of the game's texture that the exported files name
                    cur['ref_upright'] = not rest.split()[-1].lower().endswith('.dds')
                else:
                    cur['problem'] = (f'{Path(rest.split()[-1].replace(chr(92), "/")).name}: not found (put a PNG of '
                                      f'that name next to the .mtl or in livery/)')
    for info in out.values():
        if info['spec_file'] is None and info['file'] is not None:
            info['spec_file'] = specular_file(info['file'], info['mtl_dir'])
        if info['spec_file'] is not None:
            info['spec_png'] = info['spec_file'].read_bytes()
        if info['file'] is not None:
            info['refl_file'] = specular_file(info['file'], info['mtl_dir'], ('_reflection',))
            if info['refl_file'] is not None:
                info['refl_png'] = info['refl_file'].read_bytes()
    return out


ALPHA_OPAQUE = 200      # a picture whose alpha never goes below this is opaque (stray 229-254 pixels of an image editor)
_material_textures = {}     # (sha1 of the image or colour, size, alpha, upright) -> GTF bytes (one encoding per build)
TEXTURE_CEILING = 2048      # no picture of a season pack is bigger (gtf.shrink halves PNGs, a .dds loses its top mips)
MAX_TEXTURE = TEXTURE_CEILING   # new materials' pictures are halved down to this size (pack.ini max_texture_size)


def material_texture(info):
    """(GTF bytes, alpha) of a material from gltf_materials / obj_materials: its image (any size; DXT5 when it has
    alpha (a pixel below ALPHA_OPAQUE), DXT1 otherwise), else an 8x8 texture of its colour. Stored upside down as the
    game's textures, except for an OBJ ('upright'): its game UVs (1 - v) already address an upright image, as the exported OBJs address the
    upside-down DDS copies (2026-12-05: Renault R27 livery PNGs were drawn flipped)."""
    import hashlib
    if info['png']:
        w, h, px = gtf.read_image(info['png'])
    else:
        w = h = 8
        px = bytes(info['color']) * 64
    low = min(px[3::4])
    alpha = info['alpha'] or low < ALPHA_OPAQUE
    if not alpha and low < 255:
        px = bytearray(px)
        px[3::4] = b'\xff' * (w * h)
        px = bytes(px)
    upright = info.get('upright', False)
    key = (hashlib.sha1(px).hexdigest(), w, h, alpha, upright, MAX_TEXTURE)
    if key not in _material_textures:
        w, h, px = gtf.shrink(w, h, px, MAX_TEXTURE)
        _material_textures[key] = gtf.gtf_from_rgba(w, h, px if upright else gtf.flip_rows(w, h, px),
                                                    kind='DXT5' if alpha else 'DXT1')
    return _material_textures[key], alpha


def missing_specular_maps(obj_text, base_dir):
    """The specular map PNGs to make for an OBJ's materials whose texture is a PNG in the pack folder above base_dir
    (the team folder) and has none yet: [(path <texture>_s.png next to it, width, height, grey level of Ks)]."""
    team = Path(base_dir).resolve().parent
    out = []
    for info in obj_materials(obj_text, base_dir).values():
        f = info.get('file')
        if f is None or info['spec_file'] is not None or f.suffix.lower() != '.png':
            continue
        if team not in Path(f).resolve().parents:
            continue
        d = info['png']
        w, h = struct.unpack('>II', d[16:24])
        out.append((Path(f).with_name(f'{Path(f).stem}_s.png'), w, h, info['spec_level']))
    return out


def _flat_8x8(w, h, px):
    """(w, h, px), or an 8x8 picture of its one colour when every pixel is the same: a flat specular map the build
    wrote for painting is stored the size of its texture (a 2048x2048 reflection map is 5.6 MB of the game's model
    heap; four of them made the race load fault, 2026-12-12)."""
    if px == px[:4] * (w * h):
        return 8, 8, px[:4] * 64
    return w, h, px


def specular_texture(info):
    """GTF bytes (DXT1) of a material's specular map: its image ('spec_png'; with 'spec_from_alpha' the alpha
    channel as grey), else an 8x8 texture of its grey level; stored the way material_texture stores the colour."""
    import hashlib
    if info.get('spec_png'):
        w, h, px = gtf.read_image(info['spec_png'])
        if info.get('spec_from_alpha'):
            out = bytearray(len(px))
            out[0::4] = out[1::4] = out[2::4] = px[3::4]
            out[3::4] = b'\xff' * (w * h)
            px = bytes(out)
        w, h, px = _flat_8x8(w, h, px)
    else:
        w = h = 8
        px = bytes((info.get('spec_level', 128),) * 3 + (255,)) * 64
    upright = info.get('upright', False)
    key = ('spec', hashlib.sha1(px).hexdigest(), w, h, upright, MAX_TEXTURE)
    if key not in _material_textures:
        w, h, px = gtf.shrink(w, h, px, MAX_TEXTURE)
        _material_textures[key] = gtf.gtf_from_rgba(w, h, px if upright else gtf.flip_rows(w, h, px), kind='DXT1')
    return _material_textures[key]


def reflection_texture(info):
    """GTF bytes (DXT5) of a material's reflection map (the paint's Reflectivity slot): colour = its specular map
    (specular_texture's picture), alpha = where it reflects the scene: <picture>_reflection.png (greyscale, white =
    reflective) when there is one ('refl_png'), else the specular map's grey (the shiny parts reflect)."""
    import hashlib
    if info.get('spec_png'):
        w, h, px = gtf.read_image(info['spec_png'])
        if info.get('spec_from_alpha'):
            out = bytearray(len(px))
            out[0::4] = out[1::4] = out[2::4] = px[3::4]
            px = bytes(out)
    else:
        w = h = 8
        px = bytes((info.get('spec_level', 128),) * 3 + (255,)) * 64
    px = bytearray(px)
    if info.get('refl_png'):
        rw, rh, rp = gtf.read_image(info['refl_png'])
        mask = rp[0::4] if (rw, rh) == (w, h) else None
        if mask is None:        # (another size: nearest pixel)
            mask = bytes(rp[4 * ((y * rh // h) * rw + x * rw // w)] for y in range(h) for x in range(w))
        px[3::4] = mask
    else:
        px[3::4] = px[0::4]
    w, h, px = _flat_8x8(w, h, bytes(px))
    upright = info.get('upright', False)
    key = ('refl', hashlib.sha1(px).hexdigest(), w, h, upright, MAX_TEXTURE)
    if key not in _material_textures:
        w, h, px = gtf.shrink(w, h, px, MAX_TEXTURE)
        _material_textures[key] = gtf.gtf_from_rgba(w, h, px if upright else gtf.flip_rows(w, h, px), kind='DXT5')
    return _material_textures[key]


def empty_decals():
    """An 8x8 fully transparent decal sheet (a new material on the paint's shaders has no decals)."""
    if 'decals' not in _material_textures:
        _material_textures['decals'] = gtf.gtf_from_rgba(8, 8, bytes(4 * 64), kind='DXT5')
    return _material_textures['decals']


def add_new_materials(data: bytes, objects, defs, log=print, donor: bytes = None) -> bytes:
    """New .sg bytes with a material for each material name the objects' triangles use that the model does not
    have (a Blender material with its own texture or colour: add_material, named like it, texture
    textures/<name>.gtf; opaque ones on the car's reflective paint shaders with their reflection map
    textures/<name>_r.gtf, reflection_texture, else their specular map textures/<name>_s.gtf, specular_texture).
    defs = gltf_materials / obj_materials."""
    have = {safe(m.name) for m in SceneGraph(data).materials}
    for name in sorted({mt for obj in objects.values() for mt in obj[5] if mt}):
        key = safe(name)
        if key in have or name not in defs:
            continue
        info = defs[name]
        if info['problem']:
            log(f'material {name}: {info["problem"]}; its colour is used')
        tex, alpha = material_texture(info)
        extra = {'SpecularIntensity': (f'{key}_spec', f'textures/{key}_s.gtf', specular_texture(info)),
                 'Reflectivity': (f'{key}_refl', f'textures/{key}_r.gtf', reflection_texture(info)),
                 'BaseColour2': (f'{key}_decals', f'textures/{key}_decals.gtf', empty_decals())}
        try:
            data = add_material(data, key, alpha, f'{key}_tex', f'textures/{key}.gtf', tex, donor, extra=extra)
        except ValueError as e:
            log(f'material {name}: not made ({e})')
            continue
        have.add(key)
        w, h = gtf.Gtf(tex).w, gtf.Gtf(tex).h
        what = (f'specular {Path(info["spec_file"]).name}' if info.get('spec_file') else
                'specular map' if info.get('spec_png') else f'flat specular {info.get("spec_level", 128)}')
        slots = set(next(m for m in SceneGraph(data).materials if m.name == key).samplers)
        what += (', reflects' + (f' ({Path(info["refl_file"]).name})' if info.get('refl_file') else '')
                 if 'Reflectivity' in slots else '')
        log(f'material {name}: new material ({w}x{h} texture{", with alpha" if alpha else ""}, {what})')
    return data


def gltf_meshes(data: bytes, base_dir=None):
    """{node path: (positions, uv0, uv1, normals, triangles, triangle materials)} of a glTF 2.0 (.glb, or .gltf with
    its buffers as files in base_dir or data: URIs): node path = the names from the scene's top node down, joined by
    dots (as mesh_paths; Blender's .001 suffixes dropped), node transforms applied (world space), game UVs (v down,
    from glTF 1 - v), uv1 = TEXCOORD_1 when there is one, the primitives of a mesh joined (each triangle keeps its
    primitive's material name, .001 suffix dropped, or None)."""
    doc, buffers = _gltf_doc(data, base_dir)
    sizes ={'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4}
    codes = {5120: ('b', 127), 5121: ('B', 255), 5122: ('h', 32767), 5123: ('H', 65535), 5125: ('I', 0),
             5126: ('f', 0)}

    def read(i):
        a = doc['accessors'][i]
        n, (code, scale) = sizes[a['type']], codes[a['componentType']]
        if 'bufferView' not in a or 'sparse' in a:
            raise ValueError('sparse or empty accessors are not handled (export without them)')
        bv = doc['bufferViews'][a['bufferView']]
        buf = buffers[bv['buffer']]
        csize = struct.calcsize(code)
        stride = bv.get('byteStride') or n * csize
        start = bv.get('byteOffset', 0) + a.get('byteOffset', 0)
        out = [struct.unpack_from(f'<{n}{code}', buf, start + k * stride) for k in range(a['count'])]
        if a.get('normalized') and scale:
            out = [tuple(max(c / scale, -1.0) for c in v) for v in out]
        return out

    out = {}

    def visit(i, parent, path):
        nd = doc['nodes'][i]
        path = path + (re.sub(r'\.\d{3}$', '', nd.get('name') or f'node{i}'),)
        if 'matrix' in nd:
            mm = nd['matrix']       # column major, column vectors
            local = [mm[0], mm[1], mm[2], mm[4], mm[5], mm[6], mm[8], mm[9], mm[10], mm[12], mm[13], mm[14]]
        else:
            local = _quat_matrix(nd.get('translation', (0, 0, 0)), nd.get('rotation', (0, 0, 0, 1)),
                                 nd.get('scale', (1, 1, 1)))
        world = mat_mul(local, parent) if parent else local
        if 'mesh' in nd:
            name = '.'.join(path)
            pos, uv0, uv1, nrm, tris, tri_mats = [], [], [], [], [], []
            flip = det3(world) < 0
            for prim in doc['meshes'][nd['mesh']]['primitives']:
                if prim.get('mode', 4) != 4:
                    continue
                mtl = doc['materials'][prim['material']].get('name') if 'material' in prim else None
                mtl = re.sub(r'\.\d{3}$', '', mtl) if mtl else None
                at = prim['attributes']
                p = read(at['POSITION'])
                base = len(pos)
                pos += [xform(v, world) for v in p]
                nrm += [xform_dir(v, world) for v in read(at['NORMAL'])] if 'NORMAL' in at else [None] * len(p)
                for key, dst in (('TEXCOORD_0', uv0), ('TEXCOORD_1', uv1)):
                    dst += [(u, 1.0 - v) for u, v in read(at[key])] if key in at else [None] * len(p)
                idx = [k[0] for k in read(prim['indices'])] if 'indices' in prim else list(range(len(p)))
                tris += [(base + idx[k], base + idx[k + 2], base + idx[k + 1]) if flip else
                         (base + idx[k], base + idx[k + 1], base + idx[k + 2]) for k in range(0, len(idx) - 2, 3)]
                tri_mats += [mtl] * (len(tris) - len(tri_mats))
            if pos:
                out[name] = (pos, [u or (0.0, 0.0) for u in uv0], uv1 if all(uv1) else None,
                             nrm if all(nrm) else None, tris, tri_mats)
        for c in nd.get('children', []):
            visit(c, world, path)

    scene = doc.get('scenes', [{}])[doc.get('scene', 0)] if doc.get('scenes') else {}
    roots = scene.get('nodes')
    if roots is None:
        kids = {c for nd in doc.get('nodes', []) for c in nd.get('children', [])}
        roots = [i for i in range(len(doc.get('nodes', []))) if i not in kids]
    for i in roots:
        visit(i, None, ())
    return out


def _decal_corners(mesh: Mesh, nearest, tris):
    """nearest (original vertex per vertex) corrected for files without decal UVs (OBJ): original vertices with the
    same position, uv0 and normal but another uv1 (decal seams, the decal layer lying on the paint layer) look the
    same, so a triangle on an original triangle takes that triangle's vertices corner by corner (the n-th such
    triangle the n-th original one, as the export wrote them); a vertex takes the original its corners name most."""
    first = {}
    canon = [first.setdefault((tuple(mesh.attrs['position'][i]), tuple(mesh.attrs['uv0'][i]) if mesh.attrs.get('uv0')
                               else (), tuple(mesh.attrs['normal'][i]) if mesh.attrs.get('normal') else ()), i)
             for i in range(mesh.nverts)]
    originals = {}
    for t in mesh.tris:
        originals.setdefault(tuple(sorted(canon[i] for i in t)), []).append(t)
    used, votes = {}, {}
    for t in tris:
        cs = [canon[nearest[k]] for k in t]
        key = tuple(sorted(cs))
        if len(set(cs)) < 3 or key not in originals:
            continue
        n = used.get(key, 0)
        used[key] = n + 1
        o = originals[key][n % len(originals[key])]
        by_canon = {canon[i]: i for i in o}
        for k, c in zip(t, cs):
            v = votes.setdefault(k, {})
            v[by_canon[c]] = v.get(by_canon[c], 0) + 1
    return [max(votes[k], key=votes[k].get) if k in votes else i for k, i in enumerate(nearest)]


def geometry_from_verts(mesh: Mesh, world, pos_w, uv, uv1, nrm_w, tris, near_mesh=None, fill=None):
    """Vertices (attribute name -> value per vertex) and triangles of one object (world-space positions and normals,
    game UVs; uv1 and normals may be None), in the node's own space.
    fill: for a new mesh (mesh is then only the template of the vertex format): a constant per attribute the file
    does not give, used where near_mesh (an original mesh in the same node space, or None) lacks it."""
    inv = mat_inverse(world)
    rot = [world[0:3], world[3:6], world[6:9]]
    pos = [xform(p, inv) for p in pos_w]
    verts = pos
    if nrm_w:
        # world -> node space: n * R^T (the rotation part of the node's world matrix)
        nrm = [_norm([sum(n[i] * rot[j][i] for i in range(3)) for j in range(3)]) for n in nrm_w]
    else:
        acc = [[0.0, 0.0, 0.0] for _ in verts]
        for a, b, c in tris:
            e1 = [pos[b][i] - pos[a][i] for i in range(3)]
            e2 = [pos[c][i] - pos[a][i] for i in range(3)]
            fn = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
            for k in (a, b, c):
                acc[k] = [acc[k][i] + fn[i] for i in range(3)]
        nrm = [_norm(n) for n in acc]
    # tangents from the UVs (per triangle, summed per vertex, made orthogonal to the normal)
    tan = [[0.0, 0.0, 0.0] for _ in verts]
    bit = [[0.0, 0.0, 0.0] for _ in verts]
    for a, b, c in tris:
        e1 = [pos[b][i] - pos[a][i] for i in range(3)]
        e2 = [pos[c][i] - pos[a][i] for i in range(3)]
        du1, dv1 = uv[b][0] - uv[a][0], uv[b][1] - uv[a][1]
        du2, dv2 = uv[c][0] - uv[a][0], uv[c][1] - uv[a][1]
        d = du1 * dv2 - du2 * dv1
        if abs(d) < 1e-12:
            continue
        r = 1.0 / d
        t = [(e1[i] * dv2 - e2[i] * dv1) * r for i in range(3)]
        bt = [(e2[i] * du1 - e1[i] * du2) * r for i in range(3)]
        for k in (a, b, c):
            tan[k] = [tan[k][i] + t[i] for i in range(3)]
            bit[k] = [bit[k][i] + bt[i] for i in range(3)]
    tangent = []
    for k in range(len(verts)):
        n, t = nrm[k], tan[k]
        dot = sum(n[i] * t[i] for i in range(3))
        t = [t[i] - n[i] * dot for i in range(3)]
        if sum(c * c for c in t) < 1e-12:
            t = [1.0, 0.0, 0.0] if abs(n[0]) < 0.9 else [0.0, 1.0, 0.0]
        t = _norm(t)
        cr = [n[1] * t[2] - n[2] * t[1], n[2] * t[0] - n[0] * t[2], n[0] * t[1] - n[1] * t[0]]
        w = 1.0 if sum(cr[i] * bit[k][i] for i in range(3)) >= 0 else -1.0
        tangent.append((t[0], t[1], t[2], w))
    out = {'position': pos, 'uv0': uv, 'normal': nrm, 'tangent': tangent}
    if uv1 and 'uv1' in mesh.attrs:
        out['uv1'] = uv1
    src_mesh = mesh if fill is None else near_mesh
    if src_mesh is not None:
        near = _Nearest(src_mesh.attrs['position'], src_mesh.attrs.get('uv0'), src_mesh.attrs.get('normal'),
                        src_mesh.attrs.get('uv1'))
        nearest = [near.find(pos[k], uv[k], nrm[k], uv1[k] if uv1 else None) for k in range(len(verts))]
        if not uv1 and src_mesh.attrs.get('uv1'):
            nearest = _decal_corners(src_mesh, nearest, tris)
        # untouched vertices get the original's exact position back: the file's decimals and the transforms move
        # them by ~1e-6, and the coplanar layers drawn over the body (decals) z-fight on that
        orig = src_mesh.attrs['position']
        out['position'] = [orig[i] if sum((orig[i][j] - pos[k][j]) ** 2 for j in range(3)) < 1e-10 else pos[k]
                           for k, i in enumerate(nearest)]
    for name, *_ in mesh.layout:
        if name not in out:
            src = src_mesh.attrs.get(name) if src_mesh is not None else None
            if src is not None:
                out[name] = [src[i] for i in nearest]
            elif fill is not None and name in fill:
                out[name] = [fill[name]] * len(verts)
            else:
                raise ValueError(f'attribute {name} of type not handled')
    if fill is not None:
        out['_unchanged'] = False
        return out, tris

    def same(name, k, i, n, eps):
        src = mesh.attrs.get(name)
        return not src or name not in out or sum((src[i][j] - out[name][k][j]) ** 2 for j in range(n)) < eps
    # unchanged: every vertex on an original one, with its UVs, and the same triangles on the original vertices
    # (Blender re-indexes and splits vertices, the transforms add noise, UVs are stored as halves); original vertices
    # the file cannot tell apart (repeated ones; decal seams in an OBJ, which has no uv1) count as one
    first = {}
    keys = ('position', 'uv0', 'normal') + (('uv1',) if uv1 else ())
    canon = [first.setdefault(tuple(tuple(mesh.attrs[a][i]) if mesh.attrs.get(a) else () for a in keys), i)
             for i in range(mesh.nverts)]

    def tri_key(t):
        t = tuple(canon[i] for i in t)
        k = t.index(min(t))
        return t[k:] + t[:k]
    out['_unchanged'] = len(tris) == mesh.ntris and all(
        same('position', k, i, 3, 1e-8) and same('uv0', k, i, 2, 1e-6) and same('uv1', k, i, 2, 1e-6)
        for k, i in enumerate(nearest)) and (
        sorted(tri_key(tuple(nearest[k] for k in t)) for t in tris) == sorted(tri_key(t) for t in mesh.tris))
    return out, tris


def split_batches(mesh: Mesh, tris):
    """Triangles grouped in batches within the size budget: [(vertex ids, local triangles)]."""
    stride = sum({sel: st for _, sel, st, *_ in mesh.layout}.values())
    batches, cur, ids, local = [], [], {}, []
    for t in tris:
        new = [k for k in t if k not in ids]
        size = 0x40 + (len(ids) + len(new)) * stride + (len(local) + 1) * 6 + 0x100
        if local and (len(ids) + len(new) > BATCH_VERTS or len(local) >= BATCH_TRIS or size > BATCH_BYTES):
            batches.append((cur, local))
            cur, ids, local = [], {}, []
            new = list(dict.fromkeys(t))
        for k in dict.fromkeys(new):
            ids[k] = len(cur)
            cur.append(k)
        local.append(tuple(ids[k] for k in t))
    if local:
        batches.append((cur, local))
    return batches


def encode_streams(mesh: Mesh, attrs, vids):
    """One bytes blob per vertex stream, laid out as the mesh's vertex format says."""
    streams = {}
    for name, sel, stride, ty, off in mesh.layout:
        s = sel & 15 if sel & 0xF0 == 0xF0 else 0
        streams.setdefault(s, [stride, []])[1].append((name, ty >> 4, ty & 15, off))
    out = []
    for s in sorted(streams):
        stride, fields = streams[s]
        blob = bytearray(stride * len(vids))
        for name, count, ty, off in fields:
            code = {2: 'f', 3: 'e', 1: 'B', 4: 'h', 5: 'H'}[ty]
            vals = attrs[name]
            for j, k in enumerate(vids):
                x = vals[k]
                if code in 'BhH':
                    x = [int(round(c)) for c in x]
                struct.pack_into(f'>{count}{code}', blob, j * stride + off, *x[:count])
        out.append(bytes(blob))
    return out


def skin_group_bytes(groups):
    """Per-group bytes of a rigid (one bone) skinning block: 4 on the first group, 8 on the last, padded to 16."""
    b = bytearray(groups + (-groups % 16))
    b[0], b[groups - 1] = 4, 8
    return bytes(b)


def old_skin(old, rd):
    """The skinning block of a skinned mesh's batches, when it is the rigid one-bone kind (helmets, steering wheels):
    (header, table B, table C), else raises. Block (batch +0x18 points to it, right after the indices): u16 groups
    (vertices / 4 rounded up, + 1), u16 2, u32 0, u16 bones, u16 0, ptr per-group bytes, ptr B, 3 x u32, ptr C;
    per-group bytes (skin_group_bytes), B and C 16 bytes each."""
    nb = struct.unpack_from('>H', old, 0x2A)[0]
    out = None
    for b in range(nb):
        S = rd(rd(rd(0x30) + 4 * b) + 0x18)
        if not S:
            return None
        groups = struct.unpack_from('>H', old, S)[0]
        A, B, C = rd(S + 0xC), rd(S + 0x10), rd(S + 0x20)
        if old[A:B] != skin_group_bytes(groups) or C != B + 16:
            raise ValueError('skinned with several bones (bone weights), not handled')
        blk = (old[S:S + 0x24], old[B:B + 16], old[C:C + 16])
        if out and blk[1:] != out[1:]:
            raise ValueError('skinning blocks differ between batches, not handled')
        out = blk
    return out


def collapsed_image(img: bytes) -> bytes:
    """A mesh image with every triangle collapsed onto its first corner (drawn as nothing); vertices, skinning and
    sizes unchanged, for meshes whose image is not rebuilt (skinned on several bones)."""
    out = bytearray(img)
    rd = lambda o: struct.unpack_from('>I', img, o)[0]  # noqa: E731
    table = rd(0x30)
    for i in range(struct.unpack_from('>H', img, 0x2A)[0]):
        bh = rd(table + 4 * i)
        ntris, ib = struct.unpack_from('>H', img, bh + 6)[0], rd(bh + 0x10)
        for t in range(ntris):
            a = struct.unpack_from('>H', img, ib + 6 * t)[0]
            struct.pack_into('>HHH', out, ib + 6 * t, a, a, a)
    return bytes(out)


def build_image(old: bytes, batches):
    """A new mesh image: the old header and vertex-format block around new batches [(stream blobs, triangles)],
    pointers and the relocation table rebuilt (and the skinning block of rigid one-bone skinned meshes)."""
    rd = lambda o: struct.unpack_from('>I', old, o)[0]  # noqa: E731
    size = rd(0)
    relocs = [rd(size + 4 + 4 * i) for i in range(rd(size))]
    fmt, table = rd(0x2C), rd(0x30)
    first = rd(table)
    tmpl = old[first:first + 0x20]
    skin = old_skin(old, rd)
    out = bytearray(old[:table])
    struct.pack_into('>H', out, 0x2A, len(batches))
    out += bytes(4 * len(batches))
    pad = lambda a: out.extend(bytes(-len(out) % a))  # noqa: E731
    pad(16)
    head_relocs = [r for r in relocs if r < table and r not in (0, 0x2C)]
    batch_relocs = []
    for i, (blobs, tris) in enumerate(batches):
        pad(16)
        bh = len(out)
        struct.pack_into('>I', out, table + 4 * i, bh)
        out += tmpl + bytes(8 * len(blobs))
        ptrs = []
        for b in blobs:
            pad(16)
            ptrs.append(len(out))
            out += b
        pad(128)
        ib = len(out)
        flat = [k for t in tris for k in t]
        out += struct.pack(f'>{len(flat)}H', *flat)
        verts = max(flat) + 1 if flat else 0
        struct.pack_into('>HHHH', out, bh, len(blobs), struct.unpack_from('>H', tmpl, 2)[0], verts, len(tris))
        struct.pack_into('>II', out, bh + 0xC, bh + 0x20, ib)
        for s, p in enumerate(ptrs):
            struct.pack_into('>II', out, bh + 0x20 + 8 * s, p, 0xFFFFFFFF)
        batch_relocs += [table + 4 * i, bh + 0xC] + [bh + 0x20 + 8 * s for s in range(len(blobs))] + [bh + 0x10]
        if skin:
            pad(4)
            S = len(out)
            out += skin[0]
            groups = (verts + 3) // 4 + 1
            struct.pack_into('>H', out, S, groups)
            pad(16)
            A = len(out)
            out += skin_group_bytes(groups)
            B = len(out)
            out += skin[1] + skin[2]
            struct.pack_into('>I', out, S + 0xC, A)
            struct.pack_into('>I', out, S + 0x10, B)
            struct.pack_into('>I', out, S + 0x20, B + 16)
            struct.pack_into('>I', out, bh + 0x18, S)
            batch_relocs += [bh + 0x18, S + 0xC, S + 0x10, S + 0x20]
    pad(16)
    new_fmt = len(out)
    delta = new_fmt - fmt
    out += old[fmt:size]

    def moved(v):
        if v >= fmt:
            return v + delta
        if v < first:
            return v
        raise ValueError(f'pointer {v:#x} into the old vertex data')
    for r in head_relocs + [0x2C]:
        struct.pack_into('>I', out, r, moved(rd(r)))
    tail_relocs = []
    for r in relocs:
        if r >= fmt:
            struct.pack_into('>I', out, r + delta, moved(rd(r)))
            tail_relocs.append(r + delta)
    struct.pack_into('>I', out, 0, len(out))
    all_relocs = head_relocs + batch_relocs + [0x2C] + tail_relocs + ([0] if 0 in relocs else [])
    out += struct.pack(f'>I{len(all_relocs)}I', len(all_relocs), *all_relocs)
    return bytes(out)


def mesh_paths(sg):
    """{object name as cmd_obj writes it: (node, world matrix)}, and {node name: [(node, world)]}."""
    by_path, by_name = {}, {}
    for node, world, depth, path in sg.walk():
        if node.mesh:
            by_path['.'.join(safe(n) for n in path + (node.name,))] = (node, world)
            by_name.setdefault(safe(node.name), []).append((node, world))
    return by_path, by_name


# a simplified car model (made from scratch, not from the exported one): readable object names for the parts the game
# moves -> the name of the node they go under (compared in lower case without '_', '-', spaces: WHEELANDSCOOPFR is
# WHEELANDSCOOP_FR); the game's own node names (rwing, brakediscfl, ...) work as well
SIMPLE_PARTS = {'suspensionfl': 'suspensionfull_fl', 'suspensionfr': 'suspensionfull_fr',
                'wheelfl': 'wheelandscoopfl', 'wheelfr': 'wheelandscoopfr',
                'scoopfl': 'wheelandscoopfl', 'scoopfr': 'wheelandscoopfr',
                'rearwing': 'rwing', 'frontwing': 'fwing', 'nosecone': 'nose'}


def _simple_key(name):
    return re.sub(r'[^a-z0-9]', '', name.lower())


# the Transform under a moving node that a new part joins: the one holding its main original mesh, in this order
HOLDER_PREFS = ('livery', 'common', 'lowwishbone', 'scoop')


def mesh_holder(nodes, path):
    """The node a simplified model's part goes under in place of the moving node path: path itself when it holds a
    mesh, else its Transform child holding the main original mesh (HOLDER_PREFS: nose -> nose.nose_livery, rwing ->
    rwing.rwing_livery, wheelandscoopfl -> scoopfl). The garage poses those Transforms, not the moving node above
    them: a part straight under nose or wheelandscoopfl was drawn out of place in the driver select (2026-12-05),
    while in the race both are the same."""
    node = nodes[path][0]
    if any(c.mesh for c in node.children):
        return path
    kids = [c for c in node.children if c.kind == 'Transform' and any(k.mesh for k in c.children)]
    if not kids:
        return path
    best = next((c for pref in HOLDER_PREFS for c in kids if pref in c.name), kids[0])
    return f'{path}.{safe(best.name)}'


def simple_car_parts(data: bytes, objects, lod, ref: bytes = None, log=print):
    """The objects of a simplified car model renamed to node paths, or None when the file is not one. A simplified
    model has no object named like a part of the model (sg.py obj names) and the model has carparts.<lod> (a car):
    it is a whole new car of that detail level. Each object goes under the moving node it names (SIMPLE_PARTS, or a
    node of that name in the lod branch: REAR_WING -> carparts.lod0.rwing, NOSE -> carparts.lod0.pitsnose.nose, so
    it moves with it; the longest such name the object's name starts with, so NOSE_cone02 is the nose; for a path of
    names (glTF) the last name, else the nearest one above it that is such a part: the low detail levels have fewer
    nodes, brakediscfl goes with its wheel), any other object is fixed to the car (carparts.<lod>, placed by
    part_holder). Each becomes a mesh node of its name under that node: no Transform is
    added (a new Transform faults the game). ref: as import_meshes."""
    if not lod:
        return None
    nodes = node_paths(SceneGraph(ref if ref is not None else data))
    root = f'carparts.{lod}'
    if root not in nodes:
        return None
    by_path, _ = mesh_paths(SceneGraph(data))
    # bare names count in this detail level only: the car's other files may use the same object names, and their parts
    # are in the model by now (2026-12-26, RB3: the lod1 and lod2 files replaced the new lod0)
    own = {p.rsplit('.', 1)[1] for p in by_path if p.startswith(f'{root}.')}
    for name in objects:
        key = re.sub(r'\.\d{3}$', '', name or '')
        if key in by_path or key.split('.')[-1] in own:
            return None
    movable = {}        # simple key -> the shallowest node path of that name in the branch
    for p in sorted((p for p in nodes if p.startswith(f'{root}.')), key=lambda p: p.count('.')):
        if nodes[p][0].kind == 'Transform':
            movable.setdefault(_simple_key(p.rsplit('.', 1)[1]), p)
    out, where = {}, {}
    for name, obj in objects.items():
        path = re.sub(r'\.\d{3}$', '', name or 'part').split('.')
        base = safe(path[-1] or 'part')
        # the longest part name the object's name starts with: Blender's OBJ export names an object
        # <object>_<mesh data> (NOSE_cone02) when the mesh data has its own name
        parent = root
        for part in reversed(path):
            k = _simple_key(part)
            hit = max((a for a in list(SIMPLE_PARTS) + list(movable) if k.startswith(a)), key=len, default=None)
            node = movable.get(_simple_key(SIMPLE_PARTS.get(hit, hit))) if hit else None
            if node:
                parent = mesh_holder(nodes, node)
                break
        n, key = 1, f'{parent}.{base}'
        while key in out:
            n += 1
            key = f'{parent}.{base}_{n}'
        out[key] = obj
        where.setdefault(parent[len(root) + 1:] or '(fixed to the car)', []).append(name)
    log(f'simplified {lod} model: the {lod} parts are replaced; ' +
        '; '.join(f'{p}: {", ".join(names)}' for p, names in where.items()))
    return out


def import_obj(data: bytes, obj_text: str, log=print, ref: bytes = None, only=None, changed=None, base_dir=None,
               remove_missing=None, simple='lod0'):
    """New .sg bytes with the geometry of the meshes named in the OBJ replaced (object names as cmd_obj writes them:
    the node path; Blender's .001 suffixes are ignored). Each mesh keeps its material and vertex format; uv1
    (decal UVs) and occlusion come from the nearest original vertex; tangents are computed.
    ref: the model the OBJ was exported from, when it is another one with the same parts in the same node space
    (the garage model <Team>06_fe.sg has the race model's lod0 with its own occlusion and the suspension at rest):
    its world matrices take the geometry back to node space. only: the object names to import (others are left
    alone); changed: a list the names of the replaced meshes are appended to. Materials the model does not have get
    made from the .mtl next to it (base_dir): add_new_materials. remove_missing: the parts the file was exported
    with but lacks become empty placeholders (import_meshes). simple: the detail level a simplified car model
    replaces (simple_car_parts; None: never), its original parts then always become empty placeholders."""
    defs = obj_materials(obj_text, base_dir)
    # the game's materials only: one made for another detail level's file (lod1's livery, used by lod2 as well) has its
    # picture stored upright, its UVs are turned as everywhere else (2026-12-26: the lod2 liveries were upside down)
    own = {safe(m.name) for m in SceneGraph(data).materials if m.samplers.get('BaseColour') != f'{safe(m.name)}_tex'}
    objects = obj_meshes(obj_text, {n for n, d in defs.items() if safe(n) in own and d.get('ref_upright')})
    renamed = simple_car_parts(data, objects, simple, ref, log)
    if renamed is not None:
        objects, remove_missing = renamed, {simple}
    data = add_new_materials(data, objects, defs, log, ref)
    return import_meshes(data, objects, log, ref, only, changed, remove_missing=remove_missing)


def import_gltf(data: bytes, gltf: bytes, log=print, ref: bytes = None, only=None, changed=None, base_dir=None,
                remove_missing=None, simple='lod0'):
    """import_obj for a glTF written by cmd_gltf and edited in Blender: the second UV map (TEXCOORD_1) gives the
    decal UVs (nearest original vertex when it was deleted); mirrored nodes get their triangles turned back as
    cmd_gltf turned them. Materials the model does not have get made from the file's (add_new_materials)."""
    objects = gltf_meshes(gltf, base_dir)
    renamed = simple_car_parts(data, objects, simple, ref, log)
    if renamed is not None:
        objects, remove_missing = renamed, {simple}
    data = add_new_materials(data, objects, gltf_materials(gltf, base_dir), log, ref)
    return import_meshes(data, objects, log, ref, only, changed, unmirror=True, remove_missing=remove_missing)


IDENTITY = (1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0)


def node_paths(sg):
    """{node path (as mesh_paths writes them, for every node; '' = the root): (node, world matrix)}."""
    out = {}

    def visit(node, world, path):
        out[path] = (node, world)
        for c in node.children:
            visit(c, mat_mul(c.matrix, world), f'{path}.{safe(c.name)}' if path else safe(c.name))
    visit(sg.root, sg.root.matrix, '')
    return out


def same_node(paths, path):
    """The path in paths (node_paths of another model of the car) of the node at path: path itself, else the one path
    with the same first two and last names whose names are path's with some added or left out (the BMW garage model
    has carparts.lod0.nose where the race model has carparts.lod0.pitsnose.nose, at the same place); None when there
    is none or more than one."""
    if path in paths:
        return path
    a = path.split('.')

    def within(x, y):
        it = iter(y)
        return all(n in it for n in x)
    hits = [p for p in paths if (b := p.split('.'))[-1] == a[-1] and b[:2] == a[:2] and (within(a, b) or within(b, a))]
    return hits[0] if len(hits) == 1 else None


def clear_uv(sg, material):
    """A uv1 in a fully transparent 4x4 block of the material's decal sheet (BaseColour2), for new geometry with the
    livery material that should show no decals; None when the material has no readable sheet."""
    mat = next((m for m in sg.materials if m.name == material), None)
    tex = next((t for t in sg.textures if mat and t.name == mat.samplers.get('BaseColour2')), None)
    if tex is None or tex.gtf is None:
        return None
    try:
        w, h, px = gtf.decode_level(tex.gtf)
    except (KeyError, ValueError, IndexError):
        return None
    for y in range(0, h - 3, 4):
        for x in range(0, w - 3, 4):
            if all(px[4 * ((y + j) * w + x + i) + 3] == 0 for j in range(4) for i in range(4)):
                return ((x + 2) / w, (y + 2) / h)      # game v runs down the stored rows
    return None


def new_fill(sg, tmpl):
    """Constants for a new mesh made like the mesh node tmpl: the median of each attribute (occlusion), the decal
    UVs on a transparent spot."""
    m = tmpl.mesh
    fill = {name: tuple(sorted(v[i] for v in vals)[len(vals) // 2] for i in range(len(vals[0])))
            for name, vals in m.attrs.items() if vals}
    if 'uv1' in fill:
        fill['uv1'] = clear_uv(sg, m.material) or fill['uv1']
    return fill


# the branches of a car's detail level that the game moves, or takes off when damaged
MOVING_PARTS = re.compile(r'suspension|wheel|scoop|brakedisc|pitsnose|nose|fwing|rwing|[fr][lr]hook')


def part_holder(nodes, path):
    """The node a new part goes under in place of the node path (node_paths): a car's detail level branch
    (carparts.lodN) holds only the parts' Transforms (and a new Transform faults the game at race load: 2026-12-05,
    Renault06), so a part fixed to the car goes in its mainbody_livery Transform (static, always drawn). The low
    levels call theirs by other names (Williams06 lod2 mainbody_lod2, McLaren06 lod1 mainbodylod1.mainbody_lod1):
    the Transform holding the biggest mesh outside the parts that move. Else its first Transform that holds a mesh,
    keeping the game's layout (2026-12-26: that was the front right suspension in the Williams06 lod2, the rear wing
    in the RedBull06 lod1: the whole body of a new car moved with them)."""
    if not re.fullmatch(r'carparts\.lod\d+', path) or path not in nodes:
        return path
    if path != 'carparts.lod0' and f'{path}.mainbody_livery' not in nodes:
        fixed = [(sum(k.mesh.ntris for k in n.children if k.mesh), p) for p, (n, _) in nodes.items()
                 if n.kind == 'Transform' and p.startswith(f'{path}.') and
                 not MOVING_PARTS.match(p[len(path) + 1:])]
        if fixed and max(fixed)[0]:
            return max(fixed)[1]
    kids = [c for c in nodes[path][0].children if c.kind == 'Transform' and any(k.mesh for k in c.children)]
    best = next((c for c in kids if c.name == 'mainbody_livery'), kids[0] if kids else None)
    return f'{path}.{safe(best.name)}' if best else path


def _subset(obj, tri_ids):
    """(positions, uv0, uv1, normals, triangles) of some triangles of an object, vertices renumbered."""
    pos, uv0, uv1, nrm, tris = obj[:5]
    remap, out = {}, []
    for i in tri_ids:
        out.append(tuple(remap.setdefault(k, len(remap)) for k in tris[i]))
    pick = lambda a: [a[k] for k in remap] if a else a  # noqa: E731
    return pick(pos), pick(uv0), pick(uv1), pick(nrm), out


def import_meshes(data: bytes, objects, log=print, ref: bytes = None, only=None, changed=None, unmirror=False,
                  remove_missing=None):
    """import_obj on {object name: (positions, uv0, uv1, normals, triangles, triangle materials)} (obj_meshes,
    gltf_meshes).
    Materials: an object's triangles are grouped by material name (the model's own materials, named as the exported
    files name them; other names, such as materials made in Blender, count as the part's own one). The group with
    the part's material replaces its geometry (when there is none, the largest group's material becomes the part's);
    every other group becomes a new mesh node <node>_subNN under it, the way the game stores its own multi-material
    parts (lowwishbonefrshape_sub01).
    New objects (no mesh of that name): a new mesh node named after the object's last name, under the deepest node
    its name path starts with (a Blender object parented to an exported one), else under the deepest node shared by
    the objects that matched (lod0 for a car's lod0 file), identity transform. Material: its largest group's, else
    the one of the nearest original part. Vertex format, header and flags come from a mesh of the model with that
    material; occlusion is that mesh's median, the decal UVs a transparent spot of the decal sheet when the file has
    none. only / changed: node paths (a new object's: parent path + its name).
    remove_missing (None: off): the parts the file was exported with that it no longer has (deleted in Blender) get
    an empty placeholder in place of their geometry (one triangle of no area: nothing drawn, the node and its name
    kept, so nothing else in the game changes); True: any unskinned mesh of the model, or a set of node names: the
    meshes under them, as the export's --only (lod0 for a car's close-up file). With only, just those paths."""
    sg = SceneGraph(data)
    by_path, by_name = mesh_paths(sg)
    nodes = node_paths(sg)
    tree = SceneGraph(ref) if ref is not None else sg      # the model the file was exported from
    tree_nodes = node_paths(tree) if ref is not None else nodes
    path_of = {id(n): p for p, (n, _) in nodes.items()}
    templates = {}      # safe material name -> the biggest unskinned mesh node of this model with that material
    for node, _ in nodes.values():
        m = node.mesh
        if m and not m.skinned and 'position' in m.attrs:
            k = safe(m.material)
            if k not in templates or m.nverts > templates[k].mesh.nverts:
                templates[k] = node
    mat_name = {k: n.mesh.material for k, n in templates.items()}
    # materials no mesh uses yet (made by add_material): a template of the material they were made from
    kind = lambda m: (frozenset(m.samplers), m.samplers.get('BaseColour') == m.samplers.get('Opacity'))  # noqa: E731
    first = [d for d in (material_donor(sg, False), material_donor(sg, True)) if d]
    by_kind = {}
    for m in first + list(sg.materials):
        if safe(m.name) in templates:
            by_kind.setdefault(kind(m), templates[safe(m.name)])
    for m in sg.materials:
        if safe(m.name) in templates:
            continue
        # (a reflective paint material the model's meshes do not use, e.g. in the garage model: the livery's)
        k = kind(m) if kind(m) in by_kind else (kind(m)[0] - {'Reflectivity'}, kind(m)[1])
        if k in by_kind:
            templates[safe(m.name)], mat_name[safe(m.name)] = by_kind[k], m.name
    known = lambda mt: safe(mt) if mt and safe(mt) in templates else None  # noqa: E731

    plan = []
    for name, obj in objects.items():
        key = re.sub(r'\.\d{3}$', '', name or '')
        hit = by_path.get(key) or (by_name[key.split('.')[-1]][0]
                                   if len(by_name.get(key.split('.')[-1], [])) == 1 else None)
        if hit is None and len(key) >= 50:
            # Blender cuts object names to 63 bytes (less with a .001 suffix): the one node path starting so
            longer = [p for p in by_path if p.startswith(key)]
            if len(longer) == 1:
                key = longer[0]
                hit = by_path[key]
        # a part of one detail level never replaces a part of the same name in another one
        level = re.match(r'carparts\.lod\d+\.', key)
        if hit is not None and level and not path_of[id(hit[0])].startswith(level.group(0)):
            hit = None
        plan.append((name, key, hit, obj))
    # new objects without a parent in their name go where the matched ones are
    common = []
    for parts in zip(*[path_of[id(h[0])].split('.') for _, _, h, _ in plan if h]):
        if len(set(parts)) != 1:
            break
        common.append(parts[0])
    default = '.'.join(common)
    while default and (default not in tree_nodes or tree_nodes[default][0].kind == 'Mesh'):
        default = default.rsplit('.', 1)[0] if '.' in default else ''

    adds = {}           # id(parent node) -> (parent, [new child node bytes], names taken)

    def slot(parent):
        return adds.setdefault(id(parent), (parent, [], {c.name for c in parent.children}))

    def child_name(parent, base, sub=False):
        taken = slot(parent)[2]
        n, cand = 1, f'{base}_sub01' if sub else base
        while cand in taken:
            n += 1
            cand = f'{base}_sub{n:02d}' if sub else f'{base}_{n}'
        taken.add(cand)
        return cand

    def geometry(m, world, sub, flip, near=None, fill=None):
        pos_w, uv0, uv1, nrm_w, faces = sub
        if flip:
            faces = [(a, c, b) for a, b, c in faces]
        attrs, tris = geometry_from_verts(m, world, pos_w, uv0, uv1, nrm_w, faces, near, fill)
        unchanged = attrs.pop('_unchanged')
        batches = [(encode_streams(m, attrs, vids), local) for vids, local in split_batches(m, tris)]
        image = build_image(m.image, batches)
        Mesh(m.material, m.header, m.bounds, image)       # must decode
        pos = attrs['position']
        mn = [min(p[i] for p in pos) for i in range(3)]
        mx = [max(p[i] for p in pos) for i in range(3)]
        bounds = [(mn[i] + mx[i]) / 2 for i in range(3)] + [(mx[i] - mn[i]) / 2 for i in range(3)]
        return image, bounds, len(tris), unchanged, f'{len(pos)} vertices, {len(tris)} triangles'

    def head(tmpl, bounds, ntris, material=None):
        """Mesh header (index count set), material string and bounds of a mesh made like the node tmpl (with
        another material: one made from tmpl's)."""
        hdr_at, bounds_at, _, _ = tmpl.mesh_at
        header = bytearray(data[hdr_at:hdr_at + 42])
        struct.pack_into('>I', header, 36, 3 * ntris)
        mat = pack_string(material) if material else data[hdr_at + 42:bounds_at]
        return bytes(header) + mat + struct.pack('>6f', *bounds)

    def node_bytes(name, tmpl, image, bounds, ntris, kids=(), material=None):
        """A new Mesh node like tmpl (flags, header, material) with this geometry and these child nodes."""
        lead = data[tmpl.offset + 12:tmpl.offset + 16]     # u16 1, u16 3 after the type string
        return (pack_string('Mesh') + lead + pack_string(name) + struct.pack('>12f', *IDENTITY) +
                struct.pack('>HHI', 1, tmpl.flags, len(kids)) + b''.join(kids) + head(tmpl, bounds, ntris, material) +
                struct.pack('>III', 0, 0, len(image)) + image + struct.pack('>I', 0))

    def subs(name, obj, owner, groups, main, world, flip, near):
        """New <owner>_subNN mesh nodes (bytes) for the groups other than main."""
        out = []
        for k, ids in groups.items():
            if k == main:
                continue
            t = templates[k]
            image, bounds, ntris, _, what = geometry(t.mesh, world, _subset(obj, ids), flip, near, new_fill(sg, t))
            sub = child_name(owner, owner.name, sub=True)
            out.append(node_bytes(sub, t, image, bounds, ntris, material=mat_name[k]))
            log(f'{name}: new part {sub} ({mat_name[k]}), {what}')
        return out

    edits = []
    for name, key, hit, obj in plan:
        unknown = sorted({mt for mt in obj[5] if mt and not known(mt)})
        if hit is not None:
            node, world = hit
            path = path_of[id(node)]
            if only is not None and key not in only and path not in only:
                continue
            if ref is not None:
                rpath = same_node(tree_nodes, path)
                if rpath is None or tree_nodes[rpath][0].mesh is None:
                    log(f'{name}: not in the model the OBJ came from, skipped')
                    continue
                world = tree_nodes[rpath][1]
            m = node.mesh
            if m.skinned:
                try:
                    old_skin(m.image, lambda o: struct.unpack_from('>I', m.image, o)[0])
                except ValueError as e:
                    log(f'{name}: {e}')
                    continue
            own = safe(m.material)
            groups = {}
            for i, mt in enumerate(obj[5]):
                groups.setdefault(known(mt) or own, []).append(i)
            main = own if own in groups else max(groups, key=lambda k: len(groups[k]))
            flip = unmirror and det3(world) < 0
            if main == own:
                tmpl = node
                image, bounds, ntris, unchanged, what = geometry(m, world, _subset(obj, groups[own]), flip)
                if unchanged and len(groups) == 1:
                    continue        # unchanged (an OBJ written back by Blender is re-indexed, nothing else)
            else:
                tmpl = templates[main]
                image, bounds, ntris, _, what = geometry(tmpl.mesh, world, _subset(obj, groups[main]), flip, m,
                                                         new_fill(sg, tmpl))
            hdr_at, bounds_at, size_at, end = node.mesh_at
            drawn = m.material if main == own else mat_name[main]
            edits += [(hdr_at, bounds_at + 24, head(tmpl, bounds, ntris, drawn)),
                      (size_at, end, struct.pack('>I', len(image)) + image)]
            log(f'{name}: {m.nverts} -> {what}' + (f', material {m.material} -> {drawn}'
                                                   if tmpl is not node else ''))
            slot(node)[1].extend(subs(name, obj, node, groups, main, world, flip, m))
            target = path
        else:
            parts = key.split('.')
            branch = next(('.'.join(parts[:n]) for n in range(len(parts) - 1, 0, -1)
                           if '.'.join(parts[:n]) in tree_nodes), default)
            parent_path = part_holder(tree_nodes, branch)
            target = f'{parent_path}.{parts[-1]}' if parent_path else parts[-1]
            if only is not None and key not in only and target not in only:
                continue
            own_path = same_node(nodes, parent_path)
            if own_path is None:
                log(f'{name}: no node {parent_path} in this model for the new part, skipped')
                continue
            parent, world = nodes[own_path][0], tree_nodes[parent_path][1]
            groups = {}
            for i, mt in enumerate(obj[5]):
                groups.setdefault(known(mt), []).append(i)
            named = [k for k in groups if k]
            if named:
                main = max(named, key=lambda k: len(groups[k]))
            else:
                # the material of the nearest original part (bounds centres) in the same branch (lod0, not the
                # damage or low-detail parts), else anywhere
                c = [sum(p[i] for p in obj[0]) / len(obj[0]) for i in range(3)]
                inside = [(p, nw) for p, nw in tree_nodes.items() if p.startswith(f'{branch}.')]
                cands = [(sum((a - b) ** 2 for a, b in zip(xform(n.mesh.bounds[:3], w), c)), safe(n.mesh.material))
                         for _, (n, w) in (inside or tree_nodes.items()) if n.mesh and known(n.mesh.material)]
                if not cands:
                    log(f'{name}: no material to give the new part, skipped')
                    continue
                main = min(cands)[1]
            if None in groups:
                groups[main] = sorted(groups.get(main, []) + groups.pop(None))
            t = templates[main]
            flip = det3(world) < 0
            image, bounds, ntris, _, what = geometry(t.mesh, world, _subset(obj, groups[main]), flip, None,
                                                     new_fill(sg, t))
            new = child_name(parent, safe(parts[-1]))
            log(f'{name}: new part {parent_path + "." if parent_path else ""}{new} ({mat_name[main]}), {what}')
            # its other-material groups go below it (a stand-in node for the sub names: it has no children yet)
            kids = subs(name, obj, Node('Mesh', new, IDENTITY, t.flags, None), groups, main, world, flip, None)
            slot(parent)[1].append(node_bytes(new, t, image, bounds, ntris, kids, mat_name[main]))
            drawn = mat_name[main]
        if unknown:
            log(f'{name}: material(s) {", ".join(unknown)} not in this model and not made: drawn with {drawn}')
        if changed is not None:
            changed.append(target)
    if remove_missing is not None:
        # the parts the file was exported with but no longer has (deleted in Blender): an empty placeholder, one
        # triangle of no area on an original vertex (draws nothing; the node, its name and material stay)
        matched = {id(h[0]) for _, _, h, _ in plan if h}
        scope = remove_missing if isinstance(remove_missing, (set, frozenset)) else None
        matched_paths = [path_of[i] for i in matched]

        def arms_gone(side):
            # the file has none of that side's suspension arms (steering bars, lower wishbone, pushrod)
            return not any(f'.suspensionfull_{side}.' in p and f'.wheelandscoop{side}' not in p for p in matched_paths)
        for node, world, _, npath in sg.walk():
            m = node.mesh
            if not m or 'position' not in m.attrs or id(node) in matched or m.ntris <= 1:
                continue
            path = path_of[id(node)]
            # the top wishbones are in no exported file: in the race model skinned meshes of their own branch
            # (suspensionskinsfl, on the suspension bones), in the garage model parts the race model lacks
            # (lod0.suspensionfull_fl.topwishbonefl); they go with the rest of their side's suspension arms
            side = next((sd for sd in ('fl', 'fr') if f'suspensionskins{sd}' in npath or
                         any(n.startswith(f'topwishbone{sd}') for n in npath + (node.name,))), None)
            if side:
                # (a low detail level's file says nothing about them: they belong to the close-up car)
                if (scope and 'lod0' not in scope) or not arms_gone(side):
                    continue
            else:
                if scope and not scope.intersection(npath + (node.name,)):
                    continue
                rpath = path if ref is None else same_node(tree_nodes, path)
                if only is not None and rpath not in only:
                    continue
                if ref is not None:
                    if rpath is None or tree_nodes[rpath][0].mesh is None:
                        continue
                    world = tree_nodes[rpath][1]
            if m.skinned:
                if not side:
                    log(f'{path}: not in the file, but skinned: kept')
                    continue
                # (a skinned mesh's geometry is not rebuilt: its triangles collapse to zero area in place)
                _, _, size_at, end = node.mesh_at
                edits.append((size_at + 4, end, collapsed_image(m.image)))
                log(f'{path}: its suspension side is not in the file: removed (triangles collapsed)')
                if changed is not None:
                    changed.append(path)
                continue
            p = xform(m.attrs['position'][0], world)
            n = xform_dir(m.attrs['normal'][0], world) if m.attrs.get('normal') else (0.0, 1.0, 0.0)
            uv = tuple(m.attrs['uv0'][0][:2]) if m.attrs.get('uv0') else (0.0, 0.0)
            image, bounds, ntris, _, _ = geometry(m, world, ([p] * 3, [uv] * 3, None, [n] * 3, [(0, 1, 2)]), False)
            hdr_at, bounds_at, size_at, end = node.mesh_at
            edits += [(hdr_at, bounds_at + 24, head(node, bounds, ntris)),
                      (size_at, end, struct.pack('>I', len(image)) + image)]
            log(f'{path}: not in the file: removed (empty placeholder)')
            if changed is not None:
                changed.append(path)
    # a node that is its parent's last child ends where the parent's children end (nose.fwing in many cars' low detail
    # levels): the deeper node's new parts go in first there, else each takes the other's (2026-12-26: the nose under
    # fwing and the front wing under nose, both out of place in the game)
    for parent, blobs, _ in sorted((a for a in adds.values() if a[1]), key=lambda a: -a[0].offset):
        edits += [(parent.count_at, parent.count_at + 4, struct.pack('>I', len(parent.children) + len(blobs))),
                  (parent.children_end, parent.children_end, b''.join(blobs))]
    out = bytearray()
    p = 0
    for start, end, repl in sorted(edits, key=lambda e: e[:2]):
        if start < p:
            raise ValueError(f'overlapping edits at {start:#x}')
        out += data[p:start] + repl
        p = end
    out += data[p:]
    return bytes(out)


def removal_arg(argv):
    """--remove-missing [node names]: True (every part), a set of node names, or None (not given)."""
    if '--remove-missing' not in argv[4:]:
        return None
    i = argv.index('--remove-missing')
    names = argv[i + 1] if i + 1 < len(argv) else ''
    return set(names.split(',')) if names and not names.startswith('--') else True


def main(argv):
    if len(argv) < 2:
        print(__doc__); return 1
    sg = SceneGraph(Path(argv[1]).read_bytes())
    if argv[0] == 'tree':
        cmd_tree(sg)
    elif argv[0] == 'obj' and len(argv) > 2:
        only = set(argv[argv.index('--only') + 1].split(',')) if '--only' in argv[3:-1] else None
        cmd_obj(sg, argv[2], only)
    elif argv[0] == 'gltf' and len(argv) > 2:
        only = set(argv[argv.index('--only') + 1].split(',')) if '--only' in argv[3:-1] else None
        cmd_gltf(sg, argv[2], only)
    elif argv[0] == 'gltfimport' and len(argv) > 3:
        ref = Path(argv[argv.index('--ref') + 1]).read_bytes() if '--ref' in argv[4:-1] else None
        new = import_gltf(sg.data, Path(argv[2]).read_bytes(), ref=ref, base_dir=Path(argv[2]).parent,
                          remove_missing=removal_arg(argv))
        SceneGraph(new)     # the result must parse
        Path(argv[3]).write_bytes(new)
        print(f'{argv[3]}: {len(new)} bytes')
    elif argv[0] == 'textures' and len(argv) > 2:
        cmd_textures(sg, argv[2])
    elif argv[0] == 'objimport' and len(argv) > 3:
        ref = Path(argv[argv.index('--ref') + 1]).read_bytes() if '--ref' in argv[4:-1] else None
        new = import_obj(sg.data, Path(argv[2]).read_text(encoding='utf-8', errors='replace'), ref=ref,
                         remove_missing=removal_arg(argv))
        SceneGraph(new)     # the result must parse
        Path(argv[3]).write_bytes(new)
        print(f'{argv[3]}: {len(new)} bytes')
    elif argv[0] == 'settex' and len(argv) > 4 and len(argv) % 2 == 1:
        pairs = list(zip(argv[2:-1:2], argv[3:-1:2]))
        new = replace_textures(sg.data, [(k, texture_from_file(f, find_texture(sg, k).gtf)) for k, f in pairs])
        SceneGraph(new)     # the result must parse
        Path(argv[-1]).write_bytes(new)
        print(f'{argv[-1]}: {len(pairs)} texture(s) replaced, {len(new)} bytes')
    else:
        print(__doc__); return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
