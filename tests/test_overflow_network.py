import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SERVER = ROOT / "engine_server"
PORT = 8080


def request(opcode, key, value=b""):
    return struct.pack("!BBHI", 0x32, opcode, len(key), len(value)) + key + value


def recv_exact(sock, length):
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise ConnectionError("connection closed before frame completed")
        data.extend(chunk)
    return bytes(data)


def recv_response(sock):
    status, length = struct.unpack("!BI", recv_exact(sock, 5))
    return status, recv_exact(sock, length)


class OverflowNetworkTests(unittest.TestCase):
    def start_server(self, db_dir):
        server = subprocess.Popen(
            [str(SERVER)], cwd=db_dir,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if server.poll() is not None:
                self.fail(f"server exited during startup: {server.returncode}")
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=0.1):
                    return server
            except OSError:
                time.sleep(0.02)
        server.kill()
        server.wait()
        self.fail("server did not start listening")

    def stop_server(self, server):
        if server.poll() is None:
            server.send_signal(signal.SIGTERM)
            try:
                server.wait(timeout=2)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()

    def test_pipelined_large_gets_with_slow_reader(self):
        key = b"large-pipeline"
        value = bytes((index * 29) & 0xFF for index in range(4096))
        count = 10
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=3) as client:
                    client.settimeout(10)
                    client.sendall(request(0x02, key, value))
                    self.assertEqual(recv_response(client), (0, b""))

                self.stop_server(server)
                server = self.start_server(db_dir)

                client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                client.settimeout(15)
                client.connect(("127.0.0.1", PORT))
                client.sendall(request(0x01, key) * count)
                time.sleep(0.1)
                expected_frame = bytes((0,)) + struct.pack("!I", len(value)) + value
                self.assertEqual(recv_exact(client, len(expected_frame) * count), expected_frame * count)
                client.close()
                self.assertIsNone(server.poll())
            finally:
                self.stop_server(server)


if __name__ == "__main__":
    unittest.main()
