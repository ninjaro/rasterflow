#!/usr/bin/env python3
"""Compare non-enforcing native accounting with the unprotected reference model.

Only shared eligibility semantics are compared. Core's speculative admissions,
coalesced sizing and Qt handoff gaps have separate native regressions.
"""
import argparse
import hashlib
import json
import os
import platform
from pathlib import Path
import subprocess
import time

from fairness_model import Intent, Policy, Work

PROJECT = Path(__file__).resolve().parents[2]


def work(key, size=62500, operation=3, parent=None):
    return Work(key, key, operation, size, 1, parent, element="face" if operation == 3 else "")


def model_examples():
    policy = Policy([work(k) for k in ("low", "a", "b", "c")], 2, 187500, None)
    for owner, key, priority in (("waiting", "low", -1), ("first", "a", 1), ("second", "b", 1)):
        policy.refresh(Intent(owner, key, priority=priority))
    policy.dispatch()
    workers = [policy.progress["waiting"].bypasses]
    policy.dispatch()
    workers.append(policy.progress["waiting"].bypasses)
    policy.finish("a")
    policy.refresh(Intent("first", "c", priority=1))
    policy.dispatch()
    workers.append(policy.progress["waiting"].bypasses)

    policy = Policy([work("large", 141376), work("initial-0"), work("initial-1"),
                     *[work(f"turn-{n}") for n in range(16)]], 2, 141376, None)
    active = ["initial-0", "initial-1"]
    for slot, key in enumerate(active):
        policy.refresh(Intent(str(slot), key))
    policy.dispatch()
    policy.refresh(Intent("waiting", "large", priority=2**31 - 1))
    memory = []
    for turn in range(16):
        slot = turn % 2
        policy.finish(active[slot])
        active[slot] = f"turn-{turn}"
        policy.refresh(Intent(str(slot), active[slot]))
        policy.dispatch()
        memory.append(policy.progress["waiting"].bypasses)

    policy = Policy([work("prepare", 100, 0), work("inspect", 100, 1, "prepare"),
                     work("raster", parent="inspect"), *[work(f"urgent-{n}") for n in range(3)]],
                    1, 1000000, None)
    policy.refresh(Intent("waiting", "raster"))
    chain = []
    for stage in range(3):
        key = f"urgent-{stage}"
        policy.refresh(Intent("other", key, priority=1))
        policy.dispatch()
        chain.append(policy.progress["waiting"].bypasses)
        policy.finish(key)
        policy.cancel("other")
        policy.dispatch()
        policy.finish(("prepare", "inspect", "raster")[stage])
    return {"workers": workers, "memory": memory, "chain": chain}


def parse_examples(text):
    result = {}
    lengths = {"workers": 3, "memory": 16, "chain": 3}
    for line in text.splitlines():
        fields = line.split()
        if not fields or fields[0] not in lengths or fields[0] in result:
            raise ValueError("unknown or duplicate native accounting example")
        values = [int(v) for v in fields[1:]]
        if len(values) != lengths[fields[0]] or any(v < 0 or v > 2**64 - 1 for v in values):
            raise ValueError("incomplete or invalid native accounting values")
        result[fields[0]] = values
    if result.keys() != lengths.keys():
        raise ValueError("missing native accounting example")
    return result


