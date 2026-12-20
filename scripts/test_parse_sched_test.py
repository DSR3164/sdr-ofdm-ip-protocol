import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SCRIPT = Path(__file__).with_name('parse_sched_test.py')


def window(start=0, **changes):
    row = dict(start_ns=start, end_ns=start + 10, frames=1, empty=0, full=1,
               backlog=0, underfilled=0, rb_total=2, rb_allocated=2, re_total=10,
               re_allocated=10, backlog_rb_total=0, backlog_rb_allocated=0,
               payload_bits=16, allocated_bits=20, dequeued=1, scheduled_data=1,
               scheduled_control=0, defer_events=0, dropped=0, pending_begin=0,
               pending_end=0, pending_max=0, pending_sum=0, schedule_sum_ns=40,
               schedule_max_ns=40, latency_sum_ns=0, latency_max_ns=0, latency_samples=0)
    row.update(changes)
    return '[A] info:SCHED_STATS ' + ' '.join(f'{k}={v}' for k, v in row.items()) + '\n'


class SchedulerTest(unittest.TestCase):
    def run_cli(self, log, *args):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'node.log'
            path.write_text(log, encoding='utf-8')
            return subprocess.run([sys.executable, SCRIPT, '--log-a', path, *args],
                                  capture_output=True, text=True, timeout=5, env={**os.environ, 'NO_COLOR': '1'})

    def test_summary(self):
        log = 'noise\n' + window(dequeued=3, pending_end=2, pending_max=2, pending_sum=2,
                                 backlog=1, backlog_rb_total=2, backlog_rb_allocated=2,
                                 defer_events=2, latency_samples=1, latency_sum_ns=90, latency_max_ns=90)
        log += window(10, pending_begin=2, dequeued=1, scheduled_control=1, dropped=1,
                      frames=3, empty=1, full=0, rb_total=6, rb_allocated=2,
                      schedule_sum_ns=60, schedule_max_ns=30, latency_samples=2,
                      latency_sum_ns=60, latency_max_ns=40)
        result = self.run_cli(log)
        self.assertEqual(result.returncode, 0, result.stderr)
        table = [line for line in result.stdout.splitlines() if line.startswith(('┌', '│', '├', '└'))]
        self.assertEqual(len(set(map(len, table))), 1)
        summary = next(line for line in table if 'ИТОГО' in line)
        for value in ['0.5000', '0.025 мкс', '0.050 мкс']:
            self.assertIn(value, summary)
        for text in ['Окон: 2', 'Доля padding: 0.2000', '0.040 мкс', '0.090 мкс', 'в среднем 0.50 PDU', 'Максимум: 2 PDU',
                     'CTRL: 1', 'Отброшено планировщиком: 1', 'Событий переноса: 2', '[ OK ]']:
            self.assertIn(text, result.stdout)

    def test_whole_windows(self):
        log = ''.join(window(i) for i in range(0, 40, 10))
        for start, end in [('1', '39'), ('10', '30')]:
            result = self.run_cli(log, '--start-ns', start, '--end-ns', end)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('Окон: 2', result.stdout)
            self.assertIn('Занято RB в кадрах с ожидающими PDU: N/A', result.stdout)
            self.assertIn('Ожидание max: N/A', result.stdout)

    def test_fill_coefficient(self):
        for bits, capacity, expected in [(248672215, 250558776, '0.9925'), (20, 20, '1.0000'), (0, 0, 'N/A')]:
            result = self.run_cli(window(payload_bits=bits, allocated_bits=capacity))
            summary = next(line for line in result.stdout.splitlines() if 'ИТОГО' in line)
            self.assertEqual(summary.split('│')[4].strip(), expected)
        self.assertNotEqual(self.run_cli(window(payload_bits=21)).returncode, 0)

    def test_independent_windows(self):
        log = window(dequeued=3, pending_end=2, schedule_sum_ns=1000)
        log += window(10, pending_begin=2, pending_end=4, dequeued=3, schedule_sum_ns=2000)
        result = self.run_cli(log)
        rows = [line.split('│') for line in result.stdout.splitlines() if '0.0–' in line]
        self.assertEqual([(r[6].strip(), r[7].strip()) for r in rows], [('2', '1.000 мкс'), ('4', '2.000 мкс')])
        self.assertIn('Изменение: +4 PDU', result.stdout)

    def test_queue_windows(self):
        log = ''.join(window(i * 10, txq_rejected_pdu=2 * i, txq_rejected_ip=i,
                             txq_depth=30 + i, txq_limit=512) for i in range(5))
        result = self.run_cli(log, '--start-ns', '20', '--end-ns', '40')
        self.assertEqual(result.returncode, 0, result.stderr)
        for text in ['TX QUEUE', 'Отклонено PDU: 10', 'Отклонено IP-пакетов: 5',
                     'Глубина на конец выборки: 33 PDU', 'Лимит обычной очереди: 512 PDU']:
            self.assertIn(text, result.stdout)
        self.assertIn('нет полных данных TxQueue', self.run_cli(window()).stdout)
        self.assertNotEqual(self.run_cli(window(txq_depth=12)).returncode, 0)

    def test_invalid_ranges(self):
        for args in [('--start-ns', '0'), ('--end-ns', '10'), ('--start-ns', '1', '--end-ns', '1'),
                     ('--start-ns', '1', '--end-ns', '9')]:
            with self.subTest(args=args):
                self.assertNotEqual(self.run_cli(window(), *args).returncode, 0)

    def test_errors(self):
        for log, message in [('noise', 'нет целых окон'), (window(frames=0), 'нет кадров'),
                             (window(dequeued=0, scheduled_data=0), 'нет нагрузки'),
                             (window() + window(20), 'пропуск'), (window() * 2, 'перекрытие'),
                             (window(dequeued=2) + window(dequeued=0), 'баланс PDU'),
                             (window() + window(10, pending_begin=1, dequeued=0), 'между окнами'),
                             (window(frames='bad'), 'неверное'), ('SCHED_STATS frames=1', 'нет полей')]:
            with self.subTest(message=message):
                result = self.run_cli(log)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)


if __name__ == '__main__':
    unittest.main()
