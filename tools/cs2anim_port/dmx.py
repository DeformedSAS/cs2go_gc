"""Minimal reader for Valve binary DMX, encoding 9 (what Source 2 decompilers write)."""
import struct

def load(path):
    d = open(path, 'rb').read()
    p = d.index(b'\x00') + 1
    def u32():
        nonlocal p
        v = struct.unpack_from('<i', d, p)[0]; p += 4; return v
    def cstr():
        nonlocal p
        e = d.index(b'\x00', p); s = d[p:e].decode('utf-8', 'replace'); p = e + 1; return s
    for _ in range(u32()):                      # prefix elements, inline names/strings
        for _ in range(u32()):
            cstr(); t = d[p]; p += 1; value(t) if False else None
            raise ValueError('prefix attributes not supported')
    strings = [cstr() for _ in range(u32())]
    elems = []
    for _ in range(u32()):
        etype = strings[u32()]; name = strings[u32()]; p += 16
        elems.append({'_type': etype, '_name': name})
    fixed = {3: 4, 4: 1, 8: 4, 9: 4, 10: 8, 11: 12, 12: 16, 13: 12, 14: 16, 15: 64}
    fmt = {2: '<i', 3: '<f', 7: '<i', 8: '4B', 9: '<2f', 10: '<3f', 11: '<3f', 12: '<4f', 13: '<3f', 14: '<4f', 15: '<16f'}
    def value(t):
        nonlocal p
        if t == 1:
            i = u32()
            if i == -2: cstr(); return None
            return elems[i] if i >= 0 else None
        if t == 2: return u32()
        if t == 3: v = struct.unpack_from('<f', d, p)[0]; p += 4; return v
        if t == 4: v = d[p] != 0; p += 1; return v
        if t == 5: return strings[u32()]
        if t == 6:
            n = u32(); v = d[p:p + n]; p += n; return v
        if t == 7: return u32() / 10000.0        # time
        if t == 8: v = d[p:p + 4]; p += 4; return v
        size = {9: 8, 10: 12, 11: 16, 12: 12, 13: 16, 14: 64}.get(t)
        if size:
            v = struct.unpack_from('<%df' % (size // 4), d, p); p += size; return v
        if t == 15: v = struct.unpack_from('<Q', d, p)[0]; p += 8; return v
        if t == 16: v = d[p]; p += 1; return v
        raise ValueError('attribute type %d at %d' % (t, p))
    for e in elems:
        for _ in range(u32()):
            name = strings[u32()]; t = d[p]; p += 1
            if t >= 32:
                t -= 32; n = u32()
                if t == 5: e[name] = [cstr() for _ in range(n)]
                else: e[name] = [value(t) for _ in range(n)]
            else:
                e[name] = value(t)
    return elems
