#!/usr/bin/env python3
"""Tests for tools/lsp_client.py.  Run: python3 -I tools/test_lsp_client.py"""
from __future__ import annotations

import json
import math
import sys
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))  # -I drops the script dir

import lsp_client  # noqa: E402


def framed(body: bytes, extra_headers: bytes = b"") -> bytes:
    """A frame built by hand, so reading is not tested against frame() itself."""
    return b"Content-Length: %d\r\n%s\r\n%s" % (len(body), extra_headers, body)


def note(method: str, params: dict | None = None) -> bytes:
    return json.dumps({"jsonrpc": "2.0", "method": method, "params": params or {}},
                      ensure_ascii=False).encode()


# Writes each chunk on its own, with a pause so that it arrives on its own.
WRITE_CHUNKS = """
import sys, time
for chunk in {chunks!r}:
    sys.stdout.buffer.write(chunk)
    sys.stdout.buffer.flush()
    time.sleep({pause})
"""

# Reads `size` raw bytes from stdin and reports them in a notification.
REPORT_STDIN = """
import json, sys
data = sys.stdin.buffer.read({size})
body = json.dumps({{"jsonrpc": "2.0", "method": "got",
                    "params": {{"raw": data.decode("latin-1")}}}}).encode()
sys.stdout.buffer.write(b"Content-Length: %d\\r\\n\\r\\n" % len(body) + body)
"""


# A scripted server: read() takes the client's next message, send() writes one.
SERVER = r"""
import json, sys, time

def read():
    header = b""
    while not header.endswith(b"\r\n\r\n"):
        ch = sys.stdin.buffer.read(1)
        if not ch:
            sys.exit(0)
        header += ch
    return json.loads(sys.stdin.buffer.read(int(header.split()[1])))

def send(**fields):
    body = json.dumps({"jsonrpc": "2.0", **fields}).encode()
    sys.stdout.buffer.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    sys.stdout.buffer.flush()
"""


class Frame(unittest.TestCase):
    def test_header_then_json_body(self):
        data = lsp_client.frame({"id": 1})
        self.assertEqual(data, b'Content-Length: 9\r\n\r\n{"id": 1}')

    def test_content_length_is_the_body_size_in_bytes(self):
        obj = {"text": "한글 \U0001F600\r\n"}
        header, body = lsp_client.frame(obj).split(b"\r\n\r\n", 1)
        self.assertEqual(header, b"Content-Length: %d" % len(body))
        self.assertEqual(json.loads(body), obj)


class ClientCase(unittest.TestCase):
    def client(self, script: str) -> lsp_client.Client:
        client = lsp_client.Client([sys.executable, "-I", "-c", script], cwd=str(HERE))
        self.addCleanup(self.stop, client)
        return client

    def stop(self, client: lsp_client.Client):
        client.proc.kill()
        client.proc.wait()
        with client.cv:
            client.cv.wait_for(lambda: client.eof, timeout=60)
        for pipe in (client.proc.stdin, client.proc.stdout):
            try:
                pipe.close()
            except OSError:
                pass  # unflushed bytes for a dead child


class Reading(ClientCase):
    def read_all(self, *chunks: bytes, pause: float = 0) -> lsp_client.Client:
        """A client that has read everything a server wrote before exiting."""
        client = self.client(WRITE_CHUNKS.format(chunks=list(chunks), pause=pause))
        with client.cv:
            self.assertTrue(client.cv.wait_for(lambda: client.eof, timeout=60),
                            "the reader never reached the end of the stream")
        return client

    def methods(self, client: lsp_client.Client) -> list[str]:
        return [method for _, method, _ in client.notifications]

    def test_back_to_back_messages_in_one_write(self):
        client = self.read_all(framed(note("a")) + framed(note("b")) + framed(note("c")))
        self.assertEqual(self.methods(client), ["a", "b", "c"])
        self.assertEqual(client.bad_messages, [])

    def test_message_split_inside_header_and_body(self):
        data = framed(note("a", {"n": 1}))
        body_at = data.index(b"\r\n\r\n") + 4
        client = self.read_all(data[:7], data[7:body_at - 1], data[body_at - 1:body_at + 5],
                               data[body_at + 5:], pause=0.05)
        self.assertEqual([n[1:] for n in client.notifications], [("a", {"n": 1})])

    def test_content_length_counts_bytes_not_characters(self):
        text = "한글 \U0001F600"
        client = self.read_all(framed(note("a", {"text": text})) + framed(note("b")))
        self.assertEqual(self.methods(client), ["a", "b"])
        self.assertEqual(client.notifications[0][2], {"text": text})

    def test_other_headers_are_ignored(self):
        extra = b"Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n"
        client = self.read_all(framed(note("a"), extra) + framed(note("b")))
        self.assertEqual(self.methods(client), ["a", "b"])

    def test_body_that_is_not_json_does_not_lose_the_next_message(self):
        client = self.read_all(framed(b"{oops") + framed(b'"\xff"') + framed(note("a")))
        self.assertEqual(client.bad_messages, [b"{oops", b'"\xff"'])
        self.assertEqual(self.methods(client), ["a"])

    def test_stream_ending_inside_a_header_is_eof(self):
        client = self.read_all(framed(note("a")) + b"Content-Len")
        self.assertEqual(self.methods(client), ["a"])
        self.assertEqual(client.bad_messages, [])


