#!/usr/bin/env python3
"""Tests for tools/lsp_fuzz.py.  Run: python3 -I tools/test_lsp_fuzz.py"""
from __future__ import annotations

import json
import os
import random
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))  # -I drops the script dir

import lsp_fuzz  # noqa: E402

# --server is split POSIX-style, so the paths use forward slashes.
FAKE = f'"{Path(sys.executable).as_posix()}" -I "{(HERE / "fake_lsp_server.py").as_posix()}"'
CORPUS = HERE.parent / "tests" / "rtl" / "hpc60"

# Every provider the real server advertises (src/server.cpp).
SERVER_CAPABILITIES = {
    name: True for name in (
        "hoverProvider", "documentFormattingProvider", "documentRangeFormattingProvider",
        "definitionProvider", "referencesProvider", "documentHighlightProvider",
        "selectionRangeProvider", "workspaceSymbolProvider", "documentSymbolProvider",
        "signatureHelpProvider", "codeActionProvider", "inlayHintProvider",
        "foldingRangeProvider")
}
SERVER_CAPABILITIES["completionProvider"] = {"resolveProvider": False}
SERVER_CAPABILITIES["renameProvider"] = {"prepareProvider": True}
SERVER_CAPABILITIES["executeCommandProvider"] = {"commands": ["lazyverilog.lint"]}


def generate(seed: int, steps: int) -> list[dict]:
    gen = lsp_fuzz.Generator(random.Random(seed), lsp_fuzz.corpus_files([CORPUS]),
                             SERVER_CAPABILITIES)
    out = []
    for _ in range(steps):
        out.extend(gen.step())
    return out


def run_fuzz(*args: str, timeout: float = 60) -> tuple[int, float]:
    start = time.monotonic()
    proc = subprocess.run([sys.executable, "-I", str(HERE / "lsp_fuzz.py"), *args],
                          capture_output=True, timeout=timeout)
    return proc.returncode, time.monotonic() - start


class ApplyChange(unittest.TestCase):
    def test_apply_change_utf16(self):
        change = {"range": {"start": {"line": 0, "character": 3},
                            "end": {"line": 0, "character": 4}}, "text": "X"}
        self.assertEqual(lsp_fuzz.apply_change("a\U0001F600b\n", change), "a\U0001F600X\n")
        self.assertEqual(lsp_fuzz.apply_change("old", {"text": "new"}), "new")

    def test_apply_change_across_lines(self):
        change = {"range": {"start": {"line": 0, "character": 1},
                            "end": {"line": 1, "character": 1}}, "text": ""}
        self.assertEqual(lsp_fuzz.apply_change("ab\ncd\n", change), "ad\n")


class Generation(unittest.TestCase):
    def test_same_seed_same_session(self):
        self.assertEqual(generate(7, 200), generate(7, 200))

    def test_every_capability_has_generator(self):
        lsp_fuzz.check_coverage(SERVER_CAPABILITIES)
        with self.assertRaises(lsp_fuzz.MissingGenerator) as caught:
            lsp_fuzz.check_coverage({**SERVER_CAPABILITIES, "fooProvider": True})
        self.assertEqual(str(caught.exception), "fooProvider")

    def test_session_mix_includes_stale_cancels(self):
        messages = generate(3, 2000)
        issued = {m["id"] for m in messages if "id" in m}
        cancelled = [m["params"]["id"] for m in messages if m.get("method") == "$/cancelRequest"]
        self.assertTrue(any(i in issued for i in cancelled))
        self.assertTrue(any(i not in issued for i in cancelled))

    def test_session_mix_includes_reopen_checks(self):
        gen = lsp_fuzz.Generator(random.Random(3), lsp_fuzz.corpus_files([CORPUS]),
                                 SERVER_CAPABILITIES)
        compared = []
        for _ in range(2000):
            gen.step()
            compared.extend(gen.take_comparisons())
        self.assertEqual({c[2] for c in compared},
                         {"textDocument/foldingRange", "textDocument/formatting"})

    def test_session_mix_includes_closed_uri(self):
        open_uris: set[str] = set()
        hit = False
        for m in generate(5, 2000):
            method, params = m.get("method"), m.get("params") or {}
            uri = (params.get("textDocument") or {}).get("uri")
            if method == "textDocument/didOpen":
                open_uris.add(uri)
            elif method == "textDocument/didClose":
                open_uris.discard(uri)
            elif "id" in m and uri and uri not in open_uris:
                hit = True
        self.assertTrue(hit)

    def test_session_mix_includes_change_to_closed_uri(self):
        open_uris: set[str] = set()
        hit = False
        for m in generate(5, 4000):
            method, params = m.get("method"), m.get("params") or {}
            uri = (params.get("textDocument") or {}).get("uri")
            if method == "textDocument/didOpen":
                open_uris.add(uri)
            elif method == "textDocument/didClose":
                open_uris.discard(uri)
            elif method == "textDocument/didChange" and uri not in open_uris:
                hit = True
        self.assertTrue(hit)

    def test_reopened_uri_is_not_counted_closed(self):
        gen = lsp_fuzz.Generator(random.Random(5), lsp_fuzz.corpus_files([CORPUS]),
                                 SERVER_CAPABILITIES)
        for _ in range(3000):
            gen.step()
            self.assertFalse(set(gen.closed) & set(gen.docs))


