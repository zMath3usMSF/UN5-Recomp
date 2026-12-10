"""Minimal CCS (CyberConnect2 CCSF) reader for UN5 menu files.

Layout (see Al-Hydra/blender_ccs_importer): chunks = u16 type, u16 0xCCCC,
u32 size in words, payload.  0x0001 header, 0x0002 index (paths/names),
0x0003 setup, then asset chunks until 0x0005 stream.  Every asset chunk
starts with u32 index into the names table.
"""
import gzip
import struct

T_OBJECT, T_MATERIAL, T_TEXTURE, T_CLUT, T_MODEL, T_CLUMP, T_STREAM = (
    0x0100, 0x0200, 0x0300, 0x0400, 0x0800, 0x0900, 0x0005)


def load(path):
    data = open(path, 'rb').read()
    gz = data[:2] == b'\x1f\x8b'
    if gz:
        data = gzip.decompress(data)
    return bytearray(data), gz


def _texture_size(d, o, declared):
    """Texture chunks declare 0x32 extra words; compute the real length."""
    ttype, mips = d[o + 13], d[o + 14]
    w, h = d[o + 16], d[o + 17]
    if w == 0xFF or h == 0xFF or ttype in (0x87, 0x88, 0x89):
        return declared
    p = o + 20
    n = struct.unpack_from('<I', d, p + 4)[0] * 4
    p += 8 + n
    for _ in range(mips):
        p += 8 + struct.unpack_from('<I', d, p + 4)[0] * 4
    return p - o


class Chunk:
    def __init__(self, ctype, off, size, index=None, name='', path=''):
        self.type, self.off, self.size = ctype, off, size  # off = payload
        self.index, self.name, self.path = index, name, path


class CCS:
    def __init__(self, data):
        self.data = data
        u32 = lambda o: struct.unpack_from('<I', data, o)[0]
        assert u32(0) & 0xFFFF == 1, 'not a CCS'
        self.version = u32(0x2C)
        p = 8 + u32(4) * 4
        assert u32(p) & 0xFFFF == 2
        isz = u32(p + 4) * 4
        npaths, nnames = u32(p + 8), u32(p + 12)
        q = p + 16
        cstr = lambda b: b.split(b'\0')[0].decode('cp932', 'replace')
        self.paths = [cstr(data[q + i * 32:q + i * 32 + 32]) for i in range(npaths)]
        q += npaths * 32
        self.names = []
        for i in range(nnames):
            nm = cstr(data[q:q + 30])
            pi = struct.unpack_from('<H', data, q + 30)[0]
            self.names.append((nm, self.paths[pi] if pi < npaths else ''))
            q += 32
        p = p + 8 + isz
        self.chunks = []
        self.resyncs = []
        while p + 8 <= len(data):
            t, mark = struct.unpack_from('<HH', data, p)
            size = u32(p + 4) * 4
            if t == T_STREAM and mark == 0xCCCC:
                self.stream_off = p
                break
            if mark == 0xCCCC and t == T_TEXTURE:
                size = _texture_size(data, p + 8, size)
            elif mark == 0xCCCC and t == T_CLUT:
                size = 20 + u32(p + 8 + 16) * 4
            if mark != 0xCCCC or p + 8 + size > len(data):
                # some chunk sizes (deformable models) are not exact: resync
                # on the next 0xCCCC marker
                p += 4
                while p + 8 <= len(data) and struct.unpack_from('<H', data, p + 2)[0] != 0xCCCC:
                    p += 4
                if self.chunks:
                    self.chunks[-1].size = p - self.chunks[-1].off
                    self.resyncs.append(self.chunks[-1])
                continue
            c = Chunk(t, p + 8, size)
            if t != 3 and size >= 4:
                c.index = u32(p + 8)
                if c.index < len(self.names):
                    c.name, c.path = self.names[c.index]
            self.chunks.append(c)
            p += 8 + size
        self.by_index = {c.index: c for c in self.chunks if c.index is not None and c.type != 0x2000}

    def models(self):
        return [c for c in self.chunks if c.type == T_MODEL]


class RigidMesh:
    """Rigid mesh inside a model chunk: positions are int16 xyz at pos_off."""
    def __init__(self, parent, material, count, pos_off, uv_off):
        self.parent, self.material, self.count = parent, material, count
        self.pos_off, self.uv_off = pos_off, uv_off


def parse_model(ccs, c):
    d = ccs.data
    o = c.off
    _, scale = struct.unpack_from('<If', d, o)
    mtype, mflags, nmesh = struct.unpack_from('<BBH', d, o + 8)
    llc = d[o + 16]
    p = o + 20
    if ccs.version > 0x110:
        p += 8
    if (mtype & 1) == 0 and (mtype & 4) and ccs.version > 0x111:
        p += llc
        p = (p + 3) & ~3
    info = dict(scale=scale, type=mtype, flags=mflags, nmesh=nmesh, meshes=[])
    if mtype & ~1:  # deformable / trilist / shadow: not handled
        return info
    tanbin = struct.unpack_from('<H', d, o + 18)[0]
    for _ in range(nmesh):
        parent, mat, n = struct.unpack_from('<III', d, p)
        p += 12
        pos = p
        p = (p + n * 6 + 3) & ~3
        p += n * 4                      # normals
        if (mflags & 2) == 0:
            p += n * 4                  # colours
        uv = None
        if (mflags & 4) == 0:
            uv = p
            p += n * (8 if ccs.version >= 0x125 else 4)
        if tanbin:
            p += n * 8
        info['meshes'].append(RigidMesh(parent, mat, n, pos, uv))
    info['end'] = p
    return info


