import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SIM = ROOT / 'build/scheduler_sim'


@unittest.skipUnless(SIM.is_file(), 'build scheduler_sim first')
class SchedulerSimulation(unittest.TestCase):
    def run_trace(self, rows, frames=1, valid=True, raw=True, metadata='', error='CSV line', warning=False):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / 'trace.csv'
            trace.write_text(metadata + 'timestamp_ns,rnti,sequence,udp_size\n' + rows, encoding='ascii')
            cmd = [SIM, '--trace', trace]
            if frames is not None:
                cmd.extend(['--frames', str(frames)])
            if raw:
                cmd.append('--raw')
            result = subprocess.run(cmd, cwd=ROOT,
                                    capture_output=True, text=True, timeout=10)
        if not valid:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual('[WARN]' in result.stderr, warning)
        return result.stdout

    def test_duration_and_activity(self):
        meta = '# name: test\n# duration_ns: 1500000\n# seed: 42\n# users: 1\n'
        rows = '0,1,0,2000\n'
        out = self.run_trace(rows, frames=None, metadata=meta)
        self.assertIn('frames=2 ', out)
        self.assertIn('active_frames=1 empty_frames=1 rb_util_active=0.27 ', out)
        self.assertIn('rb_util=0.135 ', out)
        self.run_trace(rows, frames=1, metadata=meta, valid=False, error='--frames')
        out = self.run_trace(rows, frames=4, metadata=meta, warning=True)
        self.assertIn('active_frames=1 empty_frames=3 ', out)
        self.run_trace('1500000,1,0,500', frames=4, metadata=meta, valid=False)
        self.run_trace(rows, frames=None, valid=False, error='--frames')

    def test_empty_and_invalid_metadata(self):
        out = self.run_trace('', frames=None, metadata='# duration_ns: 1000000\n', raw=False)
        self.assertIn('Активных кадров: 0', out)
        self.assertIn('Пустых кадров: 1', out)
        self.assertIn('Активные кадры', out)
        for value in ('0', '-1', '123x', '1\n# duration_ns: 2'):
            self.run_trace('', metadata=f'# duration_ns: {value}\n', valid=False)

    def test_readable_report(self):
        output = self.run_trace('0,1,0,2000\n0,2,0,1400\n', raw=False)
        for label in ('SCHED · ЭФФЕКТИВНОСТЬ', 'ИТОГО', '0.4600', 'TX QUEUE', 'RNTI', '[ OK ]'):
            self.assertIn(label, output)
        self.assertNotIn('\033', output)
        self.assertIn('27.00% (27)', output)
        self.assertIn('46.00% (46)', output)
        self.assertIn('27.200', output)
        self.assertIn('0.00% (0)', output)
        lines = [line for line in output.splitlines() if line.startswith(('│', '┌', '├', '└'))]
        self.assertEqual(len(set(map(len, lines))), 1)
        self.assertIn('N/A', self.run_trace('', raw=False))

    def test_frame_boundary_and_idle_tail(self):
        rows = '0,1,0,2000\n1000000,2,0,1400\n'
        self.run_trace(rows, valid=False)
        output = self.run_trace(rows, frames=4)
        self.assertIn('rb_util=0.115 ', output)
        self.assertIn('rnti=2 offered_ip=1 rejected_ip=0 scheduled_pdu=1 rb=19', output)

    def test_lookahead(self):
        rows = ''.join(f'0,1,{i},2000\n' for i in range(4))
        self.assertIn('rb_util=0.81 ', self.run_trace(rows))
        output = self.run_trace(rows + '0,2,0,1400\n')
        self.assertIn('rb_util=1 ', output)
        self.assertIn('pending_end=1 ', output)
        self.assertIn('rnti=2 offered_ip=1 rejected_ip=0 scheduled_pdu=1 rb=19', output)

    def test_atomic_fragment_rejection(self):
        rows = ''.join(f'0,1,{i},2000\n' for i in range(511))
        output = self.run_trace(rows + '0,2,0,9000\n')
        self.assertIn('offered_pdu=513 ', output)
        self.assertIn('rejected_ip=1 rejected_pdu=2 ', output)
        self.assertIn('rejected_udp_bytes=9000 ', output)
        report = self.run_trace(rows + '0,2,0,9000\n', raw=False)
        self.assertIn('0.20% (1) из 512 IP-пакетов', report)
        self.assertIn('В них PDU: 2', report)
        self.assertIn('100.00% (1)', report)

    def test_plan_delay_and_bypass(self):
        rows = ''.join(f'0,1,{i},2000\n' for i in range(4)) + '750000,1,4,1400\n'
        out = self.run_trace(rows)
        self.assertIn('queue_mean=5 queue_max=5 planned_ip=4 planned_udp_bytes=7400', out)
        self.assertIn('delay_mean_ms=0.8125 delay_p95_ms=1 delay_p99_ms=1 delay_max_ms=1', out)
        self.assertIn('delay_max_ms=2', self.run_trace(rows, frames=2))

    def test_fragment_completion(self):
        rows = '0,1,0,9000\n'
        self.assertIn('planned_ip=0 planned_udp_bytes=0', self.run_trace(rows))
        out = self.run_trace(rows, frames=2)
        self.assertIn('planned_ip=1 planned_udp_bytes=9000 planned_mbps=36', out)
        self.assertIn('delay_mean_ms=2', out)

    def test_bad_trace(self):
        for rows in ('0,0,0,500', '0,1,1,500', '0,1,0,500,', '0,1,0,65508',
                     '5,1,0,500\n4,1,1,500', '0,2,0,500\n0,1,0,500'):
            with self.subTest(rows=rows):
                self.run_trace(rows, valid=False)
