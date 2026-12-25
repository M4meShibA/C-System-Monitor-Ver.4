"""live_monitor.py(受信側)のテスト。偽のサーバーから、いろいろな届き方をさせる。"""
import contextlib
import io
import json
import re
import socket
import sys
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

from live_monitor import LiveMonitor  # noqa: E402


def message(cpu):
    return json.dumps({
        "timestamp": "2026-09-01 12:00:00", "cpu": cpu, "memory": 58.2, "disk": 71.3,
        "network_rx_kbps": 120.5, "network_tx_kbps": 32.8,
    }).encode() + b"\n"


def wait_until(condition, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if condition():
            return True
        time.sleep(0.02)
    return False


class LiveMonitorTest(unittest.TestCase):
    def setUp(self):
        output = contextlib.redirect_stdout(io.StringIO())
        output.__enter__()
        self.addCleanup(output.__exit__, None, None, None)

        self.server = socket.create_server(("127.0.0.1", 0))
        self.server.settimeout(10)
        self.addCleanup(self.server.close)

    def connect(self, **options):
        self.monitor = LiveMonitor(port=self.server.getsockname()[1], **options)
        self.monitor.start()
        self.addCleanup(self.monitor.stop)
        return self.accept()

    def accept(self):
        connection, _ = self.server.accept()
        self.addCleanup(connection.close)   # stop() より先に閉じて、受信待ちを終わらせる
        return connection

    def cpus(self):
        return [item["cpu"] for item in self.monitor.get_data()]

    def test_message_split_and_joined(self):
        connection = self.connect()
        first = message(1)

        connection.sendall(first[:20])
        time.sleep(0.2)
        self.assertEqual(self.cpus(), [])   # 改行が来るまでは、まだ 1 件ではない

        connection.sendall(first[20:] + message(2) + message(3))
        self.assertTrue(wait_until(lambda: self.cpus() == [1.0, 2.0, 3.0]), self.cpus())

    def test_broken_lines_are_skipped(self):
        connection = self.connect()
        connection.sendall(b"not json\n" + b'{"cpu": 1}\n' + b"[]\n" + b"\n" + message("abc") + message(7))
        self.assertTrue(wait_until(lambda: self.cpus() == [7.0]), self.cpus())

    def test_history_keeps_only_the_latest(self):
        connection = self.connect(max_history=3)
        connection.sendall(b"".join(message(n) for n in range(6)))
        self.assertTrue(wait_until(lambda: self.cpus() == [3.0, 4.0, 5.0]), self.cpus())

    def test_reconnects_and_keeps_history(self):
        connection = self.connect()
        connection.sendall(message(1))
        self.assertTrue(wait_until(lambda: self.cpus() == [1.0]))
        connection.close()

        self.accept().sendall(message(2))
        self.assertTrue(wait_until(lambda: self.cpus() == [1.0, 2.0]), self.cpus())


class ThresholdTest(unittest.TestCase):
    def test_c_and_python_use_the_same_thresholds(self):
        c_source = (ROOT / "src" / "main.c").read_text(encoding="utf-8")
        dashboard = (ROOT / "python" / "dashboard.py").read_text(encoding="utf-8")
        for name in ("WARNING_THRESHOLD", "CRITICAL_THRESHOLD"):
            with self.subTest(name=name):
                in_c = re.search(rf"#define ALERT_{name}\s+([\d.]+)", c_source)
                in_python = re.search(rf"^{name} = ([\d.]+)", dashboard, re.M)
                self.assertEqual(float(in_c.group(1)), float(in_python.group(1)))


if __name__ == "__main__":
    unittest.main()
