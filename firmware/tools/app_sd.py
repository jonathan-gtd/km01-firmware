#!/usr/bin/env python3
"""Prépare une carte SD de récupération KM01 (voir firmware/rootfs/kmrec).

Usage : app_sd.py <rom.bin> <dossier_carte>

Écrit <dossier_carte>/km01/app.bin (partition APP de la ROM : romfs complété à un multiple de
64 Ko) et le témoin <dossier_carte>/km01/recovery. Refuse une image sans bin/app.out ni km/start.
Carte FAT (FAT32 : 32 Go au plus, l'exFAT n'est pas lu), puis batterie débranchée et rebranchée.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_rom  # noqa: E402

rom, carte = sys.argv[1:3]
d = open(rom, "rb").read()
fs = d[build_rom.APP_START:build_rom.APP_END]
taille = struct.unpack_from(">I", fs, 8)[0]
racine = build_rom.read_tree(fs[:taille], garder_compresses=True)
manque = [p for p in ("bin/app.out", "km/start") if build_rom.find(racine, p) is None]
if manque:
    sys.exit(f"image refusée, absent : {', '.join(manque)}")
n = (taille + 65535) // 65536 * 65536
os.makedirs(os.path.join(carte, "km01"), exist_ok=True)
open(os.path.join(carte, "km01", "app.bin"), "wb").write(fs[:n])
open(os.path.join(carte, "km01", "recovery"), "w").write("récupération demandée\n")
print(f"{carte}/km01/app.bin : {n} octets (romfs {taille}) ; témoin km01/recovery posé")
