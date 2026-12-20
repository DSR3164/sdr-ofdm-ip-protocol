#!/usr/bin/env python3
"""Сценарии тестов SDR-линка (два узла в ns0/ns1).

    ./scripts/test.py sched -m QAM64 --duration 10 --bitrate 20M --packet-size 1200
    ./scripts/test.py speed [-m QAM256] [--duration 10] [--bitrate 20M]
    ./scripts/test.py ping  [-m QAM256] [--count 200] [--sizes 56 600 1400]

Сам перезапускается через sudo. Парсеры результатов остаются отдельными
(parse_speed_test.py, parse_ping_test.py, parse_sched_test.py): их можно запускать на сохранённых логах.
"""
import argparse
import os
import re
import select
import shlex
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import overload

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
from soiplib.term import restore_tty  # noqa: E402

DEVNULL = subprocess.DEVNULL


@overload
def env(key: str, default: str) -> str: ...
@overload
def env(key: str, default: None = None) -> str | None: ...

def env(key: str, default: str | None = None) -> str | None:
    return os.getenv(key, default)


SPEED_AT_100_RB = {
    "QAM256": (77, 78.5, 80),
    "QAM64": (57, 58.5, 60),
    "QAM16": (37, 38.5, 40),
    "QPSK": (17, 18.5, 20),
}


def modulation_limits(modulation, soip_args):
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("-c", "--config", type=Path, default=Path("../config/sdr.conf"))
    parser.add_argument("--rb", type=int)
    parser.add_argument("--n-subcarriers", type=int)
    opts, _ = parser.parse_known_args(shlex.split(soip_args))
    config = {}
    if opts.config.is_file():
        for line in opts.config.read_text().splitlines():
            key, _, value = line.partition("#")[0].partition("=")
            config[key.strip()] = value.strip()

    rb = opts.rb
    if rb is None:
        if opts.n_subcarriers is None and "rb" in config:
            rb = int(config["rb"])
        else:
            fft = opts.n_subcarriers if opts.n_subcarriers is not None else int(config.get("n-subcarriers", 512))
            rb = {512: 25, 1024: 50, 1536: 75, 2048: 100}.get(fft)
    if rb not in (25, 50, 75, 100):
        raise ValueError("Для speed ожидается 25, 50, 75 или 100 RB")
    limits = SPEED_AT_100_RB.get(modulation.upper())
    if limits is None:
        raise ValueError(f"Неизвестная модуляция: {modulation}")
    return tuple(value * rb / 100 for value in limits)


class TestError(Exception):
    pass

def ip_netns_exec(ns, *cmd):
    if (ns != ""):
        return ["ip", "netns", "exec", ns, *cmd]
    return [*cmd]


def dump(path, title, tail=200):
    print(f"=== {title} (последние {tail} строк, полный лог: {path}) ===")
    try:
        lines = Path(path).read_text(errors="replace").splitlines()
        print("\n".join(lines[-tail:]))
    except OSError:
        pass


class Node:
    def __init__(self, name, ns, log, soip, modulation, extra_args):
        self.name, self.ns, self.log = name, ns, log
        self.cmd = ip_netns_exec(
            ns, "stdbuf", "-o0", "-e0", str(soip), "-n", name, "-m", modulation, *shlex.split(extra_args)
        )
        self.proc: subprocess.Popen[bytes] | None = None
        self._log_f = None

    @property
    def pid(self) -> int | None:
        return self.proc.pid if self.proc is not None else None

    def start(self):
        self._log_f = open(self.log, "wb")
        self.proc = subprocess.Popen(
            self.cmd, stdin=DEVNULL, stdout=self._log_f, stderr=subprocess.STDOUT, start_new_session=True
        )

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def exit_info(self):
        if self.proc is None:
            return "not started"
        rc = self.proc.returncode
        if rc is not None and rc < 0:
            return f"rc={rc} ({signal.Signals(-rc).name})"
        return f"rc={rc}"

    def stop(self, timeout=5.0):
        if self.proc is None:
            return
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGINT)
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()
            except ProcessLookupError:
                pass
        if self._log_f:
            self._log_f.close()
            self._log_f = None


def stop_stale():
    print("=== 1. Очистка старых процессов ===")
    subprocess.run(["killall", "-2", "soip", "iperf3"], stderr=DEVNULL)
    for _ in range(25):
        if subprocess.run(["pgrep", "-x", "soip"], stdout=DEVNULL).returncode != 0:
            return
        time.sleep(0.2)
    subprocess.run(["killall", "-9", "soip"], stderr=DEVNULL)
    time.sleep(0.5)


