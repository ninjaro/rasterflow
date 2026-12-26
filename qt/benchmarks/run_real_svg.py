#!/usr/bin/env python3
"""Serial, opt-in SDK-client benchmarks; no artwork or production policy changes."""

import argparse
import csv
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import time
import xml.etree.ElementTree as ET

try:
    import resource
except ImportError:
    resource = None

from monitor_workload import WorkloadMonitor


PROJECT = Path(__file__).resolve().parents[2]
WORKSPACE = PROJECT.parent
HERE = Path(__file__).resolve().parent
CARD_IDS = (0, 4, 9, 11, 23, 28, 40, 42)
MODES = {"warm": 100, "consumers": 10, "switch": 40,
         "resize": 30, "prefetch": 8, "pressure": 8}
CONTENTION_MODES = {f"{state}_prefetch_{phase}": 1
                    for state in ("cold", "warm")
                    for phase in ("prepare", "inspect", "raster", "budget")}
CONTENTION_MODES.update({"mixed": 96, "mixed_warm": 96, "mixed_budget": 96})


PROFILE_MODES = {"profile", "profile_warm", "profile_baseline", "profile_contended", "profile_queued", "profile_off", "profile_shared"}


def validate_preparation_mode(mode, deferred, queued):
    if deferred and mode not in CONTENTION_MODES:
        raise ValueError("deferred preparation comparisons require contention/mixed modes")
    if queued and mode not in {f"{state}_prefetch_{phase}" for state in ("cold", "warm") for phase in ("prepare", "budget")}:
        raise ValueError("queued preparation requires a prepare/budget contention mode")


def workload_job(entry, corpus, mode, arrivals=96, deferred_preparation=False, queued_preparation=False, profile_plan=None):
    """Deterministic real companions, independent of dictionary ordering."""
    validate_preparation_mode(mode, deferred_preparation, queued_preparation)
    position = corpus.index(entry)
    alternate = corpus[(position + 1) % len(corpus)]
    if mode == "fidelity" and entry["xml_sha256"] == alternate["xml_sha256"]:
        raise ValueError("fidelity source switching requires two distinct real sources")
    job = {**entry, "mode": mode, "iterations": MODES.get(mode, CONTENTION_MODES.get(mode, 1)),
           "alternate_input": alternate["input"], "alternate_element": alternate["element"], "alternate": alternate}
    job["deferred_preparation"] = deferred_preparation
    job["queued_preparation"] = queued_preparation
    if mode in PROFILE_MODES:
        if not profile_plan:
            raise ValueError("profiling modes require explicit elements, edges and budgets")
        if mode in {"profile_contended", "profile_queued", "profile_off"} and entry["xml_sha256"] == alternate["xml_sha256"]:
            raise ValueError("profiling arrival comparison requires two distinct sources")
        job["profile_plan"] = profile_plan
    if mode in CONTENTION_MODES:
        unique = {}
        for candidate in sorted(corpus, key=lambda x: (-x["xml_bytes"], x["id"])):
            if candidate["xml_sha256"] != entry["xml_sha256"]:
                unique.setdefault(candidate["xml_sha256"], candidate)
        companions = list(unique.values())[:2]
        if len(companions) != 2:
            raise ValueError("contention requires three distinct real sources")
        job["companions"] = companions
        if mode.startswith("mixed"):
            job["iterations"] = arrivals
    return job


def quantiles(values):
    """Empirical nearest-rank quantiles; small-sample p99 may equal the max."""
    ordered = sorted(values)
    if not ordered:
        return {"n": 0, "p50_us": None, "p95_us": None, "p99_us": None}
    return {"n": len(ordered), "min_us": ordered[0], "max_us": ordered[-1],
            **{f"p{p}_us": ordered[math.ceil(p / 100 * len(ordered)) - 1]
               for p in (50, 95, 99)}}


