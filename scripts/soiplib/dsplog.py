import os
import re

_PATTERNS = {
    "cfo": (re.compile(r"CFO:\s*(?:mean=)?([+-]?\d+(?:\.\d+)?)\s*Hz"), float),
    "drops": (re.compile(r"Drops\s*\(([^)]+)\)"), lambda s: s.replace(" ", "")),
    "decoded": (re.compile(r"Decoded:\s*(\d+)"), int),
    "cp": (re.compile(r"CP:\s*(\d+)"), int),
    "zc": (re.compile(r"ZC:\s*(\d+)"), int),
    "zc_miss": (re.compile(r"ZC_miss:\s*(\d+)"), int),
}


def parse_dsp_telemetry(path):
    info = {}
    if not path or not os.path.exists(path):
        return info
    try:
        with open(path, errors="replace") as f:
            for line in f:
                if "[RX Final Stats]" not in line and "[RX Stats]" not in line:
                    continue
                for key, (rx, conv) in _PATTERNS.items():
                    m = rx.search(line)
                    if m:
                        info[key] = conv(m.group(1))
    except OSError:
        pass
    return info
