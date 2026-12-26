#!/usr/bin/env python3
"""Offline held-out calibration using the existing real-SVG SDK workload client.

This experiment does not install an estimator or alter production dispatch. All
sample counts, sizes, IDs, worker counts and profiling budgets come from a plan.
"""

import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess

import run_real_svg as bench


def distribution(values):
    result = bench.quantiles(values)
    return {key.removesuffix("_us"): value for key, value in result.items()}


def measured(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value) and value >= 0


def validate_plan(plan):
    def unique(values):
        return isinstance(values, list) and bool(values) and len(values) == len(set(values))

    for key in ("elements", "training_elements", "mixed_elements"):
        values = plan.get(key)
        if not unique(values) or len(values) > 60 or any(not isinstance(v, str) or not v for v in values):
            raise ValueError("explicit distinct card IDs required (1..60)")
    for key in ("training_elements", "mixed_elements"):
        if not set(plan[key]) <= set(plan["elements"]):
            raise ValueError("training/mixed elements must belong to validation inventory")
    for key in ("edges", "training_edges", "mixed_edges"):
        values = plan.get(key)
        if not unique(values) or any(type(v) is not int or v <= 0 for v in values) or sorted(values) != values:
            raise ValueError("explicit distinct increasing physical edges required")
    for key in ("batches", "workers", "background_edge"):
        if type(plan.get(key)) is not int or plan[key] < 1:
            raise ValueError("explicit positive experiment counts required")
    budgets = [plan.get(key) for key in ("window_us", "worker_us")]
    if all(value is None for value in budgets) or any(value is not None and (type(value) is not int or value < 0 or value > 2**63 - 1) for value in budgets):
        raise ValueError("explicit profiling budgets required")
    if len(plan["mixed_elements"]) * len(plan["mixed_edges"]) > len(plan["elements"]):
        raise ValueError("mixed samples need distinct explicit background elements")
    if "capture_remaining_work" in plan and type(plan["capture_remaining_work"]) is not bool:
        raise ValueError("remaining-work capture must be explicitly boolean")


def card_source(workspace, name, elements):
    """Read authored semantic card metadata, never enumerate SVG/XML IDs."""
    if name not in {f"cards_{key}" for key in bench.CARD_IDS}:
        raise ValueError("select an existing approved card source")
    stem = workspace / "kcuckoounter/assets/sets/cards" / name
    metadata = json.loads(stem.with_suffix(".json").read_text())
    # Current authored face-card IDs use rank_suit; numbered cards use suit_rank.
    # These are the same explicit alternatives considered by card_sheet.cpp.
    faces = {f"{suit}_{rank}" for suit in ("club", "diamond", "heart", "spade") for rank in range(1, 11)}
    faces |= {f"{rank}_{suit}" for suit in ("club", "diamond", "heart", "spade") for rank in ("jack", "queen", "king")}
    if not metadata["composition"]["standard_52_complete"] or not set(elements) <= faces:
        raise ValueError("requested card is absent from the standard semantic deck")
    path = stem.with_suffix(".svg")
    data = path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != metadata["output_sha256"]:
        raise ValueError("card artwork disagrees with its provenance")
    return {"id": name, "input": str(path), "xml_sha256": digest, "xml_bytes": len(data),
            "element": elements[0],
            "metadata": str(stem.with_suffix(".json")), "provenance": metadata["source"]}


def validate_calibration(result, plan):
    samples = result.get("samples", [])
    expected = [(element, edge) for element in plan["elements"] for edge in plan["edges"]]
    if [(s.get("element"), s.get("edge")) for s in samples] != expected:
        raise ValueError("missing, reordered or duplicate held-out selections")
    seen = set()
    for sample in samples:
        raster = sample.get("raster") or {}
        if (sample.get("new_raster") is not True or raster.get("outcome") != 0
                or raster.get("operation") != 3 or raster.get("element") != sample["element"]
                or raster.get("job_id") is None or raster["job_id"] in seen
                or not measured(raster.get("raster_us")) or not measured(sample.get("latency_us"))
                or sample.get("actual") != [raster.get("physical_width"), raster.get("physical_height")]
                or any(value <= 0 for value in sample["actual"])):
            raise ValueError("cache reuse or incomplete evidence cannot be a fresh timing sample")
        seen.add(raster["job_id"])
        if plan.get("capture_remaining_work"):
            validate_remaining(sample)
    if result.get("counters", {}).get("failed_jobs") != 0 or not measured(result.get("cpu_us")):
        raise ValueError("failed calibration workload")