def validate_result(result, mode, iterations):
    def measured(value):
        return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value) and value >= 0

    if not isinstance(result, dict):
        raise ValueError("missing workload result object")
    if mode == "cancel_source":
        counters = result.get("counters", {})
        if result.get("canceled") is not True or counters.get("canceled_operations") != 1 or counters.get("completed_sources") != 1 or counters.get("running_jobs") != 0:
            raise ValueError("missing source cancellation acknowledgement/current completion")
        return
    if mode in PROFILE_MODES:
        values = result.get("latencies_us", [])
        if len(values) != 1 or not measured(values[0]) or not measured(result.get("cpu_us")) or not measured(result.get("operation_delta")):
            raise ValueError("missing profiling measurements")
        if mode not in ("profile_baseline", "profile_off"):
            profile = result.get("profile", {})
            if profile.get("settled") is not True or profile.get("state") not in ("complete", "admission_window_exhausted", "worker_budget_exhausted", "unknown_worker_cost"):
                raise ValueError("unsettled/invalid profiling outcome")
            plan = result.get("profile_plan", {})
            points = profile.get("points", [])
            if len(points) != len(plan.get("elements", [])) * len(plan.get("edges", [])) or not points:
                raise ValueError("incomplete profiling target inventory")
            if any(not measured(profile.get(key)) for key in ("elapsed_us", "charged_worker_us", "shared_worker_us", "unknown_worker_operations", "in_flight_operations")) or profile["in_flight_operations"] != 0:
                raise ValueError("missing profiling cost accounting")
            jobs = {}
            observations = [(profile.get("preparation"), profile.get("preparation_reused"))]
            observations += [(point.get(stage), point.get(stage + "_reused")) for point in points for stage in ("inspection", "raster")]
            for cost, reused in observations:
                if cost is not None and reused is False:
                    if not measured(cost.get("worker_elapsed_us")):
                        if profile["unknown_worker_operations"] == 0:
                            raise ValueError("unknown profiling worker cost")
                    else:
                        jobs[cost["job_id"]] = cost["worker_elapsed_us"]
            if profile["unknown_worker_operations"] == 0 and sum(jobs.values()) != profile["charged_worker_us"]:
                raise ValueError("profiling work double-counted or missing")
            if mode == "profile_warm" and (profile["state"] != "complete" or profile["charged_worker_us"] != 0 or result["operation_delta"] != 0):
                raise ValueError("warm profiling duplicated work")
        if not isinstance(result.get("counters"), dict) or result["counters"].get("failed_jobs") != 0:
            raise ValueError("profiling logical counters missing or failed")
        return
    if mode == "probe":
        if any(not measured(result.get(key)) or result[key] <= 0 for key in ("width", "height")):
            raise ValueError("missing valid Qt geometry")
        return
    if mode == "fidelity":
        if result.get("static_reference") is not True or result.get("animated") is not False:
            raise ValueError("reference must load with local static SVG options")
        animated_input = result.get("input_animation_markup")
        repeats = result.get("direct_qt_repeats", [])
        if not isinstance(animated_input, bool) or len(repeats) != (16 if animated_input else 0):
            raise ValueError("missing static-reference repeat inventory")
        if (any(not measured(x.get("elapsed_us")) for x in repeats)
                or [x["elapsed_us"] for x in repeats] != sorted(x["elapsed_us"] for x in repeats)):
            raise ValueError("invalid static-reference repeat timeline")
        elements = result.get("elements", [])
        cases = result.get("cases", [])
        if (not elements or elements[0] != "" or len(set(elements)) != len(elements)
                or len(cases) != 29 * len(elements)
                or len(result.get("retained_images", [])) != len(elements)):
            raise ValueError("incomplete fidelity case inventory")
        expected = {(element, f"frame_{frame}", dpr, size)
                    for element in elements for frame in range(3) for dpr in (1, 2)
                    for size in ((113, 79), (229, 157), (97, 181))}
        actual = [(case.get("element"), case.get("case"), case.get("dpr"),
                   tuple(case.get("logical_request", [])))
                  for case in cases if str(case.get("case", "")).startswith("frame_")]
        if len(actual) != len(expected) or set(actual) != expected:
            raise ValueError("missing/duplicate fidelity geometry or DPR case")
        fallback_expected = {(element, name, dpr, size)
                             for element in elements for frame in range(2) for dpr in (1, 2)
                             for name, size in ((f"fallback_frame_{frame}", (32, 48)),
                                                (f"fallback_target_frame_{frame}", (128, 192)))}
        fallback_actual = [(case.get("element"), case.get("case"), case.get("dpr"),
                            tuple(case.get("logical_request", [])))
                           for case in cases if str(case.get("case", "")).startswith("fallback_")]
        if len(fallback_actual) != len(fallback_expected) or set(fallback_actual) != fallback_expected:
            raise ValueError("missing/duplicate fallback fidelity or target geometry/DPR case")
        for name in ("switched_source", "returned_source", "retained_after_eviction"):
            if sum(case.get("case") == name for case in cases) != len(elements):
                raise ValueError("missing fidelity lifetime case")
        for case in [*cases, *repeats]:
            if (any(not measured(case.get(key)) for key in ("different_pixels", "max_channel_delta", "absolute_channel_error", "transparent_pixels", "translucent_pixels", "opaque_pixels"))
                    or any(not re.fullmatch(r"[0-9a-f]{64}", case.get(key, "")) for key in ("actual_sha256", "reference_sha256"))):
                raise ValueError("missing exact fidelity measurements")
            if (case["different_pixels"] != 0 or case["max_channel_delta"] != 0
                    or case["absolute_channel_error"] != 0
                    or case["actual_sha256"] != case["reference_sha256"]):
                raise ValueError(f"pixel mismatch: {case.get('case')} {case.get('element')}")
        if not any(case.get("element") == "" and case.get("case") == "frame_0"
                   and case["opaque_pixels"] + case["translucent_pixels"] > 0 for case in cases):
            raise ValueError("whole-document fidelity renders are all blank")
        if result.get("failed_comparisons") != 0:
            raise ValueError("fidelity comparison failed")
        return
    if mode.startswith("shutdown_"):
        if not measured(result.get("shutdown_us")):
            raise ValueError("missing shutdown measurement")
        return
    if mode.startswith("mixed"):
        samples = result.get("samples", [])
        if (result.get("issued") != iterations or len(samples) != iterations
                or sorted(x.get("id", -1) for x in samples) != list(range(iterations))):
            raise ValueError("mixed arrival accounting incomplete")
        for sample in samples:
            if (sample.get("outcome") not in ("completed", "canceled")
                    or not isinstance(sample.get("required"), bool)
                    or not measured(sample.get("latency_us"))):
                raise ValueError("invalid mixed terminal outcome")
        required = [x["latency_us"] for x in samples if x["outcome"] == "completed" and x.get("required") is True]
        speculative = [x["latency_us"] for x in samples if x["outcome"] == "completed" and x.get("required") is False]
        canceled = sum(x["outcome"] == "canceled" for x in samples)
        if (result.get("required_completed") != len(required)
                or result.get("speculative_completed") != len(speculative)
                or result.get("canceled") != canceled
                or len(required) + len(speculative) + canceled != iterations
                or result.get("latencies_us") != required
                or result.get("speculative_latencies_us") != speculative):
            raise ValueError("mixed completed/canceled totals disagree")
        expected = len(required)
    else:
        expected = 1 if mode == "cold" else iterations * (4 if mode == "consumers" else 1)
    values = result.get("latencies_us", [])
    if len(values) != expected or any(not measured(x) for x in values):
        raise ValueError("missing/invalid completion measurements")
    if mode in ("prefetch", "pressure"):
        control = result.get("control_latencies_us", [])
        if len(control) != iterations or any(not measured(x) for x in control):
            raise ValueError("missing/invalid paired/control measurements")
    if not isinstance(result.get("counters"), dict) or "completed_rasters" not in result["counters"]:
        raise ValueError("missing logical work counters")
    if mode in CONTENTION_MODES and not mode.startswith("mixed"):
        if "deferred_preparation" in result:
            if (not isinstance(result["deferred_preparation"], bool)
                    or not isinstance(result.get("queued_preparation"), bool)
                    or not result.get("operation_costs_at_delivery")):
                raise ValueError("missing preparation-intent operation observations")
            for cost in result["operation_costs_at_delivery"]:
                if (not re.fullmatch(r"[0-9a-f]{64}", cost.get("source", ""))
                        or cost.get("operation") not in range(4)
                        or any(value is not None and not measured(value)
                               for key, value in cost.items() if key.endswith("_us"))):
                    raise ValueError("invalid operation observation")
        fields = ("queue_wait_us", "source_parse_us", "worker_parse_us", "worker_render_us", "inspection_us", "running_jobs")
        for name in ("counters_at_arrival", "counters_at_delivery"):
            if not isinstance(result.get(name), dict) or any(not measured(result[name].get(key)) for key in fields):
                raise ValueError("missing contention stage counters")
        if (result.get("target_warm") is not mode.startswith("warm_")
                or not measured(result.get("unfinished_workers_at_arrival"))
                or not measured(result.get("unfinished_workers_after_registration"))):
            raise ValueError("missing contention overlap classification")
        timeline = result.get("timeline", [])
        if (not timeline or timeline[-1].get("state") != "ready"
                or any(not measured(x.get("us")) for x in timeline)
                or [x["us"] for x in timeline] != sorted(x["us"] for x in timeline)):
            raise ValueError("invalid contention completion timeline")
        required = result.get("required_inspection_jobs")
        completed = result["counters"].get("completed_inspections")
        if (not measured(required) or required not in (0, 1)
                or not measured(completed) or completed < required
                or result.get("completed_unused_inspections") != completed - required):
            raise ValueError("completed inspection tally disagrees with accepted work")