class Writing(ClientCase):
    def test_messages_reach_the_server_framed_and_in_order(self):
        sent = [{"jsonrpc": "2.0", "method": "a", "params": {"text": "한글\n"}},
                {"jsonrpc": "2.0", "method": "b", "params": {}}]
        expected = b"".join(lsp_client.frame(obj) for obj in sent)
        client = self.client(REPORT_STDIN.format(size=len(expected)))
        for obj in sent:
            client.notify(obj["method"], obj["params"])
        with client.cv:
            self.assertTrue(client.cv.wait_for(lambda: client.notifications, timeout=60))
        self.assertEqual(client.notifications[0][2]["raw"].encode("latin-1"), expected)

class Matching(ClientCase):
    def test_request_sends_a_new_id_and_returns_its_response(self):
        client = self.client(SERVER + """
while True:
    msg = read()
    send(id=msg["id"], result=[msg["method"], msg["params"]])
""")
        ms, first = client.request("m/a", {"n": 1}, timeout=60)
        _, second = client.request("m/b", {}, timeout=60)
        self.assertEqual((first["id"], first["result"]), (1, ["m/a", {"n": 1}]))
        self.assertEqual((second["id"], second["result"]), (2, ["m/b", {}]))
        self.assertGreaterEqual(ms, 0)
        self.assertEqual(client.responses, {})

    def test_error_response_is_returned_not_raised(self):
        client = self.client(SERVER + """
send(id=read()["id"], error={"code": -32601, "message": "no"})
read()
""")
        _, msg = client.request("m", {}, timeout=60)
        self.assertEqual(msg["error"], {"code": -32601, "message": "no"})

    def test_response_to_another_id_is_not_taken(self):
        client = self.client(SERVER + """
rid = read()["id"]
send(id=rid + 1, result="other")
send(id=str(rid), result="string id")
send(id=rid, result="mine")
read()
read()
""")
        self.assertEqual(client.request("m", {}, timeout=60)[1]["result"], "mine")
        # The early answer to id 2 was kept for the request that gets that id.
        self.assertEqual(client.request("m", {}, timeout=60)[1]["result"], "other")

    def test_server_request_with_the_same_id_is_answered_not_taken(self):
        client = self.client(SERVER + """
rid = read()["id"]
send(id=rid, method="server/asks", params={})
send(id=rid, result=read())
read()
""")
        _, msg = client.request("m", {}, timeout=60)
        self.assertEqual(msg["result"], {"jsonrpc": "2.0", "id": 1, "result": None})