def validate_remaining(sample):
    ready = sample.get("remaining_ready", {})
    arrival = sample.get("remaining_arrival", {})
    active = sample.get("remaining_active", [])
    if not ready.get("revision") or arrival.get("revision") != ready["revision"] or len(active) > 3:
        raise ValueError("missing or unbounded current-revision breakdown")
    if ready.get("raster", {}).get("state") != "satisfied_from_cache" or ready["raster"].get("actual") != sample["actual"]:
        raise ValueError("ready breakdown disagrees with real cache coverage")
    for snapshot in [arrival, *active, ready]:
        if (snapshot.get("source") != sample["raster"]["source"] or snapshot.get("element") != sample["element"]
                or snapshot.get("revision") != ready["revision"] or "finish_us" in snapshot):
            raise ValueError("stale or foreign remaining-work snapshot")
        for name, operation in (("preparation", 0), ("inspection", 1), ("raster", 3)):
            stage = snapshot.get(name, {})
            state = stage.get("state")
            if state not in ("pending", "blocked", "in_flight", "complete", "satisfied_from_cache"):
                raise ValueError("missing live operation state")
            if stage.get("context_loading") != ("unknown" if state in ("pending", "blocked", "in_flight") else "not_needed"):
                raise ValueError("worker context inferred from prepared metadata")
            if state in ("pending", "in_flight") and stage.get("wait") != "unknown":
                raise ValueError("future executor wait presented as known")
            if state in ("complete", "satisfied_from_cache") and stage.get("wait") != "not_needed":
                raise ValueError("satisfied stage reports remaining work")
            if state == "blocked" and stage.get("wait") not in ("source_preparation", "element_inspection", "resource_capacity", "worker_capacity", "cancellation_acknowledgement", "preceding_raster"):
                raise ValueError("blocked stage has no factual reason")
            if (stage.get("wait") == "resource_capacity") != (stage.get("constraint") in (1, 2)):
                raise ValueError("resource wait disagrees with admission evidence")
            if (stage.get("job_id") is not None) != (state == "in_flight"):
                raise ValueError("non-serving job presented as current work")
            evidence = stage.get("evidence")
            if evidence is not None:
                cost = evidence.get("cost", {})
                if (evidence.get("kind") != "observed_conditional_uncalibrated" or cost.get("outcome") != 0
                        or cost.get("operation") != operation or cost.get("source") != snapshot["source"]
                        or cost.get("element") != ("" if operation == 0 else sample["element"])
                        or cost.get("render_options") != (snapshot["render_options"] if operation == 3 else "")
                        or cost.get("configuration") != sample["raster"]["configuration"]
                        or cost.get("qt_renderer_options") != sample["raster"]["qt_renderer_options"]
                        or cost.get("context") not in (1, 2)):
                    raise ValueError("non-matching conditional observation")
                if operation == 3 and stage.get("actual") != [cost.get("physical_width"), cost.get("physical_height")]:
                    raise ValueError("raster observation attached without actual geometry")


def key(cost, include_element=True):
    """Condition on renderer context; source preparation is not worker affinity."""
    fields = ("source", "configuration", "render_options", "qt_renderer_options", "context")
    return tuple(cost.get(field) for field in fields) + ((cost.get("element"),) if include_element else ())


