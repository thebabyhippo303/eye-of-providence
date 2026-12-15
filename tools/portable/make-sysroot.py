#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The portable build's link sysroot (docs/portable.md): Ubuntu 22.04's glibc 2.35 and the libraries the renderer links
to, made from Ubuntu's own packages, pinned by version and by the SHA512 that Ubuntu's signed jammy index gives each one.
No container, no dpkg, no root.
    python3 -I tools/portable/make-sysroot.py OUT_DIR [--debs DIR]
Fetches the eight packages (about 6.4 MB) into --debs (default: OUT_DIR.debs) unless they are there already, checks
each against its pin, and unpacks their library folders (lib/, lib64/, usr/lib/) into OUT_DIR, which must not exist.
Python 3.14 reads the packages' zstd data itself; an older Python needs the zstd program."""
import argparse
import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path, PurePosixPath

# (package, version, file name, SHA512 from Ubuntu's jammy/jammy-updates index)
PACKAGES = [
    ("libc6", "2.35-0ubuntu3.19", "pool/main/g/glibc/libc6_2.35-0ubuntu3.19_amd64.deb",
     "e8129a42769c4af720123acb5372c306e7eaf83bd540c45f0f104108cbf65e961f69f1a2bb8463328e976f3a296a95e78f02b5f8143a20c0f5dc8b41947e5ecd"),
    ("libc6-dev", "2.35-0ubuntu3.19", "pool/main/g/glibc/libc6-dev_2.35-0ubuntu3.19_amd64.deb",
     "207414dd30878e575885404256f749eaa69ed12f0e65d1352579e4248a62e8f5c7e4d8cb6e743d3de48e22a5ebdae6d258778695c7c1b7688d0ec300be7db67c"),
    ("libpng16-16", "1.6.37-3ubuntu0.7", "pool/main/libp/libpng1.6/libpng16-16_1.6.37-3ubuntu0.7_amd64.deb",
     "b3eec9e6b18d1debb5857a3ae3f47399a408510dd49ff908574c5e9a6903e3dfd4b03e8a86442a15183a77606c0ed944be5e9ebfa67f43b5a3f61858fa3049d6"),
    ("libfreetype6", "2.11.1+dfsg-1ubuntu0.4", "pool/main/f/freetype/libfreetype6_2.11.1+dfsg-1ubuntu0.4_amd64.deb",
     "65fd035df6e66608f69d495a7853308517e06996ae17813b684009c5341c2bf24852088c113ed8fccab34aa1273f6aa9efba26ebed399ff2e2273905adc8155d"),
    ("zlib1g", "1:1.2.11.dfsg-2ubuntu9.2", "pool/main/z/zlib/zlib1g_1.2.11.dfsg-2ubuntu9.2_amd64.deb",
     "8e39a17d2b072f95a2b2feed89153f146337ea7fcca5c9ced4ac608dce5a46c7b40188b094fa3491c79a1e887a6e424713d4b0ce542e900ec39bb46d7d431751"),
    ("libgcc-s1", "12.3.0-1ubuntu1~22.04.3", "pool/main/g/gcc-12/libgcc-s1_12.3.0-1ubuntu1~22.04.3_amd64.deb",
     "d7e90d03c46012f6cb8af12ad2717a2e8aa55ed8964895d944b5636ad2cb9d6f49070c3cbd3d4be61b44fd338cac5b7ef0c0e0e84d391052a84bedc9a49290dc"),
    ("libbrotli1", "1.0.9-2ubuntu0.1", "pool/main/b/brotli/libbrotli1_1.0.9-2ubuntu0.1_amd64.deb",
     "0263348e33cd86aefd372d2fc8c28be9b996adde51f635b244bd9172ff7ae5359e94d4cbd9acf63e7929e7009852aa99c7514a8d9f0ad1964c660ef5b98ccbf7"),
    ("libbz2-1.0", "1.0.8-5ubuntu0.1", "pool/main/b/bzip2/libbz2-1.0_1.0.8-5ubuntu0.1_amd64.deb",
     "c1556a074ebfad16f1d588d8773cbf6598c7d42e34775b6e62adcdd5a2877f6d9c2e2b88e7e0338379d9aeb8e90e9c53cbd50a20bd06b6f7b61b18f109d7c149"),
]
# Ubuntu's mirror first; Launchpad keeps every version it ever published, once the mirror has dropped a superseded one
MIRRORS = ["https://archive.ubuntu.com/ubuntu/{path}", "https://launchpad.net/ubuntu/+archive/primary/+files/{name}"]
KEEP = ("lib/", "lib64/", "usr/lib/")


def fail(message):
    sys.exit(f"make-sysroot: {message}")


