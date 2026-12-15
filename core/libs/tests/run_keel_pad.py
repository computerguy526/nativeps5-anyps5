# SPDX-License-Identifier: GPL-2.0-only
"""Run the pad unit tests. Pass the original core/libs header root for a sparse checkout."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
src = here.parent / "prx/libScePad/src"
headers = Path(sys.argv[1]) if len(sys.argv) > 1 else here.parent
env = {k: v for k, v in os.environ.items() if not k.startswith(("APS5_PAD_", "KEEL_PAD"))}
with tempfile.TemporaryDirectory(dir=here) as build:
    binary = Path(build) / "pad"
    compile_args = [os.getenv("CXX", "c++"), "-std=c++20", "-O2", "-pthread", "-I", headers,
                    here / "KeelPadTests.cpp", "-o", binary]
    if os.getenv("TSAN"):
        compile_args += ["-fsanitize=thread", "-g"]
    subprocess.run([*compile_args, src / "PadState.cpp"], check=True)

    def run(test, mode=None, **extra):
        settings = env if mode is None else dict(env, KEEL_PAD=mode)
        return subprocess.check_output([binary, test], env=dict(settings, **extra))

    for test in ("tap", "ring"):
        for mode in ("0", "1"):
            run(test, mode)
    baseline = run("parity", "0")
    for mode in (None, "1", "10"):
        if run("parity", mode) != baseline:
            sys.exit(f"PadData mismatch, KEEL_PAD={mode}")
    if run("parity", "0", APS5_PAD_THIN_BACKLOG="1") != run("parity", "1", APS5_PAD_THIN_BACKLOG="1"):
        sys.exit("thinned FIFO mismatch")
    print("tap, ring, overflow, parity passed")
    print(run("stress", "1").decode().strip())
    print(run("writers", "1").decode().strip())
    run("lateclock", "1")
    print("late clock keeps the latch")

    # Mutate only the latch in an in-memory build. Require the exact tap assertion.
    source = (src / "PadState.cpp").read_text()
    line = "auto reading = p.input.Latest(true);"
    if source.count(line) != 1:
        sys.exit("cannot locate latch for negative control")
    disabled = source.replace(line, line + " reading.pressed = 0;")
    subprocess.run([*compile_args, "-I", src, "-x", "c++", "-"], input=disabled.encode(), check=True)
    result = subprocess.run([binary, "tap"], env=dict(env, KEEL_PAD="1"), capture_output=True)
    if result.returncode != 1 or b"tap.buttons == down.buttons" not in result.stderr:
        sys.exit("negative control did not fail the tap assertion")
    print("negative control rejected as expected")
