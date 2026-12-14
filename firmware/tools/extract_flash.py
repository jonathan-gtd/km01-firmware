#!/usr/bin/env python3
"""Extrait une copie de flash KM01 : les deux romfs et la partition JFFS2 de configuration.

Usage : extract_flash.py <dump.bin> <dossier_sortie>

- romfs : format Linux (big-endian, en-têtes alignés sur 16 octets) ;
- JFFS2 : petit-boutiste ; pour chaque inode, on garde la version la plus récente de chaque
  morceau. Compressions gérées : aucune (0), zlib (6), rtime (2). Une autre compression est signalée.
"""
import os
import struct
import sys
import zlib

ROMFS = (0x350000, 0x5D0000)
JFFS2_START = 0xF70000


def lcrc(b):
    return (~zlib.crc32(b, 0xFFFFFFFF)) & 0xFFFFFFFF


def romfs_extract(d, base, out):
    name_end = d.index(b"\0", base + 16)
    hdr = (name_end + 1 - base + 15) & ~15

    def walk(off, path):
        while off:
            nxt, spec, size, _ = struct.unpack(">IIII", d[base + off:base + off + 16])
            ftype = nxt & 7
            nxt &= ~15
            ne = d.index(b"\0", base + off + 16)
            name = d[base + off + 16:ne].decode("latin-1")
            data = base + off + ((ne + 1 - (base + off) + 15) & ~15)
            p = os.path.join(path, name)
            if name not in (".", ".."):
                if ftype == 1:                      # dossier
                    os.makedirs(p, exist_ok=True)
                    walk(spec & ~15, p)
                elif ftype == 2:                    # fichier
                    with open(p, "wb") as f:
                        f.write(d[data:data + size])
                elif ftype == 3:                    # lien symbolique
                    if not os.path.lexists(p):
                        os.symlink(d[data:data + size].decode("latin-1"), p)
                elif ftype == 0:                    # lien dur
                    pass
                else:                               # périphériques, fifos : ignorés
                    pass
            off = nxt

    os.makedirs(out, exist_ok=True)
    first = struct.unpack(">I", d[base + hdr:base + hdr + 4])[0]
    walk(hdr, out)
    return first


def rtime_decompress(src, dlen):
    out = bytearray()
    positions = [0] * 256
    i = 0
    while len(out) < dlen and i + 1 < len(src):
        value = src[i]
        repeat = src[i + 1]
        i += 2
        out.append(value)
        backoffs = positions[value]
        positions[value] = len(out)
        for k in range(repeat):
            out.append(out[backoffs + k])
    return bytes(out[:dlen])


def jffs2_extract(d, start, out):
    dirents = {}        # ino -> (version, pino, name, type)
    inodes = {}         # ino -> list of (version, offset, dsize, data, mode, isize)
    off = start
    unknown_compr = set()
    while off < len(d) - 12:
        magic, ntype, tot, hcrc = struct.unpack("<HHII", d[off:off + 12])
        if magic != 0x1985 or tot < 12 or off + tot > len(d) or lcrc(d[off:off + 8]) != hcrc:
            off += 4
            continue
        if ntype == 0xE001:
            pino, ver, ino, _mct, nsize, dtype = struct.unpack("<IIIIBB", d[off + 12:off + 30])
            name = d[off + 0x28:off + 0x28 + nsize].decode("latin-1")
            key = (pino, name)
            if key not in dirents or dirents[key][0] < ver:
                dirents[key] = (ver, ino, dtype)
        elif ntype == 0xE002:
            (ino, ver, mode, _uid, _gid, isize, _a, _m, _c, foff, csize, dsize, compr) = \
                struct.unpack("<IIIHHIIIIIIIB", d[off + 12:off + 0x39])
            raw = d[off + 0x44:off + 0x44 + csize]
            if compr == 0:
                data = raw[:dsize]
            elif compr == 6:
                data = zlib.decompress(raw)[:dsize]
            elif compr == 2:
                data = rtime_decompress(raw, dsize)
            else:
                unknown_compr.add(compr)
                data = b""
            inodes.setdefault(ino, []).append((ver, foff, dsize, data, mode, isize))
        off += (tot + 3) & ~3

    # arbre : dirent le plus récent par (parent, nom) ; ino 0 = supprimé
    children = {}
    for (pino, name), (_ver, ino, dtype) in dirents.items():
        if ino:
            children.setdefault(pino, []).append((name, ino, dtype))

    def content(ino):
        nodes = sorted(inodes.get(ino, []), key=lambda n: n[0])
        if not nodes:
            return b"", 0
        isize = nodes[-1][5]
        buf = bytearray(isize)
        for _ver, foff, dsize, data, _mode, _isize in nodes:
            buf[foff:foff + len(data)] = data
        return bytes(buf[:isize]), nodes[-1][4]

    def walk(pino, path):
        for name, ino, dtype in children.get(pino, []):
            p = os.path.join(path, name)
            if dtype == 4:
                os.makedirs(p, exist_ok=True)
                walk(ino, p)
            elif dtype == 10:
                if not os.path.lexists(p):
                    os.symlink(content(ino)[0].decode("latin-1"), p)
            else:
                with open(p, "wb") as f:
                    f.write(content(ino)[0])

    os.makedirs(out, exist_ok=True)
    walk(1, out)
    return unknown_compr


def main():
    dump, outdir = sys.argv[1], sys.argv[2]
    d = open(dump, "rb").read()
    for base in ROMFS:
        romfs_extract(d, base, os.path.join(outdir, f"romfs_{base:#x}"))
    unk = jffs2_extract(d, JFFS2_START, os.path.join(outdir, "jffs2"))
    if unk:
        print("compressions JFFS2 non gérées :", sorted(unk))


if __name__ == "__main__":
    main()
