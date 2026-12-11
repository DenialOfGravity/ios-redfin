"""Restart-safe background job manager for long-running redfin builds, cycles, and traces."""

from __future__ import annotations

import json
import os
import secrets
import signal
import subprocess
import time
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Any


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


@dataclass
class ManagedJob:
    job_id: str
    label: str
    cmd_display: str
    cwd: str
    pid: int
    log_path: Path
    started_at: float
    process: subprocess.Popen[bytes] | None = None
    log_handle: Any = None
    finished_at: float | None = None
    returncode: int | None = None
    exited_after_restart: bool = False
    attached: bool = False
    last_read_offset: int = 0

    def poll_update(self) -> bool:
        """Refresh state from subprocess or PID probe. Returns True if state transitioned."""
        if self.returncode is not None or self.exited_after_restart:
            return False

        if self.process is not None:
            rc = self.process.poll()
            if rc is not None:
                self.returncode = rc
                self.finished_at = time.time()
                try:
                    if self.log_handle is not None:
                        self.log_handle.close()
                except Exception:
                    pass
                self.log_handle = None
                return True
            return False

        if not _pid_alive(self.pid):
            self.exited_after_restart = True
            if self.finished_at is None:
                self.finished_at = time.time()
            return True
        return False

    @property
    def status_str(self) -> str:
        self.poll_update()
        if self.exited_after_restart:
            return "finished" if self.attached else "exited_after_restart"
        if self.returncode is None:
            return "running"
        return "completed" if self.returncode == 0 else "failed"

    def to_record(self) -> dict[str, Any]:
        return {
            "job_id": self.job_id,
            "label": self.label,
            "cmd_display": self.cmd_display,
            "cwd": self.cwd,
            "pid": self.pid,
            "log_path": str(self.log_path),
            "started_at": self.started_at,
            "finished_at": self.finished_at,
            "returncode": self.returncode,
            "exited_after_restart": self.exited_after_restart,
            "attached": self.attached,
        }

    def summary(self) -> dict[str, Any]:
        self.poll_update()
        end = self.finished_at or time.time()
        return {
            "job_id": self.job_id,
            "label": self.label,
            "status": self.status_str,
            "returncode": self.returncode,
            "pid": self.pid,
            "cwd": self.cwd,
            "cmd": self.cmd_display,
            "log_path": str(self.log_path),
            "elapsed_s": round(end - self.started_at, 2),
        }


