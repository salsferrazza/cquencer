"""Build bin/cq, then run python3 tests/test_listener.py."""

from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest


CQ = Path(__file__).resolve().parents[1] / "bin" / "cq"


class ListenerTests(unittest.TestCase):
    def start(self, address):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        server = subprocess.Popen(
            [CQ, address, "239.255.0.1", "3002"], cwd=work.name,
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
        )
        self.addCleanup(server.stderr.close)
        self.addCleanup(server.wait, 3)
        self.addCleanup(server.kill)
        return server

    def test_ipv4_loopback(self):
        self.check_loopback(socket.AF_INET, "127.0.0.1", "127.0.0.1")

    @unittest.skipUnless(socket.has_ipv6, "IPv6 unavailable")
    def test_ipv6_loopback(self):
        self.check_loopback(socket.AF_INET6, "::1", "[::1]")

    def check_loopback(self, family, ip, host):
        with socket.socket(family) as probe:
            try:
                probe.bind((ip, 0))
            except OSError as error:
                if family == socket.AF_INET6:
                    self.skipTest(str(error))
                raise
            endpoint = probe.getsockname()[:2]
        server = self.start("%s:%d" % (host, endpoint[1]))
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if server.poll() is not None:
                self.fail(server.stderr.read())
            try:
                with socket.create_connection(endpoint, timeout=0.2):
                    return
            except ConnectionRefusedError:
                time.sleep(0.02)
        self.fail("listener was not ready")

    def test_invalid_addresses_do_not_fall_back_to_wildcard(self):
        for value in (":1234", "localhost:1234", "127.0.0.1:", "127.0.0.1:65536", "[::1:1234"):
            with self.subTest(address=value):
                self.assertNotEqual(self.start(value).wait(timeout=3), 0)


if __name__ == "__main__":
    unittest.main()
