#!/usr/bin/env python3
"""Extract your own Switch dump into the game folder. Formats: .nsp, .xci, .nup.

Run by RecompLauncher as the prepare step (see recomplauncher.json), or by hand:
  python3 setup.py --game=game.nsp|.xci|.nup --keys=prod.keys [--titlekeys=title.keys] --dest=<install dir>
  python3 setup.py --game=... --keys=... --out-dir=<dir>     # build layout: <dir>/exefs, <dir>/romfs, <dir>/control

NSP/XCI go through the bundled hactool (tools/hactool[.exe], via openssl for key derivation);
NUP (clean-room unencrypted container, base+updates+DLC in one file) is parsed directly here,
with zstd frames decompressed by the bundled tools/zstd[.exe] (or a system zstandard module).
Nothing is downloaded; your dump never leaves your machine."""
import argparse, glob, hashlib, os, struct, subprocess, sys, tempfile, shutil

def _out_name():
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (os.path.join(here, "..", "game.config"), os.path.join(os.getcwd(), "game.config")):
        try:
            for ln in open(cand):
                if ln.startswith("OUT_NAME="):
                    return ln.strip().split("=", 1)[1].strip().strip('"')
        except OSError:
            pass
    return "YourGame"   # edit game.config (OUT_NAME) for your game

OUT_NAME = _out_name()

def load_keys(path):
    keys = {}
    for ln in open(path):
        ln = ln.strip()
        if "=" in ln:
            k, v = [x.strip() for x in ln.split("=", 1)]
            keys[k] = v
    return keys

_AES_INV = None
def _aes_tables():
    global _AES_INV
    if _AES_INV is not None:
        return _AES_INV
    def gf_mul(a, b):
        p = 0
        for _ in range(8):
            if b & 1: p ^= a
            hi = a & 0x80
            a = (a << 1) & 0xFF
            if hi: a ^= 0x1B
            b >>= 1
        return p
    sbox = []
    for x in range(256):
        inv = 0
        if x:
            for c in range(1, 256):
                if gf_mul(x, c) == 1:
                    inv = c; break
        s = inv
        for r in (1, 2, 3, 4):
            s ^= ((inv << r) | (inv >> (8 - r))) & 0xFF
        sbox.append((s ^ 0x63) & 0xFF)
    inv_sbox = [0] * 256
    for i, v in enumerate(sbox):
        inv_sbox[v] = i
    _AES_INV = (sbox, inv_sbox, gf_mul)
    return _AES_INV

def _aes128_ecb_decrypt(key, data):
    # pure-python AES-128 ECB decrypt (no padding): the fallback for systems without openssl
    sbox, inv_sbox, gf_mul = _aes_tables()
    w = list(key)
    rcon = 1
    while len(w) < 176:
        t = w[-4:]
        if len(w) % 16 == 0:
            t = [sbox[t[1]] ^ rcon, sbox[t[2]], sbox[t[3]], sbox[t[0]]]
            rcon = gf_mul(rcon, 2)
        for x in t:
            w.append(w[-16] ^ x)
    out = bytearray()
    for off in range(0, len(data), 16):
        s = [data[off + i] ^ w[160 + i] for i in range(16)]
        for rnd in range(9, 0, -1):
            for r in range(4):
                row = [s[r + 4 * c] for c in range(4)]
                for c in range(4):
                    s[r + 4 * c] = row[(c - r) % 4]
            s = [inv_sbox[b] for b in s]
            s = [s[i] ^ w[rnd * 16 + i] for i in range(16)]
            for c in range(4):
                a = s[4 * c:4 * c + 4]
                s[4 * c + 0] = gf_mul(a[0], 14) ^ gf_mul(a[1], 11) ^ gf_mul(a[2], 13) ^ gf_mul(a[3], 9)
                s[4 * c + 1] = gf_mul(a[0], 9) ^ gf_mul(a[1], 14) ^ gf_mul(a[2], 11) ^ gf_mul(a[3], 13)
                s[4 * c + 2] = gf_mul(a[0], 13) ^ gf_mul(a[1], 9) ^ gf_mul(a[2], 14) ^ gf_mul(a[3], 11)
                s[4 * c + 3] = gf_mul(a[0], 11) ^ gf_mul(a[1], 13) ^ gf_mul(a[2], 9) ^ gf_mul(a[3], 14)
        for r in range(4):
            row = [s[r + 4 * c] for c in range(4)]
            for c in range(4):
                s[r + 4 * c] = row[(c - r) % 4]
        s = [inv_sbox[b] for b in s]
        out += bytes(s[i] ^ w[i] for i in range(16))
    return bytes(out)

