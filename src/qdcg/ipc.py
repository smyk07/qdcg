from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import time
from pathlib import Path
from typing import Any

FORMAT_VERSION = 1


class _FileLock:
    """Small cross-platform advisory lock for worker startup."""

    def __init__(self, path: Path):
        self.path = path
        self._file = None

    def __enter__(self) -> "_FileLock":
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._file = open(self.path, "a+b")

        self._file.seek(0, os.SEEK_END)
        if self._file.tell() == 0:
            self._file.write(b"\0")
            self._file.flush()

        self._file.seek(0)
        deadline = time.monotonic() + 10.0

        while True:
            try:
                if os.name == "nt":
                    import msvcrt

                    msvcrt.locking(self._file.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl

                    fcntl.flock(self._file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if time.monotonic() >= deadline:
                    self._file.close()
                    self._file = None
                    raise TimeoutError(f"timed out waiting for lock {self.path}")
                time.sleep(0.05)

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        if self._file is None:
            return

        try:
            if os.name == "nt":
                import msvcrt

                self._file.seek(0)
                msvcrt.locking(self._file.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl

                fcntl.flock(self._file.fileno(), fcntl.LOCK_UN)
        finally:
            self._file.close()
            self._file = None


class IPC:
    """Client for the detached loopback worker.

    One worker is scoped to a project's .qdcg directory. The worker owns the
    graph and socket; this class handles endpoint discovery, detached startup,
    and one request/response exchange.
    """

    def __init__(
        self,
        worker_bin: Path,
        project_dir: Path,
        *,
        idle_timeout: int = 60 * 5,
        start_timeout: float = 5.0,
        request_timeout: float = 30.0,
    ):
        self.worker_bin = Path(worker_bin).expanduser()
        self.project_dir = Path(project_dir).expanduser().resolve()
        self.state_dir = self.project_dir / ".qdcg"
        self.idle_timeout = idle_timeout
        self.start_timeout = start_timeout
        self.request_timeout = request_timeout

        if not self.project_dir.is_dir():
            raise NotADirectoryError(f"project directory not found: {self.project_dir}")

        self._endpoint_file = self.state_dir / "worker.json"
        self._lock_file = self.state_dir / "worker.lock"
        self._log_file = self.state_dir / "qdcg.log"

    def request(self, op: str, **params: Any) -> dict[str, Any]:
        endpoint = self._read_endpoint()

        if endpoint is not None:
            try:
                return self._send(endpoint, op, params)
            except TimeoutError as exc:
                self._terminate_endpoint(endpoint)
                raise TimeoutError(self._timeout_message(exc)) from exc
            except (OSError, ValueError, KeyError, json.JSONDecodeError):
                pass

        endpoint = self._start()

        try:
            return self._send(endpoint, op, params)
        except TimeoutError as exc:
            self._terminate_endpoint(endpoint)
            raise TimeoutError(self._timeout_message(exc)) from exc

    def _timeout_message(self, exc: BaseException) -> str:
        return (
            f"worker did not respond within {self.request_timeout:.1f}s; "
            f"stopped worker ({exc})"
        ).strip()

    def _terminate_endpoint(self, endpoint: dict[str, Any]) -> None:
        pid = endpoint.get("pid")

        if isinstance(pid, int) and pid > 0 and pid != os.getpid():
            self._terminate_pid(pid)

        self._endpoint_file.unlink(missing_ok=True)

    def _terminate_pid(self, pid: int) -> None:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            return

        if os.name == "nt":
            return

        deadline = time.monotonic() + 1.0

        while time.monotonic() < deadline:
            try:
                reaped, _ = os.waitpid(pid, os.WNOHANG)

                if reaped == pid:
                    return
            except ChildProcessError:
                pass
            except OSError:
                pass

            try:
                os.kill(pid, 0)
            except OSError:
                return

            time.sleep(0.05)

        kill_signal = getattr(signal, "SIGKILL", signal.SIGTERM)

        try:
            os.kill(pid, kill_signal)
        except OSError:
            pass

        try:
            os.waitpid(pid, 0)
        except OSError:
            pass

    def _terminate_process(self, process: subprocess.Popen[Any]) -> None:
        if process.poll() is not None:
            return

        try:
            process.terminate()
            process.wait(timeout=1.0)
            return
        except (OSError, subprocess.TimeoutExpired):
            pass

        try:
            process.kill()
            process.wait(timeout=1.0)
        except (OSError, subprocess.TimeoutExpired):
            pass

    def shutdown(self) -> dict[str, Any]:
        return self.request("shutdown")

    def _read_endpoint(self) -> dict[str, Any] | None:
        try:
            data = json.loads(self._endpoint_file.read_text(encoding="utf-8"))
        except (FileNotFoundError, json.JSONDecodeError, OSError):
            return None

        if data.get("format_version") != FORMAT_VERSION:
            return None

        if not isinstance(data.get("port"), int):
            return None

        return data

    def _send(
        self,
        endpoint: dict[str, Any],
        op: str,
        params: dict[str, Any] | None = None,
        *,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        request: dict[str, Any] = dict(params or {})
        request.update(
            {
                "id": 1,
                "token": endpoint["token"],
                "op": op,
            }
        )

        host = endpoint.get("host", "127.0.0.1")
        port = int(endpoint["port"])
        payload = json.dumps(request, separators=(",", ":")).encode("utf-8") + b"\n"
        timeout = self.request_timeout if timeout is None else timeout

        with socket.create_connection((host, port), timeout=timeout) as connection:
            connection.settimeout(timeout)
            connection.sendall(payload)

            buffer = bytearray()
            while not buffer.endswith(b"\n"):
                chunk = connection.recv(4096)
                if not chunk:
                    break
                buffer.extend(chunk)

        if not buffer:
            raise ConnectionError("worker closed the connection without a response")

        return json.loads(buffer.decode("utf-8"))

    def _is_alive(self, endpoint: dict[str, Any], timeout: float = 1.0) -> bool:
        try:
            response = self._send(endpoint, "ping", timeout=timeout)
        except (OSError, ValueError, KeyError, json.JSONDecodeError):
            return False

        return bool(response.get("status")) and bool(
            response.get("results", {}).get("pong")
        )

    def _spawn(self) -> subprocess.Popen[Any]:
        if not self.worker_bin.exists():
            raise FileNotFoundError(
                f"worker binary not found: {self.worker_bin}\n"
                "Build it with: cmake --build build --target qdcg-worker"
            )

        self._log_file.parent.mkdir(parents=True, exist_ok=True)

        with open(self._log_file, "ab", buffering=0) as log:
            command = [
                str(self.worker_bin),
                "--repo-root",
                str(self.project_dir),
                "--endpoint-file",
                str(self._endpoint_file),
                "--idle-timeout",
                str(self.idle_timeout),
            ]

            kwargs: dict[str, Any] = {
                "stdin": subprocess.DEVNULL,
                "stdout": log,
                "stderr": log,
                "close_fds": True,
            }

            if os.name == "nt":
                kwargs["creationflags"] = getattr(
                    subprocess, "DETACHED_PROCESS", 0x00000008
                ) | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0x00000200)
            else:
                kwargs["start_new_session"] = True

            return subprocess.Popen(command, **kwargs)

    def _start(self) -> dict[str, Any]:
        self.state_dir.mkdir(parents=True, exist_ok=True)

        with _FileLock(self._lock_file):
            endpoint = self._read_endpoint()
            if endpoint is not None and self._is_alive(endpoint):
                return endpoint

            if endpoint is not None:
                self._terminate_endpoint(endpoint)
            else:
                self._endpoint_file.unlink(missing_ok=True)

            process = self._spawn()
            deadline = time.monotonic() + self.start_timeout

            while time.monotonic() < deadline:
                endpoint = self._read_endpoint()

                if endpoint is not None and self._is_alive(endpoint):
                    process.returncode = 0
                    return endpoint

                time.sleep(0.05)

            self._terminate_process(process)
            self._endpoint_file.unlink(missing_ok=True)

            raise TimeoutError(
                f"worker pid {process.pid} did not become ready within "
                f"{self.start_timeout:.1f}s; see {self._log_file}"
            )
