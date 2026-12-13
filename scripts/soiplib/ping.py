import glob
import os
import re
import statistics
from dataclasses import dataclass, field

from . import ReportError

_RE_REPLY = re.compile(r"icmp_seq=(\d+)\b.*?time=([\d.]+)\s*ms")


@dataclass
class PingResult:
    sent: int
    recv: int = 0
    lost_seqs: list = field(default_factory=list)
    bursts: list = field(default_factory=list)
    reordered: int = 0
    dups: int = 0
    unreachable: int = 0
    rtts: list = field(default_factory=list)

    @property
    def lost(self):
        return len(self.lost_seqs)

    @property
    def loss_pct(self):
        return 100.0 * self.lost / self.sent if self.sent else 0.0


def find_ping_logs(directory):
    items = []
    for path in glob.glob(os.path.join(directory, "ping_*.log")):
        m = re.search(r"ping_(\d+)\.log$", path)
        if m:
            items.append((int(m.group(1)), path))
    if not items:
        raise ReportError(f"В {directory} нет файлов ping_<size>.log")
    return sorted(items)


def parse_ping_log(path, count):
    arrivals, rtt_by_seq = [], {}
    dups = unreachable = 0

    with open(path, errors="replace") as f:
        for line in f:
            if "bytes from" in line:
                m = _RE_REPLY.search(line)
                if not m:
                    continue
                if "DUP" in line:
                    dups += 1
                    continue
                seq = int(m.group(1))
                arrivals.append(seq)
                rtt_by_seq[seq] = float(m.group(2))
            elif "nreachable" in line:
                unreachable += 1

    expected = set(range(1, count + 1))
    received = set(arrivals) & expected
    lost = sorted(expected - received)

    bursts, run, prev = [], 0, None
    for s in lost:
        if prev is not None and s == prev + 1:
            run += 1
        else:
            if run:
                bursts.append(run)
            run = 1
        prev = s
    if run:
        bursts.append(run)

    reordered, max_seen = 0, 0
    for s in arrivals:
        if s < max_seen:
            reordered += 1
        max_seen = max(max_seen, s)

    return PingResult(
        sent=count,
        recv=len(received),
        lost_seqs=lost,
        bursts=bursts,
        reordered=reordered,
        dups=dups,
        unreachable=unreachable,
        rtts=[rtt_by_seq[s] for s in arrivals if s in rtt_by_seq],
    )


def rtt_stats(rtts):
    if not rtts:
        return None
    s = sorted(rtts)
    jitter = statistics.mean(abs(a - b) for a, b in zip(rtts, rtts[1:])) if len(rtts) > 1 else 0.0
    return {"min": s[0], "avg": statistics.mean(s), "p95": s[int(0.95 * (len(s) - 1))],
            "max": s[-1], "jitter": jitter}
