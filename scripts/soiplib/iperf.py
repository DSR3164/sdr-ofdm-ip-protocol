import json
import statistics
from dataclasses import dataclass, field

from . import ReportError


@dataclass
class IperfSummary:
    tx_rate: float
    total_lost: int
    total_pkts: int
    loss_pct: float
    jitter_ms: float
    rx_avg: float
    min_rate: float
    max_rate: float
    std_dev: float
    intervals: list = field(default_factory=list)


def load_iperf_json(path):
    try:
        with open(path) as f:
            raw = f.read().strip()
        try:
            data = json.loads(raw)
        except json.JSONDecodeError:
            start, end = raw.find("{"), raw.rfind("}")
            if start == -1 or end <= start:
                raise
            data = json.loads(raw[start:end + 1])
    except Exception as e:
        raise ReportError(f"Ошибка чтения JSON iperf3 ({path}): {e}") from e

    if data.get("error"):
        raise ReportError(f"iperf3 вернул ошибку: {data['error']}")
    return data


def summarize(data, target_bitrate):
    intervals = data.get("intervals", [])
    s = data.get("end", {}).get("sum", {})

    tx_rate = s.get("bits_per_second", 0) / 1e6
    if tx_rate <= 0:
        tx_rate = float(target_bitrate.rstrip("MkmGKb"))

    test = [it for it in intervals if not it["sum"].get("omitted", False)]
    rates = [it["sum"]["bits_per_second"] / 1e6 for it in test if it["sum"].get("bits_per_second")]
    rx_bytes = sum(it["sum"]["bytes"] for it in test)
    duration = sum(it["sum"].get("seconds", 1.0) for it in test)
    rx_avg = (rx_bytes * 8) / (duration * 1e6) if duration > 0 else 0.0

    return IperfSummary(
        tx_rate=tx_rate,
        total_lost=s.get("lost_packets", 0),
        total_pkts=s.get("packets", 0),
        loss_pct=s.get("lost_percent", 0.0),
        jitter_ms=s.get("jitter_ms", 0.0),
        rx_avg=rx_avg,
        min_rate=min(rates) if rates else rx_avg,
        max_rate=max(rates) if rates else rx_avg,
        std_dev=statistics.stdev(rates) if len(rates) > 1 else 0.0,
        intervals=intervals,
    )
