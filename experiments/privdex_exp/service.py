"""One MPC service: its CPUs and port, start-up, query protocol, and clean-up of its processes.

A service is one `mpirun` job with three ranks: two compute servers and a gateway that accepts SQL
on a loopback port. Jobs do not share an MPI communicator, so services can run side by side as long
as they have their own port, CPUs and MPI session directory.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

RANKS = 3
# Loading the shares of a large snapshot takes minutes on a slow disk.
START_TIMEOUT_S = 1800.0
STOP_TIMEOUT_S = 60.0
MAX_REPLY_BYTES = 1 << 30
# Not SQL: the gateway answers it with a parse error and does not start any MPC work.
HELLO = "are you ready"
# What the program says before it gives up; mpirun prints more text behind it.
FATAL = re.compile(r"^\[privdex rank \d\] fatal: .*$", re.MULTILINE)


class RunError(RuntimeError):
    """The experiment cannot go on; the message says what to look at."""


@dataclass(frozen=True)
class Slot:
    """The port and the CPUs that one service owns while it runs."""

    index: int
    port: int
    cpus: tuple[int, ...]


def plan_slots(
    cpus: tuple[int, ...],
    jobs: int,
    cpus_per_service: int | None,
    port_base: int,
    plan_only: bool = False,
) -> list[Slot]:
    """Give each of `jobs` parallel services its own CPUs and port, or refuse.

    Two services on the same CPUs would measure each other, so there is no wrap-around. `cpus` must
    come from the affinity mask: a batch system may grant any subset of the machine. With
    `plan_only` no service runs, and one CPU per job is enough.
    """
    if jobs < 1:
        raise RunError(f"--jobs {jobs}: need at least 1")
    share, least = cpus_per_service or len(cpus) // jobs, 1 if plan_only else RANKS
    if share < least:
        reason = "" if plan_only else f", because a service runs {RANKS} busy processes"
        raise RunError(
            f"--jobs {jobs} with {share} CPUs each: at least {least} per job are needed{reason} "
            f"({len(cpus)} available)"
        )
    if jobs * share > len(cpus):
        raise RunError(f"--jobs {jobs} x {share} CPUs: only {len(cpus)} are available")
    if not 1024 <= port_base <= 65536 - jobs:
        raise RunError(f"--port-base {port_base}: ports {port_base}+0..{jobs - 1} are not usable")
    return [Slot(i, port_base + i, cpus[i * share : (i + 1) * share]) for i in range(jobs)]


def port_is_free(port: int) -> bool:
    """True when nothing listens on the port. Without this check, the harness could send its queries
    to another service that has the port already."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(("127.0.0.1", port))
        except OSError:
            return False
        return True


def pinned(command: list[str], cpus: tuple[int, ...]) -> list[str]:
    """The command confined to the given CPUs."""
    return ["taskset", "-c", ",".join(map(str, cpus)), *command]


def session_pids(session: int) -> list[int]:
    """Live processes of one session. MPI ranks leave mpirun's process group, not its session."""
    pids = []
    for stat in Path("/proc").glob("[0-9]*/stat"):
        try:
            # After the command name, which may contain spaces: state, ppid, pgrp, session.
            fields = stat.read_text().rsplit(")", 1)[1].split()
        except (OSError, IndexError):
            continue
        if fields[0] != "Z" and int(fields[3]) == session:
            pids.append(int(stat.parent.name))
    return pids


class Processes:
    """All child processes of a run, so that an error or Ctrl-C can stop every one of them."""

    def __init__(self) -> None:
        self.stopped = threading.Event()
        self._lock = threading.Lock()
        self._live: dict[int, subprocess.Popen] = {}

    def start(
        self, command: list[str], env: dict[str, str], log: Path, output: Path | None = None
    ) -> subprocess.Popen:
        """Start a command in a session of its own. `log` gets its messages, and also its standard
        output unless `output` is given."""
        with self._lock, log.open("w") as err, open(output or os.devnull, "w") as out:
            if self.stopped.is_set():
                raise RunError("the run is being stopped")
            proc = subprocess.Popen(
                command,
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=out if output else err,
                stderr=err,
                start_new_session=True,
            )
            self._live[proc.pid] = proc
            return proc

    def finish(self, proc: subprocess.Popen) -> None:
        """Kill whatever is left of the session and forget it."""
        for sig, patience in ((signal.SIGTERM, 10.0), (signal.SIGKILL, 10.0)):
            deadline = time.monotonic() + patience
            pids = session_pids(proc.pid)
            for pid in pids:
                try:
                    os.kill(pid, sig)
                except OSError:
                    pass  # it ended in the meantime
            while pids and time.monotonic() < deadline:
                time.sleep(0.1)
                proc.poll()
                pids = session_pids(proc.pid)
        proc.wait()
        with self._lock:
            self._live.pop(proc.pid, None)

    def run(
        self, command: list[str], env: dict[str, str], log: Path, output: Path | None = None
    ) -> None:
        """Run a tool to its end; a non-zero exit code is an error."""
        proc = self.start(command, env, log, output)
        try:
            code = proc.wait()
        finally:
            self.finish(proc)
        if code != 0:
            raise RunError(f"{Path(command[0]).name} failed with code {code}: {tail(log)}")

    def stop_all(self) -> None:
        """Refuse new processes and stop the running ones, all at the same time."""
        self.stopped.set()
        with self._lock:
            live = list(self._live.values())
        with ThreadPoolExecutor(max_workers=len(live) + 1) as pool:
            list(pool.map(self.finish, live))


