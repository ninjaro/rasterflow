"""Pure reference/evidence checks; real native probes run explicitly in check_bypass."""
import unittest

import check_bypass
from fairness_model import Intent, Policy


class BypassEvidenceTests(unittest.TestCase):
    def test_model_examples_are_deterministic_and_admission_based(self):
        expected = {"workers": [1, 1, 2], "memory": list(range(1, 17)), "chain": [1, 2, 3]}
        self.assertEqual(check_bypass.model_examples(), expected)
        self.assertEqual(check_bypass.model_examples(), expected)

    def test_native_evidence_is_complete(self):
        text = "\n".join(k + " " + " ".join(map(str, v)) for k, v in check_bypass.model_examples().items())
        self.assertEqual(check_bypass.parse_examples(text), check_bypass.model_examples())

    def test_missing_duplicate_and_invalid_evidence_is_rejected(self):
        for text in ("", "workers 1 1 2", "workers 1 1 2\nworkers 1 1 2", "unknown 1",
                     "workers -1 1 2", "workers 1 1 18446744073709551616", "workers nan 1 2"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                check_bypass.parse_examples(text)

    def test_model_holds_speculation_where_core_only_observes_it(self):
        policy = Policy([check_bypass.work(k, size) for k, size in
                         (("a", 62500), ("b", 62500), ("large", 141376), ("next", 62500))],
                        2, 141376, None)
        policy.refresh(Intent("one", "a", required=False))
        policy.refresh(Intent("two", "b", required=False))
        policy.dispatch()
        policy.refresh(Intent("waiting", "large"))
        policy.finish("a")
        policy.refresh(Intent("one", "next", required=False))
        before = len(policy.admissions)
        policy.dispatch()
        self.assertEqual(len(policy.admissions), before)
        self.assertEqual(policy.progress["waiting"].bypasses, 0)


if __name__ == "__main__":
    unittest.main()