def aes_ecb_dec(key_hex, data):
    try:
        r = subprocess.run(["openssl", "enc", "-aes-128-ecb", "-d", "-K", key_hex[:32], "-nopad"],
                           input=data, capture_output=True)
        if r.returncode == 0 and len(r.stdout) == len(data):
            return r.stdout
    except (OSError, ValueError):
        pass   # no openssl on this system (stock Windows): pure-python fallback below
    try:
        return _aes128_ecb_decrypt(bytes.fromhex(key_hex[:32]), data)
    except (ValueError, IndexError):
        return None

def find_named(base, env):
    names = (base + ".exe", base) if sys.platform.startswith("win") else (base, base + ".exe")
    return find_tool(names, env=env)

def find_tool(names, env=None):
    if env and os.environ.get(env):
        return os.environ[env]
    here = os.path.dirname(os.path.abspath(__file__))
    for d in (here, os.path.join(here, "..", "tools"), os.path.join(os.getcwd(), "tools")):
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p):
                return p
    return None

def run(cmd, quiet=False):
    if not quiet:
        print("+ " + " ".join(cmd), flush=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout[-2000:] + r.stderr[-2000:])
        raise SystemExit("command failed: %s" % cmd[0])
    return r

# ---------------------------------------------------------------- key derivation
def tik_candidates(tik, prodkeys, titlekeys):
    """[(kind, hexkey)] for one ticket: kind 'titlekey' (real ticket: pass to hactool --titlekey,
    it unwraps the KEK) or 'contentkey' (scene/fake ticket: the decrypted block IS the content key)."""
    if len(tik) < 0x2B0:
        return []
    keys = load_keys(prodkeys)
    rights = tik[0x2A0:0x2B0]
    if titlekeys and os.path.isfile(titlekeys):
        for ln in open(titlekeys):
            ln = ln.strip()
            if "=" in ln:
                k, v = [x.strip() for x in ln.split("=", 1)]
                if k.lower() == rights.hex():
                    return [("titlekey", v.lower())]
    if tik[4:20] != b"\xff" * 16:
        return []   # real signed ticket without a title.keys entry: cannot derive
    block = tik[0x180:0x190]
    gen = rights[15]
    revs = ([gen - 1] if gen >= 1 else []) + list(range(16))
    out, seen = [], set()
    for rev in revs:
        if rev in seen: continue
        seen.add(rev)
        tk = keys.get("titlekek_%02x" % rev)
        if not tk: continue
        dec = aes_ecb_dec(tk, block)
        if dec and len(dec) == 16:
            out.append(("contentkey", dec.hex()))
    return out

def pfs0_files(nsp):
    d = open(nsp, "rb").read(0x10000)
    magic, count, strsz, _ = struct.unpack("<4sIII", d[:16])
    if magic != b"PFS0":
        raise SystemExit("not an NSP (PFS0): %s" % nsp)
    hdr = 16 + count * 24 + strsz
    out = []
    for i in range(count):
        off, size, noff, _r = struct.unpack_from("<QQII", d, 16 + i * 24)
        name = d[16 + count * 24 + noff:d.index(b"\0", 16 + count * 24 + noff)].decode()
        out.append((name, hdr + off, size))
    return out

def filtered_keys(src, dst):
    out = []
    for ln in open(src):
        ln = ln.strip()
        if "=" in ln:
            k, v = [x.strip() for x in ln.split("=", 1)]
            if len(v) in (32, 64):
                out.append("%s = %s" % (k, v))
    open(dst, "w").write("\n".join(out) + "\n")

