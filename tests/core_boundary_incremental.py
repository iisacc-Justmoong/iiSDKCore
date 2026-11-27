"""Exercise the production boundary target in an isolated CMake build for this toolchain."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from time import sleep, time_ns


def command(*args, succeeds=True):
    result = subprocess.run(args, capture_output=True, text=True)
    output = result.stdout + result.stderr
    if (result.returncode == 0) != succeeds:
        raise AssertionError(f"Unexpected status from {args}\n{output}")
    return output


def check_incremental(args, fixture):
    project = Path(__file__).resolve().parents[1]
    source = fixture / "source"
    source.mkdir()
    for directory in ("src", "cmake", "tools"):
        # Fixture checks depend on contents and their own write timestamps.
        shutil.copytree(project / directory, source / directory, copy_function=shutil.copyfile)
    shutil.copy2(project / "CMakeLists.txt", source)
    (source / "tests").mkdir()
    checker = source / "tests/core_boundary.py"
    shutil.copy2(project / "tests/core_boundary.py", checker)

    sample = source / "src/BoundaryFixture.h"
    sample.write_text("#pragma once\n", encoding="utf-8")
    build = fixture / "build"
    flags = list(args.generator_flags)
    command(args.cmake, "-G", args.generator, *flags, "-S", source, "-B", build,
            "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF",
            "-DIISDKCORE_BUILD_EXAMPLES=OFF", f"-DPython3_EXECUTABLE={sys.executable}")
    stamp = build / "core-boundary-Release.stamp"

    def check_case(label, *, runs=True, error=None):
        previous = stamp.stat().st_mtime_ns if stamp.exists() else None
        output = command(args.cmake, "--build", build, "--config", "Release",
                         "--target", "iiSDKCoreFoundationBoundary", succeeds=error is None)
        marker = "Core foundation boundary passed:"
        if error is not None:
            if error not in output or not stamp.exists() or stamp.stat().st_mtime_ns != previous:
                raise AssertionError(f"{label}: failure must preserve the last successful stamp\n{output}")
        elif (output.count(marker) != int(runs) or not stamp.exists()
              or (stamp.stat().st_mtime_ns != previous) != runs):
            raise AssertionError(f"{label}: unexpected execution or stamp change\n{output}")
        print(label, flush=True)
        # Some make implementations compare file times at whole-second
        # resolution. The next fixture edit must land on a newer tick.
        if runs and error is None and "Makefiles" in args.generator:
            second = 1_000_000_000
            next_tick = (stamp.stat().st_mtime_ns // second + 1) * second
            if (delay := next_tick - time_ns()) > 0:
                sleep(delay / second)

    check_case("first build")
    check_case("unchanged build", runs=False)
    sample.write_text("#pragma once\n#include <string>\n", encoding="utf-8")
    check_case("source edit")
    sample.unlink()
    check_case("source removal")
    sample.write_text("#include <QtCore/QObject>\n", encoding="utf-8")
    check_case("new forbidden header", error="Core imports a feature SDK or Qt")
    check_case("failed checks never become fresh", error="Core imports a feature SDK or Qt")
    sample.unlink()
    check_case("removal of forbidden header")

    with checker.open("a", encoding="utf-8") as stream:
        stream.write("\n# Exercise a changed checker dependency.\n")
    check_case("checker script change")

    package = source / "cmake/iiSDKCoreConfig.cmake.in"
    original = package.read_text(encoding="utf-8")
    package.write_text(original + "\nfind_dependency(Qt6)\n", encoding="utf-8")
    check_case("package dependency change", error="Core package has an upper dependency")
    package.write_text(original, encoding="utf-8")
    check_case("restored package dependency")

    configuration = source / "CMakeLists.txt"
    original = configuration.read_text(encoding="utf-8")
    configuration.write_text(original + "\ntarget_link_libraries(iiSDKCore PRIVATE FixtureDependency)\n",
                             encoding="utf-8")
    check_case("link manifest change", error="Runtime links a non-foundation dependency")
    configuration.write_text(original, encoding="utf-8")
    check_case("restored link manifest")

    # A stale generated header can reappear between two incremental builds.
    # The original configuration cleanup must cover this transition as well.
    stale = build / "include/iiSDKCore/IO/AtomicFile.h"
    stale.write_text("#pragma once\n", encoding="utf-8")
    check_case("configuration cleans reintroduced legacy header", runs=False)
    if stale.exists():
        raise AssertionError("A fresh stamp hid a reintroduced generated AtomicFile.h")
    check_case("quiet after generated header cleanup", runs=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmake", required=True)
    parser.add_argument("--generator", required=True)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("generator_flags", nargs=argparse.REMAINDER)
    arguments = parser.parse_args()
    if arguments.generator_flags and arguments.generator_flags[0] == "--":
        arguments.generator_flags.pop(0)
    with tempfile.TemporaryDirectory(prefix="foundation-boundary-", dir=arguments.build) as temporary:
        check_incremental(arguments, Path(temporary))
