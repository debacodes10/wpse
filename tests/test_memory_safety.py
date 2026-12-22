import os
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


def recv_exact(sock, length):
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise ConnectionError("connection closed before the response frame was complete")
        data.extend(chunk)
    return bytes(data)


def recv_response(sock):
    status, length = struct.unpack("!BI", recv_exact(sock, 5))
    return status, recv_exact(sock, length)


class MemorySafetyIntegrationTests(unittest.TestCase):
    def start_server(self, db_dir):
        server = subprocess.Popen(
            [str(SERVER)],
            cwd=db_dir,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if server.poll() is not None:
                self.fail(f"server exited during startup: {server.returncode}")
            try:
                socket.create_connection(("127.0.0.1", PORT), timeout=0.1).close()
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

    def test_set_get_round_trip(self):
        key = b"phase1-key"
        value = b"phase1-value"
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=1) as client:
                    client.sendall(struct.pack("!BBHI", 0x32, 0x02, len(key), len(value)) + key + value)
                    self.assertEqual(recv_response(client), (0, b""))

                with socket.create_connection(("127.0.0.1", PORT), timeout=1) as client:
                    client.sendall(struct.pack("!BBHI", 0x32, 0x01, len(key), 0) + key)
                    self.assertEqual(recv_response(client), (0, value))
            finally:
                self.stop_server(server)

    def test_uint32_max_value_length_does_not_crash_server(self):
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                client = socket.create_connection(("127.0.0.1", PORT), timeout=1)
                with client:
                    header = struct.pack("!BBHI", 0x32, 0x02, 1, 0xFFFFFFFF)
                    client.sendall(header + b"k")
                    client.settimeout(0.5)
                    self.assertEqual(client.recv(1), b"")

                self.assertIsNone(
                    server.poll(),
                    "server crashed while rejecting a UINT32_MAX value length",
                )
            finally:
                self.stop_server(server)

    def test_invalid_lengths_and_opcode_combinations_are_rejected(self):
        invalid_headers = [
            (0x01, 1025, 0),
            (0x02, 1, 0xFFFFFFFF),
            (0x01, 1, 1),
            (0x01, 0, 0),
        ]
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                for opcode, key_length, value_length in invalid_headers:
                    with self.subTest(opcode=opcode, value_length=value_length, key_length=key_length):
                        client = socket.create_connection(("127.0.0.1", PORT), timeout=1)
                        client.settimeout(1)
                        with client:
                            client.sendall(struct.pack("!BBHI", 0x32, opcode, key_length, value_length))
                            response = client.recv(128)
                        self.assertEqual(response, b"")
                self.assertIsNone(server.poll(), "server exited after rejecting an invalid request")
            finally:
                self.stop_server(server)


if __name__ == "__main__":
    unittest.main()