def ensure_netns(*names):
    out = subprocess.run(["ip", "netns", "list"], capture_output=True, text=True).stdout
    existing = {line.split()[0] for line in out.splitlines() if line.strip()}
    for ns in names:
        if ns not in existing and ns != "":
            print(f"Создание сетевого пространства {ns}...")
            subprocess.run(["ip", "netns", "add", ns], check=True)
            subprocess.run(ip_netns_exec(ns, "ip", "link", "set", "lo", "up"), check=True)


def wait_link(nodes, args, timeout=30):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        for n in nodes:
            if not n.alive():
                dump(n.log, f"Лог Node {n.name}")
                raise TestError(f"Node {n.name} упал во время ожидания линка ({n.exit_info()})")
        r = subprocess.run(
            ip_netns_exec(args.ns_b, "ping", "-n", "-c", "1", "-W", "1", args.target),
            stdin=DEVNULL, stdout=DEVNULL, stderr=DEVNULL,
        )
        if r.returncode == 0:
            print(f"Линк синхронизирован ({time.monotonic() - t0:.0f} сек).")
            return
        time.sleep(1)
    for n in nodes:
        dump(n.log, f"Лог Node {n.name}")
    raise TestError(f"таймаут синхронизации линка ({args.target} недоступен из {args.ns_b})")


def run_sched_client(args, tmp):
    # Первый отчёт завершает прогрев, последняя секунда остаётся за окном.
    duration = args.duration + 2
    cmd = ip_netns_exec(
        args.ns_b, "iperf3", "-c", args.target, "-u", "-R", "-b", args.bitrate,
        "-l", str(args.packet_size), "-t", str(duration), "-i", "1", "--forceflush",
    )
    report = re.compile(rb"^\s*\[\s*\d+\]\s+([\d.]+)\s*-\s*([\d.]+)\s+sec\s")
    log = tmp / "iperf_client_ci.log"
    deadline = time.monotonic() + duration + 10
    stamps = []
    pending = b""
    summary = False
    with log.open("wb") as out, subprocess.Popen(
        cmd, stdin=DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        env={**os.environ, "LC_ALL": "C"},
    ) as client:
        assert client.stdout is not None
        try:
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not select.select([client.stdout], [], [], remaining)[0]:
                    raise subprocess.TimeoutExpired(cmd, duration + 10)
                # Не блокируемся на неполной строке и не теряем данные в буфере readline.
                chunk = os.read(client.stdout.fileno(), 65536)
                if not chunk:
                    break
                now = time.monotonic_ns()
                out.write(chunk)
                *lines, pending = (pending + chunk).split(b"\n")
                for line in lines:
                    if line.lstrip().startswith(b"- - -"):
                        summary = True
                    if summary or len(stamps) > args.duration or line.rstrip().endswith((b"sender", b"receiver")):
                        continue
                    match = report.match(line)
                    if match and float(match[2]) > float(match[1]):
                        stamps.append(now)
            if client.wait(timeout=max(0, deadline - time.monotonic())):
                raise TestError(f"Ошибка клиента iperf3, см. {log}")
        except subprocess.TimeoutExpired:
            raise TestError(f"Таймаут клиента iperf3, см. {log}") from None
        finally:
            if client.poll() is None:
                client.kill()
    if len(stamps) != args.duration + 1 or stamps[-1] <= stamps[0]:
        raise TestError(f"Недостаточно интервальных отчётов iperf3, см. {log}")
    start, end = stamps[0], stamps[-1]
    (tmp / "sched_window.txt").write_text(f"--start-ns {start} --end-ns {end}\n")
    return start, end


def run_speed(args, tmp):
    print(f"=== 3. Запуск iperf3 сервера в {args.ns_a} ===")
    with open(tmp / "iperf_server_ci.log", "wb") as sl:
        server = subprocess.Popen(
            ip_netns_exec(args.ns_a, "iperf3", "-s", "-1"),
            stdin=DEVNULL, stdout=sl, stderr=subprocess.STDOUT, start_new_session=True,
        )
    try:
        time.sleep(2)
        if args.cmd == "sched":
            print(f"=== 4. UDP A -> B, {args.duration} с, {args.bitrate}, {args.packet_size} байт ===")
            return run_sched_client(args, tmp)
        run_speed_client(args, tmp)
    finally:
        if server.poll() is None:
            server.terminate()
        try:
            server.wait(timeout=2)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()