def run(debug, release, output):
    output = output.resolve()
    if not output.is_relative_to(PROJECT / ".ecosystem"):
        raise ValueError("receipts must stay under Rasterflow .ecosystem")
    output.mkdir(parents=True, exist_ok=False)
    expected = model_examples()
    if expected != model_examples():
        raise ValueError("nondeterministic reference examples")
    receipt = {"model": expected, "native": [], "scope": "unprotected shared eligibility only", "validated": False}
    for name in ("check_bypass.py", "fairness_model.py"):
        receipt[name + "_sha256"] = hashlib.sha256(Path(__file__).with_name(name).read_bytes()).hexdigest()
    for profile, binary in (("debug", debug), ("release", release)):
        for repeat in range(2):
            command = [str(binary.resolve()), "--bypass-examples"]
            start = time.monotonic()
            result = subprocess.run(command, text=True, capture_output=True, timeout=60)
            stem = f"{profile}-{repeat}"
            (output / (stem + ".stdout")).write_text(result.stdout)
            (output / (stem + ".stderr")).write_text(result.stderr)
            row = {"profile": profile, "repeat": repeat, "command": command,
                   "returncode": result.returncode, "seconds": time.monotonic() - start,
                   "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest()}
            receipt["native"].append(row)
            (output / "results.json").write_text(json.dumps(receipt, indent=2) + "\n")
            if result.returncode or parse_examples(result.stdout) != expected:
                raise ValueError(f"{profile}: native accounting differs; see {output}")
    receipt["validated"] = True
    (output / "results.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps(receipt, indent=2))


def measure_overhead(before, after, profile, arrivals, width, trials, output):
    """Alternating same-caller SDK comparison. No elapsed-time acceptance limit."""
    import run_real_svg as bench
    output = output.resolve()
    if (arrivals < 1 or arrivals > (2**63 - 9) // 3 or width < 0 or trials < 1
            or not output.resolve().is_relative_to(PROJECT / ".ecosystem")):
        raise ValueError("explicit valid workload counts and project-local output required")
    output.mkdir(parents=True, exist_ok=False)
    runner = bench.Runner(output)
    client = output / "client"
    client.mkdir()
    header = PROJECT / "google/tests/policy_workload.hpp"
    (client / "probe.cpp").write_text('#include "' + header.as_posix() + '"\n' + r'''
#include <charconv>
#include <iostream>
#include <string_view>

std::size_t count(const char* text) {
    std::string_view value(text);
    std::size_t result {};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc {} || parsed.ptr != value.data() + value.size())
        throw std::runtime_error("invalid workload count");
    return result;
}
int main(int argc, char** argv) {
    try {
        if (argc != 3) throw std::runtime_error("arrivals and width required");
        const auto result = rasterflow::test::measure_policy(count(argv[1]), count(argv[2]));
        std::cout << "{\"admitted\":" << result.admitted
                  << ",\"fingerprint\":" << result.fingerprint
                  << ",\"wall_ns\":" << result.wall_ns << "}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
''')
    (client / "CMakeLists.txt").write_text(
        'cmake_minimum_required(VERSION 3.20)\nproject(policy_probe LANGUAGES CXX)\n'
        'set(CMAKE_CXX_STANDARD 20)\nfind_package(rasterflow CONFIG REQUIRED)\n'
        'add_executable(policy_probe probe.cpp)\n'
        'target_link_libraries(policy_probe PRIVATE rasterflow::core__core)\n'
        'target_compile_options(policy_probe PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)\n')
    binaries = {}
    receipt = {"profile": profile, "arrivals": arrivals, "waiting_width": width, "trials": trials,
               "measurement": "loop wall nanoseconds including identical caller/fingerprint cost; no threshold",
               "header_sha256": hashlib.sha256(header.read_bytes()).hexdigest(), "sdk": {}, "samples": [],
               "environment": {"platform": platform.platform(), "loadavg": os.getloadavg(),
                               "cpu_count": os.cpu_count(), "cpu_affinity": sorted(os.sched_getaffinity(0)),
                               "execution": "serial alternating SDK samples; caller must exclude concurrent validation"}}
    for name, prefix in (("before", before.resolve()), ("after", after.resolve())):
        headers = list(prefix.rglob("include/rasterflow/scheduler.hpp"))
        libraries = list(prefix.rglob("librasterflow_core.a"))
        configs = list(prefix.rglob("rasterflowConfig.cmake"))
        if len(headers) != 1 or len(libraries) != 1 or len(configs) != 1:
            raise ValueError("real installed Core header/library pair required")
        receipt["sdk"][name] = {"prefix": str(prefix), "header_sha256": hashlib.sha256(headers[0].read_bytes()).hexdigest(),
                                "library_sha256": hashlib.sha256(libraries[0].read_bytes()).hexdigest()}
        build = output / name
        runner.run(name + "-configure", ["cmake", "-S", str(client), "-B", str(build), "-G", "Ninja",
                                        f"-DCMAKE_BUILD_TYPE={profile.title()}", "-DCMAKE_CXX_COMPILER=clang++",
                                        f"-DCMAKE_PREFIX_PATH={prefix}", f"-Drasterflow_DIR={configs[0].parent}"])
        runner.run(name + "-build", ["cmake", "--build", str(build), "--parallel", "2"])
        binaries[name] = build / "policy_probe"
    expected = None
    for trial in range(trials):
        for name in (("before", "after") if trial % 2 == 0 else ("after", "before")):
            folder = runner.run(f"{trial}-{name}", [str(binaries[name]), str(arrivals), str(width)])
            sample = json.loads((folder / "stdout").read_text())
            identity = (sample["admitted"], sample["fingerprint"])
            if expected is None:
                expected = identity
            if identity != expected or identity[0] != arrivals or sample["wall_ns"] <= 0:
                raise ValueError("incomplete/different native jobs or invalid timing")
            receipt["samples"].append({"trial": trial, "sdk": name, **sample})
    receipt["loop_ns"] = {name: bench.quantiles([s["wall_ns"] for s in receipt["samples"] if s["sdk"] == name])
                          for name in binaries}
    # quantiles uses *_us field names; these are nanoseconds, label correctly.
    receipt["loop_ns"] = {name: {k.removesuffix("_us"): v for k, v in row.items()}
                          for name, row in receipt["loop_ns"].items()}
    paired = [next(s["wall_ns"] for s in receipt["samples"] if s["trial"] == t and s["sdk"] == "after")
              - next(s["wall_ns"] for s in receipt["samples"] if s["trial"] == t and s["sdk"] == "before")
              for t in range(trials)]
    receipt["paired_delta_ns"] = {k.removesuffix("_us"): v for k, v in bench.quantiles(paired).items()}
    receipt["validated"] = True
    (output / "results.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps(receipt, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    compare = modes.add_parser("compare")
    compare.add_argument("--debug", type=Path, required=True)
    compare.add_argument("--release", type=Path, required=True)
    compare.add_argument("--output", type=Path, required=True)
    measure = modes.add_parser("overhead")
    measure.add_argument("--before", type=Path, required=True)
    measure.add_argument("--after", type=Path, required=True)
    measure.add_argument("--profile", choices=("debug", "release"), required=True)
    for name in ("arrivals", "width", "trials"):
        measure.add_argument("--" + name, type=int, required=True)
    measure.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.mode == "compare":
        run(args.debug, args.release, args.output)
    else:
        measure_overhead(args.before, args.after, args.profile, args.arrivals, args.width, args.trials, args.output)


if __name__ == "__main__":
    main()