def find_data_dir(dest):
    cands = []
    for pat in ("*.app/Contents/MacOS/" + OUT_NAME, OUT_NAME + ".exe", OUT_NAME):
        cands += glob.glob(os.path.join(dest, pat))
    for exe in cands:
        if os.path.isfile(exe):
            return os.path.join(os.path.dirname(exe), OUT_NAME + "_data")
    # generic fallbacks (the bundled tools/setup.py runs without a game.config next to it,
    # so OUT_NAME may be the "YourGame" placeholder; discover the layout instead):
    # an exe in dest with its own <name>_data sibling (dest = the folder holding the exe, or ".")
    for exe in sorted(glob.glob(os.path.join(dest, "*"))):
        if os.path.isfile(exe):
            dd = os.path.join(dest, os.path.splitext(os.path.basename(exe))[0] + "_data")
            if os.path.isdir(dd):
                return dd
    # a .app in dest with a *_data dir in its MacOS folder (dest = the folder holding the .app)
    for dd in sorted(glob.glob(os.path.join(dest, "*.app/Contents/MacOS/*_data"))):
        if os.path.isdir(dd):
            return dd
    # a single *_data dir directly in dest
    direct = [d for d in sorted(glob.glob(os.path.join(dest, "*_data"))) if os.path.isdir(d)]
    if len(direct) == 1:
        return direct[0]
    return os.path.join(dest, OUT_NAME + "_data")

def detect_format(path):
    with open(path, "rb") as f:
        head = f.read(0x104)
    if head[:3] == b"NUP" and len(head) > 3 and head[3] == 1:
        return "nup"
    if head[:4] == b"PFS0":
        return "nsp"
    if len(head) >= 0x104 and head[0x100:0x104] == b"HEAD":
        return "xci"
    ext = os.path.splitext(path)[1].lower()
    if ext in (".nsp", ".xci", ".nup"):
        return ext[1:]
    raise SystemExit("unsupported game file (need .nsp, .xci or .nup): %s" % path)

# ---------------------------------------------------------------- hactool path (NSP / XCI)
def extract_via_hactool(hactool, keys_f, cands, prog, ctrl, datadir, out_dir_mode):
    exefs = os.path.join(datadir, "exefs")
    romfs = os.path.join(datadir, "romfs")
    os.makedirs(datadir, exist_ok=True)
    ok = False
    for kind, val in cands:
        print("extracting your game (this takes a moment)...", flush=True)
        flag = "--titlekey=" if kind == "titlekey" else "--contentkey="
        subprocess.run([hactool, "-k", keys_f, flag + val,
                        "--exefsdir=" + exefs, "--romfsdir=" + romfs, prog],
                       capture_output=True, text=True)
        if os.path.isfile(os.path.join(exefs, "main")):
            ok = True
            break
    if not ok:
        raise SystemExit("extraction failed (wrong keys? not this game's dump?)")
    if ctrl:
        subprocess.run([hactool, "-k", keys_f, "--romfsdir=" + os.path.join(datadir, "control"), ctrl],
                       capture_output=True, text=True)
        for name in ("control.nacp", "icon_AmericanEnglish.dat"):
            src = os.path.join(datadir, "control", name)
            if os.path.isfile(src):
                dst = os.path.join(datadir, name)
                if out_dir_mode:
                    shutil.copy2(src, dst)
                else:
                    os.replace(src, dst)

def find_ctrl(hactool, keys_f, ncas):
    ctrl = None
    for f in ncas:
        r = subprocess.run([hactool, "-k", keys_f, "-i", f], capture_output=True, text=True)
        if "Content Type:" in r.stdout and "Control" in r.stdout.split("Content Type:")[1].splitlines()[0]:
            ctrl = f
    return ctrl

