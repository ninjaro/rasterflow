"""Focused checks for corpus provenance and measurement/report integrity."""

import gzip
import copy
import hashlib
import json
import os
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest
from unittest import mock

import run_real_svg as bench


class MeasurementTests(unittest.TestCase):
    def setUp(self):
        parent = bench.PROJECT / ".ecosystem" / "benchmark-unit-tests"
        parent.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(dir=parent)
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def test_observation_gaps_and_foreign_diagnostics_are_not_success(self):
        from monitor_workload import WorkloadMonitor
        text = ("process[42] state=IDLE cpu=unavailable\n"
                "  heartbeat: none (no progress coverage)\n"
                "process exited; attached-process exit code/signal unavailable\n"
                "history retained=3 overwritten=0\n")
        (self.root / "monitor.stdout").write_text(text)
        session = WorkloadMonitor("/monitor", self.root, 50, 3, 2)
        session.pid = 42
        session.released = True
        session.watcher = mock.Mock()
        session.watcher.wait.return_value = 1
        (self.root / "monitor.stderr").write_text("monitor: PID 42 observation=sample_unavailable\n")
        result = session.finish()
        self.assertEqual(result["returncode"], 1)
        self.assertEqual(result["status"], "incomplete_resource_evidence")
        self.assertEqual(result["unavailable_samples"], 1)
        for diagnostic in ("fatal foreign error\n", "monitor: PID 99 observation=sample_unavailable\n"):
            (self.root / "monitor.stderr").write_text(diagnostic)
            with self.assertRaisesRegex(RuntimeError, "watcher failure"):
                session.finish()
        (self.root / "monitor.stderr").write_text("")
        session.watcher.wait.return_value = 0
        (self.root / "monitor.stdout").write_text(text.replace("state=IDLE", "state=STALLED_IDLE"))
        with self.assertRaisesRegex(RuntimeError, "unexpected progress claim"):
            session.finish()

    def test_explicit_developer_build_does_not_use_stale_default(self):
        output = self.root / "explicit-build"
        developer = self.root / "current-debug"
        arguments = ["run_real_svg.py", "--output", str(output), "--profiles", "debug",
                     "--debug-build", str(developer), "--modes", "cold"]
        with mock.patch.object(sys, "argv", arguments), \
             mock.patch.object(bench, "specifications", return_value=[]), \
             mock.patch.object(bench.subprocess, "check_output", return_value="6.11.2"), \
             mock.patch.object(bench, "build", side_effect=RuntimeError("selected build")) as build:
            with self.assertRaisesRegex(RuntimeError, "selected build"):
                bench.main()
        self.assertEqual(build.call_args.args[2], developer.resolve())

    def test_monitor_dependency_is_only_an_opt_in_debug_host_link(self):
        for enabled in (False, True):
            output = self.root / f"build-{enabled}"
            output.mkdir()
            developer = self.root / "developer"
            developer.mkdir(exist_ok=True)
            (developer / "CMakeCache.txt").write_text("CMAKE_CXX_COMPILER:FILEPATH=/compiler\n")
            runner = bench.Runner(output)
            with mock.patch.object(runner, "run"):
                bench.build(runner, "release", developer, "/real-sdk" if enabled else None)
            text = (output / "client/CMakeLists.txt").read_text()
            self.assertEqual("find_package(monitor" in text, enabled)
            if enabled:
                self.assertIn('if(CMAKE_BUILD_TYPE STREQUAL "Debug")', text)
                self.assertIn("PRIVATE monitor::watchdog_client__client", text)
                self.assertNotIn("watchdog_runtime", text)

    def test_cancellation_requires_acknowledgement_not_just_withdrawal(self):
        valid = {"canceled": True, "counters": {"canceled_operations": 1, "completed_sources": 1, "running_jobs": 0}}
        bench.validate_result(valid, "cancel_source", 1)
        for key in valid["counters"]:
            broken = copy.deepcopy(valid)
            broken["counters"].pop(key)
            with self.assertRaisesRegex(ValueError, "acknowledgement"):
                bench.validate_result(broken, "cancel_source", 1)

    def test_monitoring_requires_explicit_sdk_and_history(self):
        for arguments, message in ((["--producer"], "--monitor-prefix"),
                                   (["--monitor", "/monitor", "--monitor-prefix", "/sdk"], "--monitor-history")):
            output = self.root / "invalid-observation"
            result = subprocess.run([sys.executable, str(bench.HERE / "run_real_svg.py"),
                                     "--output", str(output), *arguments], capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn(message, result.stderr)
            self.assertFalse(output.exists())

    def test_monitoring_is_not_inherited_by_unrelated_commands_or_release(self):
        for profile in (None, "release", "debug"):
            output = self.root / str(profile)
            output.mkdir()
            runner = bench.Runner(output, producer=True)
            runner.hosts[sys.executable] = profile
            with mock.patch.dict(os.environ, RASTERFLOW_MONITOR="foreign", RASTERFLOW_MONITOR_GATE="1"):
                folder = runner.run("environment", [sys.executable, "-c", "import os; print(os.environ.get('RASTERFLOW_MONITOR')); print(os.environ.get('RASTERFLOW_MONITOR_GATE'))"])
            self.assertEqual((folder / "stdout").read_text().splitlines(),
                             ["1" if profile == "debug" else "None", "None"])

    def test_failed_observation_retains_commands_and_stops_child(self):
        output = self.root / "failed-observer"
        output.mkdir()
        runner = bench.Runner(output, producer=True, monitor="/missing-monitor", history_capacity=3)
        runner.hosts[sys.executable] = "debug"
        with self.assertRaisesRegex(RuntimeError, "rendezvous"):
            runner.run("exited-host", [sys.executable, "-c", "print('no endpoint')"], timeout=2)
        record = json.loads((output / "commands.jsonl").read_text())
        self.assertIn("rendezvous", record["controller_error"])
        self.assertIsNone(record["monitor"])
        self.assertEqual((Path(record["directory"]) / "stdout").read_text().strip(), "no endpoint")

    def test_preparation_intent_and_arrival_phase_are_explicit(self):
        corpus = [{"id": str(i), "input": f"/{i}.svg", "element": "", "xml_bytes": i + 1,
                   "xml_sha256": str(i) * 64} for i in range(3)]
        default = bench.workload_job(corpus[0], corpus, "cold_prefetch_prepare")
        self.assertFalse(default["deferred_preparation"])
        self.assertFalse(default["queued_preparation"])
        deferred = bench.workload_job(corpus[0], corpus, "warm_prefetch_budget", deferred_preparation=True, queued_preparation=True)
        self.assertTrue(deferred["deferred_preparation"])
        self.assertTrue(deferred["queued_preparation"])
        with self.assertRaisesRegex(ValueError, "contention/mixed"):
            bench.workload_job(corpus[0], corpus, "cold", deferred_preparation=True)
        with self.assertRaisesRegex(ValueError, "prepare/budget"):
            bench.workload_job(corpus[0], corpus, "warm_prefetch_raster", queued_preparation=True)

    def test_profiling_requires_explicit_targets_and_budgets(self):
        corpus = [{"id": str(i), "input": f"/{i}.svg", "element": "", "xml_sha256": str(i) * 64} for i in range(2)]
        with self.assertRaisesRegex(ValueError, "explicit"):
            bench.workload_job(corpus[0], corpus, "profile")
        settings = {"elements": ["face"], "edges": [32], "window_us": 0}
        self.assertEqual(bench.workload_job(corpus[0], corpus[:1], "profile", profile_plan=settings)["profile_plan"], settings)
        with self.assertRaisesRegex(ValueError, "distinct"):
            bench.workload_job(corpus[0], corpus[:1], "profile_contended", profile_plan=settings)
        output = self.root / "missing-budgets"
        run = subprocess.run([sys.executable, str(bench.HERE / "run_real_svg.py"), "--output", str(output), "--modes", "profile"], capture_output=True, text=True)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("explicit", run.stderr)
        self.assertFalse(output.exists())

    def test_profiling_reports_unique_work_and_unknown_costs(self):
        prep = {"job_id": 1, "worker_elapsed_us": 2}
        raster = {"job_id": 2, "worker_elapsed_us": 3}
        valid = {"latencies_us": [10], "cpu_us": 10, "operation_delta": 2,
                 "counters": {"failed_jobs": 0}, "profile_plan": {"elements": ["face"], "edges": [32]},
                 "profile": {"state": "complete", "settled": True, "elapsed_us": 10,
                             "charged_worker_us": 5, "shared_worker_us": 0, "unknown_worker_operations": 0,
                             "in_flight_operations": 0, "preparation": prep, "preparation_reused": False,
                             "points": [{"inspection": prep, "inspection_reused": False, "raster": raster, "raster_reused": False}]}}
        bench.validate_result(valid, "profile", 1)
        wrong = copy.deepcopy(valid)
        wrong["profile"]["charged_worker_us"] += 2
        with self.assertRaisesRegex(ValueError, "double-counted"):
            bench.validate_result(wrong, "profile", 1)
        unknown = copy.deepcopy(valid)
        unknown["profile"].update(state="unknown_worker_cost", unknown_worker_operations=1)
        unknown["profile"]["preparation"]["worker_elapsed_us"] = None
        bench.validate_result(unknown, "profile", 1)
        unknown["profile"]["settled"] = False
        with self.assertRaisesRegex(ValueError, "unsettled"):
            bench.validate_result(unknown, "profile", 1)

    def test_quantiles_are_nearest_rank_with_sample_counts(self):
        self.assertEqual(bench.quantiles([])["n"], 0)
        small = bench.quantiles([9, 1, 3])
        self.assertEqual((small["n"], small["p50_us"], small["p99_us"]), (3, 3, 9))
        large = bench.quantiles(list(range(1, 101)))
        self.assertEqual((large["p50_us"], large["p95_us"], large["p99_us"]), (50, 95, 99))

    def test_svgz_snapshot_hashes_and_provenance_preserve_original(self):
        xml = b'<svg xmlns="http://www.w3.org/2000/svg"><defs><path id="definition"/></defs><g id="visible"><path id="shape"/></g></svg>'
        source = self.root / "example.SVGZ"
        packed = gzip.compress(xml, mtime=0)
        source.write_bytes(packed)
        record = bench.inventory({"id": "example", "path": source, "element": "visible", "provenance": "unit fixture"}, self.root / "report")
        self.assertEqual(source.read_bytes(), packed)
        self.assertEqual(Path(record["input"]).read_bytes(), xml)
        self.assertEqual(record["sha256"], hashlib.sha256(packed).hexdigest())
        self.assertEqual(record["xml_sha256"], hashlib.sha256(xml).hexdigest())
        self.assertEqual(record["provenance"], "unit fixture")
        self.assertNotIn("definition", record["candidates"])
        self.assertIn("visible", record["candidates"])

    def test_missing_and_invalid_inputs_are_errors(self):
        spec = {"id": "bad", "path": self.root / "missing.svg", "element": "", "provenance": "fixture"}
        with self.assertRaises(FileNotFoundError):
            bench.inventory(spec, self.root / "report")
        source = self.root / "bad.svgz"
        source.write_bytes(b"not gzip")
        with self.assertRaises(gzip.BadGzipFile):
            bench.inventory({**spec, "path": source}, self.root / "report")

    def test_incomplete_reports_cannot_pass(self):
        for result, mode, iterations in [({}, "cold", 1), ({"latencies_us": [1]}, "warm", 2), ({"width": 0, "height": 1}, "probe", 0), ({}, "shutdown_render", 1)]:
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                bench.validate_result(result, mode, iterations)
        result = {"latencies_us": [1], "counters": {"completed_rasters": 1}}
        bench.validate_result(result, "cold", 1)
        with self.assertRaises(ValueError):
            bench.validate_result({**result, "latencies_us": [float("nan")]}, "cold", 1)
        for invalid, mode in [({"shutdown_us": float("inf")}, "shutdown_render"),
                              ({"width": float("nan"), "height": 1}, "probe"),
                              ({**result, "control_latencies_us": [float("nan")]}, "prefetch")]:
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                bench.validate_result(invalid, mode, 1)

    def test_subprocess_failures_retain_exit_status_and_diagnostics(self):
        output = self.root / "report"
        output.mkdir()
        runner = bench.Runner(output)
        with self.assertRaises(RuntimeError):
            runner.run("failure", [sys.executable, "-c", "import sys; print('specific failure', file=sys.stderr); sys.exit(7)"])
        record = json.loads((output / "commands.jsonl").read_text())
        self.assertEqual(record["returncode"], 7)
        self.assertIn("specific failure", (Path(record["directory"]) / "stderr").read_text())

    def test_runner_does_not_set_process_wide_svg_options(self):
        output = self.root / "options"
        output.mkdir()
        runner = bench.Runner(output)
        for value in (None, "external-setting"):
            with mock.patch.dict(os.environ):
                if value is None:
                    os.environ.pop("QT_SVG_DEFAULT_OPTIONS", None)
                else:
                    os.environ["QT_SVG_DEFAULT_OPTIONS"] = value
                folder = runner.run(f"options-{value}", [sys.executable, "-c", "import os; print(repr(os.environ.get('QT_SVG_DEFAULT_OPTIONS')))"])
                self.assertEqual((folder / "stdout").read_text().strip(), repr(value))

    def test_fidelity_cannot_claim_a_source_switch_for_identical_contents(self):
        asset = {"input": "/first.svg", "element": "", "xml_sha256": "a" * 64}
        with self.assertRaisesRegex(ValueError, "distinct"):
            bench.workload_job(asset, [asset], "fidelity")
        duplicate = {**asset, "input": "/second.svg"}
        with self.assertRaisesRegex(ValueError, "distinct"):
            bench.workload_job(asset, [asset, duplicate], "fidelity")
        alternate = {**duplicate, "xml_sha256": "b" * 64}
        self.assertEqual(bench.workload_job(asset, [asset, alternate], "fidelity")["alternate"], alternate)

    def test_corpus_preserves_eight_approved_card_sets(self):
        assets = bench.specifications(Path("/workspace"), Path("/examples"))
        self.assertEqual(len(assets), 16)
        self.assertEqual([x["id"] for x in assets[:8]], [f"cards_{x}" for x in bench.CARD_IDS])
        self.assertTrue(any(str(x["path"]).endswith(".svgz") for x in assets[8:]))

    def test_contention_companions_are_real_distinct_and_deterministic(self):
        corpus = [{"id": name, "xml_sha256": name, "xml_bytes": size,
                   "input": f"/{name}.svg", "element": ""}
                  for name, size in (("primary", 10), ("small", 20), ("large", 30))]
        job = bench.workload_job(corpus[0], corpus, "cold_prefetch_prepare")
        self.assertEqual([x["id"] for x in job["companions"]], ["large", "small"])
        self.assertEqual(job["companions"], bench.workload_job(corpus[0], [corpus[2], corpus[0], corpus[1]], "cold_prefetch_prepare")["companions"])
        with self.assertRaisesRegex(ValueError, "distinct"):
            bench.workload_job(corpus[0], corpus[:2], "mixed")
        legacy = bench.workload_job(corpus[0], corpus, "prefetch")
        self.assertEqual(legacy["alternate_input"], "/small.svg")
        self.assertNotIn("companions", legacy)
        duplicate = {**corpus[2], "id": "large-copy"}
        self.assertEqual(bench.workload_job(corpus[0], [*corpus, duplicate], "mixed")["companions"], job["companions"])

    def test_mixed_terminal_outcomes_do_not_count_cancellation_as_success(self):
        samples = [{"id": i, "outcome": "canceled" if i == 5 else "completed",
                    "required": i < 3, "latency_us": i + 1} for i in range(6)]
        valid = {"issued": 6, "samples": samples, "required_completed": 3,
                 "speculative_completed": 2, "canceled": 1,
                 "latencies_us": [1, 2, 3], "speculative_latencies_us": [4, 5],
                 "counters": {"completed_rasters": 4}}
        bench.validate_result(valid, "mixed", 6)
        for mutation in ("duplicate", "unreached", "canceled", "latency", "unknown-required"):
            result = copy.deepcopy(valid)
            if mutation == "duplicate":
                result["samples"][5]["id"] = 4
            elif mutation == "unreached":
                result["samples"].pop()
            elif mutation == "canceled":
                result["required_completed"] += 1
                result["canceled"] = 0
            elif mutation == "latency":
                result["latencies_us"].append(6)
            else:
                result["samples"][0].pop("required")
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                bench.validate_result(result, "mixed", 6)

    def test_phase_evidence_must_include_overlap_and_ordered_completion(self):
        counters = dict.fromkeys(("queue_wait_us", "source_parse_us", "worker_parse_us", "worker_render_us", "inspection_us", "running_jobs"), 0)
        valid = {"latencies_us": [100], "counters": {"completed_rasters": 1, "completed_inspections": 0},
                 "required_inspection_jobs": 0, "completed_unused_inspections": 0,
                 "counters_at_arrival": counters, "counters_at_delivery": counters,
                 "target_warm": False, "unfinished_workers_at_arrival": 2,
                 "unfinished_workers_after_registration": 1,
                 "timeline": [{"state": "preparing_source", "us": 1}, {"state": "ready", "us": 100}]}
        bench.validate_result(valid, "cold_prefetch_prepare", 1)
        for key in ("counters_at_arrival", "unfinished_workers_at_arrival", "timeline"):
            result = copy.deepcopy(valid)
            result.pop(key)
            with self.subTest(key=key), self.assertRaises(ValueError):
                bench.validate_result(result, "cold_prefetch_prepare", 1)
        observed = {**valid, "deferred_preparation": True, "queued_preparation": False}
        with self.assertRaisesRegex(ValueError, "operation observations"):
            bench.validate_result(observed, "cold_prefetch_prepare", 1)
        observed["operation_costs_at_delivery"] = [{"source": "a" * 64, "operation": 0, "worker_elapsed_us": 10}]
        bench.validate_result(observed, "cold_prefetch_prepare", 1)
        observed["operation_costs_at_delivery"][0]["worker_elapsed_us"] = -1
        with self.assertRaisesRegex(ValueError, "invalid operation"):
            bench.validate_result(observed, "cold_prefetch_prepare", 1)
        valid["timeline"][0]["us"] = 101
        with self.assertRaises(ValueError):
            bench.validate_result(valid, "cold_prefetch_prepare", 1)

    def test_completed_inspections_survive_retained_metadata_reclamation(self):
        counters = dict.fromkeys(("queue_wait_us", "source_parse_us", "worker_parse_us", "worker_render_us", "inspection_us", "running_jobs"), 0)
        result = {"latencies_us": [100], "counters": {"completed_rasters": 1, "completed_inspections": 3},
                  "counters_at_arrival": counters, "counters_at_delivery": counters,
                  "target_warm": False, "unfinished_workers_at_arrival": 2,
                  "unfinished_workers_after_registration": 1,
                  "required_inspection_jobs": 1, "completed_unused_inspections": 2,
                  "retained_unused_inspections": 0,
                  "timeline": [{"state": "ready", "us": 100}]}
        bench.validate_result(result, "cold_prefetch_prepare", 1)
        result["completed_unused_inspections"] = result["retained_unused_inspections"]
        with self.assertRaisesRegex(ValueError, "inspection"):
            bench.validate_result(result, "cold_prefetch_prepare", 1)

    def test_invalid_arrival_count_fails_before_creating_report(self):
        output = self.root / "report"
        run = subprocess.run([sys.executable, str(bench.HERE / "run_real_svg.py"),
                                          "--output", str(output), "--arrivals", "5"],
                                         text=True, capture_output=True)
        self.assertEqual(run.returncode, 2)
        self.assertIn("arrivals must be at least 6", run.stderr)
        self.assertFalse(output.exists())

    def test_fidelity_requires_every_geometry_dpr_and_lifetime_comparison(self):
        metrics = {"different_pixels": 0, "max_channel_delta": 0,
                   "absolute_channel_error": 0, "transparent_pixels": 10,
                   "translucent_pixels": 2, "opaque_pixels": 3,
                   "actual_sha256": "a" * 64, "reference_sha256": "a" * 64}
        cases = [{**metrics, "element": "", "case": f"frame_{frame}", "dpr": dpr,
                  "logical_request": list(size)}
                 for frame in range(3) for dpr in (1, 2)
                 for size in ((113, 79), (229, 157), (97, 181))]
        cases += [{**metrics, "element": "", "case": name}
                  for name in ("switched_source", "returned_source", "retained_after_eviction")]
        cases += [{**metrics, "element": "", "case": name, "dpr": dpr,
                   "logical_request": list(size)}
                  for frame in range(2) for dpr in (1, 2)
                  for name, size in ((f"fallback_frame_{frame}", (32, 48)),
                                     (f"fallback_target_frame_{frame}", (128, 192)))]
        valid = {"elements": [""], "cases": cases, "failed_comparisons": 0,
                 "static_reference": True, "animated": False,
                 "input_animation_markup": False, "direct_qt_repeats": [],
                 "retained_images": [{"element": "", "sha256": "a" * 64}]}
        bench.validate_result(valid, "fidelity", 1)
        repeated = {**valid, "input_animation_markup": True,
                    "direct_qt_repeats": [{**metrics, "elapsed_us": i} for i in range(16)]}
        bench.validate_result(repeated, "fidelity", 1)
        for mutation in ("missing", "pixel", "timeline"):
            result = copy.deepcopy(repeated)
            if mutation == "missing":
                result["direct_qt_repeats"].pop()
            elif mutation == "pixel":
                result["direct_qt_repeats"][0]["different_pixels"] = 1
            else:
                result["direct_qt_repeats"][0]["elapsed_us"] = 100
            with self.subTest(repeat_mutation=mutation), self.assertRaises(ValueError):
                bench.validate_result(result, "fidelity", 1)
        for mutation in ("missing", "duplicate", "dpr", "lifetime", "fallback-dpr", "fallback-target", "one-pixel", "one-channel", "hash", "absent-metrics", "blank", "animated", "non-static"):
            result = copy.deepcopy(valid)
            if mutation == "missing":
                result["cases"].pop()
            elif mutation == "duplicate":
                result["cases"][1] = result["cases"][0]
            elif mutation == "dpr":
                result["cases"][0]["dpr"] = 3
            elif mutation == "lifetime":
                result["cases"][20]["case"] = "switched_source"
            elif mutation == "fallback-dpr":
                result["cases"][-1]["dpr"] = 3
            elif mutation == "fallback-target":
                result["cases"][-1]["case"] = "fallback_frame_1"
            elif mutation == "one-pixel":
                result["cases"][0]["different_pixels"] = 1
            elif mutation == "one-channel":
                result["cases"][0]["max_channel_delta"] = 1
            elif mutation == "hash":
                result["cases"][0]["actual_sha256"] = "b" * 64
            elif mutation == "absent-metrics":
                result["cases"][0].pop("absolute_channel_error")
            elif mutation == "blank":
                for case in result["cases"]:
                    case["opaque_pixels"] = case["translucent_pixels"] = 0
            elif mutation == "animated":
                result["animated"] = True
            else:
                result["static_reference"] = False
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                bench.validate_result(result, "fidelity", 1)
        report = self.root / "summary"
        report.mkdir()
        bench.collect([{"profile": "debug", "asset": "example", "mode": "fidelity", "batch": 0, "result": valid}], report)
        summary = json.loads((report / "summary.json").read_text())[0]
        self.assertEqual(summary["comparisons"], 29)
        self.assertEqual(summary["different_pixels"], 0)
        self.assertEqual(summary["translucent_pixels"], 58)
        self.assertEqual(summary["n"], 0)  # fidelity cases are not latency samples
        self.assertIsNone(summary["cpu_us_median_per_process"])
        valid["cpu_us"] = 123
        bench.collect([{"profile": "debug", "asset": "example", "mode": "fidelity", "batch": 0, "result": valid}], report)
        self.assertEqual(json.loads((report / "summary.json").read_text())[0]["cpu_us_median_per_process"], 123)


if __name__ == "__main__":
    unittest.main()
