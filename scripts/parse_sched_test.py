#!/usr/bin/env python3
import argparse
import re
import sys
from collections import Counter
from pathlib import Path

from soiplib.report import Report
from soiplib.term import BOLD, CYAN, DIM, GREEN, RED, YELLOW, Style, restore_tty


FIELDS = set('''start_ns end_ns frames empty full backlog underfilled rb_total rb_allocated
re_total re_allocated backlog_rb_total backlog_rb_allocated payload_bits allocated_bits
dequeued scheduled_data scheduled_control defer_events dropped pending_begin pending_end
pending_max pending_sum schedule_sum_ns schedule_max_ns latency_sum_ns latency_max_ns
latency_samples'''.split())
QUEUE_FIELDS = {'txq_rejected_pdu', 'txq_rejected_ip', 'txq_depth', 'txq_limit'}
MAXIMA = ('pending_max', 'schedule_max_ns', 'latency_max_ns')
SUMS = FIELDS.difference(MAXIMA, ('start_ns', 'end_ns', 'pending_begin', 'pending_end'))
MARKER = re.compile(r'SCHED_STATS(?=\s|$)')


def parse_window(text):
    row = {}
    for token in text.split():
        key, _, value = token.partition('=')
        if not key or key in row or not re.fullmatch(r'[0-9]+', value):
            raise ValueError(f'неверное или повторное поле: {token}')
        row[key] = int(value)
    missing = FIELDS - row.keys()
    if QUEUE_FIELDS.intersection(row):
        missing |= QUEUE_FIELDS - row.keys()
    if missing:
        raise ValueError('нет полей: ' + ', '.join(sorted(missing)))
    if row['start_ns'] >= row['end_ns']:
        raise ValueError('неверные границы окна')
    for used, capacity in [('rb_allocated', 'rb_total'), ('re_allocated', 're_total'),
                           ('backlog_rb_allocated', 'backlog_rb_total'), ('payload_bits', 'allocated_bits')]:
        if row[used] > row[capacity]:
            raise ValueError(f'{used} превышает {capacity}')
    return row


def summarize(lines, start=None, end=None, *, intervals=None):
    total = Counter()
    for number, line in enumerate(lines, 1):
        marker = MARKER.search(line)
        if not marker:
            continue
        try:
            row = parse_window(line[marker.end():])
        except ValueError as exc:
            raise ValueError(f'строка {number}: {exc}') from exc
        if start is not None and (row['start_ns'] < start or row['end_ns'] > end):
            continue
        if total['windows']:
            if total['end_ns'] != row['start_ns']:
                raise ValueError(f'строка {number}: пропуск или перекрытие окон: '
                                 f"{total['end_ns']} → {row['start_ns']} нс")
            if total['pending_end'] != row['pending_begin']:
                raise ValueError(f'строка {number}: нарушен баланс PDU между окнами')
        else:
            total['start_ns'] = row['start_ns']
            total['pending_begin'] = row['pending_begin']
        incoming = row['pending_begin'] + row['dequeued']
        outgoing = row['scheduled_data'] + row['scheduled_control'] + row['dropped'] + row['pending_end']
        if incoming != outgoing:
            raise ValueError(f'строка {number}: нарушен баланс PDU: {incoming} != {outgoing}')
        if 'txq_depth' in row:
            total['queue_windows'] += 1
            total['txq_rejected_pdu'] += row['txq_rejected_pdu']
            total['txq_rejected_ip'] += row['txq_rejected_ip']
            total['txq_depth'] = row['txq_depth']
            total['txq_limit'] = row['txq_limit']
        if intervals is not None:
            intervals.append(row)
        total['windows'] += 1
        total['end_ns'] = row['end_ns']
        total['pending_end'] = row['pending_end']
        for key in SUMS:
            total[key] += row[key]
        for key in MAXIMA:
            total[key] = max(total[key], row[key])
    if not total['windows']:
        raise ValueError('нет целых окон SCHED_STATS в заданном интервале')
    if not total['frames']:
        raise ValueError('нет кадров')
    return total


def fraction(value, count):
    return f'{value / count:.4f}' if count else 'N/A'


def duration(ns, count=1):
    if not count:
        return 'N/A'
    us = ns / count / 1000
    return f'{us / 1000:.3f} мс' if us >= 1000 else f'{us:.3f} мкс'


