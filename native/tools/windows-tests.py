#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Package registered Windows tests for an isolated runner without a compiler."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile


def discover(build):
    result = subprocess.check_output(["ctest", "--test-dir", str(build), "--show-only=json-v1"])
    tests = json.loads(result)["tests"]
    if not tests or any(not test.get("command") for test in tests):
        raise ValueError("CTest did not resolve every test executable")
    return tests


def stage(build, source, folder, tests):
    # Reconfigure a compiler-free CTest project on the target. Cross-build
    # paths, absolute host interpreter paths and manual device tools stay out.
    lines = [
        "# SPDX-License-Identifier: MPL-2.0",
        "cmake_minimum_required(VERSION 3.24)",
        "project(DesktopArcTests NONE)",
        "enable_testing()",
        "find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)",
    ]
    copied = {}
    fixtures = source / "tests" / "fixtures"

    def copy(path, target):
        if target in copied:
            if path != copied[target]:
                raise ValueError(f"duplicate test input {target}")
            return
        copied[target] = path
        (folder / target).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, folder / target)

    def convert(item, first):
        path = Path(item)
        if first and re.fullmatch(r"python3(?:\.\d+)?", path.name):
            return "Python3::Interpreter"
        if not path.is_absolute():
            if first or not re.fullmatch(r"[-a-zA-Z0-9_]+", item):
                raise ValueError(f"unexpected test argument {item}")
            return item
        if path.suffix == ".exe" and path.is_relative_to(build):
            target = path.name
        elif path.suffix == ".py" and path.parent == source / "tests":
            target = path.name
        elif path == fixtures:
            for fixture in fixtures.glob("frame.*"):
                copy(fixture, "fixtures/" + fixture.name)
            return '"${CMAKE_CURRENT_SOURCE_DIR}/fixtures"'
        elif path.is_file() and path.parent in (fixtures, build / "fixtures"):
            target = "fixtures/" + path.name
        else:
            raise ValueError(f"unrecognized input {path}")
        copy(path, target)
        return '"${CMAKE_CURRENT_SOURCE_DIR}/' + target + '"'

    for test in tests:
        name = test["name"]
        if not re.fullmatch(r"[\w-]+", name):
            raise ValueError(f"unrecognized test name {name}")
        command = " ".join(convert(s, i == 0) for i, s in enumerate(test["command"]))
        lines.append(f"add_test(NAME {name} COMMAND {command})")
        for prop in test["properties"]:
            key, value = prop["name"], prop["value"]
            if key == "WORKING_DIRECTORY":
                # All test data is addressed by the explicit arguments above.
                continue
            if key not in ("TIMEOUT", "SKIP_RETURN_CODE") or not isinstance(value, (int, float)):
                raise ValueError(f"unhandled CTest property {key}")
            lines.append(f"set_tests_properties({name} PROPERTIES {key} {value})")
    (folder / "CMakeLists.txt").write_text("\n".join(lines) + "\n")
    shutil.copy2(Path(__file__).resolve().parents[2] / "LICENSE", folder / "LICENSE")


def signature(test):
    command = [Path(arg).name for arg in test["command"]]
    props = {p["name"]: p["value"] for p in test["properties"] if p["name"] != "WORKING_DIRECTORY"}
    return test["name"], command, props


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="Windows CMake cross-build directory")
    parser.add_argument("output", type=Path, help="new local ZIP for the matching Windows architecture")
    args = parser.parse_args()
    build = args.build.resolve()
    home = "CMAKE_HOME_DIRECTORY:INTERNAL="
    source = Path(next(line[len(home):] for line in (build / "CMakeCache.txt").read_text().splitlines()
                       if line.startswith(home)))
    tests = discover(build)
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        staged = root / "tests"
        staged.mkdir()
        stage(build, source, staged, tests)
        files = sorted(p for p in staged.rglob("*") if p.is_file())
        sums = "".join(hashlib.sha256(p.read_bytes()).hexdigest() + "  " +
                       p.relative_to(staged).as_posix() + "\n" for p in files)
        (staged / "files.sha256").write_text(sums)
        archive = root / "tests.zip"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
            for path in [*files, staged / "files.sha256"]:
                z.write(path, path.relative_to(staged))
        restored = root / "extracted"
        with zipfile.ZipFile(archive) as z:
            z.extractall(restored)
        for path in files:
            new = restored / path.relative_to(staged)
            if path.read_bytes() != new.read_bytes():
                raise RuntimeError(f"archive mismatch {new}")
        check = root / "check"
        subprocess.run(["cmake", "-S", str(restored), "-B", str(check)], check=True)
        actual = discover(check)
        if list(map(signature, tests)) != list(map(signature, actual)):
            raise RuntimeError("CTest inventory changed in transit")
        with args.output.open("xb") as dest, archive.open("rb") as src:
            shutil.copyfileobj(src, dest)
    print(f"Verified {len(tests)} registered tests in {args.output}")


if __name__ == "__main__":
    main()
