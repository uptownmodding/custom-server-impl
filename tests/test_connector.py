"""Exercise the actual native transport against an isolated loopback HTTP mock.

Build with build-server.ps1 -Test, or pass --harness PATH. No game server
or PostgreSQL instance is started or contacted. Only owned child processes stop.
"""
from __future__ import annotations

import argparse
import pathlib
import queue
import secrets
import socketserver
import subprocess
import threading
import time
import unittest
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parents[1]
HARNESS = ROOT / "bin/transport-harness.exe"
SLOW = False


class MockHandler(socketserver.StreamRequestHandler):
    def handle(self):
        self.connection.settimeout(7)
        first = self.rfile.readline().decode("ascii").rstrip("\r\n")
        headers = {}
        while True:
            line = self.rfile.readline()
            if line == b"\r\n":
                break
            if not line:
                return
            name, value = line.decode("ascii").split(":", 1)
            headers[name.lower()] = value.strip()
        body = self.rfile.read(int(headers["content-length"]))
        fields = urllib.parse.parse_qs(body.decode("ascii"), keep_blank_values=True)
        self.server.requests.put((first, headers, fields, body))
        op = fields["op"][0]
        if op in ("hold", "orphan"):
            self.server.release.wait(7)
        if op == "timeout":
            self.server.release.wait(6)
        if op == "trickle":
            try:
                for byte in b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nOK|1|2|3|4":
                    self.wfile.write(bytes([byte]))
                    self.wfile.flush()
                    time.sleep(0.2)
            except (OSError, ValueError):
                pass
            return
        reply = self.server.responses.get(op)
        if reply is None:
            payload = b"ERR|denied\n" if op == "denied" else b"OK|100|2|0|7\n1=9\n2=10\n"
            code = b"403 Forbidden" if op == "denied" else b"200 OK"
            reply = b"HTTP/1.1 " + code + b"\r\nContent-Length: " + str(len(payload)).encode() + b"\r\n\r\n" + payload
        try:
            self.wfile.write(reply)
        except OSError:
            pass


class MockServer(socketserver.ThreadingTCPServer):
    daemon_threads = True
    block_on_close = False