def raster_prediction(training, target, method):
    """Experimental within-element model. None is unknown, never zero cost.

    Matching uses actual integer geometry. Interpolation and nonnegative affine
    area fits stay inside the sampled area envelope. The source/element/options
    identify the same aspect/framing contract; no cross-element pooling.
    """
    def identified(cost):
        return (bool(cost.get("source")) and bool(cost.get("element")) and bool(cost.get("configuration"))
                and isinstance(cost.get("render_options"), str) and cost.get("qt_renderer_options") is not None
                and cost.get("context") in (1, 2) and cost.get("physical_width", 0) > 0 and cost.get("physical_height", 0) > 0)
    if not identified(target):
        return None
    rows = [cost for cost in training if identified(cost) and key(cost) == key(target) and cost.get("outcome") == 0 and measured(cost.get("raster_us"))]
    groups = {}
    for cost in rows:
        size = (cost["physical_width"], cost["physical_height"])
        groups.setdefault(size, []).append(cost["raster_us"])
    size = (target["physical_width"], target["physical_height"])
    if size in groups:
        return statistics.median(groups[size])
    if method == "prior":
        return None
    areas = {}
    for geometry, values in groups.items():
        areas.setdefault(geometry[0] * geometry[1], []).extend(values)
    points = sorted((area, statistics.median(values)) for area, values in areas.items())
    area = size[0] * size[1]
    if len(points) < 2 or not points[0][0] < area < points[-1][0]:
        return None
    if method == "interpolation":
        for (x0, y0), (x1, y1) in zip(points, points[1:]):
            if x0 <= area <= x1:
                return y0 + (y1 - y0) * (area - x0) / (x1 - x0)
    if method != "area" or len(points) < 3:
        return None
    # Nonnegative least-squares a + b*area: unconstrained fit or either boundary.
    xs, ys = zip(*points)
    mx, my = statistics.mean(xs), statistics.mean(ys)
    slope = sum((x - mx) * (y - my) for x, y in points) / sum((x - mx)**2 for x in xs)
    intercept = my - slope * mx
    fits = [(my, 0), (0, sum(x * y for x, y in points) / sum(x*x for x in xs))]
    if intercept >= 0 and slope >= 0:
        fits.append((intercept, slope))
    a, b = min(fits, key=lambda fit: sum((fit[0] + fit[1] * x - y)**2 for x, y in points))
    return a + b * area


def error_summary(pairs, unknown):
    valid = [(prediction, actual) for prediction, actual in pairs if measured(prediction) and measured(actual)]
    positive = [(prediction, actual) for prediction, actual in valid if actual > 0]
    under = [(prediction, actual) for prediction, actual in valid if prediction < actual]
    return {"predicted": len(valid), "unknown": unknown, "underpredicted": len(under),
            "absolute_error_us": distribution([abs(p-a) for p, a in valid]),
            "absolute_percentage_error": distribution([100 * abs(p-a) / a for p, a in positive]),
            "underprediction_us": distribution([a-p for p, a in under]),
            "actual_over_prediction": distribution([a/p for p, a in valid if p > 0]),
            "zero_actual": len(valid) - len(positive), "zero_prediction": sum(p == 0 for p, _ in valid)}


def analyze(records):
    training = {}
    for record in records:
        if record["mode"] == "profile":
            identity = (record["profile"], record["asset"])
            if identity in training:
                raise ValueError("ambiguous training run; do not fit held-out data")
            result = record["result"]["profile"]
            training[identity] = result
    grouped = {}
    for record in records:
        if record["mode"] not in ("calibration", "calibration_mixed"):
            continue
        prior = training.get((record["profile"], record["asset"]))
        if prior is None:
            raise ValueError("no independent profiling training evidence")
        rasters = [p["raster"] for p in prior["points"] if p.get("raster")]
        trained_elements = {p["element"] for p in prior["points"]}
        for sample in record["result"]["samples"]:
            target = sample["raster"]
            split = "seen_element" if sample["element"] in trained_elements else "held_element"
            geometries = {(row["physical_width"], row["physical_height"]) for row in rasters if row["element"] == target["element"]}
            geometry = (target["physical_width"], target["physical_height"])
            area = geometry[0] * geometry[1]
            if not geometries:
                size_split = "unprofiled_element"
            elif geometry in geometries:
                size_split = "sampled_size"
            elif min(w*h for w, h in geometries) < area < max(w*h for w, h in geometries):
                size_split = "interior_size"
            else:
                size_split = "outside_envelope"
            for method in ("prior", "interpolation", "area"):
                group = (record["profile"], record["asset"], record["mode"], split, target["context"], size_split, method)
                row = grouped.setdefault(group, {"raster": [], "delivery": [], "unknown": 0})
                prediction = raster_prediction(rasters, target, method)
                if prediction is None:
                    row["unknown"] += 1
                else:
                    row["raster"].append((prediction, target["raster_us"]))
                    row["delivery"].append((prediction, sample["latency_us"]))
    return [{"profile": k[0], "asset": k[1], "mode": k[2], "split": k[3], "context": k[4], "size_split": k[5], "method": k[6],
             "raster": error_summary(row["raster"], row["unknown"]),
             "raster_only_vs_delivery": error_summary(row["delivery"], row["unknown"])} for k, row in sorted(grouped.items())]


