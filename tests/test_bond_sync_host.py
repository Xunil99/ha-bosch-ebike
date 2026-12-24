"""Runs the host test of the eBike bridge bond sync: python3 tests/test_bond_sync_host.py

The sync protocol (esphome/components/*/bond_sync_core.h) has no ESPHome or
NimBLE includes, so tests/esphome/bond_sync_test.cpp compiles it on a host and
lets several simulated bridges merge their bonds. This wrapper only starts
tests/esphome/run_bond_sync_test.sh. Where there is no C++ compiler or no OpenSSL header it is
skipped (exit 0, or a pytest skip), says "SKIPPED: <reason>" and, under GitHub Actions, adds a
`::warning::` annotation, so that a skip is not mistaken for a pass.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def _skip_reason():
    """Why the host test cannot run here, or None."""
    if shutil.which("g++") is None or shutil.which("bash") is None:
        return "g++ or bash not available"
    probe = subprocess.run(
        ["g++", "-x", "c++", "-fsyntax-only", "-"],
        input="#include <openssl/evp.h>\n",
        text=True,
        capture_output=True,
    )
    if probe.returncode != 0:
        return "OpenSSL development headers not available"
    return None


def _run(build_dir: str) -> int:
    run = subprocess.run(
        ["bash", str(HERE / "esphome" / "run_bond_sync_test.sh")],
        env={**os.environ, "BOND_SYNC_TEST_BUILD": build_dir},
    )
    return run.returncode


def test_bond_sync_host(tmp_path=None):
    """pytest entry point; the standalone entry point is main()."""
    reason = _skip_reason()
    if reason:
        # A skipped host test must not look like a passed one.
        print(f"SKIPPED: {reason}")
        if os.environ.get("GITHUB_ACTIONS"):
            print(f"::warning title=Bond sync host test skipped::{reason}")
        try:
            import pytest
        except ImportError:  # run without pytest: nothing to skip with
            return
        pytest.skip(reason)
    # BOND_SYNC_TEST_BUILD, if set, says where the build files go.
    build = os.environ.get("BOND_SYNC_TEST_BUILD")
    if build:
        assert _run(build) == 0
    elif tmp_path is not None:
        assert _run(str(tmp_path)) == 0
    else:
        with tempfile.TemporaryDirectory() as tmp:
            assert _run(tmp) == 0


def main() -> int:
    try:
        test_bond_sync_host()
    except AssertionError:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
