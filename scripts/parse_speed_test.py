#!/usr/bin/env python3
import argparse
import os
import sys

from scripts.soiplib import ReportError
from soiplib.dsplog import parse_dsp_telemetry
from soiplib.iperf import load_iperf_json, summarize
from soiplib.report import Report
from soiplib.term import BOLD, CYAN, DIM, GREEN, RED, YELLOW, Style, restore_tty


def parse_args():
    p = argparse.ArgumentParser(description="Parse and report iperf3 SDR speed test results.")
    p.add_argument("--json", default=os.environ.get("JSON_OUT", "/tmp/iperf_client_ci.json"))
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


def main():
    args = parse_args()
    c = Style()
    if args.restore_tty:
        restore_tty()

    collect = args.dsp_telemetry if args.dsp_telemetry is not None else bool(args.log_b)
    dsp = parse_dsp_telemetry(args.log_b) if collect else {}

    try:
        s = summarize(load_iperf_json(args.json), args.target_bitrate)
    except ReportError as e:
        print(f"{c('[ERROR]', BOLD, RED)} {e}")
        sys.exit(1)

    cap = args.channel_cap
    saturation = max(0.0, (s.tx_rate - cap) / s.tx_rate * 100.0) if s.tx_rate > cap else 0.0
    radio_loss = max(0.0, s.loss_pct - saturation)

    r = Report([13, 10, 14, 10, 30], c)
    r.top()
    r.title("UDP · РЕЗУЛЬТАТЫ ТЕСТА")
    r.split("down")
    r.header(("Интервал", "Принято", "Скорость RX", "Jitter", "Потери (PL)"))
    r.split("cross")

    for it in s.intervals:
        x = it["sum"]
        omitted = x.get("omitted", False)
        lost, tot, pct = x.get("lost_packets", 0), x.get("packets", 0), x.get("lost_percent", 0.0)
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

    r.split("up")
    r.title("ИТОГО")
    r.full_sep()
    r.line(("Отправка UDP (TX target):  ", (DIM,)), (f"{s.tx_rate:.2f} Мбит/с", (BOLD,)))
    r.line(("Реальный приём (Goodput):  ", (DIM,)), (f"{s.rx_avg:.2f} Мбит/с", (BOLD, GREEN)),
           (f"  (мин: {args.min_speed:.1f} Мбит/с)", (DIM,)))
    r.line(("  └─ ", (DIM,)), (f"Мин {s.min_rate:.2f} │ Макс {s.max_rate:.2f} │ Разброс ±{s.std_dev:.2f}", ()))
    r.line(("Средний Jitter:            ", (DIM,)), (f"{s.jitter_ms:.3f} мс", (BOLD,)))
    r.line(("Общие потери (Total PL):   ", (DIM,)),
           (f"{s.loss_pct:.2f}%", (BOLD, GREEN if s.total_lost == 0 else RED)),
           (f" ({s.total_lost}/{s.total_pkts} пакетов)", ()))
    r.line(("  ├─ ", (DIM,)), (f"Макс. потери: {args.max_loss:.1f}%", ()))
    r.line(("  ├─ ", (DIM,)), (f"От перегрузки (Rate > {cap:.1f}M): ~{saturation:.2f}%", ()))

    has_dsp = dsp.get("cfo") is not None or "drops" in dsp
    r.line(("  ├─ " if has_dsp else "  └─ ", (DIM,)), (f"Чистые потери радиоканала:    ~{radio_loss:.2f}%", ()))
    if dsp.get("cfo") is not None:
        cfo = dsp["cfo"]
        r.line(("  ├─ " if "drops" in dsp else "  └─ ", (DIM,)),
               (f"DSP CFO (средний за запуск):  {cfo:+.1f} Гц ({cfo / 1e3:+.2f} кГц)", (BOLD,)))
    if "drops" in dsp:
        r.line(("  └─ ", (DIM,)),
               (f"DSP кадры (декод/CP):         {dsp.get('decoded', 0)}/{dsp.get('cp', 0)}", ()))
    r.bottom()
    r.render()

    failed = False
    if s.rx_avg < args.min_speed:
        print(f"{c('[FAIL]', BOLD, RED)} Реальная скорость {s.rx_avg:.2f} Мбит/с ниже порога {args.min_speed:.1f} Мбит/с!")
        failed = True
    if radio_loss > args.max_loss:
        print(f"{c('[FAIL]', BOLD, RED)} Потери пакетов {radio_loss:.2f}% выше допустимого порога {args.max_loss:.1f}%!")
        failed = True
    if failed:
        sys.exit(1)
    print(f"{c('[ OK ]', BOLD, GREEN)} Тест скорости радиоканала успешно пройден!")


if __name__ == "__main__":
    main()