def stage_analysis(records):
    """Unique operation evidence; never add nested stages to worker elapsed."""
    training = {}
    for record in records:
        if record["mode"] != "profile":
            continue
        profile = record["result"]["profile"]
        unique = {}
        costs = [profile.get("preparation")]
        costs += [point.get(stage) for point in profile["points"] for stage in ("inspection", "raster")]
        for cost in costs:
            if cost is not None and cost.get("outcome") == 0:
                unique[cost["job_id"]] = cost
        training[record["profile"], record["asset"]] = list(unique.values())
    groups = {}
    for record in records:
        if record["mode"] not in ("calibration", "calibration_mixed"):
            continue
        prior = training[record["profile"], record["asset"]]
        unique = {}
        for sample in record["result"]["samples"]:
            for stage in ("preparation", "inspection", "raster"):
                cost = sample.get(stage)
                if cost is not None:
                    unique[cost["job_id"]] = cost
        for cost in unique.values():
            stages = []
            if cost["operation"] == 0:
                stages.append(("preparation_worker", "worker_elapsed_us", False, True))
            if cost["operation"] == 1:
                stages.append(("inspection", "inspection_us", True, True))
            if cost["context"] == 2:
                stages.append(("context_load", "renderer_load_us", False, False))
            for name, field, element, same_operation in stages:
                identity = (record["profile"], record["asset"], record["mode"], name)
                group = groups.setdefault(identity, {"pairs": [], "unknown": 0, "actual": []})
                actual = cost.get(field)
                if not measured(actual):
                    group["unknown"] += 1
                    continue
                group["actual"].append(actual)
                matches = [row[field] for row in prior if key(row, element) == key(cost, element)
                           and (not same_operation or row["operation"] == cost["operation"]) and measured(row.get(field))]
                if matches:
                    group["pairs"].append((statistics.median(matches), actual))
                else:
                    group["unknown"] += 1
    return [{"profile": k[0], "asset": k[1], "mode": k[2], "stage": k[3],
             "actual_us": distribution(v["actual"]), "accuracy": error_summary(v["pairs"], v["unknown"])} for k, v in sorted(groups.items())]


