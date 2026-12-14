#!/usr/bin/env python3
"""Partition système (ROOTFS, 0x350000, 2560 Ko, romfs monté sur /) de la KM01 : celle d'origine,
retouchée SUR PLACE pour la récupération par carte SD. Aucun autre octet ne bouge : le noyau lit
/init lui-même très tôt au démarrage, on ne déplace donc aucun fichier.

Usage : build_rootfs.py <flash_origine.bin> <rom_entrée.bin> <rom_sortie.bin>

- /etc/init.d/rcS ← firmware/rootfs/rcS (celui d'origine, lignes de commentaire en moins, plus
  l'appel de /init/kmrec), réécrit dans sa propre place (1200 octets au plus).
- /init/0x431a.conf (réglage d'un capteur absent : celui de cette caméra est le 0x23360f, et
  len.bin ne liste que les pilotes) devient /init/kmrec, fichier ordinaire exécutable :
  firmware/rootfs/kmrec suivi du pilote de carte d'origine firmware/rootfs/ak_mmc.ko.
- Vérifications : seules ces deux zones changent ; tous les autres fichiers, relus et décompressés,
  sont identiques ; sommes des en-têtes justes.
- Seule la zone ROOTFS de <rom_entrée.bin> change.
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import akromfs  # noqa: E402
import build_rom  # noqa: E402

DEBUT, FIN = 0x350000, 0x5D0000
ICI = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(ICI, "..", "rootfs")


def entree(fs, chemin):
    """Entrée romfs d'un chemin (dict d'akromfs)."""
    off = akromfs.first_entry(fs)
    parts = chemin.strip("/").split("/")
    for i, part in enumerate(parts):
        e = next((x for x in akromfs.entries(fs, off) if x["name"] == part), None)
        if e is None:
            raise SystemExit(f"{chemin} absent")
        if i < len(parts) - 1:
            off = e["spec"] & ~15
    return e


def place(fs, e):
    """Octets occupés par les données du fichier (compressé : jusqu'à la fin du dernier bloc)."""
    if e["type"] == 6:
        return len(build_rom.compressed_blob(fs, e["data"]))
    return (e["size"] + 15) & ~15


def ecrire_entree(fs, e, nom, contenu, place_dispo):
    """Réécrit une entrée sur place : nom (même longueur alignée), fichier ordinaire exécutable,
    contenu, zéros jusqu'à la fin de la place, somme de l'en-tête."""
    nb = build_rom.name_bytes(nom)
    if len(nb) != e["data"] - e["off"] - 16:
        raise SystemExit(f"{nom} : longueur de nom différente")
    if len(contenu) > place_dispo:
        raise SystemExit(f"{nom} : {len(contenu)} octets > {place_dispo} disponibles")
    nxt = struct.unpack_from(">I", fs, e["off"])[0]
    struct.pack_into(">IIII", fs, e["off"], (nxt & ~15) | 8 | 2, 0, len(contenu), 0)
    fs[e["off"] + 16:e["data"]] = nb
    fs[e["data"]:e["data"] + place_dispo] = contenu + b"\0" * (place_dispo - len(contenu))
    struct.pack_into(">I", fs, e["off"] + 12, build_rom.checksum_fix(bytes(fs[e["off"]:e["data"]])))


def main():
    orig, src_rom, sortie = sys.argv[1:4]
    o = open(orig, "rb").read()
    taille = struct.unpack_from(">I", o, DEBUT + 8)[0]
    fs0 = o[DEBUT:DEBUT + taille]
    fs = bytearray(fs0)

    rcs = open(os.path.join(SRC, "rcS"), "rb").read()
    module = open(os.path.join(SRC, "ak_mmc.ko"), "rb").read()
    script = open(os.path.join(SRC, "kmrec"), "rb").read().replace(b"@TAILLE_MODULE@", str(len(module)).encode())
    kmrec = script + module

    e_rcs = entree(fs0, "etc/init.d/rcS")
    e_conf = entree(fs0, "init/0x431a.conf")
    zones = [(e_rcs["off"], e_rcs["data"] + place(fs0, e_rcs)), (e_conf["off"], e_conf["data"] + place(fs0, e_conf))]
    ecrire_entree(fs, e_rcs, "rcS", rcs, place(fs0, e_rcs))
    ecrire_entree(fs, e_conf, "kmrec", kmrec, place(fs0, e_conf))

    # seules les deux zones ont changé
    for i in range(0, taille, 16):
        if fs[i:i + 16] != fs0[i:i + 16] and not any(a <= i < b for a, b in zones):
            raise SystemExit(f"octets modifiés hors des zones prévues : {i:#x}")
    if sum(struct.unpack(">128I", bytes(fs[:512]))) & 0xFFFFFFFF:
        raise SystemExit("somme de l'en-tête de volume fausse")

    # relecture complète : tout identique sauf rcS, 0x431a.conf → kmrec
    avant, apres = build_rom.flatten(build_rom.read_tree(fs0)), build_rom.flatten(build_rom.read_tree(bytes(fs)))
    avant.pop("/init/0x431a.conf")
    avant.pop("/etc/init.d/rcS")
    a_rcs, a_kmrec = apres.pop("/etc/init.d/rcS"), apres.pop("/init/kmrec")
    if avant != apres:
        raise SystemExit(f"fichiers d'origine altérés : {sorted(set(avant.items()) ^ set(apres.items()))[:5]}")
    if a_rcs != ("file", True, hashlib.sha256(rcs).hexdigest()) or a_kmrec != ("file", True, hashlib.sha256(kmrec).hexdigest()):
        raise SystemExit("rcS ou kmrec relu différent")

    def sommes(off):
        for x in akromfs.entries(bytes(fs), off):
            nb = len(build_rom.name_bytes(x["name"]))
            if sum(struct.unpack(f">{(16 + nb) // 4}I", bytes(fs[x["off"]:x["off"] + 16 + nb]))) & 0xFFFFFFFF:
                raise SystemExit(f"somme d'en-tête fausse : {x['name']}")
            if x["type"] == 1 and x["name"] not in (".", ".."):
                sommes(x["spec"] & ~15)
    sommes(akromfs.first_entry(bytes(fs)))

    d = bytearray(open(src_rom, "rb").read())
    assert len(d) == 16 << 20
    if d[DEBUT:FIN] != o[DEBUT:FIN]:
        raise SystemExit("la zone ROOTFS de la ROM d'entrée n'est pas celle d'origine")
    d[DEBUT:DEBUT + taille] = fs
    open(sortie, "wb").write(d)
    print(f"rcS : {len(rcs)} octets ; kmrec : {len(kmrec)} octets (script {len(script)} + pilote {len(module)}) ; "
          f"zones modifiées : {', '.join(f'{a:#x}-{b:#x}' for a, b in zones)}")
    print(f"sha256 {hashlib.sha256(d).hexdigest()}  {sortie}")


if __name__ == "__main__":
    main()
