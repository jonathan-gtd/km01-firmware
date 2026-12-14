#!/usr/bin/env python3
"""Romfs Anyka : lecture (fichiers compressés par blocs LZ4) et construction.

Entrée romfs standard (big-endian) : next|type, spec, size, checksum, nom (aligné 16), données.
Type 2 = fichier ordinaire ; type 6 (normalement socket) = fichier compressé Anyka :
  u32 taille de bloc (0x1000), u32 type (1 = LZ4), u32 taille décompressée,
  puis par bloc : u32 taille, u32 adresse (depuis le début du romfs) ;
  chaque bloc = u32 longueur + flux LZ4 « block » qui peut copier depuis les blocs précédents
  (historique de 64 Ko) ; bit 31 de la longueur = bloc stocké brut.
"""
import struct


def lz4_block_decompress(src, max_out, history=b""):
    out = bytearray(history)
    base = len(history)
    max_out += base
    i = 0
    n = len(src)
    while i < n:
        tok = src[i]; i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1; lit += b
                if b != 255: break
        out += src[i:i + lit]; i += lit
        if i >= n: break
        off = src[i] | src[i + 1] << 8; i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]; i += 1; ml += b
                if b != 255: break
        ml += 4
        start = len(out) - off
        if start < 0: raise ValueError("offset LZ4 invalide")
        for k in range(ml): out.append(out[start + k])
        if len(out) > max_out: raise ValueError("sortie LZ4 trop longue")
    return bytes(out[base:])


def read_compressed(fs, data_off):
    bs, ctype, usize = struct.unpack_from("<III", fs, data_off)
    if ctype != 1: raise ValueError(f"compression {ctype} inconnue")
    nblk = (usize + bs - 1) // bs
    out = bytearray()
    for k in range(nblk):
        csz, coff = struct.unpack_from("<II", fs, data_off + 12 + 8 * k)
        ln, = struct.unpack_from("<I", fs, coff)
        if ln & 0x80000000:                     # bloc stocké sans compression
            out += fs[coff + 4:coff + 4 + (ln & 0x7FFFFFFF)]
        else:
            out += lz4_block_decompress(fs[coff + 4:coff + 4 + ln], bs, bytes(out[-65536:]))
    if len(out) != usize: raise ValueError(f"taille {len(out)} ≠ {usize}")
    return bytes(out)


def entries(fs, off):
    while off:
        nxt, spec, size, _ = struct.unpack_from(">IIII", fs, off)
        e = fs.index(b"\0", off + 16)
        name = fs[off + 16:e].decode("latin-1")
        data = off + ((e + 1 - off + 15) & ~15)
        yield dict(off=off, type=nxt & 7, exe=bool(nxt & 8), spec=spec, size=size, name=name, data=data)
        off = nxt & ~15


def first_entry(fs):
    e = fs.index(b"\0", 16)
    return (e + 1 + 15) & ~15
