# SPDX-License-Identifier: GPL-3.0-only
"""Start the GX client in a unique directory. Only its own EFB is captured."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

executable = Path(sys.argv[1]).resolve(strict=True)
scale = sys.argv[2]
if scale not in ("1", "2"):
    raise ValueError("Expected scale 1 or 2")
env = os.environ.copy()
env.update(SAGAS_GX_SCALE=scale, SAGAS_FRAME_DIGEST="1", SAGAS_FRAME_DIGEST_EVERY="1",
           SAGAS_FRAME_DUMP="10", SAGAS_FRAME_DUMP_PATH="frame-%ld.rgba",
           SAGAS_FRAME_DIGEST_LOG="digests.txt")
with tempfile.TemporaryDirectory(prefix="gx-window-") as directory:
    if len(sys.argv) > 3 and sys.argv[3] == "--msaa":
        user = Path(directory) / "user"
        user.mkdir()
        (user / "settings.ini").write_text("msaa=4\n")
    client = subprocess.run([executable, "--window", scale], env=env, cwd=directory, timeout=80)
    if client.returncode:
        sys.exit(client.returncode)
    rows = (Path(directory) / "digests.txt").read_text().splitlines()
    if [int(row.split()[0]) for row in rows] != list(range(12)):
        sys.exit("The session closed before all twelve window captures were delivered.")
    print("All twelve frame digests arrived before the window closed.")
