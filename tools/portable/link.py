#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Use the selected Linux runtime for the final link of the portable binaries."""

from pathlib import Path
import os
import re
import subprocess
import sys


def link(root, driver, language, original, args):
    lib = root / "lib/x86_64-linux-gnu"
    usr = root / "usr/lib/x86_64-linux-gnu"
    shared = {"libpng.so": usr / "libpng16.so.16", "libpng16.so": usr / "libpng16.so.16",
              "libfreetype.so": usr / "libfreetype.so.6", "libz.so": lib / "libz.so.1"}
    # CMake passes the development system's resolved absolute paths to the compiler.
    # Replace these with the matching ABI names in the link sysroot.
    def remap(arg):
        if not os.path.isabs(arg):
            return arg
        for name, path in shared.items():
            if os.path.basename(arg) == name or os.path.basename(arg).startswith(name + "."):
                return str(path)
        return arg

    command = [driver, f"--sysroot={root}", f"-L{lib}", f"-L{usr}",
               f"-Wl,-rpath-link,{lib}", f"-Wl,-rpath-link,{usr}", "-static-libgcc"]
    if language == "CXX":
        command += ["-static-libstdc++"]
    command += [remap(arg) for arg in args]
    subprocess.run(command, check=True)
    output = args[args.index("-o") + 1]
    symbols = subprocess.check_output(["objdump", "-T", output], text=True, errors="replace")
    versions = {(int(a), int(b)) for a, b in re.findall(r"\bGLIBC_(\d+)\.(\d+)", symbols)}
    if not versions or max(versions) > (2, 35):
        raise SystemExit(f"{output} exceeds the portable glibc 2.35 baseline: {sorted(versions)}")
    if re.search(r"\b(?:GLIBCXX|CXXABI)_\d", symbols):
        raise SystemExit(f"{output} still depends on the build machine's C++ runtime")
    print(f"{output}: GLIBC_{max(versions)[0]}.{max(versions)[1]}, no dynamic C++ runtime requirement")


if __name__ == "__main__":
    # CMake appends its normal compiler command line after the launcher arguments.
    link(Path(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:])
