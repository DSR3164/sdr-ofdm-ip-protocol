#!/usr/bin/env python3
import argparse
import json
import os
import sys

from soiplib import ReportError
from soiplib.dsplog import parse_dsp_telemetry
from soiplib.iperf import load_iperf_json, summarize
from soiplib.report import Report
from soiplib.term import BOLD, CYAN, DIM, GREEN, RED, YELLOW, Style, restore_tty


def parse_args():
    p = argparse.ArgumentParser(description="Parse and report TCP/UDP SDR speed test results.")
    p.add_argument("--json", default=os.environ.get("JSON_OUT", "/tmp/iperf_client_ci.json"))
    p.add_argument("--proto", choices=["auto", "tcp", "udp"], default="auto",
                   help="Force protocol or detect automatically from JSON")
    p.add_argument("--log-b", default=os.environ.get("LOG_B", ""))
    p.add_argument("--dsp-telemetry", dest="dsp_telemetry", action="store_true", default=None)
    p.add_argument("--no-dsp-telemetry", dest="dsp_telemetry", action="store_false")
    p.add_argument("--min-speed", type=float, default=float(os.environ.get("MIN_SPEED_MBPS", "9.5")))
    p.add_argument("--max-loss", type=float, default=float(os.environ.get("MAX_PACKET_LOSS", "45.0")))
    p.add_argument("--channel-cap", type=float, default=float(os.environ.get("MAX_PHYSICAL_MBPS", "12.0")))
    p.add_argument("--target-bitrate",
                   default=os.environ.get("TARGET_BITRATE", os.environ.get("TEST_BITRATE", "12M")))
    p.add_argument("--restore-tty", action="store_true", default=False)
    return p.parse_args()


def detect_protocol(raw_data: dict, forced: str) -> str:
    if forced != "auto":
        return forced.upper()
    proto = raw_data.get("start", {}).get("test_start", {}).get("protocol")
    if proto:
        return str(proto).upper()
    proto = raw_data.get("protocol") or raw_data.get("config", {}).get("protocol")
    if proto:
        return str(proto).upper()
    intervals = raw_data.get("intervals", [])
    if intervals:
        first_sum = intervals[0].get("sum", intervals[0])
        if "jitter_ms" in first_sum or "lost_packets" in first_sum:
            return "UDP"
    return "TCP"


def main():
    args = parse_args()
    c = Style()
    if args.restore_tty:
        restore_tty()

    collect = args.dsp_telemetry if args.dsp_telemetry is not None else bool(args.log_b)
    dsp = parse_dsp_telemetry(args.log_b) if collect else {}

    try:
        raw_json = load_iperf_json(args.json)
        proto = detect_protocol(raw_json, args.proto)
        s = summarize(raw_json, args.target_bitrate)
    except (OSError, json.JSONDecodeError, ReportError) as e:
        print(f"{c('[ERROR]', BOLD, RED)} {e}")
        sys.exit(1)

    is_udp = proto == "UDP"

    if is_udp:
        r = Report([13, 10, 14, 10, 30], c)
        r.top()
        r.title("UDP · РЕЗУЛЬТАТЫ ТЕСТА")
        r.split("down")
        r.header(("Интервал", "Принято", "Скорость RX", "Jitter", "Потери (PL)"))
        r.split("cross")

        for it in s.intervals:
            x = it.get("sum", it)
            omitted = x.get("omitted", False)
            lost = x.get("lost_packets", 0)
            tot = x.get("packets", 0)
            pct = x.get("lost_percent", 0.0)
            dim = (DIM,) if omitted else ()
            pl = f"{lost}/{tot} ({pct:.1f}%)" + (" [прогрев]" if omitted else "")
            pl_codes = (DIM,) if omitted else ((GREEN,) if lost == 0 else (YELLOW,))
            r.row([
                (f"{x.get('start', 0.0):4.1f}–{x.get('end', 0.0):4.1f} с", dim, "^"),
                (f"{x.get('bytes', 0) / 1048576.0:.2f} МБ", dim, ">"),
                (f"{x.get('bits_per_second', 0) / 1e6:.2f} Мбит/с", dim, ">"),
                (f"{x.get('jitter_ms', 0.0):.3f} мс", dim, ">"),
                (pl, pl_codes, ">"),
            ])
    else:
        r = Report([15, 14, 18, 22], c)
        r.top()
        r.title("TCP · РЕЗУЛЬТАТЫ ТЕСТА")
        r.split("down")
        r.header(("Интервал", "Передано", "Скорость", "Ретрансмиты"))
        r.split("cross")

        for it in s.intervals:
            x = it.get("sum", it)
            omitted = x.get("omitted", False)
            retr = x.get("retransmits")
            dim = (DIM,) if omitted else ()
            retr_str = f"{retr}" if retr is not None else "—"
            if omitted:
                retr_str += " [прогрев]"
            retr_codes = (DIM,) if omitted else ((GREEN,) if not retr else (YELLOW,))
            r.row([
                (f"{x.get('start', 0.0):4.1f}–{x.get('end', 0.0):4.1f} с", dim, "^"),
                (f"{x.get('bytes', 0) / 1048576.0:.2f} МБ", dim, ">"),
                (f"{x.get('bits_per_second', 0) / 1e6:.2f} Мбит/с", dim, ">"),
                (retr_str, retr_codes, ">"),
            ])

    r.split("up")
    r.title("ИТОГО")
    r.full_sep()

    if is_udp:
        r.line(("Отправка UDP (TX target):  ", (DIM,)), (f"{s.tx_rate:.2f} Мбит/с", (BOLD,)))
        r.line(("Реальный приём (Goodput):  ", (DIM,)), (f"{s.rx_avg:.2f} Мбит/с", (BOLD, GREEN)),
               (f"  (мин: {args.min_speed:.1f} Мбит/с)", (DIM,)))
        r.line(("  └─ ", (DIM,)), (f"Мин {s.min_rate:.2f} │ Макс {s.max_rate:.2f} │ Разброс ±{s.std_dev:.2f}", ()))
        r.line(("Средний Jitter:            ", (DIM,)), (f"{s.jitter_ms:.3f} мс", (BOLD,)))
    else:
        r.line(("Средняя скорость TCP:      ", (DIM,)), (f"{s.rx_avg:.2f} Мбит/с", (BOLD, GREEN)),
               (f"  (мин: {args.min_speed:.1f} Мбит/с)", (DIM,)))
        r.line(("  └─ ", (DIM,)), (f"Мин {s.min_rate:.2f} │ Макс {s.max_rate:.2f} │ Разброс ±{s.std_dev:.2f}", ()))

    r.bottom()
    r.render()

    failed = False
    if s.rx_avg < args.min_speed:
        print(f"{c('[FAIL]', BOLD, RED)} Скорость {s.rx_avg:.2f} Мбит/с ниже порога {args.min_speed:.1f} Мбит/с!")
        failed = True
    if is_udp and getattr(s, "loss_pct", 0.0) > args.max_loss:
        print(f"{c('[FAIL]', BOLD, RED)} Потери пакетов {s.loss_pct:.1f}% превышают порог {args.max_loss:.1f}%!")
        failed = True

    if failed:
        sys.exit(1)
    print(f"{c('[ OK ]', BOLD, GREEN)} Тест скорости ({proto}) успешно пройден!")


if __name__ == "__main__":
    main()
