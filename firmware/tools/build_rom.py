#!/usr/bin/env python3
"""Construit la ROM KM01 : copie de flash d'origine + partition APP (/usr) reconstruite.

Usage : build_rom.py <flash_origine.bin> <dossier_ajouts_usr> <sortie.bin> [--seul]

--seul : la partition APP ne contient QUE <dossier_ajouts_usr> (sortie de Buildroot, target/usr) ;
         rien du contenu d'origine n'est gardé.
--origine : garde tout le contenu d'origine, application comprise, sans le décompresser, et y
         ajoute <dossier_ajouts_usr> (essais avec l'appli d'origine).

- La partition APP (0x5D0000, 9856 Ko, romfs monté sur /usr) est relue : les fichiers
  compressés Anyka (LZ4 par blocs) sont décompressés.
- On retire l'application d'origine et son outil de mise à jour par le cloud, puis on ajoute
  le contenu de <dossier_ajouts_usr> (bin/app.out = notre lanceur, km/…).
- On écrit un romfs standard non compressé, on le relit et on compare chaque fichier.
- Tout le reste de la flash (U-Boot, noyau, ROOTFS, CONF, FACTORY) est recopié à l'identique.
"""
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import akromfs  # noqa: E402

APP_START, APP_END = 0x5D0000, 0xF70000
RETIRER = {"bin/app.out", "bin/nk_upgarde"}


class Node:
    def __init__(self, kind, name, exe=False, data=b"", target="", spec=0):
        self.kind, self.name, self.exe = kind, name, exe   # kind: dir, file, link, dev
        self.data, self.target, self.spec = data, target, spec
        self.children = []
        self.off = 0


def read_tree(fs, garder_compresses=False):
    def walk(off, node):
        for e in akromfs.entries(fs, off):
            if e["name"] in (".", ".."):
                continue
            t = e["type"]
            if t == 1:
                n = Node("dir", e["name"], True)
                walk(e["spec"] & ~15, n)
            elif t == 2:
                n = Node("file", e["name"], e["exe"], fs[e["data"]:e["data"] + e["size"]])
            elif t == 6 and garder_compresses:
                n = Node("comp", e["name"], e["exe"], compressed_blob(fs, e["data"]))
                n.size, n.orig_data = e["size"], e["data"]
            elif t == 6:
                n = Node("file", e["name"], e["exe"], akromfs.read_compressed(fs, e["data"]))
            elif t == 3:
                n = Node("link", e["name"], target=fs[e["data"]:e["data"] + e["size"]].decode("latin-1"))
            elif t in (4, 5, 7):
                n = Node("dev", e["name"], spec=e["spec"])
                n.devtype = t
            else:
                raise ValueError(f"type {t} non géré : {e['name']}")
            node.children.append(n)

    root = Node("dir", ".", True)
    walk(akromfs.first_entry(fs), root)
    return root


def compressed_blob(fs, data_off):
    """Octets d'un fichier compressé Anyka (en-tête, table, blocs), du début des données à la fin du dernier bloc."""
    bs, _ct, us = struct.unpack_from("<III", fs, data_off)
    n = (us + bs - 1) // bs
    fin = data_off + 12 + 8 * n
    for k in range(n):
        csz, coff = struct.unpack_from("<II", fs, data_off + 12 + 8 * k)
        fin = max(fin, coff + csz)
    return bytes(fs[data_off:fin])