def specifications(workspace, examples):
    cards = [{"id": f"cards_{key}", "path": workspace / f"kcuckoounter/assets/sets/cards/cards_{key}.svg",
              "element": "club_1", "provenance": f"kcuckoounter/assets/sets/cards/cards_{key}.json; kcuckoounter/docs/card_sets_audit.md; rights clearance remains separate"}
             for key in CARD_IDS]
    other = [
        {"id": "yodau_bug", "path": workspace / "yodau/assets/brand/bug.svg", "element": "", "provenance": "Yodau authored brand asset; existing workspace Git history"},
        {"id": "peepbooth_artwork", "path": workspace / "peepbooth/assets/brand/madam-rekame.svg", "element": "", "provenance": "Peepbooth existing brand artwork; no redistribution approval inferred"},
        {"id": "rothko_banner", "path": workspace / "rothko/assets/brand/banner.svg", "element": "", "provenance": "Rothko existing brand artwork and Git history"},
    ]
    for filename in ("tiger.svgz", "gallardo.svgz", "car.svgz", "filters.svg", "text-on-path.svg"):
        other.append({"id": "inkscape_" + filename.split(".")[0].replace("-", "_"),
                      "path": examples / filename, "element": "",
                      "provenance": "Installed Inkscape example; embedded credits and package ownership recorded; artwork is not redistributed"})
    return cards + other