class Timeout(ClientCase):
    def assert_times_out(self, client: lsp_client.Client):
        start = time.monotonic()
        with self.assertRaises(TimeoutError) as caught:
            client.request("m/slow", {}, timeout=0.5)
        self.assertLess(time.monotonic() - start, 20)
        self.assertIn("m/slow", str(caught.exception))

    def test_unanswered_request_times_out(self):
        self.assert_times_out(self.client(SERVER + "read()\nread()\n"))

    def test_notifications_do_not_restart_the_timeout(self):
        self.assert_times_out(self.client(SERVER + """
read()
for _ in range(1000):
    send(method="$/progress", params={})
    time.sleep(0.05)
"""))

    def test_late_response_does_not_answer_the_next_request(self):
        client = self.client(SERVER + """
first = read()["id"]
second = read()["id"]
send(id=first, result="late")
send(id=second, result="on time")
read()
""")
        with self.assertRaises(TimeoutError):
            client.request("m", {}, timeout=0.2)
        self.assertEqual(client.request("m", {}, timeout=60)[1]["result"], "on time")

    def test_wait_diagnostics_finds_the_uri_after_the_time_given(self):
        client = self.client(SERVER + """
read()
send(method="textDocument/publishDiagnostics", params={"uri": "file:///other"})
send(method="textDocument/publishDiagnostics", params={"uri": "file:///a"})
read()
""")
        after = time.monotonic()
        client.notify("go", {})
        self.assertGreaterEqual(client.wait_diagnostics("file:///a", after, timeout=60), 0)
        self.assertTrue(math.isnan(
            client.wait_diagnostics("file:///a", time.monotonic() + 1, timeout=0.2)))

    def test_notifications_do_not_restart_the_diagnostics_timeout(self):
        client = self.client(SERVER + """
for _ in range(1000):
    send(method="$/progress", params={})
    time.sleep(0.05)
""")
        start = time.monotonic()
        self.assertTrue(math.isnan(client.wait_diagnostics("file:///a", start, timeout=0.5)))
        self.assertLess(time.monotonic() - start, 20)

class ServerDeath(ClientCase):
    def assert_exit_is_reported(self, client: lsp_client.Client, code: int | None = None):
        """A request fails as soon as the server is gone, not at its timeout."""
        start = time.monotonic()
        with self.assertRaises(lsp_client.ServerExited) as caught:
            client.request("m/x", {}, timeout=120)
        self.assertLess(time.monotonic() - start, 60)
        self.assertIn("m/x", str(caught.exception))
        if code is not None:
            self.assertIn(f"code {code}", str(caught.exception))

    def wait_eof(self, client: lsp_client.Client):
        with client.cv:
            self.assertTrue(client.cv.wait_for(lambda: client.eof, timeout=60))

    def test_exit_while_a_request_waits(self):
        self.assert_exit_is_reported(self.client(SERVER + "read()\nsys.exit(3)\n"), code=3)

    def test_server_exited_is_still_a_timeout_error(self):
        # Callers such as rename_smoke.py treat TimeoutError as "no reply".
        self.assertTrue(issubclass(lsp_client.ServerExited, TimeoutError))

    def test_request_after_the_server_is_gone(self):
        client = self.client("raise SystemExit(4)")
        self.wait_eof(client)
        self.assert_exit_is_reported(client, code=4)
        self.assert_exit_is_reported(client, code=4)
        client.notify("still/quiet", {})

    def test_response_sent_before_exit_is_still_returned(self):
        client = self.client(SERVER + """
send(id=read()["id"], result="last words")
""")
        client.send({"jsonrpc": "2.0", "id": 1, "method": "m", "params": {}})
        self.wait_eof(client)
        self.assertEqual(client.request("m", {}, timeout=60)[1]["result"], "last words")

    def test_exit_inside_a_body_is_not_a_bad_message(self):
        client = self.client(SERVER + """
read()
sys.stdout.buffer.write(b'Content-Length: 100\\r\\n\\r\\n{"id": 1')
""")
        self.assert_exit_is_reported(client)
        self.assertEqual(client.bad_messages, [])

    def test_header_without_a_length_ends_the_session(self):
        # What a dying server's stray print to stdout looks like.
        client = self.client(SERVER + """
read()
sys.stdout.buffer.write(b"Assertion failed!\\r\\n\\r\\n")
sys.stdout.buffer.flush()
read()
""")
        self.assert_exit_is_reported(client)
        self.assertEqual(client.bad_messages, [b"Assertion failed!\r\n\r\n"])

    def test_message_that_is_not_an_object(self):
        client = self.client(SERVER + """
rid = read()["id"]
sys.stdout.buffer.write(b"Content-Length: 1\\r\\n\\r\\n5")
send(id=rid, result="ok")
read()
""")
        self.assertEqual(client.request("m", {}, timeout=60)[1]["result"], "ok")
        self.assertEqual(client.bad_messages, [b"5"])

    def test_wait_diagnostics_returns_when_the_server_is_gone(self):
        client = self.client("pass")
        start = time.monotonic()
        self.assertTrue(math.isnan(client.wait_diagnostics("file:///a", start, timeout=120)))
        self.assertLess(time.monotonic() - start, 60)


if __name__ == "__main__":
    unittest.main()
