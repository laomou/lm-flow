import unittest

from repeat_benchmark import build_report, parse_sample


class RepeatBenchmarkTest(unittest.TestCase):
    def test_aggregates_median_mad_and_preserves_raw_samples(self):
        samples = [
            {"language": "cpp", "device": "GPU A", "software": False, "results": [
                {"name": "upload", "iterations": 10, "payload_bytes": 1024,
                 "packets_per_second": 100.0, "nanoseconds_per_packet": 10.0},
            ]},
            {"language": "cpp", "device": "GPU A", "software": False, "results": [
                {"name": "upload", "iterations": 10, "payload_bytes": 1024,
                 "packets_per_second": 110.0, "nanoseconds_per_packet": 9.0},
            ]},
            {"language": "cpp", "device": "GPU A", "software": False, "results": [
                {"name": "upload", "iterations": 10, "payload_bytes": 1024,
                 "packets_per_second": 90.0, "nanoseconds_per_packet": 11.0},
            ]},
        ]
        report = build_report(samples, ["bench", "--json"], 1, {"machine": "test"})
        result = report["results"][0]
        self.assertEqual(result["packets_per_second"], 100.0)
        self.assertEqual(result["nanoseconds_per_packet"], 10.0)
        self.assertEqual(result["dispersion"]["packets_per_second"]["median_absolute_deviation"], 10.0)
        self.assertEqual(len(result["raw_samples"]), 3)
        self.assertEqual(report["metadata"]["sample_runs"][0]["device"], "GPU A")
        self.assertEqual(report["metadata"]["sample_count"], 3)

    def test_rejects_non_json_output(self):
        with self.assertRaises(ValueError):
            parse_sample("not json", 1)

    def test_rejects_result_set_drift(self):
        samples = [
            {"language": "cpp", "results": [{"name": "a", "packets_per_second": 1.0}]},
            {"language": "cpp", "results": [{"name": "b", "packets_per_second": 1.0}]},
        ]
        with self.assertRaisesRegex(ValueError, "names changed"):
            build_report(samples, ["bench"], 0, {})


if __name__ == "__main__":
    unittest.main()
