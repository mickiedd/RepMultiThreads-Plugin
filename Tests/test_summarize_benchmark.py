"""Run with python -B -m unittest discover -s Tests from the repository root."""

import contextlib
import csv
import io
import json
import tempfile
import unittest
from pathlib import Path

if __package__:
    from . import SummarizeBenchmark as benchmark
else:
    import SummarizeBenchmark as benchmark


class BenchmarkFrameTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.config = dict(Modes=["Native"], Pairs=1, Hz=10, Seconds=2, Clients=2,
                           Loads="20", Repeats=1, ClientFPS=True)

    def capture(self, rates=(60, 50), pair=1, elapsed=2.0, client=None, server=None):
        folder = self.root / f"Native-{pair}"
        folder.mkdir(exist_ok=True)
        (folder / "pass.flag").touch()
        self.config.update(Pairs=pair, Clients=len(rates))
        phase = dict(mode="Native", phase=1, actors=20, hz=10, updates=400, events=20)

        def write(name, values):
            with (folder / f"{name}.csv").open("w", newline="", encoding="utf-8") as out:
                writer = csv.DictWriter(out, fieldnames=list(phase) + list(values))
                writer.writeheader()
                writer.writerow({**phase, **values})

        sender = dict.fromkeys(benchmark.SERVER, 1)
        sender.update(echoes=20 * len(rates), secondary_bytes=0, secondary_packets=0,
                      frames=60, elapsed_s=elapsed, fps=round(60 / elapsed, 6))
        sender.update(server or {})
        write("server", sender)
        for index, rate in enumerate(rates, 1):
            peer = dict.fromkeys(benchmark.CLIENT_LATENCY, 1)
            peer.update(observed=400, rpcs=20)
            if rate is not None:
                peer.update(elapsed_s=elapsed, frames=round(rate * elapsed), fps=rate)
            if index == 1:
                peer.update(client or {})
            write(f"client{index}", peer)

    def test_process_cycles_per_frame(self):
        self.capture(server=dict(process_mcycles_s=900))
        self.publish()
        with (self.root / "runs.csv").open() as handle:
            self.assertEqual(float(next(csv.DictReader(handle))["process_mcycles_frame"]), 30)

    def publish(self):
        (self.root / "system.json").write_text(json.dumps(self.config), encoding="utf-8-sig")
        with contextlib.redirect_stdout(io.StringIO()):
            benchmark.main(self.root)

    def rows(self, name):
        with (self.root / name).open(newline="", encoding="utf-8") as source:
            return list(csv.DictReader(source))

    def rejected(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.publish()
        for name in ("summary.csv", "runs.csv", "report.md"):
            self.assertFalse((self.root / name).exists())

    def test_equal_weight_for_all_client_windows(self):
        self.capture([20] + [60] * 19)
        self.capture([50] * 20, pair=2, elapsed=2.04)
        self.capture([60] * 20, pair=3)
        self.publish()
        runs = self.rows("runs.csv")
        self.assertEqual([float(r["client_fps_mean"]) for r in runs], [58, 50, 60])
        self.assertEqual([float(r["client_fps_min"]) for r in runs], [20, 50, 60])
        summary, = self.rows("summary.csv")
        self.assertEqual(float(summary["client_fps_mean"]), 56)
        self.assertEqual(float(summary["client_fps_min"]), 20)
        self.assertEqual(int(summary["client_frames"]), 6760)
        self.assertEqual(float(summary["fps"]), 30)
        self.assertIn("Mean client FPS", (self.root / "report.md").read_text(encoding="utf-8"))

    def test_uncapped_sixty_clients_twenty_active_actors(self):
        self.config["Uncapped"] = True
        self.capture([80] * 60)
        folder = self.root / "Native-1"
        marker = "RMT_BENCH_CONFIG mode=Native maxfps=0.0 uncapped=1 effective=0.0 netrate=0\n"
        for peer in ["server"] + [f"client{i}" for i in range(1, 61)]:
            (folder / f"{peer}.log").write_text(marker, encoding="utf-8")
        for peer, valid, invalid in [("server", "netrate=0", "netrate=1"),
                                     ("client60", "effective=0.0", "effective=60.0")]:
            log = folder / f"{peer}.log"
            log.write_text(marker.replace(valid, invalid), encoding="utf-8")
            self.rejected("missing uncapped runtime settings")
            log.write_text(marker, encoding="utf-8")
        self.capture([80] * 60, server={"echoes": 1199})
        self.rejected("expected 1200 echoes")
        self.capture([80] * 60)
        self.publish()
        row, = self.rows("summary.csv")
        self.assertEqual(int(row["stamp_offered"]), 20 * 20 * 60)
        self.assertEqual(int(row["echoes"]), 20 * 60)
        self.assertEqual(float(row["client_fps_mean"]), 80)
        details = (self.root / "report.md").read_text(encoding="utf-8")
        self.assertIn("20 active + 40 idle", details)
        self.assertIn("frame rates were uncapped", details)

    def test_drain_requires_matching_echo_counts(self):
        self.capture([60] * 5)
        log = self.root / "Native-1" / "server.log"
        marker = "RMT_BENCH_DRAIN phase=1 timed_echoes=96 expected=100 drain_ms=23.5\n"
        for old, new in [("96", "101"), ("100", "99"), ("23.5", "nan")]:
            log.write_text(marker.replace(old, new), encoding="utf-8")
            self.rejected("invalid drain measurements")
        log.write_text(marker, encoding="utf-8")
        self.publish()
        row, = self.rows("runs.csv")
        self.assertEqual(int(row["timed_echoes"]), 96)
        self.assertEqual(float(row["drain_ms"]), 23.5)

    def test_invalid_frame_measurements(self):
        for peer in ("client", "server"):
            for delta, reason in [({"fps": "nan"}, "invalid fps"),
                                  ({"frames": "1.5"}, "invalid frames"),
                                  ({"elapsed_s": 0}, "missing frame measurements"),
                                  ({"fps": 42}, "fps disagrees")]:
                with self.subTest(peer=peer, delta=delta):
                    self.capture(**{peer: delta})
                    self.rejected(reason)

    def test_incomplete_or_different_window(self):
        self.capture((None, None))
        self.rejected("missing")
        del self.config["ClientFPS"]
        self.capture((None, 50), client={"fps": 60})
        self.rejected("missing")
        self.capture((None, 50))
        self.rejected("missing or mismatched server timing window")
        self.capture(client={"elapsed_s": 2.1, "frames": 126})
        self.rejected("mismatched server timing window")

    def test_mixed_runs_rejected(self):
        del self.config["ClientFPS"]
        self.capture()
        self.capture((None, None), pair=2)
        self.rejected("Missing client frame measurements in some runs")

    def test_legacy_capture_leaves_client_metrics_blank(self):
        del self.config["ClientFPS"]
        self.capture((None, None))
        self.publish()
        for name in ("runs.csv", "summary.csv"):
            row, = self.rows(name)
            for key in ("client_frames", "client_fps_mean", "client_fps_min"):
                self.assertEqual(row[key], "")
        self.assertNotIn("Mean client FPS", (self.root / "report.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
