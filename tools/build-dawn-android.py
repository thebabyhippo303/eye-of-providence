#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the patched Dawn for Android arm64: the install tree tools/build-android.sh links.

The source is the one the Linux bootstrap builds, prepared by tools/bootstrap.py itself (the archives of
dependencies.lock.json, checked, and the patches of patches/), so Linux and Android run the same Dawn. Configured
as the Dawn fork's release recipe configures Android (.github/workflows/dawn-ci.cmake: a static monolithic library),
with the dependencies from the bootstrap's cache instead of fetched, built with the Android NDK r29, then stripped
of debug information. The tree holds no path of the machine that built it.

  python3 -IB tools/build-dawn-android.py DEST [--ndk NDK] [--jobs N] [--offline]
"""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location("eop_bootstrap", ROOT / "tools/bootstrap.py")
boot = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(boot)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("dest", type=Path, help="the install tree to create, e.g. dawn-nimbus2-android-aarch64")
    parser.add_argument("--cache", type=Path, default=ROOT / ".eop-cache", help="download directory (the bootstrap's)")
    parser.add_argument("--ndk", type=Path, default=os.environ.get("ANDROID_NDK"), help="NDK r29 folder (default: ANDROID_NDK)")
    parser.add_argument("--jobs", "-j", type=int, default=2, help="parallel build jobs (default 2)")
    parser.add_argument("--offline", action="store_true", help="use only previously cached inputs")
    args = parser.parse_args()
    if args.ndk is None:
        raise SystemExit("give the NDK r29 folder (--ndk or ANDROID_NDK)")
    ndk = args.ndk.resolve()
    if not re.search(r"^Pkg\.Revision = 29\.", (ndk / "source.properties").read_text(), re.M):
        raise SystemExit(f"{ndk} is not an NDK r29")
    dest = args.dest.resolve()
    if dest.exists():
        raise SystemExit(f"{dest} exists: choose a new folder")
    dest.parent.mkdir(parents=True, exist_ok=True)

    spec = json.loads(boot.LOCK.read_text())
    boot.check_patches(spec)
    cache = args.cache.resolve()
    cache.mkdir(parents=True, exist_ok=True)
    for item in spec["inputs"]:
        boot.acquire(cache, item, args.offline)

    with tempfile.TemporaryDirectory(prefix=".eop-dawn-android-", dir=dest.parent) as tmp:
        work = Path(tmp).resolve()
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        env.update(GIT_CEILING_DIRECTORIES=str(work), PYTHONDONTWRITEBYTECODE="1")
        mapping = f"-ffile-prefix-map={work}=/eop -ffile-prefix-map={ndk}=/ndk"
        for key in ("CFLAGS", "CXXFLAGS"):
            env[key] = (env.get(key, "") + " " + mapping).strip()
        src = boot.prepare(work, work / "out", cache, spec, env)["dawn"]
        build = work / "dawn-android-build"
        options = [
            f"CMAKE_TOOLCHAIN_FILE={ndk}/build/cmake/android.toolchain.cmake", "ANDROID_ABI=arm64-v8a",
            "ANDROID_PLATFORM=android-28", "CMAKE_BUILD_TYPE=Release", "CMAKE_INSTALL_LIBDIR=lib",
            f"CMAKE_C_FLAGS={mapping}", f"CMAKE_CXX_FLAGS={mapping}",   # the NDK's toolchain file ignores CFLAGS
            "CMAKE_POLICY_VERSION_MINIMUM=3.10", "DAWN_BUILD_MONOLITHIC_LIBRARY=STATIC", "BUILD_SHARED_LIBS=OFF",
            "DAWN_FETCH_DEPENDENCIES=OFF", "DAWN_ENABLE_INSTALL=ON", "DAWN_BUILD_SAMPLES=OFF", "DAWN_BUILD_TESTS=OFF",
            "DAWN_BUILD_BENCHMARKS=OFF", "DAWN_SUPPORTS_GLFW_FOR_WINDOWING=OFF", "DAWN_USE_GLFW=OFF",
            "TINT_BUILD_TESTS=OFF", "TINT_BUILD_CMD_TOOLS=OFF", "TINT_BUILD_IR_BINARY=OFF", "DAWN_BUILD_PROTOBUF=OFF",
            "TINT_BUILD_GLSL_VALIDATOR=OFF",
        ]
        subprocess.run(["cmake", "-S", src, "-B", build, "-G", "Ninja", *["-D" + o for o in options]],
                       check=True, env=env)
        subprocess.run(["cmake", "--build", build, "--parallel", str(args.jobs), "--target", "webgpu_dawn"],
                       check=True, env=env)
        subprocess.run(["cmake", "--install", build, "--prefix", dest], check=True, env=env)
        subprocess.run([ndk / "toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip", "--strip-debug",
                        dest / "lib/libwebgpu_dawn.a"], check=True)
        (dest / "LICENSE").write_bytes((src / "LICENSE").read_bytes())

        # Dawn's exported targets name the NDK's liblog.so by its absolute path: link it by name instead.
        targets = dest / "lib/cmake/Dawn/DawnTargets.cmake"
        text = targets.read_text()
        text, count = re.subn(r"/[^;\"]*/sysroot/usr/lib/[^/;\"]+/[0-9]+/liblog\.so", "log", text)
        targets.write_text(text)
        print(f"DawnTargets.cmake: {count} absolute liblog.so path(s) replaced by log")

        # Nothing of the building machine may remain in the tree.
        leaks = [str(work), str(ndk), str(Path.home()), str(ROOT)]
        for path in sorted(p for p in dest.rglob("*") if p.is_file()):
            data = path.read_bytes()
            for leak in leaks:
                if leak.encode() in data:
                    raise SystemExit(f"{path.relative_to(dest)} still names {leak}")
    print(f"Dawn for Android arm64 installed in {dest}")


if __name__ == "__main__":
    main()
