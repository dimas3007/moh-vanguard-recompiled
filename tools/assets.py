"""Inspect the disc's data files and check what the game loaded.

usage: python tools/assets.py ls <disc file> [member]      members of a .VIV/.BIG/.REZ file
       python tools/assets.py x <disc file> <member> <out>  extract one member (decompressed)
       python tools/assets.py log <game log>                audit a MOH_FILEIO_LOG=1 run
       python tools/assets.py ram <ram.bin> <disc .REZ>     compare a "memdump 0 2000000" file with
                                                            the offline decode of the archive
<disc file> is a path on the ISO, e.g. DATA/1/1_1/LOADING.VIV. MOH_ISO overrides the ISO path.
"""
import collections
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def iso_path():
    if os.environ.get("MOH_ISO"):
        return os.environ["MOH_ISO"]
    name = "Medal of Honor - Vanguard (USA).iso"
    for up in ("..", "../..", "../../.."):
        p = os.path.join(ROOT, up, name)
        if os.path.exists(p):
            return p
    sys.exit("ISO not found; set MOH_ISO")


class Iso:
    def __init__(self):
        self.f = open(iso_path(), "rb")
        self.files = {}
        self.f.seek(16 * 2048)
        pvd = self.f.read(2048)
        self._walk(*struct.unpack_from("<I4xI", pvd, 158), "")

    def _walk(self, lba, size, prefix):
        self.f.seek(lba * 2048)
        b = self.f.read(size)
        o = 0
        while o < size:
            n = b[o]
            if n == 0:
                o = (o // 2048 + 1) * 2048
                continue
            lb, sz = struct.unpack_from("<I4xI", b, o + 2)
            name = b[o + 33:o + 33 + b[o + 32]]
            flags = b[o + 25]
            o += n
            if name in (b"\0", b"\1"):
                continue
            path = prefix + name.decode("latin1").split(";")[0].upper()
            if flags & 2:
                self._walk(lb, sz, path + "/")
            else:
                self.files[path] = (lb, sz)

    def read(self, path):
        lba, size = self.files[path.upper().replace("\\", "/").strip("/")]
        self.f.seek(lba * 2048)
        return self.f.read(size)


def lzss(s, n):
    """BRGR method 8: flag bits LSB first, 1 = literal; pair a,c = distance 4096-(a|(c&15)<<8), length (c>>4)+3."""
    o = bytearray()
    i = 0
    while len(o) < n:
        flags = s[i]
        i += 1
        for b in range(8):
            if len(o) >= n:
                break
            if flags >> b & 1:
                o.append(s[i])
                i += 1
            else:
                a, c = s[i], s[i + 1]
                i += 2
                d = 4096 - (a | (c & 15) << 8)
                for _ in range((c >> 4) + 3):
                    o.append(o[-d])
    return bytes(o[:n])


def packbits(s, n):
    """BRGR method 0x10."""
    o = bytearray()
    i = 0
    while len(o) < n:
        c = s[i]
        i += 1
        if c < 128:
            o += s[i:i + c + 1]
            i += c + 1
        else:
            o += bytes([s[i]]) * (257 - c)
            i += 1
    return bytes(o[:n])


def members(d):
    """[(name, offset, size, method, stored size)] of a c0fb/BIG3/BIG4/BIGF/BRGR archive."""
    out = []
    if d[:4] == b"BRGR":
        for i in range(struct.unpack_from("<I", d, 28)[0]):
            off, size, nm, stored = struct.unpack_from("<4I", d, 32 + i * 16)
            o = (nm & 0xFFFF) + 0x18
            out.append((d[o:d.index(b"\0", o)].decode("latin1"), off, size, nm >> 16, stored))
        return out
    if d[:2] == b"\xc0\xfb":
        n, o, w = struct.unpack_from(">H", d, 4)[0], 6, 3
    elif d[:3] == b"BIG":
        n, o, w = struct.unpack_from(">I", d, 8)[0], 16, 3 if d[3:4] == b"3" else 4
    else:
        return out
    for _ in range(n):
        off, size = int.from_bytes(d[o:o + w], "big"), int.from_bytes(d[o + w:o + 2 * w], "big")
        e = d.index(b"\0", o + 2 * w)
        out.append((d[o + 2 * w:e].decode("latin1"), off, size, 0, size))
        o = e + 1
    return out


def unpack(d, m):
    s = d[m[1]:m[1] + m[4]]
    return lzss(s, m[2]) if m[3] == 8 else packbits(s, m[2]) if m[3] == 0x10 else s


def cmd_log(path):
    iso = Iso()
    index = collections.defaultdict(set)  # member base name -> archives
    for f in iso.files:
        if f.endswith((".VIV", ".BIG")):
            for m in members(iso.read(f)):
                index[re.split(r"[\\/]", m[0])[-1].lower()].add(f)
    names, pos, reads, probes = {}, {}, collections.OrderedDict(), collections.Counter()
    for line in open(path, errors="replace"):
        m = re.search(r"\[FILEIO\] (open\(|skip FMV )'([^']*)'\)? -> fd=(-?\d+)", line)
        if m:
            name, fd = re.sub(r"^\w+:\\?/?", "", m[2]), int(m[3])
            if fd >= 0:
                names[fd], pos[fd] = name, 0
            else:
                probes[(name, m[1].startswith("skip"))] += 1
            continue
        m = re.search(r"\[FIO\] t=([\d.]+) fn=(\d) fd=(-?\d+) a=0x\w+ b=0x(\w+) mode=\d+ -> (-?\d+)", line)
        if not m:
            continue
        fn, fd, want, got = int(m[2]), int(m[3]), int(m[4], 16), int(m[5])
        if fn == 4:
            pos[fd] = got
        elif fn == 2:
            name, p = names.get(fd, "?"), pos.get(fd, 0)
            size = iso.files.get(name.upper().replace("\\", "/").split(";")[0], (0, None))[1]
            r = reads.setdefault(name, [0, 0, 0, size])
            r[0] += 1
            r[1] += max(got, 0)
            if got < want and (size is None or p + max(got, 0) < size):
                r[2] += 1
            pos[fd] = p + max(got, 0)
    print("reads (short = returned less than asked before the end of the file)")
    for k, (n, b, short, size) in reads.items():
        print("  %-52s reads=%-5d bytes=%-9d size=%-9s short=%d" % (k, n, b, size, short))
    print("failed opens")
    for (k, skipped), n in sorted(probes.items()):
        base = re.split(r"[\\/]", k)[-1].lower()
        if skipped:
            why = "movie skipped by MOH_FMV"
        elif k.upper().replace("\\", "/") in iso.files:
            why = "MISS: the file is on the disc"
        elif base in index:
            why = "loose-file probe, member of " + ", ".join(sorted(index[base])[:3])
        else:
            why = "not on the disc, loose or in a .VIV/.BIG"
        print("  %-52s x%-4d %s" % (k, n, why))


def cmd_ram(ram_path, disc):
    ram, d = open(ram_path, "rb").read(), Iso().read(disc)
    for m in members(d):
        u, votes = unpack(d, m), collections.Counter()
        for k in range(40):
            p = (len(u) * (2 * k + 1) // 80) & ~15
            w = u[p:p + 48]
            i = ram.find(w) if len(set(w)) >= 12 else -1
            if i >= 0:
                votes[i - p] += 1
        name = re.split(r"[\\/]", m[0])[-1]
        base, v = votes.most_common(1)[0] if votes else (0, 0)
        if v < 5:
            print("%-28s size=%06X not resident" % (name, m[2]))
            continue
        words = len(u) // 4
        a, b = struct.unpack_from("<%dI" % words, u), struct.unpack_from("<%dI" % words, ram, base)
        diff = [i for i in range(words) if a[i] != b[i]]
        # in-place pointer fixups: offset + load address, or a pointer into RAM
        other = [i for i in diff if (b[i] - a[i]) & 0xFFFFFFFF != base and not 0x100000 <= b[i] & 0x1FFFFFFF < 0x2000000]
        print("%-28s size=%06X at %08X: %d of %d words differ, %d are not pointer fixups"
              % (name, m[2], base, len(diff), words, len(other)))


def main():
    a = sys.argv[1:]
    if len(a) >= 2 and a[0] == "ls":
        for n, o, s, c, st in members(Iso().read(a[1])):
            if len(a) < 3 or a[2].lower() in n.lower():
                print("%-60s off=%07X size=%07X method=%X stored=%07X" % (n, o, s, c, st))
    elif len(a) == 4 and a[0] == "x":
        d = Iso().read(a[1])
        m = next(m for m in members(d) if a[2].lower() in m[0].lower())
        open(a[3], "wb").write(unpack(d, m))
    elif len(a) == 2 and a[0] == "log":
        cmd_log(a[1])
    elif len(a) == 3 and a[0] == "ram":
        cmd_ram(a[1], a[2])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