def report(t, intervals, c):
    r = Report([13, 9, 9, 11, 8, 9, 13, 13], c)
    r.top()
    r.title('SCHED · ЭФФЕКТИВНОСТЬ ПЛАНИРОВЩИКА')
    r.split('down')
    r.header(('Интервал', 'Занято RB', 'Занято RE', 'Биты PDU', 'План PDU', 'Ждут PDU', 'План/кадр ср.', 'Ждали PDU ср.'))
    r.split('cross')

    def row(w, label, style=()):
        values = [fraction(w['rb_allocated'], w['rb_total']), fraction(w['re_allocated'], w['re_total']),
                  fraction(w['payload_bits'], w['allocated_bits']), str(w['scheduled_data'] + w['scheduled_control']),
                  str(w['pending_end']), duration(w['schedule_sum_ns'], w['frames']), duration(w['latency_sum_ns'], w['latency_samples'])]
        r.row([(label, style, '^')] + [(value, style, '>') for value in values])

    for w in intervals:
        start = (w['start_ns'] - t['start_ns']) / 1e9
        end = (w['end_ns'] - t['start_ns']) / 1e9
        row(w, f'{start:.1f}–{end:.1f} с')
    r.split('cross')
    row(t, 'ИТОГО', (BOLD, CYAN))
    r.split('up')
    r.line((f"Окон: {t['windows']}  ·  Длительность: {(t['end_ns'] - t['start_ns']) / 1e9:.3f} с  ·  Кадров: {t['frames']}", (BOLD,)))
    r.line((f"Пустых: {t['empty']}  ·  Полных: {t['full']}  ·  С ожидающими PDU: {t['backlog']}  ·  Из них неполных: {t['underfilled']}", ()))
    r.line(('Доли 0–1: занято RB и RE от всей сетки DATA; биты PDU от выделенной битовой ёмкости.', (DIM,)))
    padding = t['allocated_bits'] - t['payload_bits']
    r.line(("Занято RB в кадрах с ожидающими PDU: ", ()),
           (fraction(t['backlog_rb_allocated'], t['backlog_rb_total']), (CYAN,)),
           (f"  ·  Доля padding: {fraction(padding, t['allocated_bits'])}", ()))
    r.full_sep()
    r.line((f"Извлечено PDU: {t['dequeued']}  ·  Запланировано DATA: {t['scheduled_data']}  ·  CTRL: {t['scheduled_control']}", ()))
    r.line((f"Событий переноса: {t['defer_events']}  ·  Отброшено планировщиком: ", ()),
           (str(t['dropped']), (YELLOW if t['dropped'] else GREEN,)))
    r.line(('PDU: отложены внутри Scheduler на конец интервала, без TxQueue', (DIM,)))
    delta = t['pending_end'] - t['pending_begin']
    r.line((f"На начало выборки: {t['pending_begin']}  ·  На конец: {t['pending_end']}  ·  Изменение: {delta:+d} PDU", ()))
    r.line((f"Ожидают после каждого кадра: в среднем {t['pending_sum'] / t['frames']:.2f} PDU  ·  Максимум: {t['pending_max']} PDU", ()))
    r.full_sep()
    r.title('TX QUEUE')
    if t['queue_windows'] == t['windows']:
        color = YELLOW if t['txq_rejected_pdu'] else GREEN
        r.line(('Отклонено PDU: ', ()), (str(t['txq_rejected_pdu']), (color,)),
               ('  ·  Отклонено IP-пакетов: ', ()), (str(t['txq_rejected_ip']), (color,)))
        r.line((f"Глубина на конец выборки: {t['txq_depth']} PDU  ·  Лимит обычной очереди: {t['txq_limit']} PDU", ()))
    else:
        r.line(('N/A · В логе нет полных данных TxQueue за выбранные окна.', (DIM,)))
    r.full_sep()
    latency_max = duration(t['latency_max_ns']) if t['latency_samples'] else 'N/A'
    r.line((f"Планирование max: {duration(t['schedule_max_ns'])}  ·  Ожидание max: {latency_max}", (BOLD,)))
    r.line((f"Ожидание: от постановки в очередь до выделения ресурсов ({t['latency_samples']} PDU)", (DIM,)))
    r.bottom()
    r.render()


def main():
    parser = argparse.ArgumentParser(description='Сводка статистики планировщика узла A')
    parser.add_argument('--log-a', type=Path, required=True)
    parser.add_argument('--start-ns', type=int)
    parser.add_argument('--end-ns', type=int)
    parser.add_argument('--restore-tty', action='store_true')
    args = parser.parse_args()
    c = Style()
    if args.restore_tty:
        restore_tty()
    if (args.start_ns is None) != (args.end_ns is None):
        parser.error('--start-ns и --end-ns задаются вместе')
    if args.start_ns is not None and args.start_ns >= args.end_ns:
        parser.error('--start-ns должен быть меньше --end-ns')
    try:
        intervals = []
        with args.log_a.open(encoding='utf-8', errors='replace') as lines:
            total = summarize(lines, args.start_ns, args.end_ns, intervals=intervals)
        report(total, intervals, c)
    except (OSError, ValueError) as exc:
        print(f"{c('[ERROR]', BOLD, RED)} {exc}", file=sys.stderr)
        return 1
    if not total['scheduled_data']:
        print(f"{c('[FAIL]', BOLD, RED)} нет нагрузки DATA: ни одного запланированного DATA PDU", file=sys.stderr)
        return 1
    print(f"{c('[ OK ]', BOLD, GREEN)} Статистика планировщика собрана и проверена.")
    return 0


if __name__ == '__main__':
    sys.exit(main())