def workload_analysis(records):
    grouped = {}
    for record in records:
        grouped.setdefault((record["profile"], record["asset"], record["mode"]), []).append(record["result"])
    result = []
    for (profile, asset, mode), runs in sorted(grouped.items()):
        samples = [sample for run in runs for sample in run.get("samples", [])]
        profiles = [run["profile"] for run in runs if "profile" in run]
        row = {"profile": profile, "asset": asset, "mode": mode, "runs": len(runs),
               "wall_us": distribution([r["wall_us"] for r in runs]),
               "cpu_us": distribution([r["cpu_us"] for r in runs]),
               "delivery_us": distribution([v for r in runs for v in r["latencies_us"]]),
               "peak_rss_kib": distribution([r["memory_after"]["peak_rss_kib"] for r in runs]),
               "rss_growth_kib": distribution([r["memory_after"]["rss_kib"] - r["memory_before"]["rss_kib"] for r in runs]),
               "logical_maxima": {key: max(r["observed_maxima"].get(key, 0) for r in runs) for key in ("resident_bytes", "in_flight_bytes", "source_records", "resource_records", "inspection_records")},
               "profile_worker_us": distribution([r["charged_worker_us"] for r in profiles]),
               "profile_states": dict(Counter(p["state"] for p in profiles)),
               "new_operations": [r["operation_delta"] for r in runs if "operation_delta" in r],
               "context_counts": dict(Counter(str(s["raster"]["context"]) for s in samples)),
               "arrival_overlap": dict(Counter(str(s["unfinished_at_arrival"]) for s in samples)),
               "cold_source_arrivals": sum(s["source_ready_at_arrival"] is False for s in samples),
               "uninspected_arrivals": sum(s["inspected_at_arrival"] is False for s in samples)}
        row["operation_intervals_us"] = {field: distribution([s["raster"][field] for s in samples if measured(s["raster"].get(field))]) for field in ("dependency_wait_us", "admission_wait_us", "worker_wait_us", "delivery_wait_us", "renderer_load_us", "raster_us", "worker_elapsed_us")}
        result.append(row)
    return result


