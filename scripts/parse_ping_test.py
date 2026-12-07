#!/usr/bin/env python3
import argparse
import os
import sys

from soiplib import ReportError
from soiplib.ping import find_ping_logs, parse_ping_log, rtt_stats
from soiplib.report import Report
from soiplib.term import BOLD, CYAN, DIM, GREEN, RED, YELLOW, Style, restore_tty


def parse_args():
    p = argparse.ArgumentParser(description="Parse and report ping packet loss results.")
    p.add_argument("--dir", required=True)
    p.add_argument("--count", type=int, required=True)
    p.add_argument("--interval", type=float, default=0.05)
    p.add_argument("--max-loss", type=float, default=float(os.environ.get("MAX_PACKET_LOSS", "5.0")))
    p.add_argument("--restore-tty", action="store_true", default=False)
    return p.parse_args()


def main():
    args = parse_args()
    c = Style()
    if args.restore_tty:
        restore_tty()

    try:
        results = [(size, parse_ping_log(path, args.count)) for size, path in find_ping_logs(args.dir)]
    except ReportError as e:
        print(f"{c('[ERROR]', BOLD, RED)} {e}")
        sys.exit(1)

    r = Report([8, 11, 9, 16, 10, 11, 9, 9], c)
    r.top()
    r.title("PING · ПОТЕРИ ПАКЕТОВ")
    r.split("down")
    r.header(("Размер", "Отправлено", "Принято", "Потери", "Макс.серия", "RTT avg", "RTT p95", "RTT max"))
    r.split("cross")

    failed = False
    for size, res in results:
        st = rtt_stats(res.rtts)
        color = GREEN if res.lost == 0 else (YELLOW if res.loss_pct <= args.max_loss else RED)
        failed |= res.loss_pct > args.max_loss
        r.row([
            (f"{size} B", (), "^"),
            (str(res.sent), (), ">"),
            (str(res.recv), (), ">"),
            (f"{res.lost} ({res.loss_pct:.1f}%)", (color,), ">"),
            (str(max(res.bursts) if res.bursts else 0), (), ">"),
            (f"{st['avg']:.2f} мс" if st else "-", (), ">"),
            (f"{st['p95']:.2f} мс" if st else "-", (), ">"),
            (f"{st['max']:.2f} мс" if st else "-", (), ">"),
        ])

    r.split("up")
    r.title("ДЕТАЛИ")
    r.full_sep()
    for size, res in results:
        st = rtt_stats(res.rtts)
        text = f"{size} B: серий потерь {len(res.bursts)}"
        if res.bursts:
            text += f" (длины: {', '.join(map(str, res.bursts[:8]))}{'…' if len(res.bursts) > 8 else ''})"
        r.line((text, ()))
        extra = f"  └─ перестановок {res.reordered}, дублей {res.dups}, unreachable {res.unreachable}"
        if st:
            extra += f", jitter {st['jitter']:.2f} мс, RTT min {st['min']:.2f} мс"
        r.line((extra, (DIM,)))
        if res.lost_seqs and res.lost <= 12:
            r.line((f"  └─ потеряны seq: {res.lost_seqs}", (DIM,)))
    r.line((f"Порог потерь: {args.max_loss:.1f}%", (DIM,)))
    r.bottom()
    r.render()

    if failed:
        print(f"{c('[FAIL]', BOLD, RED)} Потери пакетов выше порога {args.max_loss:.1f}%!")
        sys.exit(1)
    print(f"{c('[ OK ]', BOLD, GREEN)} Ping-тест пройден!")


if __name__ == "__main__":
    main()
