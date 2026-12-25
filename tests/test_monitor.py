"""C側のテスト。gcc でビルドして、一時フォルダの中で動かす(build/ と logs/ には触れない)。"""
import csv
import json
import os
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIBRARIES = ["-lpsapi", "-lws2_32", "-liphlpapi"]


def build(source, output):
    result = subprocess.run(
        ["gcc", "-Wall", str(ROOT / source), "-o", str(output), *LIBRARIES],
        capture_output=True, text=True, encoding="utf-8", errors="replace",
    )
    if result.returncode != 0:
        raise AssertionError(f"{source} のビルドに失敗しました\n{result.stderr}")


@unittest.skipUnless(os.name == "nt", "Windows 専用")
class MonitorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if shutil.which("gcc") is None:
            raise AssertionError("gcc が見つかりません(MinGW を入れて、PATH に追加してください)")
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.bin = Path(folder.name)
        build("src/main.c", cls.bin / "monitor.exe")
        build("tests/test_core.c", cls.bin / "test_core.exe")

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)

    def start_monitor(self):
        with socket.create_server(("127.0.0.1", 0)) as probe:
            self.port = probe.getsockname()[1]   # 空いているポートを借りる
        env = {**os.environ, "MONITOR_HOST": "127.0.0.1",
               "MONITOR_PORT": str(self.port), "MONITOR_INTERVAL_MS": "1000"}
        process = subprocess.Popen(
            [str(self.bin / "monitor.exe")], cwd=self.work, env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP,
        )
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        return process

    def connect(self):
        deadline = time.monotonic() + 10
        while True:
            try:
                client = socket.create_connection(("127.0.0.1", self.port), timeout=10)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        reader = client.makefile("r", encoding="utf-8")
        self.addCleanup(client.close)
        self.addCleanup(reader.close)
        return client, reader

    def test_core_functions(self):
        result = subprocess.run([str(self.bin / "test_core.exe")], cwd=self.work, timeout=30,
                                capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_broadcast_csv_and_shutdown(self):
        process = self.start_monitor()
        first, first_reader = self.connect()
        _, second_reader = self.connect()

        # つながっている全員に、同じ計測値が届く
        line = first_reader.readline()
        self.assertEqual(second_reader.readline(), line)
        record = json.loads(line)
        self.assertEqual(list(record), ["timestamp", "cpu", "memory", "disk",
                                        "network_rx_kbps", "network_tx_kbps"])
        for name in ("cpu", "memory", "disk"):
            self.assertTrue(0 <= record[name] <= 100, record)

        # あとから来た人には、次の計測を待たずに、直近の値が届く
        _, late_reader = self.connect()
        self.assertIn(late_reader.readline(), (line, first_reader.readline()))

        # 1 人が切断しても、ほかの人への配信は続く
        first_reader.close()
        first.close()
        for _ in range(2):
            json.loads(second_reader.readline())

        # Ctrl+Break で、きちんと終わる
        process.send_signal(signal.CTRL_BREAK_EVENT)
        self.assertEqual(process.wait(timeout=10), 0)

        # 届いた値は、CSV にも残っている
        with open(self.work / "logs" / "system_monitor.csv", encoding="utf-8", newline="") as file:
            rows = list(csv.DictReader(file))
        self.assertGreaterEqual(len(rows), 3)
        self.assertEqual(rows[0]["timestamp"], record["timestamp"])
        self.assertEqual(float(rows[0]["cpu_usage"]), record["cpu"])
        self.assertFalse((self.work / "logs" / "error.log").exists())

    def test_ninth_client_is_rejected(self):
        self.start_monitor()
        readers = [self.connect()[1] for _ in range(8)]
        for reader in readers:
            self.assertTrue(reader.readline())

        _, rejected = self.connect()
        self.assertEqual(rejected.readline(), "")   # 何も届かずに、切断される
        self.assertTrue(readers[0].readline())      # ほかの人には、影響しない


if __name__ == "__main__":
    unittest.main()
