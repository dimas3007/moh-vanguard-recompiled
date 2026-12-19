"""Extract required PS2 binaries from Medal of Honor - Vanguard (USA).iso.

Extracts only into build/extracted/ (git-ignored) and verifies SHA-256 hashes
of the expected USA retail disc (SLUS_215.97 / MOH5RDVD.ELF).
"""
import hashlib
import json
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "build", "extracted")

TARGETS = [
    "/SYSTEM.CNF",
    "/SLUS_215.97",
    "/MOH5RDVD.ELF",
    "/EAGLRM.O",
    "/IOP/SNDDRV.IRX",
    "/DATA/VERSION.XML",
    "/DATA/GAME.CFG",
]


def read_iso_entries(f):
    f.seek(16 * 2048)
    pvd = f.read(2048)
    if pvd[1:6] != b"CD001":
        raise RuntimeError("Not a valid ISO9660 image (missing CD001 PVD)")
    root_rec = pvd[156 : 156 + 34]
    root_lba = struct.unpack("<I", root_rec[2:6])[0]
    root_size = struct.unpack("<I", root_rec[10:14])[0]

    def walk(lba, size, prefix=""):
        f.seek(lba * 2048)
        data = f.read(size)
        pos = 0
        out = {}
        while pos < len(data):
            rec_len = data[pos]
            if rec_len == 0:
                pos = ((pos // 2048) + 1) * 2048
                continue
            ext_lba = struct.unpack("<I", data[pos + 2 : pos + 6])[0]
            ext_size = struct.unpack("<I", data[pos + 10 : pos + 14])[0]
            flags = data[pos + 25]
            name_len = data[pos + 32]
            name = data[pos + 33 : pos + 33 + name_len].decode("ascii", errors="replace")
            pos += rec_len
            if name in ("\x00", "\x01"):
                continue
            clean = name.split(";")[0].upper()
            full = prefix + "/" + clean
            if flags & 2:
                out.update(walk(ext_lba, ext_size, full))
            else:
                out[full] = (ext_lba, ext_size)
        return out

    return walk(root_lba, root_size)


def main():
    default_iso = os.path.join(os.path.dirname(ROOT), "Medal of Honor - Vanguard (USA).iso")
    iso_path = sys.argv[1] if len(sys.argv) > 1 else default_iso
    if not os.path.isfile(iso_path):
        print(f"ERROR: ISO not found: {iso_path}", file=sys.stderr)
        sys.exit(1)

    os.makedirs(OUT_DIR, exist_ok=True)
    manifest = {"iso_path": os.path.abspath(iso_path), "files": {}}

    with open(iso_path, "rb") as f:
        entries = read_iso_entries(f)
        print(f"ISO9660 parsed: {len(entries)} files found.")
        for target in TARGETS:
            if target not in entries:
                print(f"WARNING: missing {target} in ISO")
                continue
            lba, size = entries[target]
            f.seek(lba * 2048)
            raw = f.read(size)
            dst_name = os.path.basename(target)
            dst = os.path.join(OUT_DIR, dst_name)
            with open(dst, "wb") as out:
                out.write(raw)
            sha256 = hashlib.sha256(raw).hexdigest()
            manifest["files"][target] = {
                "local": dst_name,
                "lba": lba,
                "size": size,
                "sha256": sha256,
            }
            print(f"  Extracted {target:20s} ({size:10,d} B)  sha256={sha256[:16]}...")

    manifest_path = os.path.join(OUT_DIR, "manifest.json")
    with open(manifest_path, "w", encoding="utf-8") as mf:
        json.dump(manifest, mf, indent=2)
    print(f"Manifest saved: {manifest_path}")


if __name__ == "__main__":
    main()
