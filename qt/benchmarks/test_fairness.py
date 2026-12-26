"""Deterministic policy experiments; no timers, renderers or production changes."""

from dataclasses import asdict
import unittest

from fairness_model import Intent, Policy, Work, replay, model_oracle, oracle_fixture


def arrival(time, owner, target, **kwargs):
    return {"time": time, "action": "refresh", "intent": asdict(Intent(owner, target, **kwargs))}


def stream(count):
    work = [Work("low", "low", 3, 1, 2)]
    events = [arrival(1, "persistent", "low")]
    for index in range(count):
        key = f"high-{index:03}"
        work.append(Work(key, key, 3, 1, 2))
        events += [arrival(1 + index * 2, key, key, priority=1),
                   arrival(1 + index * 2, "persistent", "low", priority=-index,
                           mode="deadline_first" if index % 2 else "quality_first")]
    events.append({"time": 1 + (count - 1) * 2, "action": "checkpoint"})
    return work, events



class FairnessTests(unittest.TestCase):
    def test_sustained_arrivals_refreshes_and_finite_bounds(self):
        work, events = stream(64)  # finite prefix; not a production bound
        for bound in (None, 1, 2, 8, 64):
            policy = replay(work, events, 1, 1, bound)
            order = [a["key"] for a in policy.admissions]
            self.assertEqual(order.index("low"), 64 if bound is None else bound)
            record = next(d for d in policy.deliveries if d["owner"] == "persistent")
            self.assertEqual(record["ticket"], 1)
            self.assertEqual(record["bypasses"], 64 if bound is None else bound)
            if bound in (1, 2, 8):
                self.assertNotIn("persistent", policy.checkpoints[0]["progress"])
            self.assertEqual(len(policy.completed), 65)

    def test_polls_and_coalescing_do_not_reissue_tickets(self):
        policy = Policy([Work("a", "s", 3, 1, 2), Work("b", "s", 3, 1, 2)], 1, 1, 2)
        policy.now = 1
        policy.refresh(Intent("one", "a"))
        policy.refresh(Intent("urgent", "b", priority=1))
        policy.dispatch()
        before = asdict(policy.progress["one"])
        for index in range(20):
            policy.refresh(Intent("one", "a", priority=-index, deadline_us=index))
            policy.dispatch()
        self.assertEqual(asdict(policy.progress["one"]), before)
        policy.refresh(Intent("shared", "a"))
        self.assertEqual(asdict(policy.progress["one"]), before)
        self.assertNotEqual(policy.progress["shared"].ticket, before["ticket"])

    def test_protection_transfers_through_the_entire_dependency_chain(self):
        work = [Work("prepare", "s", 0, 1, 1), Work("inspect", "s", 1, 1, 1, "prepare"),
                Work("raster", "s", 3, 1, 1, "inspect")]
        work += [Work(f"urgent{i}", "other", 3, 1, 1) for i in range(8)]
        events = [arrival(1, "old", "raster")]
        events += [arrival(1, f"u{i}", f"urgent{i}", priority=1) for i in range(8)]
        policy = replay(work, events, 1, 1, 2)
        self.assertEqual([a["key"] for a in policy.admissions][2:5], ["prepare", "inspect", "raster"])
        serving = [a for a in policy.admissions if a["key"] in {"prepare", "inspect", "raster"}]
        self.assertEqual({a["protection"] for a in serving}, {1})
        self.assertEqual(next(d for d in policy.deliveries if d["owner"] == "old")["bypasses"], 2)
        readiness = replay(work, [arrival(1, "ready", "prepare")], 1, 1, 1)
        self.assertEqual(readiness.completed, {"prepare"})
        self.assertFalse(replay(work, [], 1, 1, 1).admissions)  # deferred declaration only

    def test_shared_protection_recomputes_after_owner_retirement(self):
        work = [Work("p", "s", 0, 1, 2), Work("r", "s", 3, 1, 2, "p"), Work("u", "u", 3, 1, 2)]
        policy = Policy(work, 1, 1, 1)
        policy.now = 1
        policy.refresh(Intent("first", "r", priority=10))
        policy.refresh(Intent("second", "r", priority=0))
        policy.refresh(Intent("urgent", "u", priority=100))
        policy.dispatch()
        saved = asdict(policy.progress["second"])
        policy.cancel("first")
        policy.refresh(Intent("second", "r", priority=-100))
        self.assertEqual(asdict(policy.progress["second"]), saved)
        policy.now = 3
        policy.finish("u")
        policy.dispatch()
        self.assertEqual(policy.admissions[-1]["key"], "p")
        self.assertEqual(policy.admissions[-1]["protection"], saved["protected"])
        policy.now = 5
        policy.finish("p")
        policy.dispatch()
        self.assertEqual(policy.admissions[-1]["key"], "r")

    def test_cancellation_return_and_source_replacement_cannot_revive_old_work(self):
        policy = Policy([Work("a", "source-a", 3, 1, 2), Work("b", "source-b", 3, 1, 2)], 1, 1, 1)
        policy.now = 1
        policy.refresh(Intent("owner", "a"))
        old = policy.progress["owner"].ticket
        policy.dispatch()
        policy.cancel("owner")
        policy.refresh(Intent("owner", "a"))
        self.assertGreater(policy.progress["owner"].ticket, old)
        policy.now = 3
        policy.finish("a")
        self.assertNotIn("a", policy.completed)
        policy.refresh(Intent("owner", "b"))
        policy.dispatch()
        self.assertEqual(policy.admissions[-1]["key"], "b")
        self.assertIsNone(policy.progress["owner"].protected)

    def test_small_completion_does_not_erase_large_obligation(self):
        work = [Work("prep", "s", 0, 1, 1), Work("small", "s", 3, 1, 1, "prep"),
                Work("large", "s", 3, 2, 2, "prep")]
        policy = Policy(work, 1, 2, 1)
        policy.now = 1
        policy.refresh(Intent("large", "large"))
        ticket = policy.progress["large"].ticket
        policy.refresh(Intent("small", "small", priority=1))
        policy.dispatch()
        policy.now = 2
        policy.finish("prep")
        policy.dispatch()
        policy.now = 3
        policy.finish("small")
        self.assertEqual(policy.progress["large"].ticket, ticket)
        self.assertEqual(policy.progress["large"].bypasses, 1)
        self.assertNotIn("large", policy.completed)
        policy.dispatch()
        self.assertEqual(policy.admissions[-1]["key"], "large")

    def test_resource_reservation_drains_only_conflicting_new_admissions(self):
        work = [Work("old", "old", 3, 4, 100), Work("large", "large", 3, 8, 3),
                Work("first", "hi", 3, 4, 1), Work("conflict", "hi", 3, 4, 1),
                Work("harmless", "hi", 3, 2, 200)]
        policy = Policy(work, 2, 10, 1)
        policy.now = 1
        policy.refresh(Intent("old", "old"))
        policy.dispatch()
        policy.refresh(Intent("large", "large"))
        policy.refresh(Intent("first", "first", priority=1))
        policy.dispatch()
        self.assertIsNotNone(policy.progress["large"].protected)
        policy.now = 2
        policy.finish("first")
        policy.refresh(Intent("conflict", "conflict", priority=10))
        policy.refresh(Intent("harmless", "harmless", priority=9))
        policy.dispatch()
        self.assertEqual(policy.admissions[-1]["key"], "harmless")
        self.assertNotIn("conflict", policy.running)
        self.assertEqual(policy.progress["large"].bypasses, 1)
        self.assertEqual(policy.running["old"].finish, 101)  # no preemption
        policy.now = 101
        policy.finish("old")
        policy.dispatch()
        self.assertIn("large", policy.running)
        self.assertIn("harmless", policy.running)
        self.assertLessEqual(policy.peak_bytes, 10)

    def test_canceling_a_reserved_obligation_releases_its_protection(self):
        policy = Policy([Work("old", "o", 3, 4, 10), Work("large", "s", 3, 8, 1),
                         Work("first", "f", 3, 4, 1), Work("next", "n", 3, 4, 1)], 2, 10, 1)
        policy.now = 1
        policy.refresh(Intent("old", "old"))
        policy.dispatch()
        policy.refresh(Intent("large", "large"))
        policy.refresh(Intent("first", "first", priority=1))
        policy.dispatch()
        policy.now = 2
        policy.finish("first")
        policy.refresh(Intent("next", "next", priority=1))
        policy.dispatch()
        self.assertEqual(policy.reservation, "large")
        policy.cancel("large")
        policy.dispatch()
        self.assertIn("next", policy.running)

    def test_oversized_work_is_visible_and_never_blocks_feasible_work(self):
        work = [Work("too-large", "s", 0, 11, 1), Work("fits", "t", 3, 1, 1)]
        policy = replay(work, [arrival(1, "big", "too-large"), arrival(1, "small", "fits", priority=10)], 1, 10, 1)
        self.assertEqual(policy.completed, {"fits"})
        self.assertEqual(policy.progress["big"].bypasses, 0)
        policy.budget = 11
        policy.dispatch()
        self.assertIn("too-large", policy.running)

    def test_required_priority_and_speculation_never_override_protection(self):
        work = [Work("low", "s", 3, 1, 1), Work("first", "s", 3, 1, 1),
                Work("urgent", "s", 3, 1, 1), Work("spec", "s", 3, 1, 1)]
        events = [arrival(1, "low", "low"), arrival(1, "first", "first", priority=1),
                  arrival(1, "spec", "spec", required=False, priority=100, deadline_us=0),
                  arrival(2, "urgent", "urgent", priority=100, deadline_us=0)]
        policy = replay(work, events, 1, 1, 1)
        self.assertEqual([a["key"] for a in policy.admissions], ["first", "low", "urgent", "spec"])
        self.assertFalse(any(r["owner"] == "spec" for r in policy.retired))
        self.assertIsNone(policy.admissions[-1]["protection"])

    def test_modes_do_not_change_service_wide_progress(self):
        work, events = stream(16)
        expected = replay(work, events, 1, 1, 2).admissions
        for mode in ("deadline_first", "quality_first", "memory_first"):
            changed = [{**e, "intent": {**e["intent"], "mode": mode}} if e["action"] == "refresh" else e for e in events]
            self.assertEqual(replay(work, changed, 1, 1, 2).admissions, expected)

    def test_deterministic_replay_and_unprotected_native_rank_fixture(self):
        self.assertEqual(model_oracle(oracle_fixture()), ["epsilon", "delta", "gamma", "beta", "alpha", "eta", "zeta"])
        work, events = stream(16)
        one, two = (replay(work, events, 2, 2, 2) for _ in range(2))
        self.assertEqual(one.admissions, two.admissions)
        self.assertEqual(one.deliveries, two.deliveries)
        self.assertEqual(one.checkpoints, two.checkpoints)

    def test_invalid_inputs_and_dependencies_cannot_become_free_work(self):
        for bound in (0, -1, True):
            with self.assertRaises(ValueError):
                Policy([], 1, 1, bound)
        for work in ([Work("a", "s", 3, 1, 1, "missing")],
                     [Work("a", "s", 3, 1, 1, "b"), Work("b", "s", 0, 1, 1, "a")],
                     [Work("a", "s", 3, 1, -1)]):
            with self.assertRaises(ValueError):
                Policy(work, 1, 1, 1)
        with self.assertRaises(ValueError):
            replay([], [{"time": 1, "action": "unknown"}], 1, 1, 1)

    def test_protection_threshold_is_not_a_global_maximum_overtake_count(self):
        work = [Work("p", "s", 0, 1, 1), Work("i", "s", 1, 1, 1, "p"),
                Work("r", "s", 3, 1, 1, "i"), Work("younger", "s", 3, 1, 1), Work("high", "s", 3, 1, 1)]
        policy = replay(work, [arrival(1, "old", "r"), arrival(1, "young", "younger"),
                               arrival(1, "high", "high", priority=1)], 1, 1, 1)
        young = next(d for d in policy.deliveries if d["owner"] == "young")
        self.assertGreater(young["bypasses"], 1)  # finite earlier protected chain
        self.assertEqual([a["key"] for a in policy.admissions], ["high", "p", "i", "r", "younger"])