def fetch(path, sha512, debs):
    name = path.rsplit("/", 1)[1]
    dest = debs / name
    if dest.is_symlink():
        fail(f"unexpected link in the download cache: {dest}")
    if dest.exists():
        if not dest.is_file() or hashlib.sha512(dest.read_bytes()).hexdigest() != sha512:
            fail(f"{dest} does not match its pin. Choose a fresh --debs directory.")
        return dest
    for mirror in MIRRORS:
        url = mirror.format(path=urllib.request.quote(path), name=urllib.request.quote(name))
        try:
            with urllib.request.urlopen(url, timeout=60) as r:
                if not r.geturl().startswith("https://"):
                    print(f"  {url}: non-HTTPS redirect ignored", file=sys.stderr)
                    continue
                data = r.read()
        except OSError as e:
            print(f"  {url}: {e}", file=sys.stderr)
            continue
        if hashlib.sha512(data).hexdigest() != sha512:
            print(f"  {url}: not the pinned package (SHA512 differs)", file=sys.stderr)
            continue
        with dest.open("xb") as f:
            f.write(data)
        return dest
    fail(f"could not get {name} as pinned")


def data_tar(deb):
    # a .deb is an ar archive: debian-binary, control.tar.*, data.tar.*
    blob = deb.read_bytes()
    if not blob.startswith(b"!<arch>\n"):
        fail(f"{deb.name} is not a Debian package")
    at = 8
    while at + 60 <= len(blob):
        name = blob[at:at + 16].decode().strip().rstrip("/")
        size = int(blob[at + 48:at + 58].decode().strip())
        body = blob[at + 60:at + 60 + size]
        if name.startswith("data.tar"):
            if name.endswith(".zst"):
                if "zst" in tarfile.TarFile.OPEN_METH:
                    return tarfile.open(fileobj=io.BytesIO(body), mode="r:zst")
                if not shutil.which("zstd"):
                    fail("this Python cannot read zstd and there is no zstd program")
                body = subprocess.run(["zstd", "-dc"], input=body, capture_output=True, check=True).stdout
                return tarfile.open(fileobj=io.BytesIO(body), mode="r:")
            return tarfile.open(fileobj=io.BytesIO(body), mode="r:*")
        at += 60 + size + (size & 1)
    fail(f"{deb.name} has no data")


def unpack(tar, out):
    for m in tar.getmembers():
        rel = PurePosixPath(m.name.removeprefix("./"))
        if not str(rel).startswith(KEEP) or ".." in rel.parts or rel.is_absolute():
            continue
        dest = out / rel
        if not dest.resolve().is_relative_to(out) or dest.is_symlink():
            fail(f"unsafe output path {rel}")
        if m.isdir():
            dest.mkdir(parents=True, exist_ok=True)
        elif m.isfile():
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(tar.extractfile(m).read())
            dest.chmod(0o755 if m.mode & 0o111 else 0o644)
        elif m.issym() or m.islnk():
            dest.parent.mkdir(parents=True, exist_ok=True)
            target = m.linkname
            if m.islnk():   # (a hard link names the other member: a copy)
                existing = (out / PurePosixPath(target.removeprefix("./"))).resolve()
                if not existing.is_relative_to(out):
                    fail(f"unsafe link target {target}")
                shutil.copyfile(existing, dest)
                continue
            if target.startswith("/"):   # inside the sysroot, never the build machine's own files
                target = os.path.relpath(out / target.lstrip("/"), dest.parent)
            if not (dest.parent / target).resolve().is_relative_to(out):
                fail(f"unsafe link target {target}")
            dest.symlink_to(target)


def build(out, debs):
    for package, version, path, sha512 in PACKAGES:
        deb = fetch(path, sha512, debs)
        with data_tar(deb) as archive:
            unpack(archive, out)
        print(f"{package} {version}", flush=True)
    for need in ("lib/x86_64-linux-gnu/libc.so.6", "usr/lib/x86_64-linux-gnu/libc.so", "usr/lib/x86_64-linux-gnu/libm.so",
                 "lib/x86_64-linux-gnu/libz.so.1", "usr/lib/x86_64-linux-gnu/libpng16.so.16",
                 "usr/lib/x86_64-linux-gnu/libfreetype.so.6", "lib64/ld-linux-x86-64.so.2"):
        if not (out / need).exists():
            fail(f"{need} is missing from the sysroot")


def main():
    parser = argparse.ArgumentParser(description="Build the Linux x86-64 glibc 2.35 link sysroot.")
    parser.add_argument("out", type=Path, help="new output directory")
    parser.add_argument("--debs", type=Path, help="cache of SHA-512-pinned packages")
    args = parser.parse_args()
    out = args.out.absolute()
    debs = (args.debs or out.with_name(out.name + ".debs")).resolve()
    if out.exists() or out.is_symlink() or debs.is_relative_to(out.resolve()):
        fail(f"choose a fresh directory separate from the cache: {out}")
    debs.mkdir(parents=True, exist_ok=True)
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as temp:
        build(Path(temp).resolve(), debs)
        Path(temp).rename(out)
    print(f"sysroot ready: {out}")


if __name__ == "__main__":
    main()
