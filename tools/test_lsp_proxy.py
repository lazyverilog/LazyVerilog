#!/usr/bin/env python3
"""Tests for tools/lsp_proxy.py.

Usage:
    python tools/test_lsp_proxy.py

Tests marked expectedFailure describe defects lsp_proxy.py still has. Drop the
marker together with the fix.
"""
import io
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True

import lsp_proxy  # noqa: E402

PROXY = os.path.abspath(lsp_proxy.__file__)


def frame(body: bytes) -> bytes:
    return b"Content-Length: %d\r\n\r\n%s" % (len(body), body)


class PipeTest(unittest.TestCase):
    def pipe_with(self, data: bytes) -> int:
        """Read end of a pipe holding data (keep it small) followed by EOF."""
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        os.write(w, data)
        os.close(w)
        return r


class WriteMessageTest(unittest.TestCase):
    def written(self, limit: int, body: bytes) -> bytes:
        """What reaches the fd when one os.write takes at most limit bytes."""
        out = bytearray()

        def short_write(_fd, data):
            chunk = bytes(data[:limit])
            out.extend(chunk)
            return len(chunk)

        with mock.patch.object(lsp_proxy.os, "write", short_write):
            lsp_proxy.write_message(99, body)
        return bytes(out)

    def test_frames_body_with_its_byte_length(self):
        body = '{"x":"한"}'.encode("utf-8")
        self.assertEqual(self.written(1 << 20, body), frame(body))

    @unittest.expectedFailure
    def test_finishes_a_partial_write(self):
        body = b'{"x":"' + b"a" * 1000 + b'"}'
        self.assertEqual(self.written(64, body), frame(body))


class ReadMessageTest(PipeTest):
    def forward(self, data: bytes):
        """Run forward_loop over data; return (bytes forwarded, done flag)."""
        src = self.pipe_with(data)
        r, w = os.pipe()
        self.addCleanup(os.close, r)
        done = threading.Event()
        try:
            lsp_proxy.forward_loop(src, w, "C->S", io.StringIO(), done)
        finally:
            os.close(w)
        return os.read(r, 4096), done.is_set()

    def test_reads_consecutive_messages(self):
        fd = self.pipe_with(frame(b'{"id":1}') + frame(b'{"id":2}'))
        self.assertEqual(lsp_proxy.read_message(fd)[1], b'{"id":1}')
        self.assertEqual(lsp_proxy.read_message(fd)[1], b'{"id":2}')
        self.assertEqual(lsp_proxy.read_message(fd), (None, None))

    def test_eof_inside_body_is_eof(self):
        fd = self.pipe_with(b"Content-Length: 10\r\n\r\nabc")
        self.assertEqual(lsp_proxy.read_message(fd), (None, None))

    @unittest.expectedFailure
    def test_non_numeric_length_ends_the_loop_without_raising(self):
        forwarded, done = self.forward(b"Content-Length: abc\r\n\r\n{}")
        self.assertEqual((forwarded, done), (b"", True))

    @unittest.expectedFailure
    def test_missing_length_forwards_nothing(self):
        forwarded, done = self.forward(b"Content-Type: x\r\n\r\n")
        self.assertEqual((forwarded, done), (b"", True))


class ShutdownTest(unittest.TestCase):
    def run_proxy(self, server_code: str, stdin: bytes):
        """Run the proxy around a Python server, then close its stdin."""
        with tempfile.TemporaryDirectory() as tmp:
            # The server leaves on its own after 20s so a hung proxy cannot
            # outlive the test.
            server = (
                "import os, sys, threading\n"
                "t = threading.Timer(20, os._exit, (3,)); t.daemon = True; t.start()\n"
                + server_code
            )
            proc = subprocess.Popen(
                [sys.executable, PROXY, os.path.join(tmp, "proxy.log"),
                 sys.executable, "-c", server],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                env=dict(os.environ, PYTHONUTF8="1"),
            )
            try:
                out, _ = proc.communicate(stdin, timeout=10)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()  # waits for the server to drop the pipes
            return out

    def test_exits_after_the_server_exits(self):
        reply = frame(b'{"id":1}')
        code = f"sys.stdout.buffer.write({reply!r}); sys.stdout.flush()\n"
        self.assertEqual(self.run_proxy(code, b""), reply)

    @unittest.expectedFailure
    def test_client_eof_reaches_the_server(self):
        self.run_proxy("sys.stdin.buffer.read()\n", b"")


if __name__ == "__main__":
    unittest.main()
