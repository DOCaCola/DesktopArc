#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Check the isolated Linux trial inputs and generated Ninja commands."""
import pathlib
import re
import shutil
import subprocess
import sys

build = pathlib.Path(sys.argv[1])
forbidden = re.compile(r"(?<![\w-])(?:rustc|rustup|cargo|cargo-build|rust-std|rust-toolchain)(?:\.exe)?(?![\w-])|(?:static|sh)\.rust-lang\.org", re.I)
for name in ("rustc", "cargo", "rustup"):
    if shutil.which(name):
        sys.exit("unexpected compiler tool on PATH: " + name)
packages = subprocess.check_output(["dpkg-query", "-W", "-f", "${Package}\n"], text=True)
if forbidden.search(packages):
    sys.exit("unexpected toolchain package")
hooks = 0
for item in pathlib.Path("/var/lib/dpkg/info").iterdir():
    if item.suffix not in (".postinst", ".preinst", ".prerm", ".postrm", ".config"):
        continue
    hooks += 1
    if forbidden.search(item.read_text(errors="replace")):
        sys.exit("inspect package hook " + str(item))
for root in (pathlib.Path("deps"), pathlib.Path("pugixml"), pathlib.Path("/src/native"), pathlib.Path("/src/crates")):
    for item in root.rglob("*"):
        if not item.is_file() or item.resolve() == pathlib.Path(__file__).resolve():
            continue
        if item.suffix == ".rs" or item.name in ("Cargo.toml", "Cargo.lock", "rust-toolchain.toml"):
            sys.exit("unexpected build input: " + str(item))
        if item.name in ("CMakeLists.txt", "Dockerfile") or item.suffix in (".cmake", ".sh"):
            lines = (s for s in item.read_text(errors="replace").splitlines() if not s.lstrip().startswith("#"))
            for line in lines:
                if forbidden.search(line) and not line.startswith("    ! command -v "):
                    sys.exit(f"inspect recipe {item}: {line}")
commands = subprocess.check_output(["ninja", "-C", str(build), "-t", "commands"], text=True).splitlines()
for line in commands:
    if forbidden.search(line) or re.search(r"\.rs\b", line):
        sys.exit("unexpected command: " + line)
print(f"Checked {len(packages.splitlines())} packages, {hooks} package hooks, native and dependency recipes, and {len(commands)} Ninja commands")
for command in (["c++","--version"],["cmake","--version"],["protoc","--version"]):
    print(subprocess.check_output(command,text=True).splitlines()[0])
