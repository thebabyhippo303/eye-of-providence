#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Prepare the Linux x86-64 build dependencies for Eye of Providence."""

import argparse
from contextlib import nullcontext
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import platform
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "dependencies.lock.json"
RECEIPT = ".eop-installed.json"


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def fingerprint(root):
    """Hash relative names and file contents, independent of mtimes and build host."""
    if not root.is_dir() or root.is_symlink():
        raise ValueError(f"Missing directory or unexpected link: {root}")
    digest = hashlib.sha256()
    count = 0
    for path in sorted(root.rglob("*"), key=lambda p: p.relative_to(root).as_posix()):
        if path.is_symlink():
            raise ValueError(f"Unexpected link: {path}")
        if path.is_dir():
            continue
        if not path.is_file():
            raise ValueError(f"Expected a regular file: {path}")
        digest.update(path.relative_to(root).as_posix().encode() + b"\0")
        digest.update(bytes.fromhex(sha(path)))
        count += 1
    return {"files": count, "tree_sha256": digest.hexdigest()}


def relative(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or "\n" in name or "\\" in name:
        raise ValueError(f"Unsafe archive name: {name!r}")
    return path


def gitiles_hash(path):
    # Gitiles varies the gzip and tar timestamps between otherwise identical downloads.
    records = {}
    with tarfile.open(path, "r|gz") as archive:
        for member in archive:
            name = str(relative(member.name))
            if member.isdir():
                continue
            if not member.isfile() or name in records:
                raise ValueError(f"Unexpected Gitiles entry: {name!r}")
            with archive.extractfile(member) as stream:
                records[name] = hashlib.sha256(stream.read()).hexdigest()
    digest = hashlib.sha256()
    for name, value in sorted(records.items()):
        digest.update(f"{value}  {name}\n".encode())
    return digest.hexdigest()


def validate(path, item):
    if item.get("format") == "gitiles":
        good = gitiles_hash(path) == item["content_sha256"]
    else:
        good = path.stat().st_size == item["bytes"] and sha(path) == item["sha256"]
    if not good:
        raise ValueError(f"Checksum mismatch for {item['name']} at {path}")


def acquire(cache, item, offline):
    output = cache / item["archive"]
    if output.is_symlink():
        raise ValueError(f"Unexpected cache link: {output}")
    if output.exists():
        validate(output, item)
        print(f"Verified {item['name']}", flush=True)
        return
    if offline:
        raise ValueError(f"Offline cache is missing {output}")
    print(f"Fetching {item['name']} from {item['url']}", flush=True)
    for attempt in range(3):
        pending = None
        try:
            with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
                pending = Path(tmp.name)
                with urllib.request.urlopen(item["url"], timeout=90) as response:
                    if not response.geturl().startswith("https://"):
                        raise ValueError("Expected an HTTPS response")
                    shutil.copyfileobj(response, tmp)
            validate(pending, item)
            pending.replace(output)
            return
        except OSError:
            if attempt == 2:
                raise
            time.sleep(2 ** attempt)
        finally:
            if pending is not None:
                pending.unlink(missing_ok=True)


def write_member(stream, path, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("xb") as out:
        shutil.copyfileobj(stream, out)
    if executable:
        path.chmod(path.stat().st_mode | 0o100)


def unpack(source, root, item):
    destination = root / item["path"]
    if item.get("format") == "file":
        with source.open("rb") as stream:
            write_member(stream, destination)
    elif source.suffix == ".zip":
        with zipfile.ZipFile(source) as archive:
            for member in archive.infolist():
                parts = relative(member.filename).parts
                if not member.is_dir():
                    with archive.open(member) as stream:
                        write_member(stream, destination.joinpath(*parts[1:]))
    else:
        strip = 0 if item.get("format") == "gitiles" else 1
        with tarfile.open(source, "r|*") as archive:
            for member in archive:
                if member.isdir():
                    continue
                parts = relative(member.name).parts[strip:]
                # Skip Dawn's large standalone test corpus and its macOS tool link.
                if item["name"] == "dawn" and (parts[:1] == ("test",) or member.issym()):
                    continue
                if not member.isfile() or not parts:
                    raise ValueError(f"Unexpected entry: {member.name!r}")
                with archive.extractfile(member) as stream:
                    write_member(stream, destination.joinpath(*parts), bool(member.mode & 0o111))


def check_patches(spec):
    for patch in spec["patches"]:
        if sha(ROOT / patch["path"]) != patch["sha256"]:
            raise ValueError(f"Patch hash mismatch: {patch['path']}")


def check_sources(prefix, spec):
    for item in spec["inputs"]:
        if "installed" in item:
            actual = fingerprint(prefix / item["path"])
            if any(actual[k] != item["installed"][k] for k in actual):
                raise ValueError(f"Source tree mismatch: {item['path']}")


def prepare(work, output, cache, spec, env):
    paths = {}
    print("Unpacking verified inputs", flush=True)
    for item in spec["inputs"]:
        folder = output if "installed" in item else work
        unpack(cache / item["archive"], folder, item)
        paths[item["name"]] = folder / item["path"]
    for patch in spec["patches"]:
        print(f"Applying {patch['path']}", flush=True)
        subprocess.run(["git", "apply", "--whitespace=nowarn", ROOT / patch["path"]],
                       check=True, cwd=paths[patch["package"]], env=env)
    for name, value in spec["dawn_patched_sha256"].items():
        if sha(paths["dawn"] / name) != value:
            raise ValueError(f"Patched Dawn file mismatch: {name}")
    check_sources(output, spec)
    set_archive_version(paths["dawn"])
    return paths


def set_archive_version(src):
    # Use Dawn's archive version input. Otherwise its generator reads the enclosing
    # checkout's HEAD or uses all zeroes when the user downloaded a release tarball.
    project = src / "src/dawn/CMakeLists.txt"
    original = project.read_text()
    line = '         "${Dawn_SOURCE_DIR}"'
    if original.count(line) != 1:
        raise ValueError("Cannot identify the Dawn version generator")
    (src / "eop-version").write_text(sha(LOCK)[:40] + "\n")
    archive_version = '\n         "--version-file" "${Dawn_SOURCE_DIR}/eop-version"'
    project.write_text(original.replace(line, line + archive_version))


def build_dawn(src, build, dest, jobs, env):
    options = [
        "CMAKE_BUILD_TYPE=Release", "CMAKE_INSTALL_LIBDIR=lib", f"CMAKE_INSTALL_PREFIX={dest}",
        "CMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG", "CMAKE_C_FLAGS_RELEASE=-O1 -DNDEBUG",
        "CMAKE_POLICY_VERSION_MINIMUM=3.10", "DAWN_BUILD_MONOLITHIC_LIBRARY=STATIC",
        "DAWN_FETCH_DEPENDENCIES=OFF", "DAWN_ENABLE_INSTALL=ON", "DAWN_BUILD_SAMPLES=OFF",
        "DAWN_BUILD_TESTS=OFF", "DAWN_BUILD_BENCHMARKS=OFF", "DAWN_USE_GLFW=OFF",
        "TINT_BUILD_TESTS=OFF", "TINT_BUILD_CMD_TOOLS=OFF", "TINT_BUILD_IR_BINARY=OFF",
        "DAWN_BUILD_PROTOBUF=OFF", "DAWN_USE_WAYLAND=ON", "DAWN_USE_X11=ON",
        "DAWN_ENABLE_PIC=ON", "DAWN_ENABLE_VULKAN=ON", "DAWN_ENABLE_DESKTOP_GL=ON",
        "DAWN_ENABLE_OPENGLES=ON", "DAWN_ENABLE_NULL=ON", "TINT_BUILD_GLSL_VALIDATOR=OFF",
    ]
    subprocess.run(["cmake", "-S", src, "-B", build, "-G", "Ninja",
                    *["-D" + opt for opt in options]], check=True, env=env)
    subprocess.run(["cmake", "--build", build, "--parallel", str(jobs),
                    "--target", "webgpu_dawn"], check=True, env=env)
    subprocess.run(["cmake", "--install", build], check=True, env=env)


def build_dav1d(src, build, dest, jobs, env):
    resume = ["--reconfigure"] if (build / "meson-private/coredata.dat").exists() else []
    subprocess.run(["meson", "setup", *resume, build, src, "--buildtype=release",
                    "--default-library=static", "--libdir=lib", f"--prefix={dest}",
                    "--wrap-mode=nodownload", "-Denable_tools=false", "-Denable_tests=false",
                    "-Db_staticpic=true"], check=True, env=env)
    subprocess.run(["ninja", "-C", build, "-j", str(jobs), "install"], check=True, env=env)
    pc = dest / "lib/pkgconfig/dav1d.pc"
    pc.write_text(pc.read_text().replace(f"prefix={dest}", "prefix=${pcfiledir}/../.."))


def receipt(prefix, spec):
    outputs = {}
    for item in spec["inputs"]:
        if "install" in item:
            directory = item["install"]
            outputs[directory] = fingerprint(prefix / directory)
    return {"lock_sha256": sha(LOCK), "built_locally": outputs}


def verify(prefix, spec):
    record = prefix / RECEIPT
    if not record.is_file():
        raise ValueError(f"No bootstrap receipt found in {prefix}. Choose a fresh --prefix.")
    check_sources(prefix, spec)
    if json.loads(record.read_text()) != receipt(prefix, spec):
        raise ValueError(f"Dependencies or lock changed. Use a new --prefix to rebuild {prefix}.")
    print(f"Verified source trees, patches and locally built libraries in {prefix}")


def check_tools():
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
        raise ValueError("The bootstrap currently targets Linux x86-64")
    for tool in ("git", "cmake", "meson", "nasm", "ninja", "pkg-config"):
        if not shutil.which(tool):
            raise ValueError(f"Install {tool} first. See BUILD.md.")
    if not importlib.util.find_spec("jinja2"):
        raise ValueError("Install python3-jinja2 first. See BUILD.md.")
    cxx = shlex.split(os.environ.get("CXX") or "c++")
    probe = subprocess.run([*cxx, "-std=c++20", "-x", "c++", "-fsyntax-only", "-"],
                           input=b"#include <X11/Xlib-xcb.h>\n")
    if probe.returncode:
        raise ValueError("Dawn needs a C++20 compiler and Xlib-xcb.h (libx11-xcb-dev). See BUILD.md.")
    subprocess.run(["pkg-config", "--print-errors", "--exists", "x11", "wayland-client",
                    "xkbcommon", "libpng", "zlib", "freetype2", "libzstd"], check=True)


def prepare_or_resume(work, output, cache, spec, env):
    # Resume only a build made with the same script, source lock and compilers.
    state = work / ".eop-build.json"
    expected = {"lock": sha(LOCK), "recipe": sha(Path(__file__)),
                "toolchain": {key: env.get(key) for key in ("CC", "CXX", "CFLAGS", "CXXFLAGS")}}
    if not state.exists():
        if any(work.iterdir()):
            raise ValueError(f"Choose an empty --work-dir, {work} already contains unrelated files")
        paths = prepare(work, output, cache, spec, env)
        expected["source"] = fingerprint(work / "src")
        state.write_text(json.dumps(expected, indent=2) + "\n")
        return paths
    expected["source"] = fingerprint(work / "src")
    if json.loads(state.read_text()) != expected:
        raise ValueError("Workspace inputs changed. Choose a new --work-dir.")
    check_sources(output, spec)
    print(f"Resuming verified workspace {work}", flush=True)
    return {i["name"]: (output if "installed" in i else work) / i["path"] for i in spec["inputs"]}


def install(prefix, cache, jobs, spec, workspace):
    prefix.parent.mkdir(parents=True, exist_ok=True)
    if workspace:
        workspace = workspace.resolve()
        if (workspace.is_relative_to(prefix) or prefix.is_relative_to(workspace)
                or workspace.is_relative_to(cache) or cache.is_relative_to(workspace)):
            raise ValueError("Choose separate workspace, installation and cache directories")
        workspace.mkdir(parents=True, exist_ok=True)
        if workspace.stat().st_dev != prefix.parent.stat().st_dev:
            raise ValueError("Keep --work-dir and --prefix on the same filesystem")
    manager = (nullcontext(workspace) if workspace else
               tempfile.TemporaryDirectory(dir=prefix.parent, prefix=".eop-build-"))
    with manager as tmp:
        work = Path(tmp)
        output = work / "out"
        # Isolate Git from any parent repository, including the user's checkout.
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env.update(GIT_CEILING_DIRECTORIES=str(work), PYTHONDONTWRITEBYTECODE="1")
        for key in ("CFLAGS", "CXXFLAGS"):
            mapping = shlex.quote(f"-ffile-prefix-map={work}=/eop")
            env[key] = (env.get(key, "") + " " + mapping).strip()
        paths = prepare_or_resume(work, output, cache, spec, env)
        for item in spec["inputs"]:
            if "install" not in item:
                continue
            name = item["name"]
            build = {"dawn": build_dawn, "dav1d": build_dav1d}[name]
            build(paths[name], work / f"{name}-build", output / item["install"], jobs, env)
        (output / RECEIPT).write_text(json.dumps(receipt(output, spec), indent=2) + "\n")
        verify(output, spec)
        output.rename(prefix)
    print(f"Installed dependencies in {prefix}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, default=ROOT / ".eop-cache", help="download directory")
    parser.add_argument("--prefix", type=Path, default=ROOT / "third_party", help="install directory")
    parser.add_argument("--jobs", "-j", type=int, default=2, help="parallel build jobs (default 2)")
    parser.add_argument("--work-dir", type=Path, help="keep intermediate files to resume an interrupted build")
    parser.add_argument("--offline", action="store_true", help="use only previously cached inputs")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--download-only", action="store_true", help="populate and validate the cache")
    mode.add_argument("--verify", action="store_true", help="check an existing installation offline")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    spec = json.loads(LOCK.read_text())
    check_patches(spec)
    prefix, cache = args.prefix.resolve(), args.cache.resolve()
    if args.verify or (prefix.exists() and not args.download_only):
        verify(prefix, spec)
        return
    if cache.is_relative_to(prefix):
        parser.error("Keep the download cache outside the installation directory")
    if not args.download_only:
        check_tools()
    cache.mkdir(parents=True, exist_ok=True)
    for item in spec["inputs"]:
        acquire(cache, item, args.offline)
    if not args.download_only:
        install(prefix, cache, args.jobs, spec, args.work_dir)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError, zipfile.BadZipFile) as exc:
        sys.exit(f"bootstrap: {exc}")