class JobManager:
    """Tracks background subprocesses with file-backed output logs and JSON metadata."""

    def __init__(self, logs_dir: Path) -> None:
        self.logs_dir = logs_dir
        self.logs_dir.mkdir(parents=True, exist_ok=True)
        self.state_file = self.logs_dir / "jobs.json"
        self.jobs: dict[str, ManagedJob] = {}
        self._load_state()

    def _load_state(self) -> None:
        if not self.state_file.exists():
            return
        try:
            raw = json.loads(self.state_file.read_text(encoding="utf-8"))
        except Exception:
            return
        if not isinstance(raw, dict):
            return
        for jid, rec in raw.items():
            try:
                job = ManagedJob(
                    job_id=rec["job_id"],
                    label=rec.get("label", ""),
                    cmd_display=rec.get("cmd_display", ""),
                    cwd=rec.get("cwd", ""),
                    pid=int(rec.get("pid", 0)),
                    log_path=Path(rec["log_path"]),
                    started_at=float(rec.get("started_at", time.time())),
                    finished_at=rec.get("finished_at"),
                    returncode=rec.get("returncode"),
                    exited_after_restart=bool(rec.get("exited_after_restart", False)),
                    attached=bool(rec.get("attached", False)),
                )
                job.poll_update()
                self.jobs[jid] = job
            except Exception:
                continue

    def _save_state(self) -> None:
        self.logs_dir.mkdir(parents=True, exist_ok=True)
        ordered = sorted(self.jobs.values(), key=lambda j: j.started_at, reverse=True)[:100]
        payload = {j.job_id: j.to_record() for j in ordered}
        tmp = self.state_file.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        os.replace(tmp, self.state_file)

    def start(
        self,
        cmd: list[str] | str,
        *,
        cwd: str,
        shell: bool = False,
        label: str = "",
        env: dict[str, str] | None = None,
    ) -> dict[str, Any]:
        stamp = time.strftime("%Y%m%d-%H%M%S")
        job_id = f"job-{stamp}-{secrets.token_hex(3)}"
        log_path = self.logs_dir / f"{job_id}.log"

        cmd_display = cmd if isinstance(cmd, str) else " ".join(cmd)
        proc_env = os.environ.copy()
        if env:
            proc_env.update(env)

        log_handle = open(log_path, "ab", buffering=0)
        header = f"[redfin-mcp] started={stamp} cwd={cwd} cmd={cmd_display}\n".encode("utf-8")
        log_handle.write(header)

        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            shell=shell,
            executable="/bin/bash" if shell else None,
            stdin=subprocess.DEVNULL,
            stdout=log_handle,
            stderr=subprocess.STDOUT,
            env=proc_env,
            start_new_session=True,
        )

        job = ManagedJob(
            job_id=job_id,
            label=label or cmd_display[:60],
            cmd_display=cmd_display,
            cwd=cwd,
            pid=proc.pid,
            log_path=log_path,
            started_at=time.time(),
            process=proc,
            log_handle=log_handle,
        )
        self.jobs[job_id] = job
        self._save_state()
        return job.summary()

    def attach(
        self,
        pid: int,
        log_path: Path,
        *,
        cwd: str,
        cmd_display: str,
        label: str = "",
    ) -> dict[str, Any]:
        """Track an already-running detached process (e.g. `pa build` -> lb.sh) as a managed job."""
        stamp = time.strftime("%Y%m%d-%H%M%S")
        job_id = f"job-{stamp}-{secrets.token_hex(3)}"
        job = ManagedJob(
            job_id=job_id,
            label=label or cmd_display[:60],
            cmd_display=cmd_display,
            cwd=cwd,
            pid=pid,
            log_path=log_path,
            started_at=time.time(),
            attached=True,
        )
        job.poll_update()
        self.jobs[job_id] = job
        self._save_state()
        return job.summary()

    def status(self, job_id: str, tail_lines: int = 60, *, delta: bool = False) -> dict[str, Any]:
        job = self.jobs.get(job_id)
        if job is None:
            raise KeyError(f"Unknown job_id: {job_id}")
        if job.poll_update():
            self._save_state()
        info = job.summary()
        tail_lines = max(0, min(tail_lines, 500))
        info["log_unchanged"] = False
        if tail_lines > 0 and job.log_path.exists():
            try:
                file_size = job.log_path.stat().st_size
            except OSError:
                file_size = 0
            if delta and info["status"] == "running" and job.last_read_offset > 0:
                if file_size <= job.last_read_offset:
                    info["log_tail"] = ""
                    info["log_unchanged"] = True
                    return info
                with open(job.log_path, "rb") as fb:
                    fb.seek(job.last_read_offset)
                    chunk = fb.read().decode("utf-8", errors="replace")
                job.last_read_offset = file_size
                lines = chunk.splitlines(keepends=True)
                info["log_tail"] = "".join(lines[-tail_lines:])
                return info
            with open(job.log_path, "r", encoding="utf-8", errors="replace") as f:
                lines = list(deque(f, maxlen=tail_lines))
            job.last_read_offset = file_size
            info["log_tail"] = "".join(lines)
        else:
            info["log_tail"] = ""
        return info

    def forget(self, job_id: str) -> None:
        """Drop a finished job and its log (a call that ended inside its reply leaves nothing behind)."""
        job = self.jobs.get(job_id)
        if job is None or job.status_str == "running":
            return
        self.jobs.pop(job_id, None)
        try:
            job.log_path.unlink()
        except OSError:
            pass
        self._save_state()

    def list_jobs(self, limit: int = 20) -> list[dict[str, Any]]:
        limit = max(1, min(limit, 100))
        changed = False
        for j in self.jobs.values():
            if j.poll_update():
                changed = True
        if changed:
            self._save_state()
        all_jobs = sorted(self.jobs.values(), key=lambda j: j.started_at, reverse=True)
        return [j.summary() for j in all_jobs[:limit]]

    def kill(self, job_id: str) -> dict[str, Any]:
        job = self.jobs.get(job_id)
        if job is None:
            raise KeyError(f"Unknown job_id: {job_id}")
        if job.poll_update():
            self._save_state()
        if job.status_str == "running":
            try:
                pgid = os.getpgid(job.pid)
                os.killpg(pgid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            for _ in range(10):
                if job.poll_update():
                    break
                time.sleep(0.1)
            if job.status_str == "running":
                try:
                    pgid = os.getpgid(job.pid)
                    os.killpg(pgid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                time.sleep(0.05)
                job.poll_update()
            self._save_state()
        return job.summary()