def extract_nsp(hactool, keys_f, game, prodkeys, titlekeys, datadir, out_dir_mode):
    work = tempfile.mkdtemp(prefix="swr-nsp-")
    try:
        files = pfs0_files(game)
        tiks = [(n, o, s) for (n, o, s) in files if n.endswith(".tik")]
        if not tiks:
            raise SystemExit("no .tik in the NSP")
        with open(game, "rb") as raw:
            raw.seek(tiks[0][1]); tik = raw.read(tiks[0][2])
        cands = tik_candidates(tik, prodkeys, titlekeys)
        if not cands:
            raise SystemExit("could not derive the key (need prod.keys with titlekek entries, or a title.keys with this game's rights id)")
        print("unpacking NSP...", flush=True)
        run([hactool, "-t", "pfs0", "-k", keys_f, "-x", "--pfs0dir=" + work, game])
        ncas = sorted(glob.glob(os.path.join(work, "*.nca")), key=os.path.getsize, reverse=True)
        if not ncas:
            raise SystemExit("no NCA found in the NSP")
        extract_via_hactool(hactool, keys_f, cands, ncas[0], find_ctrl(hactool, keys_f, ncas), datadir, out_dir_mode)
    finally:
        shutil.rmtree(work, ignore_errors=True)

def extract_xci(hactool, keys_f, game, prodkeys, titlekeys, datadir, out_dir_mode):
    work = tempfile.mkdtemp(prefix="swr-xci-")
    secure = os.path.join(work, "secure")
    try:
        print("unpacking XCI secure partition...", flush=True)
        run([hactool, "-t", "xci", "-x", "-k", keys_f, "--outdir=" + work, game])
        ncas = sorted(glob.glob(os.path.join(secure, "*.nca")), key=os.path.getsize, reverse=True)
        tiks = glob.glob(os.path.join(secure, "*.tik"))
        if not ncas or not tiks:
            raise SystemExit("no NCA/ticket found in the XCI secure partition")
        cands = tik_candidates(open(tiks[0], "rb").read(), prodkeys, titlekeys)
        if not cands:
            raise SystemExit("could not derive the key (need prod.keys with titlekek entries, or a title.keys with this game's rights id)")
        extract_via_hactool(hactool, keys_f, cands, ncas[0], find_ctrl(hactool, keys_f, ncas), datadir, out_dir_mode)
    finally:
        shutil.rmtree(work, ignore_errors=True)

# ---------------------------------------------------------------- NUP path (own parser, spec v1)
def _zstd_decompress(data, size, zstd_bin):
    try:
        import zstandard
        return zstandard.ZstdDecompressor().decompress(data, max_output_size=size)
    except ImportError:
        pass
    if not zstd_bin:
        raise SystemExit("this .nup uses zstd compression: bundle tools/zstd with the game (or pip install zstandard)")
    fd, tmp = tempfile.mkstemp(prefix="swr-zstd-")
    try:
        with os.fdopen(fd, "wb") as o:
            o.write(data)
        r = subprocess.run([zstd_bin, "-d", "-q", "-c", tmp], capture_output=True)
    finally:
        os.unlink(tmp)
    if r.returncode != 0:
        raise SystemExit("zstd decompression failed (%s)" % zstd_bin)
    return r.stdout