def tail(log: Path, lines: int = 8) -> str:
    """The end of a log file, for error messages."""
    text = log.read_text(errors="replace").splitlines()[-lines:]
    return f"see {log}\n    " + "\n    ".join(text)


@dataclass
class Service:
    """One running MPC service, as a context manager; `command` is the binary with its flags."""

    processes: Processes
    slot: Slot
    command: list[str]
    env: dict[str, str]
    log: Path
    query_timeout_s: float
    peak_memory_gb: float = 0.0
    _proc: subprocess.Popen | None = None
    _socket: socket.socket | None = None
    _tmp: str = ""

    def __enter__(self) -> Service:
        if not port_is_free(self.slot.port):
            raise RunError(f"port {self.slot.port} is in use; choose another --port-base")
        # Open MPI keeps Unix sockets in its session directory, and their path length is limited, so
        # the private directory sits directly under the system's temporary directory.
        self._tmp = tempfile.mkdtemp(prefix="privdex_")
        mpirun = ["mpirun", "--oversubscribe", "--bind-to", "none", "-np", str(RANKS)]
        for name in sorted(self.env):
            if name.startswith("PRIVDEX_"):
                mpirun += ["-x", name]
        command = [*mpirun, *self.command, f"--port={self.slot.port}"]
        try:
            self._proc = self.processes.start(
                pinned(command, self.slot.cpus), {**self.env, "TMPDIR": self._tmp}, self.log
            )
            self._wait_until_ready()
        except BaseException:
            self._close(ask=False)
            raise
        return self

    def __exit__(self, error: type | None, *_: object) -> None:
        self._close(ask=error is None)

    def _wait_until_ready(self) -> None:
        """The gateway opens its port once both servers hold their shares; ask it to be sure."""
        deadline = time.monotonic() + START_TIMEOUT_S
        while time.monotonic() < deadline:
            if self._proc.poll() is not None:
                reason = FATAL.search(self.log.read_text(errors="replace"))
                what = f"{reason.group(0)}; see {self.log}" if reason else tail(self.log)
                raise RunError(f"the service ended during start-up: {what}")
            try:
                self._socket = socket.create_connection(("127.0.0.1", self.slot.port), timeout=1.0)
                break
            except OSError:
                time.sleep(0.2)
        else:
            raise RunError(
                f"the service was not ready in {START_TIMEOUT_S:.0f} s: {tail(self.log)}"
            )
        self._socket.settimeout(self.query_timeout_s)
        if self.ask(HELLO).get("status") != "error":
            raise RunError(f"port {self.slot.port} answers, but not like a PrivDex gateway")

    def ask(self, sql: str) -> dict:
        """Send one statement and return the gateway's reply (length-prefixed JSON)."""
        try:
            payload = sql.encode()
            self._socket.sendall(struct.pack("!I", len(payload)) + payload)
            size = struct.unpack("!I", self._receive(4))[0]
            if not 0 < size <= MAX_REPLY_BYTES:
                raise RunError(f"invalid reply length {size}")
            return json.loads(self._receive(size))
        except TimeoutError as exc:
            raise RunError(f"no answer in {self.query_timeout_s:.0f} s: {sql[:200]}") from exc
        except OSError as exc:
            raise RunError(f"lost the service ({exc}): {tail(self.log)}") from exc

    def _receive(self, size: int) -> bytes:
        data = bytearray()
        while len(data) < size:
            chunk = self._socket.recv(size - len(data))
            if not chunk:
                raise ConnectionError("connection closed")
            data += chunk
        return bytes(data)

    def _close(self, ask: bool) -> None:
        """Stop the three ranks, politely if they still answer, and remove the session directory."""
        if self._proc is not None:
            self.peak_memory_gb = peak_memory_gb(self._proc.pid)
            if ask:
                try:
                    self._socket.sendall(struct.pack("!I", 4) + b"exit")
                    self._proc.wait(STOP_TIMEOUT_S)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            self.processes.finish(self._proc)
        if self._socket is not None:
            self._socket.close()
        shutil.rmtree(self._tmp, ignore_errors=True)


def peak_memory_gb(session: int) -> float:
    """Sum of the peak resident sizes of a session's processes, in GiB."""
    total_kb = 0
    for pid in session_pids(session):
        try:
            status = Path(f"/proc/{pid}/status").read_text()
        except OSError:
            continue
        if match := re.search(r"^VmHWM:\s+(\d+) kB", status, re.MULTILINE):
            total_kb += int(match.group(1))
    return total_kb / 2**20