class StubClient:
    """Just what Runner.poll() reads from a Client."""
    def __init__(self, responses: dict):
        self.cv = threading.Condition()
        self.responses = {rid: (0.0, msg) for rid, msg in responses.items()}
        self.sanitizer_hit, self.bad_messages, self.eof = False, [], False
        self.proc = type("Proc", (), {"poll": staticmethod(lambda: None)})()

    def send(self, msg: dict):
        pass


class Comparison(unittest.TestCase):
    def poll(self, first: dict, second: dict):
        runner = lsp_fuzz.Runner(StubClient({1: first, 2: second}), [], reply_timeout=60)
        runner.compare(1, 2, "textDocument/foldingRange", "file:///a.sv")
        runner.pending = {1: (time.monotonic(), "m", False), 2: (time.monotonic(), "m", False)}
        runner.poll()

    def test_different_answers_are_a_mismatch(self):
        with self.assertRaises(lsp_fuzz.Failure) as caught:
            self.poll({"id": 1, "result": [1]}, {"id": 2, "result": [2]})
        self.assertEqual(caught.exception.kind, "incremental-mismatch")

    def test_a_cancelled_answer_is_not_compared(self):
        cancelled = {"code": -32800, "message": "request cancelled"}
        self.poll({"id": 1, "result": [1]}, {"id": 2, "error": cancelled})
        self.poll({"id": 1, "error": cancelled}, {"id": 2, "result": [2]})


class Watchdog(unittest.TestCase):
    def runner(self, methods: list[str], responses: dict | None = None):
        """Sends one request per method (ids from 1), all 5 s ago."""
        runner = lsp_fuzz.Runner(StubClient(responses or {}), [], reply_timeout=1,
                                 command_timeout=60)
        for rid, method in enumerate(methods, 1):
            runner.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": {}})
        runner.pending = {rid: (time.monotonic() - 5, *rest)
                          for rid, (_, *rest) in runner.pending.items()}
        return runner

    def test_slow_command_is_not_a_hang(self):
        # A request queued behind the command waits for it too.
        self.runner(["workspace/executeCommand", "textDocument/hover"]).poll()

    def test_request_behind_an_answered_command_keeps_the_command_timeout(self):
        # The command's answer is read first; the hover queued behind it is
        # answered a moment later and still waited out the whole command.
        runner = self.runner(["workspace/executeCommand", "textDocument/hover"])
        del runner.pending[1]
        runner.poll()

    def test_slow_request_is_a_hang_whatever_the_command_timeout(self):
        with self.assertRaises(lsp_fuzz.Failure) as caught:
            self.runner(["textDocument/hover"]).poll()
        self.assertEqual(caught.exception.kind, "hang")

    def test_request_sent_before_a_command_keeps_its_timeout(self):
        with self.assertRaises(lsp_fuzz.Failure):
            self.runner(["textDocument/hover", "workspace/executeCommand"]).poll()

    def test_response_to_an_id_not_pending_is_a_protocol_failure(self):
        with self.assertRaises(lsp_fuzz.Failure) as caught:
            self.runner([], {7: {"id": 7, "result": None}}).poll()
        self.assertEqual(caught.exception.kind, "protocol")