def extract_nup(game, datadir, out_dir_mode, zstd_bin):
    f = open(game, "rb")
    sb = f.read(0x80)
    if sb[:3] != b"NUP" or sb[3] != 1:
        raise SystemExit("not a NUP file: %s" % game)
    header_size, _ver = struct.unpack_from("<HH", sb, 4)
    toc_off, toc_size = struct.unpack_from("<QQ", sb, 8)
    toc_sha = sb[0x18:0x38]
    blob_off, file_size = struct.unpack_from("<QQ", sb, 0x38)
    pkg_count, = struct.unpack_from("<I", sb, 0x48)
    f.seek(toc_off)
    toc = f.read(toc_size)
    if hashlib.sha256(toc).digest() != toc_sha:
        print("warning: NUP TOC checksum mismatch (continuing)", flush=True)
    if toc[:3] != b"TOC":
        raise SystemExit("corrupt NUP TOC")
    dir_count, file_count, pool_off = struct.unpack_from("<QQQ", toc, 8)
    pool = toc[pool_off:]
    def sname(off, ln):
        return pool[off:off + ln].decode("utf-8", "replace")
    pkgs = []
    for i in range(pkg_count):
        o = 0x30 + i * 0x40
        tid, root_dir, exefs_dir, romfs_dir, version = struct.unpack_from("<QIIII", toc, o)
        kind, flags = toc[o + 0x18], toc[o + 0x19]
        meta_off, meta_size = struct.unpack_from("<QI", toc, o + 0x20)
        pkgs.append(dict(tid=tid, root=root_dir, exefs=exefs_dir, romfs=romfs_dir,
                         version=version, kind=kind, flags=flags, meta=(meta_off, meta_size)))
    dirs_base = 0x30 + pkg_count * 0x40
    dirs = []
    for i in range(dir_count):
        o = dirs_base + i * 0x18
        noff, nlen, fc, cc = struct.unpack_from("<IIII", toc, o)
        dirs.append((sname(noff, nlen), fc, cc))
    files_base = dirs_base + dir_count * 0x18
    files = []
    for i in range(file_count):
        o = files_base + i * 0x50
        noff, nlen, size, eoff, esize = struct.unpack_from("<IIQQQ", toc, o)
        sha = toc[o + 0x20:o + 0x40]
        codec = toc[o + 0x40]
        files.append((sname(noff, nlen), size, eoff, esize, sha, codec))
    child_base = files_base + file_count * 0x50
    children = [struct.unpack_from("<I", toc, child_base + 4 * i)[0]
                for i in range((pool_off - child_base) // 4)]

    def walk(dir_idx, prefix, out):
        name, fc, cc = dirs[dir_idx]
        for s in range(fc, fc + cc):
            nid = children[s]
            if nid < dir_count:
                walk(nid, prefix + [dirs[nid][0]], out)
            else:
                fn = files[nid - dir_count]
                out.append(("/".join(prefix + [fn[0]]) if prefix else fn[0], fn))

    def extract_file(fn, dest):
        _name, size, eoff, esize, sha, codec = fn
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        h = hashlib.sha256()
        if size == 0:
            open(dest, "wb").close()
            return
        if codec == 0:
            f.seek(eoff)
            with open(dest, "wb") as o:
                left = esize
                while left > 0:
                    chunk = f.read(min(1 << 20, left))
                    if not chunk: break
                    h.update(chunk); o.write(chunk); left -= len(chunk)
        elif codec == 1:
            f.seek(eoff)
            data = f.read(esize)
            if len(data) != esize:
                raise SystemExit("truncated NUP extent for %s" % dest)
            content = _zstd_decompress(data, size, zstd_bin)
            h.update(content)
            with open(dest, "wb") as o:
                o.write(content)
        else:
            raise SystemExit("unsupported NUP codec %d for %s" % (codec, dest))
        if h.digest() != sha:
            raise SystemExit("checksum mismatch extracting %s (corrupt .nup?)" % dest)

    order = {0: 0, 1: 1, 2: 2}
    pkgs.sort(key=lambda p: (order.get(p["kind"], 3), p["version"] if p["kind"] == 1 else 0))
    os.makedirs(datadir, exist_ok=True)
    meta_done = False
    for p in pkgs:
        for sub, dindex in (("exefs", p["exefs"]), ("romfs", p["romfs"])):
            if dindex == 0xFFFFFFFF:
                continue
            entries = []
            walk(dindex, [], entries)
            rootname = dirs[dindex][0]
            for rel, fn in entries:
                # paths are relative to the subtree dir itself (its own name is the kind word)
                r = rel[len(rootname) + 1:] if rootname and rel.startswith(rootname + "/") else rel
                if r:
                    extract_file(fn, os.path.join(datadir, sub, r))
        if not meta_done and p["meta"][1] > 0:
            meta_done = True
            moff, msize = p["meta"]
            f.seek(moff)
            meta = f.read(msize)
            o = 0
            while o + 8 <= len(meta):
                typ, _res, sz = struct.unpack_from("<HHI", meta, o)
                payload = meta[o + 8:o + 8 + sz]
                if typ == 0x0002:
                    open(os.path.join(datadir, "control.nacp"), "wb").write(payload)
                elif typ == 0x0003:
                    open(os.path.join(datadir, "icon_AmericanEnglish.dat"), "wb").write(payload)
                o += 8 + sz
    f.close()
    if out_dir_mode:
        cdir = os.path.join(datadir, "control")
        os.makedirs(cdir, exist_ok=True)
        for name in ("control.nacp", "icon_AmericanEnglish.dat"):
            src = os.path.join(datadir, name)
            if os.path.isfile(src):
                shutil.copy2(src, os.path.join(cdir, name))

# ---------------------------------------------------------------- main
def find_titlekeys(gamefile, given):
    if given and os.path.isfile(given):
        return given
    cands = [os.path.join(os.path.dirname(os.path.abspath(gamefile)), "title.keys")]
    if sys.platform == "darwin":
        h = os.environ.get("HOME")
        if h: cands.append(os.path.join(h, "Library/Application Support/Ryujinx/system/title.keys"))
    elif sys.platform.startswith("win"):
        a = os.environ.get("APPDATA")
        if a: cands.append(os.path.join(a, "Ryujinx/system/title.keys"))
    else:
        h = os.environ.get("HOME")
        if h: cands.append(os.path.join(h, ".config/Ryujinx/system/title.keys"))
    for c in cands:
        if os.path.isfile(c):
            return c
    return given

def extract_one(gamefile, datadir, out_dir_mode, keys_f, keys, titlekeys):
    fmt = detect_format(gamefile)
    print("%s format: %s" % (os.path.basename(gamefile), fmt), flush=True)
    os.makedirs(datadir, exist_ok=True)   # hactool creates leaf dirs but not missing parents
    if fmt == "nup":
        zstd_bin = find_named("zstd", "ZSTD")
        print("unpacking NUP...", flush=True)
        extract_nup(gamefile, datadir, out_dir_mode, zstd_bin)
    else:
        hactool = find_named("hactool", "HACTOOL")
        if not hactool:
            raise SystemExit("hactool not found next to setup.py (tools/hactool), and none bundled")
        tk = find_titlekeys(gamefile, titlekeys)
        if fmt == "nsp":
            extract_nsp(hactool, keys_f, gamefile, keys, tk, datadir, out_dir_mode)
        else:
            extract_xci(hactool, keys_f, gamefile, keys, tk, datadir, out_dir_mode)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", required=True, help="your .nsp/.xci/.nup dump")
    ap.add_argument("--keys", help="your prod.keys (not needed for .nup dumps)")
    ap.add_argument("--titlekeys")
    ap.add_argument("--update", help="optional: title update dump, layered over the base")
    ap.add_argument("--dlc", action="append", default=[], help="optional: DLC dump to layer (repeatable)")
    ap.add_argument("--dest", help="install dir (where the game exe is)")
    ap.add_argument("--out-dir", help="build layout: extract exefs/ + romfs/ + control into this dir")
    ap.add_argument("--progress-lines", action="store_true", help="accepted for RecompLauncher, progress is printed either way")
    a = ap.parse_args()
    if not a.dest and not a.out_dir:
        ap.error("--dest or --out-dir is required")

    if a.out_dir:
        datadir = a.out_dir
        work_root = tempfile.mkdtemp(prefix="swr-extract-")
    else:
        datadir = find_data_dir(a.dest)
        work_root = os.path.join(a.dest, ".setup-work")
        os.makedirs(work_root, exist_ok=True)
    os.makedirs(datadir, exist_ok=True)   # hactool creates leaf dirs but not missing parents
    keys_f = os.path.join(work_root, "prod.keys")
    os.makedirs(work_root, exist_ok=True)
    if a.keys:
        filtered_keys(a.keys, keys_f)
    elif any(detect_format(f) != "nup" for f in [a.game] + ([a.update] if a.update else []) + list(a.dlc)):
        raise SystemExit("--keys is required for .nsp/.xci dumps (your prod.keys)")

    files = [a.game] + ([a.update] if a.update else []) + list(a.dlc)
    try:
        for i, f in enumerate(files):
            if i:
                print("layering %s..." % os.path.basename(f), flush=True)
            extract_one(f, datadir, bool(a.out_dir), keys_f, a.keys, a.titlekeys)
    finally:
        shutil.rmtree(work_root, ignore_errors=True)   # unpacked NCAs are large; the game data stays
    print("done: your game is in %s" % datadir, flush=True)

if __name__ == "__main__":
    main()
