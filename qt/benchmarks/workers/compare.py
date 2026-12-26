"""Replay Kcuckoounter's real SVG tests and table paint with different worker limits."""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
SYMBOL = "_ZN10rasterflow2qt13image_serviceC1EP7QObjectNS_16scheduler_limitsE"
CASES = (
    ("card_sheet_tests", "retained_themes_render_all_logical_cards:set-4"),
    ("card_sheet_tests", "retained_themes_render_all_logical_cards:set-42"),
    ("table_tests", "theme_and_resize_transitions_are_non_blocking"),
    ("preview_carousel_tests", "table_and_preview_share_master_images"),
)


def presentation_flags(output):
    """Build the optional Wayland instrument using the same Qt kit as the app."""
    protocols = subprocess.check_output(
        ["pkg-config", "--variable=pkgdatadir", "wayland-protocols"], text=True
    ).strip()
    xml = Path(protocols) / "stable/presentation-time/presentation-time.xml"
    for mode, target in [("client-header", "presentation-time.h"), ("private-code", "protocol.c")]:
        subprocess.run(["wayland-scanner", mode, xml, output / target], check=True)
    subprocess.run(["cc", "-c", output / "protocol.c", "-o", output / "protocol.o"], check=True)
    extra = ["-DMEASURE_WAYLAND_PRESENTATION", "-I", str(output)]
    for qt in ("Qt6Core", "Qt6Gui"):
        headers = subprocess.check_output(["pkg-config", "--variable=includedir", qt], text=True).strip()
        version = subprocess.check_output(["pkg-config", "--modversion", qt], text=True).strip()
        private = Path(headers) / qt.replace("Qt6", "Qt") / version
        extra.extend(["-isystem", str(private), "-isystem", str(private / qt.replace("Qt6", "Qt"))])
    return extra


def link_clients(build, sdk, output, presentation=False):
    """Reuse the existing Ninja Debug app objects and a Release Rasterflow SDK."""
    commands = subprocess.check_output(
        ["ninja", "-t", "commands", "trainer_app__tests"], cwd=build, text=True
    )
    recipe = shlex.split(commands.splitlines()[-1])
    if recipe[:2] != [":", "&&"]:
        raise ValueError("expected the CMake Ninja test link recipe")
    link = recipe[2:recipe.index("&&", 2)]
    main = next(i for i, arg in enumerate(link) if arg.endswith("/app/tests/main_tests.cpp.o"))
    out = link.index("-o") + 1
    compile_db = json.loads((build / "compile_commands.json").read_text())
    compile_args = shlex.split(next(
        row["command"] for row in compile_db if row["file"].endswith("/app/tests/main_tests.cpp")
    ))
    object_index = compile_args.index("-o") + 1
    for stem in ("worker", "paint"):
        compile_args[object_index] = str(output / f"{stem}.o")
        compile_args[-1] = str(HERE / f"{stem}.cpp")
        extra = presentation_flags(output) if presentation and stem == "paint" else []
        subprocess.run([*compile_args, *extra], cwd=build, check=True)
    for library in ("librasterflow_qt.a", "librasterflow_core.a"):
        index = next(i for i, arg in enumerate(link) if arg.endswith("/" + library))
        link[index] = str(sdk / "lib" / library)
    link.extend([str(output / "worker.o"), "-Wl,--wrap=" + SYMBOL])
    link[out] = str(output / "test_probe")
    subprocess.run(link, cwd=build, check=True)
    link[out] = str(output / "paint_probe")
    link[main] = str(output / "paint.o")
    if presentation:
        link.extend([str(output / "protocol.o"), "-lwayland-client"])
    subprocess.run(link, cwd=build, check=True)


def run(build, argv, workers, log, suite=""):
    with tempfile.TemporaryDirectory() as directory, log.open("w") as stream:
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", RF_PROBE_WORKERS=str(workers),
                   KCUCKOOUNTER_TEST_SUITE=suite, XDG_CONFIG_HOME=directory,
                   XDG_DATA_HOME=directory, XDG_CACHE_HOME=directory)
        start = time.perf_counter()
        proc = subprocess.Popen(argv, env=env, cwd=build, stdout=stream, stderr=subprocess.STDOUT)
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        wall = time.perf_counter() - start
    if proc.returncode != 0:
        raise subprocess.CalledProcessError(proc.returncode, argv, stderr=log.read_text())
    costs = [usage.ru_maxrss, round(usage.ru_utime * 1000, 2), round(usage.ru_stime * 1000, 2)]
    return round(wall * 1000, 2), costs


def compare(build, output, rounds):
    with ((output / "samples.csv").open("w", newline="") as tests_file,
          (output / "paint.csv").open("w", newline="") as paints_file):
        tests = csv.writer(tests_file)
        paints = csv.writer(paints_file)
        resource_fields = ["peak_kib", "user_ms", "system_ms"]
        tests.writerow(["suite", "case", "round", "workers", "wall_ms", "suite_ms",
                        *resource_fields])
        paints.writerow(["deck", "load", "round", "workers", "paint_us", "settled_us",
                         "preparation_parse_us", "later_parse_us", "rasters", "context_hits",
                         "live_source_bytes", *resource_fields])
        for trial in range(rounds):
            order = (2, 1) if trial % 2 else (1, 2)
            for suite, case in CASES:
                for workers in order:
                    log = output / f"{case}-{trial}-{workers}.log"
                    wall, costs = run(build, [output / "test_probe", case], workers, log, suite)
                    total = re.search(r"Totals: 3 passed, 0 failed, 0 skipped, 0 blacklisted, (\d+)ms",
                                      log.read_text())
                    if total is None:
                        raise ValueError(f"expected one passing fixture row in {log}")
                    tests.writerow([suite, case, trial, workers, wall, int(total[1]), *costs])
                    tests_file.flush()
            for deck in ("4", "42"):
                for load in ("solo", "contended"):
                    for workers in order:
                        log = output / f"paint-{deck}-{load}-{trial}-{workers}.log"
                        _, costs = run(build, [output / "paint_probe", deck, load], workers, log)
                        line, = (row for row in log.read_text().splitlines() if row.startswith("PAINT "))
                        paints.writerow([deck, load, trial, workers, *line.split()[1:], *costs])
                        paints_file.flush()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kc_build", type=Path)
    parser.add_argument("release_sdk", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rounds", type=int, default=5)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--link-only", action="store_true", help="build probes for a paired lifecycle replay")
    mode.add_argument("--wayland-presentation", action="store_true", help="link a real-compositor paint probe")
    args = parser.parse_args()
    if args.rounds <= 0:
        parser.error("--rounds must be positive")
    build = args.kc_build.resolve(strict=True)
    sdk = args.release_sdk.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir()
    link_clients(build, sdk, output, args.wayland_presentation)
    if not args.link_only and not args.wayland_presentation:
        compare(build, output, args.rounds)
