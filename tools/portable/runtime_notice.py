#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate a notice from an installed Ubuntu or Debian GCC toolchain."""
from pathlib import Path
import subprocess
import sys


def output(*args):
    return subprocess.check_output(args, text=True).strip()


compiler, destination = sys.argv[1:]
major = output(compiler, "-dumpversion").split(".")[0]
source = Path(f"/usr/share/doc/gcc-{major}-base/copyright")
if not source.is_file():
    sys.exit("Supply -DEOP_PORTABLE_NOTICE for the selected compiler runtime.")
copyright_text = source.read_text(errors="replace")
start = copyright_text.index("GCC RUNTIME LIBRARY EXCEPTION")
end = copyright_text.index("presumption that third-party software is unaffected by the copyleft", start)
end = copyright_text.index("requirements of the license of GCC.", end) + len("requirements of the license of GCC.")
exception = copyright_text[start:end]
packages = output("dpkg-query", "-W", "-f=" + "$" + "{Package} " + "$" + "{Version}\\n",
                  f"libstdc++-{major}-dev", f"libgcc-{major}-dev")
Path(destination).write_text(
    "Eye of Providence - プロビデンスの目\n"
    "Portable Linux build. Static libstdc++ and libgcc runtime notices\n\n"
    "Copyright Free Software Foundation, Inc.\n"
    "GPL-3.0-or-later WITH GCC-exception-3.1. See LICENSE for GPL version 3.\n"
    f"{output(compiler, '--version').splitlines()[0]}\n{packages}\n"
    f"Source package gcc-{major}. Upstream https://gcc.gnu.org/\n\n"
    + exception + "\n", encoding="utf-8")