def inventory(spec, output):
    path = Path(spec["path"]).resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"not a regular file: {path}")
    start = time.perf_counter_ns()
    original = path.read_bytes()
    read_us = (time.perf_counter_ns() - start) / 1000
    start = time.perf_counter_ns()
    xml = gzip.decompress(original) if path.suffix.lower() == ".svgz" else original
    decode_us = (time.perf_counter_ns() - start) / 1000
    tree = ET.fromstring(xml)
    tags, credits, links, candidates = {}, [], [], []
    for node in tree.iter():
        tag = node.tag.rsplit("}", 1)[-1]
        tags[tag] = tags.get(tag, 0) + 1
        if tag in ("creator", "rights", "license", "title", "description"):
            text = " ".join(" ".join(node.itertext()).split())
            if text:
                credits.append({"kind": tag, "text": text[:2000]})
            for key, value in node.attrib.items():
                if key.endswith("resource"):
                    credits.append({"kind": tag, "uri": value})
        for key, value in node.attrib.items():
            if key.rsplit("}", 1)[-1] == "href" and not value.startswith(("#", "data:")):
                links.append(value)

    def visible_candidates(node, definition=False):
        tag = node.tag.rsplit("}", 1)[-1]
        definition = definition or tag in ("defs", "clipPath", "mask", "metadata")
        identity = node.get("id")
        if not definition and identity and tag in ("g", "path", "rect", "circle", "ellipse", "use", "text", "polygon"):
            candidates.append(identity)
        for child in node:
            visible_candidates(child, definition)

    visible_candidates(tree)
    if spec["element"]:
        candidates = ["club_2", "diamond_1", "spade_1"] + candidates
    candidates = list(dict.fromkeys(candidates))[:80]
    digest = hashlib.sha256(xml).hexdigest()
    snapshot = output / "corpus" / f"{digest}.svg"
    snapshot.parent.mkdir(parents=True, exist_ok=True)
    snapshot.write_bytes(xml)
    owner = None
    if str(path).startswith("/usr/share/"):
        try:
            owner = subprocess.check_output(["pacman", "-Qo", str(path)], text=True, stderr=subprocess.STDOUT).strip()
        except (FileNotFoundError, subprocess.CalledProcessError):
            owner = "package ownership unavailable"
    return {**spec, "path": str(path), "input": str(snapshot), "candidates": candidates,
            "stored_bytes": len(original), "xml_bytes": len(xml), "tags": tags,
            "id_count": sum(bool(n.get("id")) for n in tree.iter()),
            "sha256": hashlib.sha256(original).hexdigest(), "xml_sha256": digest,
            "acquisition_read_us": read_us, "acquisition_decode_us": decode_us,
            "embedded_credits": credits, "external_references": sorted(set(links)),
            "package_owner": owner}