def relocate_blob(blob, old_off, new_off):
    """La table des blocs donne des adresses absolues dans le romfs : on les décale."""
    b = bytearray(blob)
    bs, _ct, us = struct.unpack_from("<III", b, 0)
    for k in range((us + bs - 1) // bs):
        csz, coff = struct.unpack_from("<II", b, 12 + 8 * k)
        struct.pack_into("<II", b, 12 + 8 * k, csz, coff - old_off + new_off)
    return bytes(b)


def find(root, path, create=False):
    node = root
    for part in [p for p in path.split("/") if p]:
        nxt = next((c for c in node.children if c.name == part), None)
        if nxt is None:
            if not create:
                return None
            nxt = Node("dir", part, True)
            node.children.append(nxt)
        node = nxt
    return node


def remove(root, path):
    d, _, name = path.rpartition("/")
    parent = find(root, d)
    parent.children = [c for c in parent.children if c.name != name]


def overlay(root, src):
    for dirpath, dirs, files in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        parent = find(root, "" if rel == "." else rel, create=True)
        liens = [d for d in dirs if os.path.islink(os.path.join(dirpath, d))]   # os.walk ne les suit pas
        for f in sorted(files + liens):
            p = os.path.join(dirpath, f)
            parent.children = [c for c in parent.children if c.name != f]
            if os.path.islink(p):
                parent.children.append(Node("link", f, target=os.readlink(p)))
            else:
                exe = bool(os.stat(p).st_mode & 0o111)
                parent.children.append(Node("file", f, exe, open(p, "rb").read()))


def pad16(n):
    return (n + 15) & ~15


def name_bytes(name):
    b = name.encode("latin-1") + b"\0"
    return b + b"\0" * (pad16(len(b)) - len(b))


def checksum_fix(blob):
    """Valeur à mettre dans le champ checksum pour que la somme des mots BE fasse 0."""
    s = sum(struct.unpack(f">{len(blob) // 4}I", blob)) & 0xFFFFFFFF
    return (-s) & 0xFFFFFFFF


def build(root, volname="romfs"):
    # Disposition : en-tête de volume, puis chaque répertoire = ".", "..", enfants.
    hdr = b"-rom1fs-" + b"\0" * 8 + name_bytes(volname)
    entries = []          # (node_or_marker, parent_dir_node)

    def layout(dirnode, parent, off):
        dirnode.first = off
        dot = ("dot", dirnode, parent)
        dotdot = ("dotdot", dirnode, parent)
        items = [dot, dotdot] + sorted(dirnode.children, key=lambda c: c.name)
        for it in items:
            if isinstance(it, tuple):
                it_name = "." if it[0] == "dot" else ".."
                size = 16 + len(name_bytes(it_name))
                entries.append((it, off))
                if it[0] == "dot" and dirnode is root:
                    root.off = off
                off += size
            else:
                it.off = off
                nb = len(name_bytes(it.name))
                body = 0
                if it.kind == "file":
                    body = pad16(len(it.data))
                elif it.kind == "comp":
                    body = pad16(len(it.data))
                elif it.kind == "link":
                    body = pad16(len(it.target) + 1)
                entries.append((it, off))
                off += 16 + nb + body
        # Ordre déterministe des sous-répertoires : « km » en dernier à la racine afin qu'une
        # modification de script (/usr/km/*) ne décale aucun binaire et ne touche que 2-4 blocs flash.
        dirs = [c for c in dirnode.children if c.kind == "dir"]
        dirs.sort(key=lambda c: (1 if (dirnode is root and c.name == "km") else 0, c.name))
        for c in dirs:
            off = layout(c, dirnode, off)
        return off

    total = layout(root, root, len(hdr))
    total_padded = (total + 1023) & ~1023
    img = bytearray(b"\0" * total_padded)
    img[:len(hdr)] = hdr

    # chaînage : next = entrée suivante du même répertoire
    order = {}

    def collect(dirnode):
        lst = [e for e in entries if (isinstance(e[0], tuple) and e[0][1] is dirnode)]
        kids = sorted(dirnode.children, key=lambda c: c.name)
        lst += [(c, c.off) for c in kids]
        order[id(dirnode)] = lst
        for c in kids:
            if c.kind == "dir":
                collect(c)

    collect(root)

    for dirid, lst in order.items():
        for i, (it, off) in enumerate(lst):
            nxt = lst[i + 1][1] if i + 1 < len(lst) else 0
            if isinstance(it, tuple):
                kind, dirnode, parent = it
                nm = "." if kind == "dot" else ".."
                if kind == "dot" and dirnode is root:
                    t, spec = 1 | 8, root.first          # le « . » de la racine est le répertoire
                elif kind == "dot":
                    t, spec = 0, dirnode.off               # lien dur vers l'en-tête du répertoire
                else:
                    t, spec = 0, (root.first if parent is root else parent.off)
                body = b""
                size = 0
            else:
                nm = it.name
                if it.kind == "dir":
                    t, spec, size, body = 1 | 8, it.first, 0, b""
                elif it.kind == "file":
                    t, spec, size, body = 2 | (8 if it.exe else 0), 0, len(it.data), it.data
                elif it.kind == "comp":
                    data_off = off + 16 + len(name_bytes(it.name))
                    t, spec, size = 6 | (8 if it.exe else 0), 0, it.size
                    body = relocate_blob(it.data, it.orig_data, data_off)
                elif it.kind == "link":
                    tb = it.target.encode("latin-1") + b"\0"
                    t, spec, size, body = 3, 0, len(tb) - 1, tb
                else:
                    t, spec, size, body = it.devtype, it.spec, 0, b""
            nb = name_bytes(nm)
            h = bytearray(struct.pack(">IIII", nxt | t, spec, size, 0) + nb)
            struct.pack_into(">I", h, 12, checksum_fix(bytes(h)))
            img[off:off + len(h)] = h
            img[off + len(h):off + len(h) + len(body)] = body

    struct.pack_into(">I", img, 8, total_padded)
    struct.pack_into(">I", img, 12, checksum_fix(bytes(img[:512])))
    return bytes(img)


def flatten(node, prefix=""):
    out = {}
    for c in node.children:
        p = f"{prefix}/{c.name}"
        if c.kind == "dir":
            out[p] = ("dir",)
            out.update(flatten(c, p))
        elif c.kind == "file":
            out[p] = ("file", c.exe, hashlib.sha256(c.data).hexdigest())
        elif c.kind == "comp":
            out[p] = ("comp", c.exe, c.size)
        elif c.kind == "link":
            out[p] = ("link", c.target)
        else:
            out[p] = ("dev", c.devtype, c.spec)
    return out


def main():
    src, add, dst = sys.argv[1:4]
    seul = '--seul' in sys.argv[4:]
    origine = '--origine' in sys.argv[4:]
    d = bytearray(open(src, "rb").read())
    assert len(d) == 16 << 20
    old_size = struct.unpack_from(">I", d, APP_START + 8)[0]
    fs = bytes(d[APP_START:APP_START + old_size])
    if seul:
        root = Node("dir", ".", True)
    elif origine:
        root = read_tree(fs, garder_compresses=True)
    else:
        root = read_tree(fs)
        for p in RETIRER:
            remove(root, p)
    overlay(root, add)
    # garde-fou : sans /usr/bin/app.out, rien ne démarre (ni Wi-Fi ni SSH) ; erreur classique :
    # donner le dossier parent (usr-vXXX) au lieu du contenu de /usr (usr-vXXX/usr)
    for indispensable in ("bin/app.out", "km/start"):
        if find(root, indispensable) is None:
            raise SystemExit(f"{indispensable} absent de la partition APP : <dossier_ajouts_usr> doit être le contenu de /usr")
    img = build(root)
    if len(img) > APP_END - APP_START:
        raise SystemExit(f"romfs trop gros : {len(img)} > {APP_END - APP_START}")

    # vérification : relecture et comparaison
    if sum(struct.unpack(">128I", img[:512])) & 0xFFFFFFFF:
        raise SystemExit("somme de l'en-tête de volume fausse")
    back = flatten(read_tree(img, garder_compresses=origine))
    want = flatten(root)
    if origine:   # contenu décompressé des fichiers d'origine gardés compressés : identique
        avant, apres = flatten(read_tree(fs)), flatten(read_tree(img))
        for p, v in want.items():
            if v[0] == "comp" and avant.get(p) != apres.get(p):
                raise SystemExit(f"fichier d'origine altéré : {p}")
    if back != want:
        diff = set(back.items()) ^ set(want.items())
        raise SystemExit(f"relecture différente : {sorted(diff)[:5]}")
    off = akromfs.first_entry(img)

    def check_headers(off):
        for e in akromfs.entries(img, off):
            nb = len(name_bytes(e["name"]))
            if sum(struct.unpack(f">{(16 + nb) // 4}I", img[e["off"]:e["off"] + 16 + nb])) & 0xFFFFFFFF:
                raise SystemExit(f"somme d'en-tête fausse : {e['name']}")
            if e["type"] == 1 and e["name"] not in (".", ".."):
                check_headers(e["spec"] & ~15)
    check_headers(off)

    d[APP_START:APP_END] = img + b"\xff" * (APP_END - APP_START - len(img))
    open(dst, "wb").write(d)
    print(f"APP : {len(img)} octets sur {APP_END - APP_START} ({len(want)} entrées, relecture identique)")
    print(f"sha256 {hashlib.sha256(d).hexdigest()}  {dst}")


if __name__ == "__main__":
    main()
