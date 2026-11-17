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
