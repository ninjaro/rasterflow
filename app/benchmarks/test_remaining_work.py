"""Remaining-stage receipt validation uses facts, not latency thresholds."""

import copy
import unittest

import calibrate_svg as calibration


def sample():
    cost = {"source": "content", "element": "face", "render_options": "",
            "configuration": "static", "qt_renderer_options": 1, "context": 1,
            "outcome": 0, "operation": 3, "physical_width": 10, "physical_height": 20}

    def stage(state, wait="not_needed"):
        return {"state": state, "wait": wait, "constraint": 0, "job_id": None,
                "context_loading": "unknown" if state in ("pending", "blocked", "in_flight") else "not_needed",
                "actual": None, "evidence": None}

    ready = {"source": "content", "element": "face", "render_options": "", "revision": 1,
             "preparation": stage("complete"), "inspection": stage("complete"),
             "raster": {**stage("satisfied_from_cache"), "actual": [10, 20],
                        "evidence": {"kind": "observed_conditional_uncalibrated", "cost": cost}}}
    arrival = {**copy.deepcopy(ready), "raster": stage("pending", "unknown")}
    return {"element": "face", "actual": [10, 20], "raster": cost,
            "remaining_arrival": arrival, "remaining_ready": ready, "remaining_active": []}


class RemainingWorkTests(unittest.TestCase):
    def test_matching_cost_is_historical_and_future_context_stays_unknown(self):
        value = sample()
        calibration.validate_remaining(value)
        active = copy.deepcopy(value["remaining_arrival"])
        active["raster"].update(state="in_flight", job_id=2, actual=[10, 20],
                                evidence=copy.deepcopy(value["remaining_ready"]["raster"]["evidence"]))
        # The historical observation's worker context is conditional, not the
        # unknown executing worker's state. It need not match the new result.
        value["raster"]["context"] = 2
        value["remaining_active"] = [active]
        calibration.validate_remaining(value)

    def test_unproven_context_wait_geometry_and_revision_are_rejected(self):
        for mutation in ("context", "wait", "geometry", "revision", "source", "label", "bounded", "finish", "job", "constraint"):
            value = sample()
            stage = value["remaining_arrival"]["raster"]
            if mutation == "context":
                stage["context_loading"] = "complete"
            elif mutation == "wait":
                stage["wait"] = "not_needed"
            elif mutation == "geometry":
                value["remaining_ready"]["raster"]["evidence"]["cost"]["physical_width"] = 11
            elif mutation == "revision":
                value["remaining_arrival"]["revision"] = 2
            elif mutation == "source":
                value["remaining_arrival"]["source"] = "retired"
            elif mutation == "label":
                value["remaining_ready"]["raster"]["evidence"]["kind"] = "prediction"
            elif mutation == "bounded":
                value["remaining_active"] = [value["remaining_ready"]] * 4
            elif mutation == "finish":
                value["remaining_arrival"]["finish_us"] = 0
            elif mutation == "job":
                stage["job_id"] = 2
            else:
                stage["constraint"] = 1
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                calibration.validate_remaining(value)

    def test_capture_is_opt_in_and_cannot_change_the_experiment_policy(self):
        import json
        from pathlib import Path

        plan = json.loads(Path(__file__).with_name("calibration_plan.json").read_text())
        self.assertNotIn("capture_remaining_work", plan)
        calibration.validate_plan({**plan, "capture_remaining_work": True})
        focused = json.loads(Path(__file__).with_name("remaining_work_plan.json").read_text())
        calibration.validate_plan(focused)
        self.assertTrue(focused["capture_remaining_work"])
        self.assertEqual(len(focused["elements"]), 6)
        with self.assertRaisesRegex(ValueError, "boolean"):
            calibration.validate_plan({**plan, "capture_remaining_work": "true"})


if __name__ == "__main__":
    unittest.main()
