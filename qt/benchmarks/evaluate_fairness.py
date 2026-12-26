#!/usr/bin/env python3
"""Offline admission-policy experiment on retained real-SVG costs.

No timers, new measurements, production imports, accepted latency thresholds or
policy default. Counterfactual worker durations are frozen across each comparison.
"""

import argparse
from collections import defaultdict
import csv
from dataclasses import asdict, replace
import hashlib
import json
from pathlib import Path
import statistics
import subprocess

from fairness_model import Intent, Work, replay, model_oracle, oracle_fixture
import run_real_svg as measurements

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
FIELDS = ("profile", "asset", "element", "width", "height", "source_bytes", "preparation_worker_us",
          "inspection_worker_us", "raster_worker_us", "context", "source", "preparation_job", "inspection_job",
          "raster_job", "evidence")
NUMERIC = FIELDS[3:10] + FIELDS[11:14]


def arrival(time, owner, target, **kwargs):
    return {"time": time, "action": "refresh", "intent": asdict(Intent(owner, target, **kwargs))}


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def import_costs(probe, probe_corpus, cards, card_corpus, output):
    provenance = []
    records = []
    all_configurations, all_options = set(), set()
    for label, path, corpus_path in (("probe", probe, probe_corpus), ("cards", cards, card_corpus)):
        corpus = {r["id"]: r for r in json.loads(corpus_path.read_text())}
        provenance.append({"label": label, "measurements": str(path.relative_to(PROJECT)),
                           "sha256": digest(path), "corpus": str(corpus_path.relative_to(PROJECT)),
                           "corpus_sha256": digest(corpus_path)})
        for line, text in enumerate(path.read_text().splitlines(), 1):
            row = json.loads(text)
            if label == "cards" and row["mode"] not in ("calibration", "calibration_mixed"):
                continue
            samples = [(None, row["records"])] if label == "probe" else [
                (index, [s["preparation"], s["inspection"], s["raster"]])
                for index, s in enumerate(row["result"]["samples"])]
            for index, costs in samples:
                ops = {c["operation"]: c for c in costs}
                if (len(ops) != len(costs) or set(ops) not in ({0, 1, 3}, {0, 3}) or any(c["outcome"] != 0 for c in costs)
                        or (1 not in ops and ops[3]["element"])):
                    raise ValueError("complete accepted operation evidence required")
                source = corpus[row["asset"]]
                if any(c["source"] != source["xml_sha256"] for c in costs):
                    raise ValueError("operation/source provenance mismatch")
                configurations = {c.get("configuration", c.get("renderer")) for c in costs}
                options = {c.get("qt_renderer_options", c.get("renderer_options")) for c in costs}
                if (len(configurations) != 1 or not isinstance(next(iter(configurations)), str)
                        or "DisableAnimations" not in next(iter(configurations)) or len(options) != 1 or None in options):
                    raise ValueError("inconsistent static render configuration")
                if any(c.get("render_options") != "" for c in costs):
                    raise ValueError("framed costs require a separate experiment identity")
                all_configurations.update(configurations)
                all_options.update(options)
                if any(type(c.get("worker_elapsed_us")) is not int or c["worker_elapsed_us"] < 0 for c in costs):
                    raise ValueError("missing worker elapsed duration (never substitute zero)")
                raster = ops[3]
                records.append(dict(zip(FIELDS, (
                    row["profile"], row["asset"], raster["element"],
                    raster.get("physical_width", raster.get("width")),
                    raster.get("physical_height", raster.get("height")), source["xml_bytes"],
                    ops[0]["worker_elapsed_us"], ops[1]["worker_elapsed_us"] if 1 in ops else "not_needed", raster["worker_elapsed_us"],
                    raster["context"], raster["source"], ops[0].get("job_id", "unrecorded"),
                    ops[1].get("job_id", "unrecorded") if 1 in ops else "not_needed",
                    raster.get("job_id", "unrecorded"),
                    f"{label}:{line}" + ("" if index is None else f":samples:{index}")
                ))))
                # The probe predates the job_id serializer; its records are the
                # complete three-operation run, not fabricated scheduler IDs.
                if label == "probe":
                    for field in ("preparation_job", "inspection_job", "raster_job"):
                        if records[-1][field] != "not_needed":
                            records[-1][field] = "unrecorded"
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w") as stream:
        writer = csv.DictWriter(stream, FIELDS, delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(records)
    metadata = {"inputs": provenance, "records": len(records), "tsv_sha256": digest(output),
                "duration": "worker elapsed wall microseconds; includes load, never add sub-stages again",
                "render_configuration": sorted(all_configurations), "renderer_options": sorted(all_options)}
    output.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")
    return metadata


def load_costs(path):
    metadata = json.loads(path.with_suffix(".json").read_text())
    if digest(path) != metadata["tsv_sha256"]:
        raise ValueError("cost snapshot hash mismatch")
    with path.open() as stream:
        records = list(csv.DictReader(stream, delimiter="\t"))
    if len(records) != metadata["records"]:
        raise ValueError("missing cost records")
    for row in records:
        for key in NUMERIC:
            if row[key] not in ("unrecorded", "not_needed"):
                row[key] = int(row[key])
        if any(type(row[k]) is not int or row[k] < 0 for k in ("source_bytes", "preparation_worker_us", "raster_worker_us")):
            raise ValueError("invalid measured costs")
        if row["inspection_worker_us"] != "not_needed" and (type(row["inspection_worker_us"]) is not int or row["inspection_worker_us"] < 0):
            raise ValueError("unknown inspection cost")
        if row["inspection_worker_us"] == "not_needed" and row["element"]:
            raise ValueError("element inspection cannot silently disappear")
        if row["width"] < 1 or row["height"] < 1 or row["context"] not in (1, 2):
            raise ValueError("missing physical geometry/context")
    return records, metadata


def identity(row):
    return (row["source"], row["element"])


def scenarios(records, selection):
    # Choose one measured size/context realization per source/element for this
    # trace. Other size samples are alternatives, not duplicate concurrent work.
    # Exact shared owners coalesce; pixel-coverage/resize policy is not modeled.
    groups = defaultdict(list)
    for row in records:
        groups[identity(row)].append(row)
    chosen = [items[selection % len(items)] for _, items in sorted(groups.items())]
    sources = len({r["source"] for r in chosen})
    workers = 2  # measured Task 11/15 service configuration, not a new default
    for family in ("warm_stream", "cold_chain", "shared_switch", "memory_drain"):
        work = []
        nodes = {}
        for index, row in enumerate(chosen):
            key = f"r{index:03}"
            nodes[key] = row
            work.append(Work(key, row["source"], 3, row["width"] * row["height"] * 4,
                             row["raster_worker_us"], element=row["element"]))
        if family == "warm_stream":
            low = max(nodes, key=lambda k: nodes[k]["raster_worker_us"])
        else:
            low = max((k for k in nodes if nodes[k]["asset"] == "cards_42"),
                      key=lambda k: nodes[k]["preparation_worker_us"])
            row = nodes[low]
            work += [Work("prepare", row["source"], 0, row["source_bytes"], row["preparation_worker_us"]),
                     Work("inspect", row["source"], 1, row["source_bytes"], row["inspection_worker_us"], "prepare", element=row["element"])]
            work = [replace(w, parent="inspect") if w.key == low else w for w in work]
        urgent = [k for k in nodes if k != low and
                  (family == "warm_stream" or nodes[k]["source"] != nodes[low]["source"])]
        # Distinct actual masters; no invented cache misses for identical work.
        gap = max(1, int(statistics.median(nodes[k]["raster_worker_us"] for k in urgent)))
        burst = min(len(urgent), workers + sources)
        events = [arrival(1, "persistent", low)]
        for index, key in enumerate(urgent):
            time = 1 if index < burst else 1 + (1 + (index - burst) // workers) * gap
            events.append(arrival(time, "urgent-" + key, key, priority=1))
        horizon = max(e["time"] for e in events)
        if family == "shared_switch":
            middle = 1 + (horizon - 1) // 2
            events += [arrival(1, "shared", low), arrival(1, "profile", low, required=False, priority=100),
                       {"time": middle, "action": "cancel", "owner": "shared"},
                       {"time": middle, "action": "cancel", "owner": "profile"},
                       arrival(middle, "persistent", low, priority=-1),
                       arrival(1, "switcher", low), arrival(middle, "switcher", urgent[-1])]
        if family == "memory_drain":
            # Start a real-sized warm operation before the cold large source.
            old = max(urgent, key=lambda k: nodes[k]["raster_worker_us"])
            events = [{**e, "time": e["time"] + 1} for e in events
                      if e.get("intent", {}).get("target") != old]
            events.insert(0, arrival(1, "urgent-" + old, old, priority=1))
            horizon += 1
        events.append({"time": horizon, "action": "checkpoint"})
        events.sort(key=lambda e: e["time"])
        maximum = max(w.bytes for w in work)
        budget = maximum if family == "memory_drain" else workers * maximum
        yield family, work, events, workers, budget


def metrics(policy, events):
    urgent = {owner: d["time"] - d["started_at"] for d in policy.deliveries
              if (owner := d["owner"]).startswith("urgent-")}
    waits = [a["time"] - a["queued_at"] for a in policy.admissions if a["required"]]
    first = next((a["time"] for a in policy.admissions if "persistent" in a["owners"]), None)
    last = next((d["time"] for d in policy.deliveries if d["owner"] == "persistent"), None)
    horizon = policy.checkpoints[0]["time"]
    return {"urgent_us": urgent, "urgent_latency": measurements.quantiles(list(urgent.values())),
            "stage_wait": measurements.quantiles(waits), "persistent_first_us": first,
            "persistent_done_us": last, "stream_end_us": horizon,
            "persistent_admitted_during_stream": first is not None and first <= horizon,
            "persistent_done_during_stream": last is not None and last <= horizon,
            "required_done_during_stream": sum(d["time"] <= horizon for d in policy.deliveries),
            "required_completed": len(policy.deliveries), "remaining_required": len(policy.progress),
            "last_required_us": max((d["time"] for d in policy.deliveries), default=None),
            "peak_bytes": policy.peak_bytes, "drain_blocks": policy.drain_blocks,
            "maximum_waiting": policy.maximum_waiting, "maximum_live": policy.maximum_live}


def run(costs, output, binaries):
    records, metadata = load_costs(costs)
    if not output.resolve().is_relative_to(PROJECT / ".ecosystem"):
        raise ValueError("evaluation output must stay under rasterflow/.ecosystem")
    output.mkdir(parents=True, exist_ok=False)
    # The unchanged native policy is the ordinary-order oracle; Debug also
    # records/replays every call with the existing native replay facility.
    fixtures = {"rank": oracle_fixture(), "empty": "",
                "age": "one z 1 0 - - 1\ntwo a 1 0 - - 2\n",
                "saturation": "one z 1 0 -9223372036854775808 - 1\ntwo a 1 0 -9223372036854775807 - 1\n"}
    native = {}
    for profile, binary in binaries.items():
        for name, fixture in fixtures.items():
            result = subprocess.run([str(binary), "--fairness-order"], input=fixture,
                                    capture_output=True, text=True)
            (output / f"{profile}-{name}-oracle.stdout").write_text(result.stdout)
            (output / f"{profile}-{name}-oracle.stderr").write_text(result.stderr)
            (output / f"{profile}-{name}-oracle.input").write_text(fixture)
            if result.returncode or result.stdout.splitlines() != model_oracle(fixture):
                raise ValueError(f"{profile} native ordinary ordering/replay mismatch: {name}")
            native[profile + "/" + name] = {"command": [str(binary), "--fairness-order"], "returncode": result.returncode,
                               "binary_sha256": digest(binary), "fixture_sha256": hashlib.sha256(fixture.encode()).hexdigest()}
    traces = []
    for profile in sorted({r["profile"] for r in records}):
        subset = [r for r in records if r["profile"] == profile]
        # Real probe has nine cost realizations/profile. Card observations have
        # fewer repeats: modulo selection is sensitivity, not new independent data.
        selections = max(sum(r["asset"] == asset and r["evidence"].startswith("probe:") for r in subset)
                         for asset in {r["asset"] for r in subset})
        for selection in range(selections):
            for family, work, events, workers, budget in scenarios(subset, selection):
                payload = json.dumps({"work": [asdict(w) for w in work], "events": events,
                                      "workers": workers, "budget": budget}, sort_keys=True)
                baseline = replay(work, events, workers, budget, None)
                traces.append((profile, selection, family, work, events, workers, budget,
                               hashlib.sha256(payload.encode()).hexdigest(), baseline))
    with (output / "traces.jsonl").open("w") as stream:
        for profile, selection, family, work, events, workers, budget, trace_hash, _ in traces:
            stream.write(json.dumps({"profile": profile, "selection": selection, "family": family,
                                     "trace_sha256": trace_hash, "work": [asdict(w) for w in work],
                                     "events": events, "workers": workers, "budget": budget}) + "\n")
    queue = max(t[-1].maximum_waiting for t in traces)
    workers = max(t[5] for t in traces)
    bounds = sorted({1, workers, max(1, queue // workers), queue})
    results = []
    for profile, selection, family, work, events, workers, budget, trace_hash, baseline in traces:
        base = metrics(baseline, events)
        for bound in [None, *bounds]:
            policy = baseline if bound is None else replay(work, events, workers, budget, bound)
            repeat = replay(work, events, workers, budget, bound)
            if policy.admissions != repeat.admissions or policy.deliveries != repeat.deliveries:
                raise ValueError("nondeterministic model replay")
            if policy.peak_bytes > budget or policy.progress:
                raise ValueError("resource overcommit or unfinished feasible required work")
            result = metrics(policy, events)
            if set(result["urgent_us"]) != set(base["urgent_us"]):
                raise ValueError("urgent evidence missing across counterfactual policies")
            delta = [result["urgent_us"][k] - base["urgent_us"][k] for k in base["urgent_us"]]
            result["urgent_delta"] = measurements.quantiles(delta)
            results.append({"profile": profile, "selection": selection, "family": family,
                            "bound": bound, "trace_sha256": trace_hash, "budget": budget,
                            "admissions": policy.admissions, **result})
    (output / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in results))
    summary = {"bounds": bounds, "derivation": {"minimum_positive": 1, "measured_workers": workers,
               "peak_model_feasible_waiting": queue, "half_queue": queue // workers},
               "cost_records": len(records), "native": native, "cost_metadata": metadata,
               "controller_sha256": {name: digest(HERE / name) for name in
                                     ("fairness_model.py", "evaluate_fairness.py", "fairness_costs.tsv", "fairness_costs.json")},
               "result_count": len(results), "traces": len(traces), "summary": []}
    for profile in sorted({r["profile"] for r in results}):
        for family in sorted({r["family"] for r in results}):
            for bound in [None, *bounds]:
                group = [r for r in results if (r["profile"], r["family"], r["bound"]) == (profile, family, bound)]
                latencies = [v for r in group for v in r["urgent_us"].values()]
                summary["summary"].append({"profile": profile, "family": family, "bound": bound,
                    "runs": len(group), "urgent_latency": measurements.quantiles(latencies),
                    "persistent_admitted_during_stream": sum(r["persistent_admitted_during_stream"] for r in group),
                    "persistent_done_during_stream": sum(r["persistent_done_during_stream"] for r in group),
                    "persistent_first_us": measurements.quantiles([r["persistent_first_us"] for r in group]),
                    "persistent_done_us": measurements.quantiles([r["persistent_done_us"] for r in group]),
                    "required_done_during_stream": measurements.quantiles([r["required_done_during_stream"] for r in group]),
                    "max_urgent_increase_us": max(r["urgent_delta"]["max_us"] for r in group),
                    "remaining_required": sum(r["remaining_required"] for r in group),
                    "drain_blocks": sum(r["drain_blocks"] for r in group)})
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({k: v for k, v in summary.items() if k not in ("summary", "native", "cost_metadata")}, indent=2))
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    extract = commands.add_parser("import-costs")
    for name in ("probe", "probe-corpus", "cards", "card-corpus", "output"):
        extract.add_argument("--" + name, type=Path, required=True)
    evaluate = commands.add_parser("run")
    evaluate.add_argument("--costs", type=Path, default=HERE / "fairness_costs.tsv")
    for name in ("output", "debug", "release"):
        evaluate.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    if args.command == "import-costs":
        print(json.dumps(import_costs(args.probe.resolve(), args.probe_corpus.resolve(),
                                      args.cards.resolve(), args.card_corpus.resolve(), args.output.resolve()), indent=2))
    else:
        run(args.costs.resolve(), args.output.resolve(), {p: getattr(args, p).resolve() for p in ("debug", "release")})


if __name__ == "__main__":
    main()
