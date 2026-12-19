from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

from qdcg.ipc import IPC

ROOT = Path(__file__).resolve().parents[1]


def worker_binary() -> Path:
    configured = os.environ.get("QDCG_WORKER")
    if configured:
        return Path(configured)

    name = "qdcg-worker.exe" if os.name == "nt" else "qdcg-worker"
    candidates = [
        ROOT / "build" / "bin" / name,
        ROOT / "build" / "bin" / "Debug" / name,
        ROOT / "build" / "bin" / "Release" / name,
    ]

    for candidate in candidates:
        if candidate.exists():
            return candidate

    return candidates[0]


WORKER = worker_binary()


@unittest.skipUnless(WORKER.exists(), f"qdcg-worker not found: {WORKER}")
class IPCTest(unittest.TestCase):
    def setUp(self) -> None:
        self._temp = tempfile.TemporaryDirectory()
        self.root = Path(self._temp.name)
        self.addCleanup(self._temp.cleanup)

    def project(self, name: str) -> Path:
        path = self.root / name
        path.mkdir()
        return path

    def client(self, project: Path, idle_timeout: int = 5) -> IPC:
        client = IPC(
            worker_bin=WORKER,
            project_dir=project,
            idle_timeout=idle_timeout,
            start_timeout=10.0,
            request_timeout=10.0,
        )
        self.addCleanup(self._shutdown, client, project)
        return client

    def _shutdown(self, client: IPC, project: Path) -> None:
        endpoint = project / ".qdcg" / "worker.json"

        if endpoint.exists():
            try:
                client.request("shutdown")
            except Exception:
                pass

            self._wait_removed(endpoint)

        # Windows will not allow the temp directory to be removed while the
        # worker still holds qdcg.log open. Unlinking it also acts as a
        # process-exit barrier, since Windows requires all handles closed.
        self._wait_unlinked(project / ".qdcg" / "qdcg.log")

    def _endpoint(self, project: Path) -> dict:
        path = project / ".qdcg" / "worker.json"
        return json.loads(path.read_text(encoding="utf-8"))

    def _kill(self, pid: int) -> None:
        if os.name == "nt":
            os.kill(pid, signal.SIGTERM)
        else:
            os.kill(pid, signal.SIGKILL)

    def _wait_removed(self, path: Path, timeout: float = 5.0) -> None:
        deadline = time.monotonic() + timeout
        while path.exists() and time.monotonic() < deadline:
            time.sleep(0.05)

        self.assertFalse(path.exists(), f"file was not removed: {path}")

    def _wait_unlinked(self, path: Path, timeout: float = 5.0) -> None:
        deadline = time.monotonic() + timeout

        while path.exists() and time.monotonic() < deadline:
            try:
                path.unlink()
            except FileNotFoundError:
                return
            except OSError:
                time.sleep(0.05)
            else:
                return

        self.assertFalse(path.exists(), f"file is still locked: {path}")

    def test_same_project_reuses_worker(self) -> None:
        project = self.project("same")
        client = self.client(project)

        ping = client.request("ping")
        status = client.request("status")

        self.assertTrue(ping["status"])
        self.assertTrue(status["status"])
        self.assertGreater(status["results"]["requests"], ping["results"]["requests"])
        self.assertIn("pid", self._endpoint(project))

        self.assertTrue((project / ".qdcg" / "worker.json").is_file())
        self.assertTrue((project / ".qdcg" / "worker.lock").is_file())
        self.assertTrue((project / ".qdcg" / "qdcg.log").is_file())

        shutdown = client.request("shutdown")
        self.assertTrue(shutdown["status"])
        self._wait_removed(project / ".qdcg" / "worker.json")

    def test_different_projects_use_different_workers(self) -> None:
        first_project = self.project("first")
        second_project = self.project("second")

        first = self.client(first_project)
        second = self.client(second_project)

        self.assertTrue(first.request("ping")["status"])
        self.assertTrue(second.request("ping")["status"])

        first_pid = self._endpoint(first_project)["pid"]
        second_pid = self._endpoint(second_project)["pid"]

        self.assertNotEqual(first_pid, second_pid)

    def test_stale_endpoint_starts_replacement(self) -> None:
        project = self.project("stale")
        client = self.client(project)

        self.assertTrue(client.request("ping")["status"])
        old_pid = self._endpoint(project)["pid"]
        self._kill(old_pid)
        time.sleep(0.5)

        response = client.request("ping")

        self.assertTrue(response["status"])
        self.assertNotEqual(self._endpoint(project)["pid"], old_pid)

    def test_query_uses_cached_graph_until_explicit_index(self) -> None:
        project = self.project("cached-index")
        (project / "app.py").write_text("def first():\n    pass\n", encoding="utf-8")
        client = self.client(project)

        before = client.request(
            "query", qop="find_def", symbol="app.first", context=0
        )
        self.assertTrue(before["status"])
        self.assertEqual(before["results"], [])
        self.assertFalse((project / ".qdcg" / "manifest.json").exists())

        indexed = client.request("index")
        self.assertTrue(indexed["status"])
        self.assertEqual(indexed["results"]["index_status"], "built")

        found = client.request(
            "query", qop="find_def", symbol="app.first", context=-1
        )
        self.assertTrue(found["status"])
        self.assertEqual(len(found["results"]), 1)
        self.assertEqual(found["results"][0]["qualified_name"], "app.first")

        (project / "app.py").write_text(
            "def first():\n    pass\n\ndef second():\n    pass\n",
            encoding="utf-8",
        )

        stale = client.request(
            "query", qop="find_def", symbol="app.second", context=-1
        )
        self.assertTrue(stale["status"])
        self.assertEqual(stale["results"], [])

        reindexed = client.request("index")
        self.assertTrue(reindexed["status"])

        refreshed = client.request(
            "query", qop="find_def", symbol="app.second", context=-1
        )
        self.assertTrue(refreshed["status"])
        self.assertEqual(len(refreshed["results"]), 1)
        self.assertEqual(refreshed["results"][0]["qualified_name"], "app.second")

        self.assertTrue(client.request("shutdown")["status"])
        self._wait_removed(project / ".qdcg" / "worker.json")

        restarted = self.client(project)
        loaded = restarted.request(
            "query", qop="find_def", symbol="app.second", context=-1
        )
        self.assertTrue(loaded["status"])
        self.assertEqual(len(loaded["results"]), 1)
        self.assertEqual(loaded["results"][0]["qualified_name"], "app.second")

    def test_query_error_propagates(self) -> None:
        project = self.project("query-error")
        client = self.client(project)

        response = client.request(
            "query", qop="find_enclosing_symbol", symbol="bad-location", context=0
        )

        self.assertFalse(response["status"])
        self.assertIn("expected <path>:<line>", response["error"])

    def test_idle_timeout_removes_endpoint(self) -> None:
        project = self.project("idle")
        client = self.client(project, idle_timeout=1)

        client.request("ping")
        endpoint_file = project / ".qdcg" / "worker.json"
        self.assertTrue(endpoint_file.exists())

        self._wait_removed(endpoint_file, timeout=10.0)

    def test_index_handles_cyclic_python_imports(self) -> None:
        project = self.project("cyclic-python")
        (project / "a.py").write_text(
            "from b import Helper\n\n"
            "class Base:\n"
            "    def __init__(self):\n"
            "        self.helper = Helper()\n\n"
            "    def run(self):\n"
            "        return self.helper.work()\n",
            encoding="utf-8",
        )
        (project / "b.py").write_text(
            "from a import Base\n\n"
            "class Helper:\n"
            "    def work(self):\n"
            "        return 1\n\n"
            "def build():\n"
            "    base = Base()\n"
            "    return base.run()\n",
            encoding="utf-8",
        )
        client = self.client(project)

        indexed = client.request("index")
        self.assertTrue(indexed["status"])

        callers = client.request(
            "query", qop="find_callers", symbol="b.Helper.work", context=0
        )
        self.assertTrue(callers["status"])
        self.assertEqual(
            [node["qualified_name"] for node in callers["results"]["nodes"]],
            ["a.Base.run"],
        )

    def test_start_timeout_terminates_spawned_worker(self) -> None:
        project = self.project("start-timeout")
        client = self.client(project)
        client.start_timeout = 0.0
        process = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)"]
        )
        self.addCleanup(self._ensure_process_exited, process)

        with patch.object(client, "_spawn", return_value=process):
            with self.assertRaises(TimeoutError):
                client.request("ping")

        self.assertIsNotNone(process.poll())
        self.assertFalse((project / ".qdcg" / "worker.json").exists())

    def test_request_timeout_stops_worker(self) -> None:
        project = self.project("request-timeout")
        client = self.client(project)

        self.assertTrue(client.request("ping")["status"])
        old_pid = self._endpoint(project)["pid"]

        with patch.object(client, "_send", side_effect=TimeoutError("timed out")):
            with self.assertRaises(TimeoutError):
                client.request("ping")

        self.assertFalse((project / ".qdcg" / "worker.json").exists())
        self._wait_process_gone(old_pid)

    def test_stale_endpoint_process_is_terminated_before_replacement(self) -> None:
        project = self.project("stale-process")
        old_process = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)"]
        )
        self.addCleanup(self._ensure_process_exited, old_process)

        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()

        state = project / ".qdcg"
        state.mkdir()
        (state / "worker.json").write_text(
            json.dumps(
                {
                    "format_version": 1,
                    "pid": old_process.pid,
                    "host": "127.0.0.1",
                    "port": port,
                    "token": "stale",
                }
            ),
            encoding="utf-8",
        )

        client = self.client(project)
        response = client.request("ping")

        self.assertTrue(response["status"])
        self.assertNotEqual(self._endpoint(project)["pid"], old_process.pid)
        self._wait_process_gone(old_process.pid, process=old_process)

    def _ensure_process_exited(self, process: subprocess.Popen) -> None:
        if process.poll() is None:
            process.kill()
        try:
            process.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            pass

    def _wait_process_gone(
        self, pid: int, timeout: float = 5.0, process: subprocess.Popen | None = None
    ) -> None:
        deadline = time.monotonic() + timeout

        while time.monotonic() < deadline:
            if process is not None and process.poll() is not None:
                return

            if process is None and os.name != "nt":
                try:
                    os.waitpid(pid, os.WNOHANG)
                except ChildProcessError:
                    pass
                except OSError:
                    pass

                try:
                    os.kill(pid, 0)
                except OSError:
                    return

            time.sleep(0.05)

        if process is None and os.name != "nt":
            try:
                os.kill(pid, 0)
            except OSError:
                return
            self.fail(f"process {pid} is still running")
        elif process is not None:
            self.assertIsNotNone(process.poll(), f"process {pid} is still running")