class Runner:
    def __init__(self, output, producer=False, monitor=None, interval_ms=1000, history_capacity=0):
        self.output = output
        self.records = []
        self.producer = producer
        self.monitor = monitor
        self.interval_ms = interval_ms
        self.history_capacity = history_capacity
        self.hosts = {}

    def run(self, label, command, timeout=180):
        directory = self.output / "runs" / label
        directory.mkdir(parents=True)
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen")
        for key, name in (("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
                          ("XDG_CACHE_HOME", "cache"), ("XDG_STATE_HOME", "state"),
                          ("XDG_RUNTIME_DIR", "runtime")):
            folder = directory / name
            folder.mkdir(mode=0o700)
            env[key] = str(folder)
        host_profile = self.hosts.get(str(command[0]))
        observing = bool(self.monitor and host_profile == "debug")
        if self.producer and host_profile == "debug":
            env["RASTERFLOW_MONITOR"] = "1"
        else:
            env.pop("RASTERFLOW_MONITOR", None)
        env.pop("RASTERFLOW_MONITOR_GATE", None)
        if observing:
            env["RASTERFLOW_MONITOR_GATE"] = "1"
        session = WorkloadMonitor(self.monitor, directory, self.interval_ms, self.history_capacity, timeout) if observing else None
        start = time.monotonic()
        child_cpu = resource.getrusage(resource.RUSAGE_CHILDREN) if resource else None
        controller_cpu = time.process_time_ns()
        timed_out = False
        monitor_result = None
        controller_error = None
        with (directory / "stdout").open("w") as stdout, (directory / "stderr").open("w") as stderr, (directory / "process.csv").open("w") as sample:
            writer = csv.DictWriter(sample, fieldnames=("elapsed_s", "rss_kib", "hwm_kib", "threads"))
            writer.writeheader()
            process = subprocess.Popen(command, stdout=stdout, stderr=stderr, env=env, cwd=PROJECT,
                                       stdin=subprocess.PIPE if observing else None, text=True)
            try:
                if session:
                    session.start(process)
                while process.poll() is None:
                    row = {"elapsed_s": round(time.monotonic() - start, 4)}
                    try:
                        for line in Path(f"/proc/{process.pid}/status").read_text().splitlines():
                            key, _, value = line.partition(":")
                            if key in ("VmRSS", "VmHWM", "Threads"):
                                row[{"VmRSS": "rss_kib", "VmHWM": "hwm_kib", "Threads": "threads"}[key]] = int(value.split()[0])
                    except (FileNotFoundError, PermissionError, ProcessLookupError):
                        pass
                    writer.writerow(row)
                    sample.flush()
                    if time.monotonic() - start > timeout:
                        timed_out = True
                        process.kill()
                        break
                    time.sleep(0.02)
                    if session:
                        session.tick(process)
                code = process.wait()
                if session and code == 0:
                    monitor_result = session.finish()
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as error:
                controller_error = str(error)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
                if process.stdin:
                    process.stdin.close()
                if session:
                    session.close()
                code = process.returncode
        final_cpu = resource.getrusage(resource.RUSAGE_CHILDREN) if resource else None
        record = {"label": label, "command": [str(x) for x in command], "returncode": code,
                  "children_cpu_us": round(1e6 * (final_cpu.ru_utime + final_cpu.ru_stime - child_cpu.ru_utime - child_cpu.ru_stime)) if resource else None,
                  "controller_cpu_us": (time.process_time_ns() - controller_cpu) // 1000,
                  "seconds": round(time.monotonic() - start, 6), "controller_timeout": timed_out,
                  "directory": str(directory), "monitor": monitor_result,
                  "producer": bool(self.producer and host_profile == "debug"),
                  "controller_error": controller_error,
                  "monitor_status": (monitor_result["status"] if monitor_result else
                                     "not_applicable: Release producer disabled" if self.monitor and host_profile == "release" else
                                     "failed" if controller_error else
                                     "disconnected" if self.producer and host_profile == "debug" else "not_requested")}
        self.records.append(record)
        with (self.output / "commands.jsonl").open("a") as stream:
            stream.write(json.dumps(record) + "\n")
        if code or controller_error:
            raise RuntimeError(f"{label}: exit {code}; {controller_error or ''}; diagnostics: {directory / 'stderr'}")
        return directory


def build(runner, profile, developer, monitor_prefix=None):
    """Use the existing real SDK, without redefining any Rasterflow target."""
    prefix = runner.output / "sdk" / profile
    runner.run(f"{profile}-library-build", ["cmake", "--build", str(developer), "--target", "qt__qt", "--parallel", "2"])
    runner.run(f"{profile}-sdk-install", ["cmake", "--install", str(developer), "--prefix", str(prefix)])
    client = runner.output / "client"
    client.mkdir(exist_ok=True)
    (client / "CMakeLists.txt").write_text(
        'cmake_minimum_required(VERSION 3.20)\nproject(rasterflow_measurements LANGUAGES CXX)\n'
        'set(CMAKE_CXX_STANDARD 20)\nset(CMAKE_EXPORT_COMPILE_COMMANDS ON)\n'
        'find_package(rasterflow CONFIG REQUIRED)\n'
        f'add_executable(rasterflow_real_svg_workloads "{(HERE / "real_svg_workloads.cpp").as_posix()}")\n'
        'target_link_libraries(rasterflow_real_svg_workloads PRIVATE rasterflow::qt__qt)\n'
        'target_compile_options(rasterflow_real_svg_workloads PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror)\n'
        + ('if(CMAKE_BUILD_TYPE STREQUAL \"Debug\")\nfind_package(monitor CONFIG REQUIRED)\ntarget_link_libraries(rasterflow_real_svg_workloads PRIVATE monitor::watchdog_client__client)\ntarget_compile_definitions(rasterflow_real_svg_workloads PRIVATE RASTERFLOW_MONITOR_HOST)\nendif()\n' if monitor_prefix else ''))
    destination = runner.output / "build" / profile
    cache = (developer / "CMakeCache.txt").read_text()
    compiler = re.search(r"^CMAKE_CXX_COMPILER:[^=]+=(.+)$", cache, re.MULTILINE)
    if not compiler:
        raise ValueError("developer build has no recorded C++ compiler")
    runner.run(f"{profile}-configure", ["cmake", "-S", str(client), "-B", str(destination),
                                      f"-DCMAKE_BUILD_TYPE={profile.title()}", f"-DCMAKE_PREFIX_PATH={prefix}" + (f";{monitor_prefix}" if monitor_prefix else ""),
                                      f"-DCMAKE_CXX_COMPILER={compiler.group(1)}"])
    runner.run(f"{profile}-build", ["cmake", "--build", str(destination), "--parallel", "2"])
    executable = destination / "rasterflow_real_svg_workloads"
    runner.hosts[str(executable)] = profile
    return executable


def collect(results, output):
    grouped = {}
    for record in results:
        key = (record["profile"], record["asset"], record["mode"])
        grouped.setdefault(key, []).append(record)
    rows = []
    for (profile, asset, mode), records in grouped.items():
        values = [value for item in records for value in item["result"].get("latencies_us", [])]
        if mode.startswith("shutdown_"):
            values = [item["result"]["shutdown_us"] for item in records]
        control = [value for item in records for value in item["result"].get("control_latencies_us", [])]
        settled = [value for item in records for value in item["result"].get("settled_us", [])]
        cpu = [item["result"]["cpu_us"] for item in records if "cpu_us" in item["result"]]
        memories = [snapshot.get("peak_rss_kib", 0) for item in records for key, snapshot in item["result"].items() if key.startswith("memory_") and isinstance(snapshot, dict)]
        row = {"profile": profile, "asset": asset, "mode": mode, **quantiles(values),
               "runs": len(records), "control": quantiles(control), "settled": quantiles(settled),
               "cpu_us_median_per_process": statistics.median(cpu) if len(cpu) == len(records) else None, "peak_rss_kib": max(memories, default=0),
               "batches": {str(batch): quantiles([v for item in records if item["batch"] == batch for v in item["result"].get("latencies_us", [])]) for batch in sorted({x["batch"] for x in records})}}
        row["source_ready"] = quantiles([item["result"]["source_ready_us"] for item in records if "source_ready_us" in item["result"]])
        row["content"] = quantiles([item["result"]["content_us"] for item in records if "content_us" in item["result"]])
        row["warm_registration"] = quantiles([value for item in records for value in item["result"].get("register_latencies_us", [])])
        row["max_observed_state"] = {key: max(item["result"].get("observed_maxima", {}).get(key, 0) for item in records) for key in ("running_jobs", "resident_bytes", "in_flight_bytes", "source_bytes", "source_records", "resource_records", "inspection_records")}
        row["work"] = {key: [item["result"].get("counters", {}).get(key) for item in records] for key in ("completed_sources", "completed_rasters", "worker_render_us", "worker_parse_us", "source_parse_us", "queue_wait_us")}
        row["cache_hits"] = sum(item["result"].get("cache_hits", 0) for item in records)
        row["unfinished_shutdowns"] = sum(item["result"].get("unfinished_futures_at_close", 0) > 0 for item in records)
        row["active_prefetch_observations"] = [value for item in records for value in item["result"].get("active_prefetch_before_required", [])]
        row["unconsumed_prefetch_rasters"] = [item["result"]["unconsumed_prefetch_rasters"] for item in records if "unconsumed_prefetch_rasters" in item["result"]]
        for field in ("cold_latencies_us", "warm_latencies_us", "speculative_latencies_us", "cache_latencies_us"):
            row[field.removesuffix("_us")] = quantiles([v for item in records for v in item["result"].get(field, [])])
        row["contention_totals"] = {field: sum(item["result"].get(field, 0) for item in records)
                                    for field in ("issued", "required_completed", "speculative_completed", "canceled", "priority_changes", "source_replacements", "constrained_requests", "completed_unused_sources", "completed_unused_inspections", "unused_speculative_masters_observed", "unattributed_rasters")}
        row["running_at_arrival"] = [item["result"]["counters_at_arrival"]["running_jobs"] for item in records if "counters_at_arrival" in item["result"]]
        row["critical_work"] = {field: [item["result"]["counters_at_delivery"][field] - item["result"]["counters_at_arrival"][field] for item in records if "counters_at_delivery" in item["result"]]
                                for field in ("queue_wait_us", "source_parse_us", "worker_parse_us", "worker_render_us", "inspection_us")}
        if mode == "fidelity":
            cases = [case for item in records for case in item["result"]["cases"]]
            row["comparisons"] = len(cases)
            row["different_pixels"] = sum(case["different_pixels"] for case in cases)
            row["max_channel_delta"] = max(case["max_channel_delta"] for case in cases)
            row["transparent_pixels"] = sum(case["transparent_pixels"] for case in cases)
            row["translucent_pixels"] = sum(case["translucent_pixels"] for case in cases)
        rows.append(row)
    (output / "summary.json").write_text(json.dumps(rows, indent=2) + "\n")
    with (output / "summary.tsv").open("w") as stream:
        columns = ("profile", "asset", "mode", "runs", "n", "p50_us", "p95_us", "p99_us", "cpu_us_median_per_process", "peak_rss_kib", "comparisons", "different_pixels", "max_channel_delta")
        writer = csv.DictWriter(stream, fieldnames=columns, delimiter="\t", extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new directory below rasterflow/.ecosystem")
    parser.add_argument("--workspace", type=Path, default=WORKSPACE)
    parser.add_argument("--examples", type=Path, default=Path("/usr/share/inkscape/examples"))
    parser.add_argument("--monitor-prefix", type=Path, help="installed real Monitor SDK, Debug executable host only")
    parser.add_argument("--producer", action="store_true", help="opt-in Debug host discovery endpoint; no progress owners")
    parser.add_argument("--monitor", type=Path, help="observe Debug workloads with this real Monitor console")
    parser.add_argument("--monitor-interval-ms", type=int, default=1000, help="existing Monitor poll interval, not a hang threshold")
    parser.add_argument("--monitor-history", type=int, default=0, help="explicit bounded history capacity, required with --monitor")
    parser.add_argument("--select", help="comma-separated corpus IDs; omitted means all 16")
    parser.add_argument("--profiles", default="debug,release")
    parser.add_argument("--debug-build", type=Path, help="explicit current canonical Debug developer build")
    parser.add_argument("--release-build", type=Path, help="explicit current canonical Release developer build")
    parser.add_argument("--batches", type=int, default=3)
    parser.add_argument("--cold-per-batch", type=int, default=10)
    parser.add_argument("--modes", default="cold," + ",".join(MODES) + ",shutdown_prepare,shutdown_render")
    parser.add_argument("--whole-atlas", action="store_true", help="one extra whole cards_42 stress per profile; not normal card demand")
    parser.add_argument("--contention-repeats", type=int, default=3, help="fresh phase trials per batch; opt-in *_prefetch_* modes")
    parser.add_argument("--arrivals", type=int, default=96, help="finite arrival count for opt-in mixed workloads")
    parser.add_argument("--deferred-preparation", action="store_true", help="defer source registration in contention/mixed comparisons")
    parser.add_argument("--queued-preparation", action="store_true", help="required arrival precedes worker dispatch (prepare/budget modes only)")
    parser.add_argument("--profile-elements", help="explicit comma-separated SVG IDs (empty means whole document)")
    parser.add_argument("--profile-edges", help="explicit comma-separated physical longest-edge sizes")
    parser.add_argument("--profile-window-ms", type=int, help="explicit admission window; no default")
    parser.add_argument("--profile-worker-ms", type=int, help="explicit worker elapsed budget; no default")
    args = parser.parse_args()
    modes = args.modes.split(",")
    if set(modes) - (set(MODES) | set(CONTENTION_MODES) | PROFILE_MODES | {"cold", "shutdown_prepare", "shutdown_render", "fidelity", "cancel_source"}):
        parser.error("unknown workload mode")
    profile_plan = None
    if set(modes) & PROFILE_MODES:
        if args.profile_elements is None or args.profile_edges is None or (args.profile_window_ms is None and args.profile_worker_ms is None):
            parser.error("profiling requires explicit elements, edges and at least one budget")
        try:
            edges = [int(value) for value in args.profile_edges.split(",")]
        except ValueError:
            parser.error("profile edges must be positive integers")
        elements = args.profile_elements.split(",")
        if min(edges) <= 0 or len(set(edges)) != len(edges) or len(set(elements)) != len(elements):
            parser.error("profile points must be positive and distinct")
        profile_plan = {"elements": elements, "edges": edges}
        for key, value in (("window_us", args.profile_window_ms), ("worker_us", args.profile_worker_ms)):
            if value is not None:
                if value < 0 or value > (2**63 - 1) // 1000:
                    parser.error("profiling budgets must be nonnegative representable microseconds")
                profile_plan[key] = value * 1000
    try:
        for mode in modes:
            validate_preparation_mode(mode, args.deferred_preparation, args.queued_preparation)
    except ValueError as error:
        parser.error(str(error))
    output = args.output.resolve()
    if not output.is_relative_to((PROJECT / ".ecosystem").resolve()):
        parser.error("output must remain below Rasterflow's .ecosystem")
    if args.batches < 1 or args.cold_per_batch < 1 or args.contention_repeats < 1 or args.arrivals < 6:
        parser.error("batch/repetition counts must be positive; mixed arrivals must be at least 6")
    if (args.producer or args.monitor) and not args.monitor_prefix:
        parser.error("producer/observation requires an installed --monitor-prefix")
    if args.monitor and (args.monitor_history < 1 or not 50 <= args.monitor_interval_ms <= 60000):
        parser.error("observation requires positive --monitor-history and existing 50..60000 ms interval")
    if args.monitor_prefix:
        args.monitor_prefix = args.monitor_prefix.resolve()
        if not args.monitor_prefix.is_dir():
            parser.error("Monitor SDK prefix must be an existing installed package directory")
    if args.monitor:
        args.monitor = args.monitor.resolve()
        if not args.monitor.is_file() or not os.access(args.monitor, os.X_OK):
            parser.error("Monitor console must be an existing executable")
    output.mkdir(parents=True, exist_ok=False)
    environment = {"platform": platform.platform(), "cpu_count": os.cpu_count(),
                   "loadavg": os.getloadavg(), "cpuinfo": Path("/proc/cpuinfo").read_text() if Path("/proc/cpuinfo").exists() else None,
                   "meminfo": Path("/proc/meminfo").read_text() if Path("/proc/meminfo").exists() else None,
                   "command": os.sys.argv, "clock": "monotonic/perf_counter; process CPU clock",
                   "cold_definition": "fresh process/service/renderer; OS page cache NOT flushed",
                   "quantile_definition": "nearest rank; no interpolation; report n; small n p99 is a maximum"}
    environment["harness_sha256"] = {name: hashlib.sha256((HERE / name).read_bytes()).hexdigest() for name in ("real_svg_workloads.cpp", "run_real_svg.py", "svg_fidelity.hpp", "monitor_host.hpp", "monitor_workload.py")}
    snapshot = output / "harness"
    snapshot.mkdir()
    for name in environment["harness_sha256"]:
        (snapshot / name).write_bytes((HERE / name).read_bytes())
    environment["cpu_affinity"] = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else None
    environment["qt_version"] = subprocess.check_output(["pkg-config", "--modversion", "Qt6Core"], text=True).strip()
    environment["qt_svg_default_options"] = os.environ.get("QT_SVG_DEFAULT_OPTIONS")
    environment["reference_policy"] = "per-instance QtSvg::DisableAnimations before load"
    governor = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    environment["cpu_governor"] = governor.read_text().strip() if governor.exists() else None
    (output / "environment.json").write_text(json.dumps(environment, indent=2) + "\n")
    corpus = [inventory(item, output) for item in specifications(args.workspace, args.examples)]
    if args.select:
        wanted = set(args.select.split(","))
        if wanted - {x["id"] for x in corpus}:
            parser.error("unknown corpus ID")
        corpus = [x for x in corpus if x["id"] in wanted]
    (output / "corpus.json").write_text(json.dumps(corpus, indent=2) + "\n")
    runner = Runner(output, args.producer or bool(args.monitor), args.monitor, args.monitor_interval_ms, args.monitor_history)
    results = []
    for profile in args.profiles.split(","):
        if profile not in ("debug", "release"):
            parser.error("profiles must be debug or release")
        developer = (getattr(args, profile + "_build") or
                     PROJECT / f".ecosystem/build/project/desktop/{profile}/default").resolve()
        executable = build(runner, profile, developer, args.monitor_prefix)
        (output / f"toolchain-{profile}.json").write_text(json.dumps({"executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(), "developer_cache": str(developer / "CMakeCache.txt"), "client_cache": str(output / "build" / profile / "CMakeCache.txt")}, indent=2) + "\n")
        for entry in corpus:
            job = {**entry, "mode": "probe"}
            jobfile = output / "jobs" / f"{profile}-{entry['id']}-probe.json"
            jobfile.parent.mkdir(exist_ok=True)
            jobfile.write_text(json.dumps(job) + "\n")
            folder = runner.run(f"{profile}-{entry['id']}-probe", [str(executable), str(jobfile)])
            probe = json.loads((folder / "stdout").read_text())
            validate_result(probe, "probe", 0)
            entry.update(probe)
        (output / f"corpus-{profile}.json").write_text(json.dumps(corpus, indent=2) + "\n")
        for batch in range(args.batches):
            with (output / "batch-environment.jsonl").open("a") as stream:
                stream.write(json.dumps({"profile": profile, "batch": batch, "loadavg": os.getloadavg(), "processes": subprocess.check_output(["ps", "-eo", "pid,comm,pcpu,rss", "--sort=-pcpu"], text=True)}) + "\n")
            # Serial batches and rotating asset order expose ordinary run variation.
            ordered = corpus[batch % len(corpus):] + corpus[:batch % len(corpus)]
            for entry in ordered:
                for mode in modes:
                    repeats = args.cold_per_batch if mode == "cold" else (args.contention_repeats if "_prefetch_" in mode else 1)
                    for repeat in range(repeats):
                        label = f"{profile}-{entry['id']}-{mode}-b{batch}-r{repeat}"
                        job = workload_job(entry, corpus, mode, args.arrivals, args.deferred_preparation, args.queued_preparation, profile_plan)
                        jobfile = output / "jobs" / f"{label}.json"
                        jobfile.write_text(json.dumps(job) + "\n")
                        result = None
                        try:
                            folder = runner.run(label, [str(executable), str(jobfile)])
                            result = json.loads((folder / "stdout").read_text())
                            validate_result(result, mode, job["iterations"])
                            record = {"profile": profile, "asset": entry["id"], "mode": mode,
                                      "batch": batch, "repeat": repeat, "result": result,
                                      "diagnostics": str(folder / "stderr")}
                            results.append(record)
                            with (output / "measurements.jsonl").open("a") as stream:
                                stream.write(json.dumps(record) + "\n")
                        except (RuntimeError, ValueError) as error:
                            with (output / "failures.jsonl").open("a") as stream:
                                stream.write(json.dumps({"label": label, "reason": str(error), "result": result}) + "\n")
                        collect(results, output)
                print(f"{profile} batch {batch + 1}/{args.batches}: {entry['id']} complete", flush=True)
        if args.whole_atlas:
            atlas = next((x for x in corpus if x["id"] == "cards_42"), None)
            if atlas:
                job = {**atlas, "mode": "shutdown_render", "element": ""}
                # Probe root geometry rather than assuming units/viewBox semantics.
                probe_job = output / "jobs" / f"{profile}-whole-probe.json"
                probe_job.write_text(json.dumps({**job, "mode": "probe"}) + "\n")
                folder = runner.run(f"{profile}-whole-probe", [str(executable), str(probe_job)])
                job.update(json.loads((folder / "stdout").read_text()))
                path = output / "jobs" / f"{profile}-whole-stress.json"
                path.write_text(json.dumps(job) + "\n")
                try:
                    folder = runner.run(f"{profile}-whole-stress", [str(executable), str(path)])
                    record = {"profile": profile, "asset": "cards_42_whole_atlas_stress", "mode": "shutdown_render", "batch": 0, "repeat": 0, "result": json.loads((folder / "stdout").read_text())}
                    results.append(record)
                    with (output / "measurements.jsonl").open("a") as stream:
                        stream.write(json.dumps(record) + "\n")
                except RuntimeError as error:
                    with (output / "failures.jsonl").open("a") as stream:
                        stream.write(json.dumps({"label": f"{profile}-whole-stress", "reason": str(error)}) + "\n")
                collect(results, output)
    for entry in corpus:
        if hashlib.sha256(Path(entry["path"]).read_bytes()).hexdigest() != entry["sha256"]:
            raise RuntimeError("corpus changed during measurement")
    for name, expected in environment["harness_sha256"].items():
        if hashlib.sha256((HERE / name).read_bytes()).hexdigest() != expected:
            raise RuntimeError("harness changed during measurement; do not pool these results")
    return 1 if (output / "failures.jsonl").exists() or any(row.get("monitor", {}).get("returncode") for row in runner.records if row.get("monitor")) else 0


if __name__ == "__main__":
    raise SystemExit(main())