class ConnectorTests(unittest.TestCase):
    def setUp(self):
        self.mock = MockServer(("127.0.0.1", 0), MockHandler)
        self.mock.requests = queue.Queue()
        self.mock.release = threading.Event()
        self.mock.responses = {}
        self.thread = threading.Thread(target=self.mock.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True)
        self.thread.start()
        self.proc = subprocess.Popen([str(HARNESS)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, encoding="utf-8", bufsize=1)
        self.lines = queue.Queue()
        self.reader = threading.Thread(target=self.read_output, daemon=True)
        self.reader.start()
        self.token = secrets.token_urlsafe(24)
        self.configure()

    def read_output(self):
        for line in self.proc.stdout:
            self.lines.put(line.rstrip("\r\n"))

    def tearDown(self):
        self.mock.release.set()
        try:
            self.command("QUIT", reply=False)
            self.proc.wait(timeout=2)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()  # Only the harness process created by this test.
            self.proc.wait(timeout=2)
        self.proc.stdin.close()
        self.reader.join(timeout=2)
        self.proc.stdout.close()
        error = self.proc.stderr.read()
        self.proc.stderr.close()
        self.mock.shutdown()
        self.mock.server_close()
        self.thread.join(timeout=2)
        self.assertFalse(error, error)
        self.assertEqual(self.proc.returncode, 0)

    def command(self, *parts, reply=True):
        self.proc.stdin.write("\t".join(map(str, parts)) + "\n")
        self.proc.stdin.flush()
        return self.lines.get(timeout=8) if reply else None

    def configure(self, host="127.0.0.1", token=None, port=None):
        self.assertEqual(self.command("CONFIG", host, port or self.mock.server_address[1],
                                      self.token if token is None else token), "CONFIGURED")

    def submit(self, operation="load", guid="guid", event="event", payload=""):
        return int(self.command("SUBMIT", operation, guid, event, payload))

    def finish(self, handle, timeout=7):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            status = self.command("STATUS", handle)
            if status == "1":
                return self.command("RESULT", handle)
            self.assertEqual(status, "0")
            time.sleep(0.01)
        self.fail("native request did not complete within its bound")

    def raw(self, op, payload, headers=b"", code=b"200 OK"):
        self.mock.responses[op] = (b"HTTP/1.1 " + code + b"\r\nContent-Length: " +
                                   str(len(payload)).encode() + b"\r\n" + headers + b"\r\n" + payload)

    def test_roundtrip_form_encoding_auth_and_consumption(self):
        values = ("load+&= /%", "guid&\"=+", "event ?=+", "id=7&xp=1+2 /% caf\u00e9")
        handle = self.submit(*values)
        self.assertGreater(handle, 0)
        self.assertEqual(self.finish(handle), "OK|100|2|0|7\\n1=9\\n2=10\\n")
        first, headers, fields, body = self.mock.requests.get(timeout=2)
        self.assertEqual(first, "POST /rpc HTTP/1.1")
        self.assertEqual(headers["authorization"], "Bearer " + self.token)
        self.assertEqual(headers["content-type"], "application/x-www-form-urlencoded")
        self.assertEqual(fields, {key: [value] for key, value in zip(("op", "guid", "event_id", "payload"), values)})
        self.assertIn(b"%26", body)
        self.assertIn(b"%C3%A9", body)
        self.assertEqual(self.command("STATUS", handle), "-1")
        self.assertEqual(self.command("RESULT", handle), "")

    def test_configuration_and_header_injection_rejected(self):
        for host in ("192.168.1.1", "localhost", "2130706433", "127.1", "127.0.0.01", "127.0.0.1/x"):
            self.configure(host=host)
            self.assertEqual(self.submit(), 0, host)
        for token in ("", "bad token", "bad:token", "bad\\r\\nX:x", "a=b"):
            self.configure(token=token)
            self.assertEqual(self.submit(), 0)
        self.configure(port=65536)
        self.assertEqual(self.submit(), 0)
        self.assertTrue(self.mock.requests.empty())

    def test_encoded_body_limit(self):
        prefix = len("op=load&guid=guid&event_id=event&payload=")
        handle = self.submit(payload="x" * (16384 - prefix))
        self.assertGreater(handle, 0)
        self.finish(handle)
        self.assertEqual(self.submit(payload="x" * (16385 - prefix)), 0)
        self.assertEqual(self.submit(payload="&" * 6000), 0)
        self.assertEqual(self.submit(operation=""), 0)

    def test_pending_is_nonblocking_and_not_consumed_or_cancelled(self):
        start = time.monotonic()
        handle = self.submit("hold")
        self.mock.requests.get(timeout=2)
        self.assertEqual(self.command("STATUS", handle), "0")
        self.assertEqual(self.command("RESULT", handle), "")
        self.assertEqual(self.command("CANCEL", handle), "0")
        self.assertLess(time.monotonic() - start, 1.5)
        self.mock.release.set()
        self.finish(handle)

    def test_queue_full_no_handle_alias_and_completed_cancel(self):
        handles = [self.submit("hold") for _ in range(256)]
        self.assertEqual(len(set(handles)), 256)
        self.assertTrue(all(handle > 0 for handle in handles))
        self.assertEqual(self.submit(), 0)
        self.mock.release.set()
        old = handles[0]
        deadline = time.monotonic() + 5
        while self.command("STATUS", old) == "0" and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual(self.command("CANCEL", old), "1")
        self.assertEqual(self.command("STATUS", old), "-1")
        newer = self.submit()
        self.assertGreater(newer, max(handles))
        self.finish(newer)

    def test_service_error_is_completed_even_http_error(self):
        self.assertEqual(self.finish(self.submit("denied")), "ERR|denied\\n")

    def test_disconnect_or_orphan_does_not_abort_work(self):
        orphan = self.submit("orphan")
        self.mock.requests.get(timeout=2)
        other = self.submit()
        self.finish(other)
        self.assertEqual(self.command("CANCEL", orphan), "0")
        self.mock.release.set()
        self.finish(orphan)

    def test_connection_refused_is_completed(self):
        # Bind but do not listen: keep the port reserved against unrelated use.
        import socket
        with socket.socket() as guard:
            guard.bind(("127.0.0.1", 0))
            self.configure(port=guard.getsockname()[1])
            self.assertEqual(self.finish(self.submit()), "ERR|transport")

    def test_absolute_timeout_even_trickling_headers(self):
        start = time.monotonic()
        response = self.finish(self.submit("trickle"))
        self.assertEqual(response, "ERR|timeout")
        self.assertGreater(time.monotonic() - start, 4.5)
        self.assertLess(time.monotonic() - start, 6.5)

    def test_line_length_and_crlf(self):
        self.raw("valid", b"OK|1|2|3|4\r\n" + b"x" * 900 + b"\r\n")
        self.assertTrue(self.finish(self.submit("valid")).startswith("OK|"))
        self.raw("long", b"OK|1|2|3|4\n" + b"x" * 901)
        self.assertEqual(self.finish(self.submit("long")), "ERR|reply_format")
        self.raw("control", b"OK|1|2|3|4\nabc\x00def")
        self.assertEqual(self.finish(self.submit("control")), "ERR|http_framing")
        self.raw("barecr", b"OK|1|2|3|4\rx")
        self.assertEqual(self.finish(self.submit("barecr")), "ERR|reply_format")

    def test_reply_size_and_line_count(self):
        payload = b"OK|1|2|3|4\n" + (b"x" * 899 + b"\n") * 36
        payload += b"x" * (32768 - len(payload))
        self.raw("cap", payload)
        self.assertTrue(self.finish(self.submit("cap")).startswith("OK|"))
        self.raw("overflow", payload + b"x")
        self.assertTrue(self.finish(self.submit("overflow")).startswith("ERR|"))
        self.raw("manylines", b"OK|1|2|3|4\n" + b"x\n" * 1024)
        self.assertEqual(self.finish(self.submit("manylines")), "ERR|reply_format")

    def test_close_delimited_and_truncation(self):
        self.mock.responses["close"] = b"HTTP/1.0 200 OK\r\n\r\nOK|1|2|3|4"
        self.assertEqual(self.finish(self.submit("close")), "OK|1|2|3|4")
        self.mock.responses["truncated"] = b"HTTP/1.1 200 OK\r\nContent-Length: 200\r\n\r\nOK|1|2|3|4"
        self.assertEqual(self.finish(self.submit("truncated")), "ERR|http_framing")
        self.mock.responses["chunked"] = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"
        self.assertEqual(self.finish(self.submit("chunked")), "ERR|http_framing")

    def test_bad_http_headers_status_and_body(self):
        self.raw("duplicate", b"OK|1|2|3|4", headers=b"Content-Length: 10\r\n")
        self.assertEqual(self.finish(self.submit("duplicate")), "ERR|http_framing")
        self.raw("status", b"OK|1|2|3|4", code=b"302 Found")
        self.assertEqual(self.finish(self.submit("status")), "ERR|http_status")
        self.raw("json", b'{"ok":true}')
        self.assertEqual(self.finish(self.submit("json")), "ERR|reply_format")
        self.mock.responses["largeheaders"] = b"HTTP/1.1 200 OK\r\nX-Long: " + b"x" * 8300 + b"\r\n\r\n"
        self.assertEqual(self.finish(self.submit("largeheaders")), "ERR|http_headers")

    def test_invalid_handles(self):
        for handle in (-1, 0, 2147483647):
            self.assertEqual(self.command("STATUS", handle), "-1")
            self.assertEqual(self.command("CANCEL", handle), "0")
            self.assertEqual(self.command("RESULT", handle), "")

    def test_completed_ttl(self):
        if not SLOW:
            self.skipTest("use --slow for real 60-second completed TTL")
        handle = self.submit()
        deadline = time.monotonic() + 5
        while self.command("STATUS", handle) != "1":
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)
        time.sleep(60.2)
        self.assertEqual(self.command("STATUS", handle), "-1")
        self.assertGreater(self.submit(), handle)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--harness", type=pathlib.Path, default=HARNESS)
    parser.add_argument("--slow", action="store_true")
    args = parser.parse_args()
    HARNESS = args.harness.resolve()
    SLOW = args.slow

    if not HARNESS.is_file():
        parser.error("Build the native harness first with build-server.ps1 -Test")
    unittest.main(argv=[__file__], verbosity=2)
