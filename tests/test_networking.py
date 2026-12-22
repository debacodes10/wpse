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
STATUS_OK = 0


def request(opcode, key, value=b""):
    return struct.pack("!BBHI", 0x32, opcode, len(key), len(value)) + key + value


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


class NetworkingIntegrationTests(unittest.TestCase):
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

    def send_set(self, key, value):
        with socket.create_connection(("127.0.0.1", PORT), timeout=2) as client:
            client.settimeout(3)
            client.sendall(request(0x02, key, value))
            self.assertEqual(recv_response(client), (STATUS_OK, b""))

    def test_request_arriving_one_byte_at_a_time(self):
        key = b"bytewise"
        value = b"fragmented"
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=2) as client:
                    client.settimeout(3)
                    for byte in request(0x02, key, value):
                        client.sendall(bytes((byte,)))
                        time.sleep(0.001)
                    self.assertEqual(recv_response(client), (STATUS_OK, b""))

                with socket.create_connection(("127.0.0.1", PORT), timeout=2) as client:
                    client.settimeout(3)
                    client.sendall(request(0x01, key))
                    self.assertEqual(recv_response(client), (STATUS_OK, value))
            finally:
                self.stop_server(server)

    def test_pipelined_requests_return_ordered_frames(self):
        key = b"pipeline"
        value = b"first\nresponse\x00"
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=2) as client:
                    client.settimeout(3)
                    client.sendall(request(0x02, key, value) + request(0x01, key) + request(0x01, b"missing"))
                    self.assertEqual(recv_response(client), (STATUS_OK, b""))
                    self.assertEqual(recv_response(client), (STATUS_OK, value))
                    self.assertEqual(recv_response(client), (1, b""))
            finally:
                self.stop_server(server)

    def test_disconnect_mid_request_does_not_affect_other_clients(self):
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                client = socket.create_connection(("127.0.0.1", PORT), timeout=2)
                client.settimeout(2)
                valid = request(0x02, b"before-drop", b"ok")
                partial = struct.pack("!BBHI", 0x32, 0x02, 5, 6) + b"ab"
                client.sendall(valid + partial)
                client.shutdown(socket.SHUT_WR)
                self.assertEqual(recv_response(client), (STATUS_OK, b""))
                self.assertEqual(client.recv(1), b"")
                client.close()

                self.send_set(b"after-drop", b"still-alive")
                self.assertIsNone(server.poll())
            finally:
                self.stop_server(server)

    def test_disconnect_mid_response_does_not_raise_sigpipe(self):
        key = b"disconnect"
        value = b"0123456789abcdef"
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                self.send_set(key, value)
                client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                client.settimeout(3)
                client.connect(("127.0.0.1", PORT))
                get_request = request(0x01, key)
                client.sendall(get_request * 8000)
                self.assertEqual(recv_exact(client, 1), bytes((STATUS_OK,)))
                client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                client.close()

                self.send_set(b"after-rst", b"alive")
                self.assertIsNone(server.poll())
            finally:
                self.stop_server(server)

    def test_slow_reader_receives_all_bounded_queued_responses(self):
        key = b"slow-reader"
        value = b"slow-reader-1234"
        request_count = 6000
        response = bytes((STATUS_OK,)) + struct.pack("!I", len(value)) + value
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                self.send_set(key, value)
                client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                client.settimeout(10)
                client.connect(("127.0.0.1", PORT))
                client.sendall(request(0x01, key) * request_count)
                time.sleep(0.1)

                received = recv_exact(client, len(response) * request_count)
                self.assertEqual(received, response * request_count)
                client.close()
                self.assertIsNone(server.poll())
            finally:
                self.stop_server(server)

    def test_corrupt_tree_page_returns_internal_error(self):
        with tempfile.TemporaryDirectory() as db_dir:
            server = self.start_server(db_dir)
            try:
                self.send_set(b"present", b"value")
                database_path = Path(db_dir) / "engine.db"
                with database_path.open("r+b") as database:
                    database.seek(4096)
                    original = database.read(1)
                    database.seek(4096)
                    database.write(bytes((original[0] ^ 0xFF,)))
                    database.flush()

                with socket.create_connection(("127.0.0.1", PORT), timeout=2) as client:
                    client.settimeout(3)
                    client.sendall(request(0x01, b"not-cached"))
                    self.assertEqual(recv_response(client), (2, b""))
                self.assertIsNone(server.poll())
            finally:
                self.stop_server(server)


if __name__ == "__main__":
    unittest.main()
