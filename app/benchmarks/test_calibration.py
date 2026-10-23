"""Deterministic offline model and held-out evidence tests; no Qt mocks."""

import copy
import json
from pathlib import Path
import unittest

import calibrate_svg as calibration


def cost(edge, duration, element="face", context=1):
    return {"source": "immutable", "element": element, "configuration": "static-qt",
            "render_options": "", "qt_renderer_options": 1, "context": context, "physical_width": edge,
            "physical_height": edge * 2, "raster_us": duration, "outcome": 0,
            "job_id": 1, "operation": 3}


class CalibrationTests(unittest.TestCase):
    def test_retained_plan_records_the_explicit_experiment_inventory(self):
        plan = json.loads(Path(__file__).with_name("calibration_plan.json").read_text())
        calibration.validate_plan(plan)
        self.assertEqual((len(plan["elements"]), len(plan["training_elements"]), len(plan["mixed_elements"])), (52, 16, 12))
        self.assertEqual(len(set(plan["elements"]) - set(plan["training_elements"])), 36)

    def test_prior_requires_actual_geometry_and_matching_identity(self):
        prior = [cost(10, 2), cost(10, 4)]
        self.assertEqual(calibration.raster_prediction(prior, cost(10, 0), "prior"), 3)
        for change in ({"source": "other"}, {"element": "unseen"}, {"context": 2},
                       {"render_options": "viewport"}, {"configuration": "different"}, {"physical_width": 11},
                       {"qt_renderer_options": None}, {"qt_renderer_options": 2}, {"context": 0}):
            with self.subTest(change=change):
                self.assertIsNone(calibration.raster_prediction(prior, {**cost(10, 0), **change}, "prior"))

    def test_interpolation_and_nonnegative_area_fit_stay_in_sample_envelope(self):
        prior = [cost(edge, 5 + 2 * edge**2) for edge in (10, 20, 30)]
        target = cost(15, 0)
        for method in ("interpolation", "area"):
            self.assertAlmostEqual(calibration.raster_prediction(prior, target, method), 455)
            self.assertIsNone(calibration.raster_prediction(prior, cost(40, 0), method))
            self.assertIsNone(calibration.raster_prediction(prior, cost(5, 0), method))
            self.assertIsNone(calibration.raster_prediction(prior, cost(15, 0, "unseen"), method))
        self.assertIsNone(calibration.raster_prediction(prior[:2], target, "area"))
        self.assertGreaterEqual(calibration.raster_prediction([cost(10, 10), cost(20, 9), cost(30, 8)], target, "area"), 0)

    def test_bad_or_failed_observations_do_not_become_free_predictions(self):
        prior = [cost(10, None), cost(10, float("nan")), {**cost(10, 3), "outcome": 1}]
        self.assertIsNone(calibration.raster_prediction(prior, cost(10, 0), "prior"))
        self.assertEqual(calibration.raster_prediction([cost(10, 0)], cost(10, 0), "prior"), 0)

    def test_underprediction_and_zero_costs_are_not_hidden(self):
        result = calibration.error_summary([(5, 10), (20, 10), (0, 0), (0, 10)], 2)
        self.assertEqual((result["predicted"], result["unknown"], result["underpredicted"]), (4, 2, 2))
        self.assertEqual(result["underprediction_us"]["max"], 10)
        self.assertEqual(result["zero_actual"], 1)
        self.assertEqual(result["zero_prediction"], 2)

    def test_reused_pixels_and_missing_selections_cannot_validate_raster_cost(self):
        plan = {"elements": ["face"], "edges": [10]}
        sample = {"element": "face", "edge": 10, "new_raster": True, "raster": cost(10, 3),
                  "actual": [10, 20], "latency_us": 5}
        valid = {"samples": [sample], "cpu_us": 10, "counters": {"failed_jobs": 0}}
        calibration.validate_calibration(valid, plan)
        for mutation in ("reuse", "missing", "geometry", "identity"):
            invalid = copy.deepcopy(valid)
            if mutation == "reuse":
                invalid["samples"][0]["new_raster"] = False
            elif mutation == "missing":
                invalid["samples"] = []
            elif mutation == "geometry":
                invalid["samples"][0]["actual"] = [11, 20]
            else:
                invalid["samples"][0]["raster"]["element"] = "other"
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                calibration.validate_calibration(invalid, plan)
        duplicate = copy.deepcopy(valid)
        duplicate["samples"].append({**sample, "edge": 20, "actual": [20, 40], "raster": cost(20, 5)})
        with self.assertRaises(ValueError):
            calibration.validate_calibration(duplicate, {"elements": ["face"], "edges": [10, 20]})

    def test_training_is_distinct_and_unseen_element_remains_unknown(self):
        training = {"profile": "debug", "asset": "cards", "mode": "profile",
                    "result": {"profile": {"points": [{"element": "face", "raster": cost(10, 3)}]}}}
        held = {"profile": "debug", "asset": "cards", "mode": "calibration",
                "result": {"samples": [{"element": "unseen", "raster": cost(10, 4, "unseen"), "latency_us": 5}]}}
        rows = calibration.analyze([training, held])
        self.assertEqual(len(rows), 3)
        self.assertTrue(all(row["raster"]["unknown"] == 1 for row in rows))
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            calibration.analyze([training, training, held])
        with self.assertRaisesRegex(ValueError, "independent"):
            calibration.analyze([held])

    def test_explicit_plan_rejects_unknown_inventory_and_missing_bounds(self):
        plan = {"elements": ["face", "other"], "training_elements": ["face"],
                "mixed_elements": ["other"], "edges": [10, 20], "training_edges": [10, 20],
                "mixed_edges": [10], "workers": 2, "batches": 1, "background_edge": 20, "window_us": 0}
        calibration.validate_plan(plan)
        for field, value in (("window_us", None), ("training_elements", ["unknown"]),
                             ("edges", [20, 10]), ("elements", ["face"] * 61)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                calibration.validate_plan({**plan, field: value})

    def test_stage_accounting_deduplicates_shared_preparation_and_inspection(self):
        prep = {**cost(0, 0, "", 2), "operation": 0, "job_id": 1,
                "worker_elapsed_us": 10, "renderer_load_us": 8}
        inspection = {**cost(0, 0), "operation": 1, "job_id": 2, "inspection_us": 2}
        raster = {**cost(10, 3), "operation": 3, "job_id": 3}
        point = {"element": "face", "inspection": inspection, "raster": raster}
        training = {"profile": "debug", "asset": "cards", "mode": "profile",
                    "result": {"profile": {"preparation": prep, "points": [point, point]}}}
        sample = {"element": "face", "preparation": {**prep, "worker_elapsed_us": 20},
                  "inspection": inspection, "raster": raster}
        held = {"profile": "debug", "asset": "cards", "mode": "calibration",
                "result": {"samples": [sample, sample]}}
        rows = {row["stage"]: row for row in calibration.stage_analysis([training, held])}
        self.assertEqual(rows["preparation_worker"]["actual_us"]["n"], 1)
        self.assertEqual(rows["inspection"]["actual_us"]["n"], 1)
        self.assertEqual(rows["context_load"]["accuracy"]["predicted"], 1)
        self.assertEqual(rows["preparation_worker"]["accuracy"]["actual_over_prediction"]["max"], 2)


if __name__ == "__main__":
    unittest.main()