class Oracle(unittest.TestCase):
    def setUp(self):
        self.out = Path(tempfile.mkdtemp(prefix="lsp_fuzz_test_"))

    def fuzz(self, server_args: str, seconds: str = "5") -> tuple[int, float]:
        return run_fuzz("--server", f"{FAKE} {server_args}", "--root", str(CORPUS),
                        "--seed", "1", "--seconds", seconds, "--out", str(self.out),
                        "--reply-timeout", "2", "--command-timeout", "30")

    def test_clean_server_passes(self):
        code, _ = self.fuzz("")
        self.assertEqual(code, 0)
        self.assertEqual(list(self.out.iterdir()), [])  # the streamed session is removed

    def test_crash_is_reported(self):
        code, _ = self.fuzz("--exit-after 5")
        self.assertEqual(code, 1)
        session = next(self.out.glob("fail-*.jsonl")).read_text().splitlines()
        self.assertEqual(json.loads(session[0])["seed"], 1)
        self.assertIn("send", json.loads(session[1]))
        self.assertFalse(list(self.out.glob("*.part")))
        self.assertIn("crash", next(self.out.glob("fail-*.txt")).read_text())

    def test_hang_is_reported(self):
        code, elapsed = self.fuzz("--stall-method textDocument/hover", seconds="30")
        self.assertEqual(code, 1)
        self.assertLess(elapsed, 15)
        self.assertIn("textDocument/hover", next(self.out.glob("fail-*.txt")).read_text())

    def test_low_machine_memory_fails_before_the_runner_dies(self):
        import argparse
        from unittest import mock
        args = argparse.Namespace(server=FAKE, root=str(CORPUS), src=None, seed=1, seconds=5,
                                  out=str(self.out), reply_timeout=2, command_timeout=None)
        with mock.patch.object(lsp_fuzz, "machine_available_kb", return_value=1),                 mock.patch("sys.stderr"):
            self.assertEqual(lsp_fuzz.fuzz(args), 1)
        self.assertIn("memory", next(self.out.glob("fail-*.txt")).read_text())

    def test_stderr_flood_is_not_a_hang(self):
        code, _ = self.fuzz(f"--stderr-bytes {10 * 1024 * 1024}", seconds="3")
        self.assertEqual(code, 0)

    def test_server_flooding_stdout_is_not_a_deadlock(self):
        code, _ = self.fuzz("--flood-stdout 200", seconds="3")
        self.assertEqual(code, 0)

    def test_incremental_mismatch_is_reported(self):
        code, _ = self.fuzz("--corrupt-incremental", seconds="10")
        self.assertEqual(code, 1)
        report = next(self.out.glob("fail-*.txt")).read_text()
        self.assertIn("incremental-mismatch", report)
        self.assertIn("file:///", report)
        session = next(self.out.glob("fail-*.jsonl")).read_text()
        code, _ = run_fuzz("--server", f"{FAKE} --corrupt-incremental", "--replay",
                           str(next(self.out.glob("fail-*.jsonl"))), "--reply-timeout", "2",
                           "--out", str(self.out / "replay"))
        self.assertIn('"compare"', session)
        self.assertEqual(code, 1)

    def test_replay_skips_a_comparison_the_session_did_not_get_to(self):
        """A session cut off between the two requests: the shutdown gets the second one's id."""
        code, _ = self.fuzz("--corrupt-incremental", seconds="10")
        self.assertEqual(code, 1)
        lines = next(self.out.glob("fail-*.jsonl")).read_text(encoding="utf-8").splitlines()
        second = next(json.loads(l)["compare"][1] for l in reversed(lines)
                             if '"compare"' in l)
        at = next(i for i, l in enumerate(lines)
                  if json.loads(l).get("send", {}).get("id") == second)
        cut = self.out / "cut.jsonl"
        cut.write_text("\n".join(lines[:at]) + "\n", encoding="utf-8")
        code, output = run_fuzz("--server", FAKE, "--replay", str(cut),
                                "--out", str(self.out / "replay"))
        self.assertEqual(code, 0, output)

    def test_incremental_match_passes(self):
        code, _ = self.fuzz("", seconds="10")
        self.assertEqual(code, 0)

    def test_answer_from_a_later_snapshot_is_not_a_mismatch(self):
        # The real server answers foldingRange off the dispatch thread, from
        # whatever snapshot is current when the work runs.
        code, _ = self.fuzz("--late-folding", seconds="10")
        self.assertEqual(code, 0)

    def test_undecodable_response_is_reported(self):
        code, elapsed = self.fuzz("--bad-utf8 textDocument/hover", seconds="30")
        self.assertEqual(code, 1)
        self.assertLess(elapsed, 15)
        self.assertIn("protocol", next(self.out.glob("fail-*.txt")).read_text())

    def test_sanitizer_report_is_reported(self):
        code, _ = self.fuzz("--stderr-text 'ERROR: AddressSanitizer: heap-use-after-free'")
        self.assertEqual(code, 1)
        self.assertIn("sanitizer", next(self.out.glob("fail-*.txt")).read_text())

    def test_sanitizer_report_keeps_the_stack(self):
        # ASan writes its stack after the first line; the report must wait for it.
        code, _ = self.fuzz("--stderr-text 'ERROR: AddressSanitizer: heap-buffer-overflow' "
                            "--stderr-stack")
        self.assertEqual(code, 1)
        self.assertIn("#0 0x1 in frame_zero", next(self.out.glob("fail-*.txt")).read_text())

    def replay_line(self, report: Path) -> list[str]:
        lines = report.read_text(encoding="utf-8").splitlines()
        return shlex.split(next(l for l in lines if l.startswith("replay: "))[len("replay: "):])

    def crash_session(self) -> Path:
        self.fuzz("--exit-after 5")
        return self.out / "fail-1.jsonl"

    def replay_crash(self, *sessions: Path) -> int:
        code, _ = run_fuzz("--server", f"{FAKE} --exit-after 5", "--replay",
                           *map(str, sessions), "--reply-timeout", "2", "--out", str(self.out))
        return code

    def test_printed_replay_command_reproduces(self):
        out = self.out / "with space"
        fuzzed = subprocess.run(
            [sys.executable, "-I", str(HERE / "lsp_fuzz.py"), "--server", f"{FAKE} --exit-after 5",
             "--root", str(CORPUS), "--seed", "1", "--seconds", "5", "--out", str(out),
             "--reply-timeout", "2", "--command-timeout", "30"], capture_output=True, timeout=60)
        self.assertIn(b"replay: ", fuzzed.stderr)
        session = out / "fail-1.jsonl"
        recorded = session.read_bytes()
        header = json.loads(recorded.splitlines()[0])
        self.assertIn("fake_lsp_server.py", header["server"])
        self.assertEqual((header["seconds"], header["reply_timeout"], header["command_timeout"]),
                         (5.0, 2.0, 30.0))
        again = subprocess.run(self.replay_line(out / "fail-1.txt"), cwd=tempfile.gettempdir(),
                               capture_output=True, timeout=60)
        self.assertEqual(again.returncode, 1, again.stderr)
        self.assertEqual(session.read_bytes(), recorded)

    def test_replay_failure_never_overwrites(self):
        session = self.crash_session()
        recorded = session.read_bytes()
        self.assertEqual(self.replay_crash(session), 1)
        first = (self.out / "replay-fail-1.jsonl").read_bytes()
        self.assertEqual(self.replay_crash(session), 1)
        self.assertEqual(session.read_bytes(), recorded)
        self.assertEqual((self.out / "replay-fail-1.jsonl").read_bytes(), first)
        self.assertTrue((self.out / "replay-fail-1-2.jsonl").exists())
        command = self.replay_line(self.out / "replay-fail-1.txt")
        self.assertEqual(command[command.index("--replay") + 1], session.resolve().as_posix())
        self.assertNotIn("--command-timeout", command)
        self.assertNotIn("None", command)

    def test_each_replayed_session_reports_itself(self):
        session = self.crash_session()
        a, b = self.out / "a.jsonl", self.out / "b.jsonl"
        shutil.copy(session, a)
        shutil.copy(session, b)
        self.assertEqual(self.replay_crash(a, b), 1)
        for name, source in (("replay-a.txt", a), ("replay-b.txt", b)):
            command = self.replay_line(self.out / name)
            self.assertEqual(command[command.index("--replay") + 1], source.resolve().as_posix())

    def test_server_path_is_recorded_resolved(self):
        cwd = os.getcwd()
        self.addCleanup(os.chdir, cwd)
        os.chdir(HERE.parent)
        self.assertEqual(lsp_fuzz.server_argv("tools/lsp_fuzz.py --x"),
                         [(HERE / "lsp_fuzz.py").as_posix(), "--x"])

    def test_server_with_spaces_needs_no_nested_quotes(self):
        # PowerShell cannot read the '"'"' that quoting a quoted word produces.
        argv = ["C:/a b/lsp", "--log", "C:/c d/x.log", ""]
        word = lsp_fuzz.server_command(shlex.join(argv))
        self.assertEqual(shlex.split(word), argv)
        self.assertEqual(shlex.join([word]).count("'"), 2, shlex.join([word]))

    @unittest.skipUnless(os.name == "nt", "Windows runs srv.exe for ./bin/srv")
    def test_server_named_without_exe_is_recorded_resolved(self):
        (self.out / "bin").mkdir()
        (self.out / "bin" / "srv.exe").write_bytes(b"")
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.out)
        self.assertEqual(lsp_fuzz.server_argv("./bin/srv"),
                         [(self.out / "bin" / "srv.exe").resolve().as_posix()])

    def test_replay_reproduces_crash(self):
        self.fuzz("--exit-after 5")
        session = next(self.out.glob("fail-*.jsonl"))
        header = json.loads(session.read_text().splitlines()[0])
        self.assertEqual(header["seed"], 1)
        code, _ = run_fuzz("--server", f"{FAKE} --exit-after 5", "--replay", str(session),
                           "--reply-timeout", "2", "--out", str(self.out / "replay"))
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
