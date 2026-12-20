import csv
import io
import unittest
from contextlib import redirect_stdout
from pathlib import Path

import yaml

from simulation.traffic_generator import Loader, events, generate, parse


def scenario(name):
    path = Path(__file__).resolve().parents[1] / 'scenarios' / (name + '.yaml')
    return yaml.load(path.read_text(encoding='utf-8'), Loader=Loader)


class TrafficTests(unittest.TestCase):
    def test_cbr_no_drift(self):
        rows = list(events(*parse(scenario('fixed_2000'), 1)))
        self.assertEqual(len(rows), 3750)
        for i, row in enumerate(rows):
            self.assertEqual(row, (i * 800000 // 3, 1, i, 2000))

    def test_pattern_pps(self):
        rows = list(events(*parse(scenario('mixed_pattern'), 0.004)))
        self.assertEqual([r[3] for r in rows], ([2000] * 6 + [1400] * 2) * 2)
        self.assertEqual([r[0] for r in rows], list(range(0, 4000000, 250000)))

    def test_weighted_replay_and_independence(self):
        cfg = scenario('mixed_random')
        rows = list(events(*parse(cfg, 5)))
        self.assertAlmostEqual(sum(r[3] == 2000 for r in rows) / len(rows), 0.75, delta=0.02)
        self.assertEqual(rows, list(events(*parse(cfg, 5))))
        self.assertNotEqual(rows, list(events(*parse(cfg, 5, seed=43))))
        cfg['users'].insert(0, dict(cfg['users'][0], rnti=2))
        self.assertEqual(rows, [r for r in events(*parse(cfg, 5)) if r[1] == 1])

    def test_multi_csv(self):
        out = io.StringIO()
        with redirect_stdout(io.StringIO()):
            generate(out, *parse(scenario('multi_user'), 0.01))
        lines = out.getvalue().splitlines()
        self.assertIn('# duration_ns: 10000000', lines)
        reader = csv.reader(line for line in lines if not line.startswith('#'))
        self.assertEqual(next(reader), ['timestamp_ns', 'rnti', 'sequence', 'udp_size'])
        rows = [tuple(map(int, row)) for row in reader]
        self.assertEqual(rows, sorted(rows))
        self.assertLess(rows[-1][0], 10000000)
        for user in range(1, 5):
            stream = [r for r in rows if r[1] == user]
            self.assertEqual(stream[0][0], (user - 1) * 100000)
            self.assertEqual([r[2] for r in stream], list(range(len(stream))))

    def test_ties(self):
        cfg = scenario('fixed_2000')
        cfg['users'].insert(0, dict(cfg['users'][0], rnti=2))
        self.assertEqual([r[1] for r in events(*parse(cfg, 0.0005))], [1, 2, 1, 2])

    def test_invalid_user(self):
        for change in (dict(rnti=0), dict(rnti=65535), dict(rnti=True), dict(typo=1),
                       dict(traffic={'type': 'cbr', 'bitrate_mbps': 0}),
                       dict(packet_size={'type': 'fixed', 'size': 65508}),
                       dict(packet_size={'type': 'pattern', 'sizes': []})):
            cfg = scenario('fixed_2000')
            cfg['users'][0].update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                parse(cfg)

    def test_duplicate_user(self):
        cfg = scenario('fixed_2000')
        cfg['users'] *= 2
        with self.assertRaises(ValueError):
            parse(cfg)

    def test_duplicate_yaml_key(self):
        with self.assertRaises(ValueError):
            yaml.load('seed: 1\nseed: 2', Loader=Loader)
