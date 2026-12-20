"""Stream independent DL traffic sources into a timestamp-ordered CSV trace."""

import argparse
import csv
import heapq
import random
from collections import Counter
from dataclasses import dataclass
from fractions import Fraction
from itertools import accumulate, cycle, repeat
from pathlib import Path

import yaml

NS = 1_000_000_000


class Loader(yaml.SafeLoader):
    def construct_mapping(self, node, deep=False):
        mapping = super().construct_mapping(node, deep)
        if len(mapping) != len(node.value):
            raise ValueError(f'duplicate YAML key near line {node.start_mark.line + 1}')
        return mapping


def fields(obj, required, optional=()):
    if not isinstance(obj, dict):
        raise ValueError(f'expected mapping with {required}')
    missing = set(required) - obj.keys()
    extra = obj.keys() - set(required) - set(optional)
    if missing or extra:
        raise ValueError(f'missing fields: {missing}; unknown fields: {extra}')


def integer(value, name, minimum=0, maximum=2**64 - 1):
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f'{name} must be an integer in {minimum}..{maximum}')
    return value


def positive(value, name):
    if type(value) not in (int, float) or not 0 < value < float('inf'):
        raise ValueError(f'{name} must be a positive finite number')
    return Fraction(str(value))


def nonempty(items, name):
    if not isinstance(items, list) or not items:
        raise ValueError(f'{name} must be a nonempty list')
    return items


def sizes(config, rng):
    def size(n):
        return integer(n, 'udp_size', 1, 65507)

    mode = config.get('type') if isinstance(config, dict) else None
    if mode == 'fixed':
        fields(config, ['type', 'size'])
        return repeat(size(config['size']))
    if mode == 'pattern':
        fields(config, ['type', 'sizes'])
        return cycle([size(n) for n in nonempty(config['sizes'], 'sizes')])
    if mode == 'weighted':
        fields(config, ['type', 'distribution'])
        values, weights = [], []
        for item in nonempty(config['distribution'], 'distribution'):
            fields(item, ['size', 'weight'])
            values.append(size(item['size']))
            weights.append(integer(item['weight'], 'weight', 1))
        cumulative = list(accumulate(weights))
        return iter(lambda: rng.choices(values, cum_weights=cumulative)[0], None)
    raise ValueError('packet_size.type must be fixed, pattern or weighted')


@dataclass
class Source:
    rnti: int
    offset_ns: int
    mode: str
    rate: Fraction
    packet_size: dict

    def events(self, seed, end_ns):
        rng = random.Random((seed << 16) | self.rnti)
        # Round absolute deadlines, not individual intervals.
        scale = Fraction(NS, 1) / self.rate
        units = 0
        for seq, size in enumerate(sizes(self.packet_size, rng)):
            time = self.offset_ns + units * scale.numerator // scale.denominator
            if time >= end_ns:
                break
            yield time, self.rnti, seq, size
            units += size * 8 if self.mode == 'cbr' else 1


def parse(config, duration=None, seed=None):
    fields(config, ['name', 'duration_s', 'seed', 'users'], ['description'])
    if not isinstance(config['name'], str) or not config['name'].strip():
        raise ValueError('name must be a nonempty string')
    seconds = config['duration_s'] if duration is None else duration
    end = positive(seconds, 'duration_s') * NS
    if end.denominator != 1 or end >= 2**64:
        raise ValueError('duration must fit uint64 whole nanoseconds')
    seed = integer(config['seed'] if seed is None else seed, 'seed')
    sources = {}
    for user in nonempty(config['users'], 'users'):
        fields(user, ['rnti', 'traffic', 'packet_size'], ['start_offset_us'])
        rnti = integer(user['rnti'], 'rnti', 1, 65534)
        if rnti in sources:
            raise ValueError(f'duplicate RNTI {rnti}')
        offset = integer(user.get('start_offset_us', 0), 'start_offset_us') * 1000
        traffic = user['traffic']
        mode = traffic.get('type') if isinstance(traffic, dict) else None
        if mode == 'cbr':
            fields(traffic, ['type', 'bitrate_mbps'])
            rate = positive(traffic['bitrate_mbps'], 'bitrate_mbps') * 1_000_000
        elif mode == 'pps':
            fields(traffic, ['type', 'packets_per_second'])
            rate = positive(traffic['packets_per_second'], 'packets_per_second')
        else:
            raise ValueError('traffic.type must be cbr or pps')
        sizes(user['packet_size'], random.Random(0))  # Validate even inactive sources.
        sources[rnti] = Source(rnti, offset, mode, rate, user['packet_size'])
    return int(end), seed, sources


def events(end, seed, sources):
    return heapq.merge(*(src.events(seed, end) for src in sources.values()))


def generate(out, end, seed, sources, name=None):
    if name is not None:
        print('# name:', ' '.join(name.splitlines()), file=out)
    print(f'# duration_ns: {end}\n# seed: {seed}\n# users: {len(sources)}', file=out)
    writer = csv.writer(out, lineterminator='\n')
    writer.writerow(['timestamp_ns', 'rnti', 'sequence', 'udp_size'])
    counts, payload, histogram = Counter(), Counter(), Counter()
    for row in events(end, seed, sources):
        writer.writerow(row)
        _, rnti, _, size = row
        counts[rnti] += 1
        payload[rnti] += size
        histogram[size] += 1

    seconds = end / NS
    print('RNTI  packets  actual_Mbps  actual_pps  target')
    for rnti, src in sources.items():
        target = (f'{float(src.rate / 1_000_000):g} Mbps' if src.mode == 'cbr'
                  else f'{float(src.rate):g} pps')
        print(rnti, counts[rnti], f'{payload[rnti] * 8e-6 / seconds:.6f}',
              f'{counts[rnti] / seconds:.2f}', target)
    total = sum(counts.values())
    print(f'Total: {total} packets, {sum(payload.values()) * 8e-6 / seconds:.6f} Mbps')
    for size, count in sorted(histogram.items()):
        print(f'{size} bytes: {count} ({100 * count / total:.2f}%)')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', required=True, type=Path)
    parser.add_argument('--duration', type=float, help='override duration in seconds')
    parser.add_argument('--seed', type=int)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--validate', action='store_true')
    action.add_argument('--output', type=Path, help='CSV path (overwrites existing file)')
    args = parser.parse_args()
    try:
        config = yaml.load(args.config.read_text(encoding='utf-8'), Loader=Loader)
        end, seed, sources = parse(config, args.duration, args.seed)
        print(f"{config['name']}: {end / NS} s, seed={seed}, users={len(sources)}")
        if not args.validate:
            if args.output.exists() and args.output.samefile(args.config):
                parser.error('--output must not overwrite --config')
            with args.output.open('w', newline='', encoding='utf-8') as out:
                generate(out, end, seed, sources, config['name'])
    except (OSError, ValueError, yaml.YAMLError) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
