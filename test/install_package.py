#!/usr/bin/env python3
"""Check installer preflight and rollback with an extracted package."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def snapshot(root):
    files = {}
    for path in root.rglob("*"):
        relative = path.relative_to(root)
        if path.is_symlink():
            files[relative] = ("link", os.readlink(path))
        elif path.is_file():
            files[relative] = ("file", path.read_bytes(), path.stat().st_mode)
        else:
            files[relative] = ("directory",)
    return files


def write_command(path, text):
    path.write_text(text)
    path.chmod(0o755)


def exercise(package, root):
    library_dir = root / "lib"
    extension_dir = root / "share/extension"
    library_dir.mkdir()
    extension_dir.mkdir(parents=True)
    payload = package / "lib"
    module = next(p.name for p in payload.glob("pg_prism.*"))
    adapter = next(p.name for p in payload.glob("pg_duckdb.*"))
    legacy_engine = library_dir / next((payload / "pg_prism").iterdir()).name
    legacy_engine.write_bytes(b"shared DuckDB from a previous installation\n")
    (library_dir / module).write_bytes(b"previous Prism module\n")
    (library_dir / "previous-adapter").write_bytes(b"previous adapter\n")
    (library_dir / adapter).symlink_to("previous-adapter")
    control = extension_dir / "pg_prism.control"
    control.write_bytes(b"previous control file\n")
    version = next(line.split(": ", 1)[1] for line in
                   (package / "BUILD-MANIFEST.txt").read_text().splitlines()
                   if line.startswith("PostgreSQL version: "))

    pg_config = root / "pg_config"
    write_command(pg_config, '''#!/bin/sh
case "$1" in
    --version) printf 'PostgreSQL %s (test distribution)\n' "$TEST_PG_VERSION" ;;
    --pkglibdir) printf '%s/lib\n' "$TEST_INSTALL_ROOT" ;;
    --sharedir) printf '%s/share\n' "$TEST_INSTALL_ROOT" ;;
    *) exit 2 ;;
esac
''')
    shim = root / "shim"
    shim.mkdir()
    write_command(shim / "mv", '''#!/bin/sh
case "$2:$3" in
    */.pg_prism-install.*/new/*:*/pg_prism.control)
        echo "simulated SQL commit failure" >&2
        exit 1 ;;
esac
exec "$TEST_REAL_MV" "$@"
''')

    command = [package / "install.sh", pg_config]
    env = {**os.environ, "TEST_INSTALL_ROOT": str(root), "TEST_PG_VERSION": version}
    before = (snapshot(library_dir), snapshot(extension_dir))
    wrong_version = subprocess.run(command, env={**env, "TEST_PG_VERSION": "0.0"},
                                   capture_output=True, text=True)
    assert wrong_version.returncode and "This package targets" in wrong_version.stderr, wrong_version
    assert (snapshot(library_dir), snapshot(extension_dir)) == before
    failed = subprocess.run(command, env={**env, "PATH": f"{shim}:{env['PATH']}",
                                         "TEST_REAL_MV": shutil.which("mv")},
                            capture_output=True, text=True)
    assert failed.returncode and "simulated SQL commit failure" in failed.stderr, failed
    assert (snapshot(library_dir), snapshot(extension_dir)) == before

    installed = subprocess.run(command, env=env, capture_output=True, text=True)
    assert installed.returncode == 0, installed
    assert not (library_dir / adapter).is_symlink()
    assert not (library_dir / ".pg_prism-install.lock").exists()
    assert legacy_engine.read_bytes() == b"shared DuckDB from a previous installation\n"
    for source, target in ((payload, library_dir), (package / "share/extension", extension_dir)):
        for path in source.rglob("*"):
            if path.is_file():
                assert path.read_bytes() == (target / path.relative_to(source)).read_bytes()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-installer-") as directory:
        exercise(args.package.resolve(), Path(directory))
    print("PASS: installer version check, distribution suffix, private library layout, and rollback")