def run_speed_client(args, tmp):
    print(f"=== 4. Запуск теста iperf3 ({args.ns_b} -> {args.ns_a}, {args.duration}c, {args.bitrate}) ===")
    if (args.tcp):
        cmd = ip_netns_exec(
            args.ns_b, "iperf3", "-c", args.target,
            "-C", "bbr", "-w", "512K", "-P", "2",
            "-i", "1", "-R", "-t", str(args.duration), "-O", "1", "-J",
        )
    else:
        cmd = ip_netns_exec(
            args.ns_b, "iperf3", "-c", args.target, "-u", "-b", args.bitrate,
            "-i", "1", "-R", "-t", str(args.duration), "-O", "1", "-J",
        )

    try:
        with open(tmp / "iperf_client_ci.json", "wb") as jo, open(tmp / "iperf_client_ci.err", "wb") as eo:
            subprocess.run(cmd, stdin=DEVNULL, stdout=jo, stderr=eo, timeout=args.duration + 10)
    except subprocess.TimeoutExpired:
        raise TestError(f"Таймаут клиента iperf3 через {args.duration + 10} с, см. {tmp}/iperf_server_ci.log") from None


def run_ping(args, tmp):
    print("=== 3. Прогрев (5 пакетов) ===")
    subprocess.run(
        ip_netns_exec(args.ns_b, "ping", "-n", "-c", "5", "-W", str(args.wait), args.target),
        stdin=DEVNULL, stdout=DEVNULL, stderr=DEVNULL,
    )

    timeout = args.count * args.interval + args.wait + 10
    sizes = [int(s) for s in args.sizes]
    print(f"=== 4. Ping {args.ns_b} -> {args.target}: {args.count} пакетов, интервал {args.interval} с, размеры: {sizes} ===")
    for size in sizes:
        print(f"  размер {size} байт...")
        cmd = ip_netns_exec(
            args.ns_b, "ping", "-n", "-c", str(args.count), "-i", str(args.interval),
            "-s", str(size), "-W", str(args.wait), args.target,
        )
        with open(tmp / f"ping_{size}.log", "wb") as f:
            try:
                r = subprocess.run(cmd, stdin=DEVNULL, stdout=f, stderr=subprocess.STDOUT, timeout=timeout)
                print(f"  ping rc={r.returncode}")  # rc=1 при потерях - это нормально
            except subprocess.TimeoutExpired:
                print("  ping: таймаут, лог неполный")


def run_parser(args, tmp, b_log, window=None):
    if args.cmd == "sched":
        start, end = window
        cmd = [
            sys.executable, str(SCRIPT_DIR / "parse_sched_test.py"),
            "--log-a", str(tmp / "soip_a_ci.log"), "--start-ns", str(start), "--end-ns", str(end),
        ]
        cmd.append("--restore-tty")
    elif args.cmd == "speed":
        cmd = [
            sys.executable, str(SCRIPT_DIR / "parse_speed_test.py"),
            "--json", str(tmp / "iperf_client_ci.json"),
            "--log-b", str(b_log),
            "--min-speed", str(args.min_speed),
            "--max-loss", str(args.max_loss),
            "--channel-cap", str(args.channel_cap),
            "--target-bitrate", args.bitrate,
            "--restore-tty",
        ]
    else:
        cmd = [
            sys.executable, str(SCRIPT_DIR / "parse_ping_test.py"),
            "--dir", str(tmp),
            "--count", str(args.count),
            "--interval", str(args.interval),
            "--max-loss", str(args.max_loss),
            "--restore-tty",
        ]
    return subprocess.run(cmd).returncode