def run(args):
    plan = json.loads(args.plan.read_text())
    validate_plan(plan)
    output = args.output.resolve()
    if not output.is_relative_to((bench.PROJECT / ".ecosystem").resolve()):
        raise ValueError("output must remain below Rasterflow .ecosystem")
    sources = [card_source(args.workspace, name, plan["elements"]) for name in args.sources.split(",")]
    if len(sources) != 2 or sources[0]["xml_sha256"] == sources[1]["xml_sha256"]:
        raise ValueError("two distinct authored sources required")
    output.mkdir(parents=True, exist_ok=False)
    (output / "plan.json").write_text(json.dumps(plan, indent=2) + "\n")
    (output / "corpus.json").write_text(json.dumps(sources, indent=2) + "\n")
    environment = {"platform": platform.platform(), "loadavg": os.getloadavg(),
                   "cpu_affinity": sorted(os.sched_getaffinity(0)), "baseline": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=bench.PROJECT, text=True).strip(),
                   "command": os.sys.argv, "qt": subprocess.check_output(["pkg-config", "--modversion", "Qt6Core"], text=True).strip(),
                   "cold": "fresh process/service; filesystem caches not flushed", "clock": "monotonic elapsed; CPU separately; RSS not logical reservations"}
    for name, path in (("cpuinfo", "/proc/cpuinfo"), ("meminfo", "/proc/meminfo"),
                       ("governor", "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")):
        environment[name] = Path(path).read_text() if Path(path).is_file() else None
    environment["qt_svg_default_options"] = os.environ.get("QT_SVG_DEFAULT_OPTIONS")
    environment["qt_platform_theme"] = os.environ.get("QT_QPA_PLATFORMTHEME")
    snapshot = output / "harness"
    snapshot.mkdir()
    for name in ("real_svg_workloads.cpp", "run_real_svg.py", "calibrate_svg.py"):
        (snapshot / name).write_bytes((bench.HERE / name).read_bytes())
    (output / "environment.json").write_text(json.dumps(environment, indent=2) + "\n")
    runner = bench.Runner(output)
    records = []
    for profile in args.profiles.split(","):
        if profile not in ("debug", "release"):
            raise ValueError("use debug/release builds")
        developer = getattr(args, profile + "_build") or bench.PROJECT / f".ecosystem/build/project/desktop/{profile}/default"
        executable = bench.build(runner, profile, developer)
        (output / f"toolchain-{profile}.json").write_text(json.dumps({"developer": str(developer), "developer_cache_sha256": hashlib.sha256((developer / "CMakeCache.txt").read_bytes()).hexdigest(), "executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest()}, indent=2) + "\n")
        for source in sources:
            probe = output / f"probe-{profile}-{source['id']}.json"
            probe.write_text(json.dumps({**source, "mode": "probe"}) + "\n")
            folder = runner.run(probe.stem, [str(executable), str(probe)])
            geometry = json.loads((folder / "stdout").read_text())
            bench.validate_result(geometry, "probe", 0)
            source.update(geometry)
        for source_index, source in enumerate(sources):
            alternate = sources[1 - source_index]
            profile_plan = {"elements": plan["training_elements"], "edges": plan["training_edges"], **{k: plan[k] for k in ("window_us", "worker_us") if k in plan}}
            jobs = [("profile", -1, {"profile_plan": profile_plan})]
            for batch in range(plan["batches"]):
                for mode in ("calibration", "calibration_mixed"):
                    mixed = mode.endswith("mixed")
                    settings = {"elements": plan["mixed_elements"] if mixed else plan["elements"],
                                "edges": plan["mixed_edges"] if mixed else plan["edges"],
                                "workers": plan["workers"] if mixed else 1,
                                "background_elements": plan["elements"], "background_edge": plan["background_edge"]}
                    if plan.get("capture_remaining_work"):
                        settings["capture_remaining_work"] = True
                    jobs.append((mode, batch, {"calibration_plan": settings}))
            for mode in ("profile_baseline", "profile_warm", "profile_off", "profile_queued", "profile_contended"):
                for batch in range(plan["batches"]):
                    jobs.append((mode, batch, {"profile_plan": profile_plan}))
            for mode, batch, settings in jobs:
                label = f"{profile}-{source['id']}-{mode}-{batch}"
                job = {**source, "alternate": alternate, "mode": mode, **settings}
                jobfile = output / "jobs" / (label + ".json")
                jobfile.parent.mkdir(exist_ok=True)
                jobfile.write_text(json.dumps(job) + "\n")
                print(label, flush=True)
                folder = runner.run(label, [str(executable), str(jobfile)], timeout=600)
                result = json.loads((folder / "stdout").read_text())
                if mode.startswith("calibration"):
                    validate_calibration(result, settings["calibration_plan"])
                else:
                    bench.validate_result(result, mode, 1)
                    if mode == "profile" and (result["profile"]["state"] != "complete" or any(p["state"] not in (2, 3) for p in result["profile"]["points"])):
                        raise ValueError("training profile must finish with valid rendered/reused points")
                record = {"profile": profile, "asset": source["id"], "mode": mode, "batch": batch, "result": result}
                records.append(record)
                with (output / "measurements.jsonl").open("a") as stream:
                    stream.write(json.dumps(record) + "\n")
                with (output / "load.jsonl").open("a") as stream:
                    stream.write(json.dumps({"label": label, "loadavg": os.getloadavg(), "processes": subprocess.check_output(["ps", "-eo", "pid,comm,pcpu,rss", "--sort=-pcpu"], text=True)}) + "\n")
    (output / "accuracy.json").write_text(json.dumps(analyze(records), indent=2) + "\n")
    (output / "stage-accuracy.json").write_text(json.dumps(stage_analysis(records), indent=2) + "\n")
    (output / "workload-analysis.json").write_text(json.dumps(workload_analysis(records), indent=2) + "\n")
    bench.collect(records, output)
    for source in sources:
        if hashlib.sha256(Path(source["input"]).read_bytes()).hexdigest() != source["xml_sha256"]:
            raise ValueError("source changed during experiment")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    measure = commands.add_parser("run")
    measure.add_argument("--output", type=Path, required=True)
    measure.add_argument("--plan", type=Path, required=True)
    measure.add_argument("--workspace", type=Path, default=bench.WORKSPACE)
    measure.add_argument("--sources", default="cards_0,cards_42")
    measure.add_argument("--profiles", default="debug,release")
    measure.add_argument("--debug-build", type=Path)
    measure.add_argument("--release-build", type=Path)
    report = commands.add_parser("analyze")
    report.add_argument("measurements", type=Path)
    args = parser.parse_args()
    if args.command == "run":
        run(args)
    else:
        records = [json.loads(line) for line in args.measurements.read_text().splitlines()]
        print(json.dumps({"raster": analyze(records), "stages": stage_analysis(records), "workloads": workload_analysis(records)}, indent=2))


if __name__ == "__main__":
    main()