class FairnessEvidenceTests(unittest.TestCase):
    def test_committed_costs_are_available_without_ignored_reports(self):
        from pathlib import Path
        from evaluate_fairness import load_costs, scenarios
        rows, metadata = load_costs(Path(__file__).with_name("fairness_costs.tsv"))
        self.assertEqual(len(rows), 144)
        self.assertEqual({r["profile"] for r in rows}, {"debug", "release"})
        self.assertEqual({r["asset"] for r in rows}, {"cards_0", "cards_42", "yodau_bug", "inkscape_car", "inkscape_filters"})
        self.assertEqual(sum(r["inspection_worker_us"] == "not_needed" for r in rows), 54)
        self.assertTrue(all(r["raster_job"] == "unrecorded" for r in rows if r["evidence"].startswith("probe:")))
        self.assertEqual(sum(r["context"] == 2 for r in rows), 10)
        self.assertEqual(len(metadata["inputs"]), 2)
        for profile in ("debug", "release"):
            family = list(scenarios([r for r in rows if r["profile"] == profile], 0))
            self.assertEqual(len(family), 4)
            for _, work, events, workers, budget in family:
                policy = replay(work, events, workers, budget, 2)
                self.assertFalse(policy.progress)
                self.assertLessEqual(policy.peak_bytes, budget)
                self.assertTrue(all(i.target in policy.completed for i in policy.intents.values() if i.required))

    def test_live_source_hints_and_speculative_promotions_preserve_classes(self):
        policy = Policy([Work("a", "a", 0, 1, 1), Work("b", "b", 0, 1, 1),
                         Work("r", "a", 3, 1, 1, "a")], 1, 1, 2)
        policy.now = 1
        policy.refresh(Intent("spec", "r", required=False, priority=999, deadline_us=0))
        policy.refresh(Intent("ready", "a", priority=0))
        policy.refresh(Intent("other", "b", priority=1))
        candidates = policy.candidates()
        self.assertLess(policy._rank("b", candidates["b"]), policy._rank("a", candidates["a"]))
        ticket = policy.progress["ready"].ticket
        policy.refresh(Intent("ready", "a", priority=2))
        self.assertEqual(policy.progress["ready"].ticket, ticket)
        candidates = policy.candidates()
        self.assertLess(policy._rank("a", candidates["a"]), policy._rank("b", candidates["b"]))
        self.assertNotIn("spec", policy.progress)
        policy.refresh(Intent("spec", "r", required=True))
        self.assertEqual(policy.progress["spec"].bypasses, 0)
        promoted = policy.progress["spec"].ticket
        policy.refresh(Intent("spec", "r", required=False))
        self.assertNotIn("spec", policy.progress)
        policy.refresh(Intent("spec", "r", required=True))
        self.assertGreater(policy.progress["spec"].ticket, promoted)

    def test_running_required_work_never_accumulates_waiting_bypasses(self):
        policy = Policy([Work("p", "s", 0, 1, 10), Work("r", "s", 3, 1, 1, "p"),
                         Work("other", "t", 3, 1, 1)], 2, 2, 1)
        policy.now = 1
        policy.refresh(Intent("owner", "r"))
        policy.dispatch()
        policy.refresh(Intent("other", "other", priority=100))
        policy.dispatch()
        self.assertEqual(policy.progress["owner"].bypasses, 0)

    def test_conflicting_speculation_cannot_prolong_required_memory_starvation(self):
        policy = Policy([Work("old", "s", 3, 4, 10), Work("large", "s", 3, 8, 1),
                         Work("spec", "t", 3, 4, 1)], 2, 10, 2)
        policy.now = 1
        policy.refresh(Intent("old", "old"))
        policy.dispatch()
        policy.refresh(Intent("large", "large"))
        policy.refresh(Intent("spec", "spec", required=False, priority=999))
        policy.dispatch()
        self.assertNotIn("spec", policy.running)
        self.assertEqual(policy.progress["large"].bypasses, 0)
        self.assertIsNone(policy.progress["large"].protected)

    def test_hash_and_unknown_cost_evidence_are_rejected(self):
        import csv
        import io
        import json
        import tempfile
        from pathlib import Path
        from evaluate_fairness import digest, load_costs, HERE, PROJECT
        parent = PROJECT / ".ecosystem" / "benchmark-unit-tests"
        parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=parent) as temporary:
            path = Path(temporary) / "costs.tsv"
            path.write_bytes((HERE / "fairness_costs.tsv").read_bytes())
            path.with_suffix(".json").write_bytes((HERE / "fairness_costs.json").read_bytes())
            path.write_text(path.read_text() + "tampered")
            with self.assertRaisesRegex(ValueError, "hash"):
                load_costs(path)
            raw = list(csv.DictReader(io.StringIO((HERE / "fairness_costs.tsv").read_text()), delimiter="\t"))
            raw[0]["inspection_worker_us"] = "unknown"
            with path.open("w") as stream:
                writer = csv.DictWriter(stream, list(raw[0]), delimiter="\t", lineterminator="\n")
                writer.writeheader()
                writer.writerows(raw)
            metadata = json.loads(path.with_suffix(".json").read_text())
            metadata["tsv_sha256"] = digest(path)
            path.with_suffix(".json").write_text(json.dumps(metadata))
            with self.assertRaises(ValueError):
                load_costs(path)


if __name__ == "__main__":
    unittest.main()