def parse_args():
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-m", "--modulation", default=env("MODULATION", "QAM64"))
    common.add_argument("--ns-a", default="")
    common.add_argument("--ns-b", default="ns1")
    common.add_argument("--target", default="10.0.0.1")

    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("speed", parents=[common])
    s.add_argument("--duration", type=int, default=int(env("TEST_DURATION", "10")))
    s.add_argument("--bitrate")
    s.add_argument("--min-speed", type=float)
    s.add_argument("--channel-cap", type=float)
    s.add_argument("--max-loss", type=float, default=float(env("MAX_PACKET_LOSS", "45.0")))
    s.add_argument("--soip-args", default=env("SOIP_ARGS", "--log-level info --log-main info"))
    s.add_argument("--tcp", action="store_true", help="Использовать TCP вместо UDP")

    sched = sub.add_parser("sched", parents=[common])
    sched.add_argument("--duration", type=int, default=10, help="Секунды измерения без прогрева и остановки")
    sched.add_argument("--bitrate", default="20M")
    sched.add_argument("--packet-size", type=int, default=1200, help="Размер UDP payload в байтах")
    sched.add_argument("--soip-args", default=env("SOIP_ARGS", "--log-level info --log-main info"))

    g = sub.add_parser("ping", parents=[common])
    g.add_argument("--count", type=int, default=int(env("PING_COUNT", "1000")))
    g.add_argument("--interval", type=float, default=float(env("PING_INTERVAL", "0.05")))
    g.add_argument("--sizes", nargs="+", default=env("PING_SIZES", "56 600 1400").split())
    g.add_argument("--wait", type=float, default=float(env("PING_WAIT", "0.05")))
    g.add_argument("--max-loss", type=float, default=float(env("MAX_PACKET_LOSS", "5.0")))
    g.add_argument("--soip-args", default=env("SOIP_ARGS", "--log-dsp debug --log-tun debug"))

    args = p.parse_args()
    if args.cmd == "sched":
        if args.duration < 3 or not 16 <= args.packet_size <= 65507:
            sched.error("для полных окон нужны duration >= 3 и packet-size от 16 до 65507")
        if any(arg.split("=")[0] in ("--sched-stats", "--log-sched") for arg in shlex.split(args.soip_args)):
            sched.error("--sched-stats и --log-sched задаются автоматически только для A")
    return args


def main():
    args = parse_args()
    
    if os.geteuid() != 0:
        os.execvp("sudo", ["sudo", sys.executable, *sys.argv])

    if args.cmd == "speed":
        try:
            default_min, default_cap, target_speed = modulation_limits(args.modulation, args.soip_args)
        except (ValueError, OSError) as exc:
            sys.exit(f"Ошибка конфигурации speed: {exc}")

        if args.min_speed is None:
            args.min_speed = float(env("MIN_SPEED_MBPS", str(default_min)))

        if args.channel_cap is None:
            args.channel_cap = float(env("MAX_PHYSICAL_MBPS", str(default_cap)))

        args.bitrate = args.bitrate or f"{float(env('TEST_BITRATE', str(target_speed)))}M"

    soip = Path(env("BUILD_DIR", str(SCRIPT_DIR.parent / "build"))) / "soip"
    if not soip.is_file():
        print(f"❌ Ошибка: исполняемый файл {soip} не найден. Сначала соберите проект.")
        return 1

    if args.cmd == "sched" and not any(
        arg.startswith("-c") or arg.split("=")[0] == "--config" for arg in shlex.split(args.soip_args)
    ):
        args.soip_args += " --config " + shlex.quote(str(SCRIPT_DIR.parent / "config/sdr.conf"))

    tmp = Path(tempfile.mkdtemp(prefix=f"soip_{args.cmd}_test_", dir="/tmp"))
    tmp.chmod(0o777)
    nodes, rc = [], 1
    try:
        stop_stale()
        ensure_netns(args.ns_a, args.ns_b)

        a = Node("A", args.ns_a, tmp / "soip_a_ci.log", soip, args.modulation, args.soip_args)
        b = Node("B", args.ns_b, tmp / "soip_b_ci.log", soip, args.modulation, args.soip_args)

        if args.cmd == "sched":
            a.cmd.extend(["--sched-stats", "--log-sched", "info"])

        print(f"=== 2. Запуск Node A ({args.ns_a}) и Node B ({args.ns_b}) с модуляцией {args.modulation} ===")
        a.start()
        nodes.append(a)
        time.sleep(3)
        b.start()
        nodes.append(b)
        print(f"Узлы запущены (PID A: {a.pid}, PID B: {b.pid}). Ожидание синхронизации линка...")
        wait_link(nodes, args)

        window = (run_ping if args.cmd == "ping" else run_speed)(args, tmp)

        for n in nodes:  # остановка узлов для фиксации финальной статистики DSP
            n.stop()
        rc = run_parser(args, tmp, b.log, window)
    except TestError as e:
        print(f"❌ Ошибка: {e}")
    except KeyboardInterrupt:
        print("\nПрервано.")
    finally:
        for n in nodes:
            n.stop()
        restore_tty()
        print(f"Логи оставлены в: {tmp}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
