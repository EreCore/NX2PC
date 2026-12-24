#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC - fetch and verify Arch Linux packages without root.
#
# Used for the laptop-side toolchain (x86_64 packages such as qemu-user-static
# and the aarch64-linux-gnu cross compiler) and for Arch Linux ARM packages.
#
# Trust chain:
#   1. The package's SHA-256 must match the repository database entry.
#   2. The package's detached OpenPGP signature (.sig) must verify against the
#      distribution keyring (archlinux.gpg / archlinuxarm.gpg), and the signing
#      key must not be listed in the keyring's *-revoked file.
# Packages that fail either check are deleted and reported, never extracted.
import argparse, hashlib, io, os, subprocess, sys, tarfile, tempfile, urllib.request

def read_db(path):
    """Parse a pacman sync database (tar, gzip/zstd/xz) into {name: fields}."""
    data = open(path, "rb").read()
    if data[:4] == b"\x28\xb5\x2f\xfd":
        data = subprocess.run(["zstd", "-dc"], input=data, capture_output=True, check=True).stdout
    pkgs = {}
    with tarfile.open(fileobj=io.BytesIO(data)) as tf:
        for m in tf.getmembers():
            if not m.name.endswith("/desc"):
                continue
            fh = tf.extractfile(m)
            if fh is None:
                continue
            text = fh.read().decode()
            fields, key = {}, None
            for line in text.splitlines():
                if line.startswith("%") and line.endswith("%"):
                    key = line.strip("%"); fields[key] = []
                elif line and key:
                    fields[key].append(line)
            pkgs[fields["NAME"][0]] = fields
    return pkgs

def fetch(url, dest):
    req = urllib.request.Request(url, headers={"User-Agent": "nx2linux-archpkg/0.1"})
    with urllib.request.urlopen(req, timeout=120) as r, open(dest, "wb") as f:
        while chunk := r.read(1 << 20):
            f.write(chunk)

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()

def gpg_verify(gnupghome, sig, pkg, revoked):
    r = subprocess.run(["gpg", "--homedir", gnupghome, "--batch", "--status-fd", "1",
                        "--verify", sig, pkg], capture_output=True, text=True)
    valid = [l.split()[2] for l in r.stdout.splitlines() if l.startswith("[GNUPG:] VALIDSIG")]
    if r.returncode != 0 and not valid:
        return False, r.stderr.strip().splitlines()[-1:] or ["gpg failed"]
    for fpr in valid:
        if fpr.upper() in revoked:
            return False, [f"signing key {fpr} is revoked"]
    return bool(valid), valid

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--db", action="append", required=True, help="repo:path/to/repo.db")
    ap.add_argument("--mirror", action="append", required=True, help="URL with {repo} and {file}")
    ap.add_argument("--keyring", required=True, help="dir with <name>.gpg and <name>-revoked")
    ap.add_argument("--keyring-name", default="archlinux")
    ap.add_argument("--cache", required=True)
    ap.add_argument("--extract", help="extract verified packages into this root")
    ap.add_argument("--manifest", help="append 'sha256  file  name version' lines here")
    ap.add_argument("packages", nargs="+")
    a = ap.parse_args()

    repos = {}
    for spec in a.db:
        repo, path = spec.split(":", 1)
        repos[repo] = read_db(path)
    revoked = set()
    rpath = os.path.join(a.keyring, a.keyring_name + "-revoked")
    if os.path.exists(rpath):
        revoked = {l.split()[0].upper() for l in open(rpath) if l.strip()}
    os.makedirs(a.cache, exist_ok=True)
    gnupghome = tempfile.mkdtemp(prefix="nx2-gpg-")
    os.chmod(gnupghome, 0o700)
    subprocess.run(["gpg", "--homedir", gnupghome, "--batch", "--quiet", "--import",
                    os.path.join(a.keyring, a.keyring_name + ".gpg")], check=True,
                   capture_output=True)
    failures = 0
    for name in a.packages:
        hit = [(repo, db[name]) for repo, db in repos.items() if name in db]
        if not hit:
            print(f"MISSING    {name}: missing from package databases", file=sys.stderr); failures += 1; continue
        repo, f = hit[0]
        fn, want = f["FILENAME"][0], f["SHA256SUM"][0]
        pkg, sig = os.path.join(a.cache, fn), os.path.join(a.cache, fn + ".sig")
        if not (os.path.exists(pkg) and sha256(pkg) == want):
            err = None
            for m in a.mirror:
                try:
                    fetch(m.format(repo=repo, file=fn, name=name, initial=name[0]), pkg)
                    fetch(m.format(repo=repo, file=fn + ".sig", name=name, initial=name[0]), sig)
                    err = None
                    break
                except Exception as e:
                    err = e
            if err:
                print(f"ERROR   {name}: Download {err}", file=sys.stderr); failures += 1; continue
        got = sha256(pkg)
        if got != want:
            print(f"ERROR   {name}: SHA-256 {got} != database {want}", file=sys.stderr)
            os.unlink(pkg); failures += 1; continue
        if not os.path.exists(sig):
            fetch(a.mirror[0].format(repo=repo, file=fn + ".sig", name=name, initial=name[0]), sig)
        ok, info = gpg_verify(gnupghome, sig, pkg, revoked)
        if not ok:
            print(f"ERROR   {name}: signature {info}", file=sys.stderr)
            os.unlink(pkg); failures += 1; continue
        print(f"OK       {name} {f['VERSION'][0]} sha256={got[:16]}… key={info[0][-16:]}")
        if a.manifest:
            with open(a.manifest, "a") as m:
                m.write(f"{got}  {fn}  {name} {f['VERSION'][0]}\n")
        if a.extract:
            os.makedirs(a.extract, exist_ok=True)
            subprocess.run(["bsdtar", "-xpf", pkg, "-C", a.extract,
                            "--exclude", ".PKGINFO", "--exclude", ".BUILDINFO",
                            "--exclude", ".MTREE", "--exclude", ".INSTALL"], check=True)
    return 1 if failures else 0

if __name__ == "__main__":
    sys.exit(main())