def verts(ccs, mesh):
    return [struct.unpack_from('<hhh', ccs.data, mesh.pos_off + i * 6) for i in range(mesh.count)]


def anim_subchunks(ccs, c):
    """Yield (type, payload offset, frame) of the sub-chunks of an animation chunk."""
    d = ccs.data
    p, end, frame = c.off + 12, c.off + c.size, 0
    while p + 8 <= end:
        t = struct.unpack_from('<H', d, p)[0]
        size = struct.unpack_from('<I', d, p + 4)[0] * 4
        q = p + 8
        if t == 0xFF01:
            frame = struct.unpack_from('<i', d, q)[0]
            if frame < 0:
                return
        yield t, q, frame
        p = q + size


def object_position_x_offsets(ccs, names):
    """File offsets of every X position float of the given objects: clump bind
    pose, animation controllers (constant or keyframed) and object frames."""
    d = ccs.data
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    nm = lambda i: ccs.names[i][0] if i < len(ccs.names) else ''
    out = []
    for c in ccs.chunks:
        if c.type == T_CLUMP and ccs.version > 0x110:
            n = u32(c.off + 4)
            bones = c.off + 8 + 4 * n
            for j in range(n):
                if nm(u32(c.off + 8 + 4 * j)) in names:
                    out.append(bones + j * 36)
        elif c.type == 0x0700:
            for t, q, _ in anim_subchunks(ccs, c):
                if t == 0x0102 and nm(u32(q)) in names:
                    flags, r = u32(q + 4), q + 8
                    if flags & 7 == 1:
                        out.append(r)
                    elif flags & 7 == 2:
                        out += [r + 4 + 16 * k + 4 for k in range(u32(r))]
                elif t == 0x0101 and nm(u32(q)) in names and not u32(q + 4) & 2:
                    out.append(q + 8)
    return out


def clump_position_x_offsets(ccs, names):
    """File offsets of the clump bind pose X of the given objects."""
    d = ccs.data
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    nm = lambda i: ccs.names[i][0] if i < len(ccs.names) else ''
    out = []
    for c in ccs.chunks:
        if c.type == T_CLUMP and ccs.version > 0x110:
            n = u32(c.off + 4)
            for j in range(n):
                if nm(u32(c.off + 8 + 4 * j)) in names:
                    out.append(c.off + 8 + 4 * n + j * 36)
    return out


def model_world_x(ccs, model):
    """X of the clump bind pose of the object that draws this model (0 if none)."""
    d = ccs.data
    u32 = lambda o: struct.unpack_from('<I', d, o)[0]
    objs = {c.index for c in ccs.chunks if c.type == T_OBJECT and u32(c.off + 8) == model.index}
    for c in ccs.chunks:
        if c.type == T_CLUMP and ccs.version > 0x110:
            n = u32(c.off + 4)
            for j in range(n):
                if u32(c.off + 8 + 4 * j) in objs:
                    return struct.unpack_from('<f', d, c.off + 8 + 4 * n + j * 36)[0]
    return 0.0


def read_track(d, r, mode, kind):
    """Decode one controller track at r. kind: 'vec' (3 floats), 'quat', 'float'.
    Returns (keys, next offset); keys = {frame: tuple}."""
    n = {'vec': 3, 'quat': 4, 'float': 1}[kind]
    if mode == 1 and kind != 'quat':
        return {0: struct.unpack_from(f'<{n}f', d, r)}, r + 4 * n
    if (mode == 2 and kind != 'quat') or (mode == 4 and kind == 'quat'):
        cnt = struct.unpack_from('<I', d, r)[0]
        keys = {}
        for k in range(cnt):
            o = r + 4 + k * (4 + 4 * n)
            keys[struct.unpack_from('<i', d, o)[0]] = struct.unpack_from(f'<{n}f', d, o + 4)
        return keys, r + 4 + cnt * (4 + 4 * n)
    return {}, r


def object_controller(d, q):
    """Parse an object controller (0x0102) payload: dict of tracks + offsets."""
    obj, flags = struct.unpack_from('<II', d, q)
    r = q + 8
    out = {'obj': obj, 'flags': flags}
    out['pos_off'] = r
    out['pos'], r = read_track(d, r, flags & 7, 'vec')
    out['rot'], r = read_track(d, r, (flags >> 3) & 7, 'vec')
    out['quat'], r = read_track(d, r, (flags >> 3) & 7, 'quat')
    out['scale_off'] = r
    out['scale'], r = read_track(d, r, (flags >> 6) & 7, 'vec')
    out['opacity'], r = read_track(d, r, (flags >> 9) & 7, 'float')
    return out
