"""redfin-mcp: Unified OAuth 2.1 Streamable HTTP MCP server for iOS_Pixel5."""

from __future__ import annotations

import asyncio
import os as _os
_os.environ.setdefault("PA_ACTOR_DEFAULT", "mcp")  # the journal names MCP callers (tools/agent/phonelog.py)
import base64
import contextvars
import difflib
import fnmatch
import io
import functools
import html
import json
import logging
import os
import re
import secrets
import shlex
import shutil
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, Literal

import uvicorn
from pydantic import AnyHttpUrl
from starlette.requests import Request
from starlette.responses import HTMLResponse, JSONResponse, RedirectResponse, Response

from mcp.server.auth.middleware.auth_context import get_access_token
from mcp.server.auth.settings import (
    AuthSettings,
    ClientRegistrationOptions,
    RevocationOptions,
)
from mcp.server.mcpserver import MCPServer
from mcp.server.mcpserver.exceptions import ToolError
from mcp.server.transport_security import TransportSecuritySettings
from mcp.types import ImageContent, TextContent, ToolAnnotations

import config
from jobs import JobManager
from oauth_provider import RedfinOAuthProvider

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
logger = logging.getLogger("redfin-mcp")

# Generous on purpose (2026-11-30): Gemini web runs out of tool calls per turn long before it runs out of context.
MAX_OUTPUT_CHARS = 24_000
MAX_FULL_OUTPUT_CHARS = 120_000
MAX_LINE_CHARS = 600
MAX_READ_LINES = 1_500
MAX_READ_BYTES = 80_000
MAX_IMAGE_BYTES = 10 * 1024 * 1024

LONG_PA_ACTIONS = {"build", "cycle", "session", "trace", "fpsbench"}   # fpsbench v4: ~4-5 min
LOCK_WAIT_PA_ACTIONS = {
    "overlay", "run", "state", "put", "revert", "keep",
    "wake", "sleep", "disp", "shot", "tap", "swipe", "key",
    "boot", "boot-twrp", "to-fastboot", "adb-to-fastboot", "fb-reboot-bootloader",
    "lease", "perf", "fallback", "crashdump", "crash", "flash-boot", "install-audio",
}
LONG_PA_WAIT_S = 90  # pa_run waits this long for a long action, then hands back a job id
JOB_WAIT_MAX_S = 90

# HK-07: no call blocks past what its client waits for a reply. The claude.ai connector gives up after ~60 s: by
# 2026-12-10, 20 of 617 Claude calls ran longer (pa boot 151 s, train boot 90 s, "sleep 50-95; check" polls) and
# 9 came back as errors although the work finished here. Past the cap the work goes on as a job and the reply
# carries its id. Gemini web waits longer and is short of calls per turn, so other clients keep 90 s.
REPLY_CAP_S_DEFAULT = 90
REPLY_CAP_S_SHORT = 45
_SHORT_REPLY_CLIENTS_RE = re.compile(r"claude|anthropic", re.IGNORECASE)
try:
    REPLY_CAP_S_ENV = int(os.environ.get("REDFIN_MCP_REPLY_CAP_S", "0") or 0)  # > 0: one cap for every client
except ValueError:
    REPLY_CAP_S_ENV = 0
_REPLY_DEADLINE: contextvars.ContextVar[float | None] = contextvars.ContextVar("redfin_reply_deadline", default=None)
LOCK_WAIT_DEFAULT_TIMEOUT_S = 180  # survives queueing behind an in-progress ~120 s kernel train boot

# fs_search over a whole root: skip the bulky data folders of the workspace (zips, images, firmware, builds).
# Before 2026-12-01 a search of pf:'.' read all of them and timed out after 30 s (15 timeouts in 3 days),
# after which agents fell back to grep in run_shell.
SEARCH_EXCLUDE_DIRS = (".git", "__pycache__", "node_modules")
# Only for root 'pf' (D: through WSL's drive mount: every file costs a round trip). logs/ alone is ~48 GB and
# agent/outbox-archive ~17k files. Searching inside one of these still works: give it as path=.
PF_SEARCH_EXCLUDE_DIRS = (
    "logs", "builds", "Stock", "apple-ref", "attic", "Bundles", "phone", "backup-*", "*.tmp", "twrp*",
    "outbox*", "lock-released", "stage", "tmp", "hm-cache-pull", "snapshots", "r[0-9]*-*", "r5*",
)
BUILD_SEARCH_EXCLUDE_DIRS = ("ccache", "toolchain")
SEARCH_EXCLUDE_FILES = (
    "*.zip", "*.img", "*.tgz", "*.tar", "*.tar.*", "*.xz", "*.zst", "*.gz", "*.png", "*.jpg", "*.raw", "*.ipsw",
    "*.db", "*.bundle", "*.bin", "*.dmg", "*.adt", "*.ips", "*.gputrace", "*.trace", "*.o", "*.a", "*.dylib",
)
SEARCH_TIMEOUT_S = 45

# Exit code and output size of the current tool call, for the audit log (set by _run_subprocess).
_CALL_META: contextvars.ContextVar[dict[str, Any] | None] = contextvars.ContextVar("_CALL_META", default=None)

IMAGE_MIME_TYPES = {
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".webp": "image/webp",
}

FORBIDDEN_FLASH_PARTITIONS = (
    "abl",
    "xbl",
    "tz",
    "modem",
    "devcfg",
    "aop",
    "qupfw",
    "uefisecapp",
    "keymaster",
    "hyp",
    "pmic",
    "rpm",
    "sbl1",
)

_FORBIDDEN_FLASH_RE = re.compile(
    r"\bfastboot\b.*\b(?:flash\s+(?:" + "|".join(FORBIDDEN_FLASH_PARTITIONS) + r")\b|flashing\s+lock\b|oem\s+lock\b)",
    re.IGNORECASE,
)

provider = RedfinOAuthProvider(
    issuer_url=config.ISSUER_URL,
    auth_secret=config.AUTH_SECRET,
    state_file=config.OAUTH_STATE_FILE,
    static_clients_file=config.STATIC_CLIENTS_FILE,
    static_clients_json=config.STATIC_CLIENTS_ENV,
    default_scopes=["redfin"],
)

job_manager = JobManager(config.JOBS_DIR)


def _client_reply_cap_s() -> int:
    """Seconds the calling client waits for one reply (HK-07)."""
    if REPLY_CAP_S_ENV > 0:
        return REPLY_CAP_S_ENV
    try:
        tok = get_access_token()
        cl = provider.clients.get(tok.client_id) if tok and tok.client_id else None
        name = (cl.client_name or "") if cl else ""
    except Exception:
        name = ""
    return REPLY_CAP_S_SHORT if _SHORT_REPLY_CLIENTS_RE.search(name) else REPLY_CAP_S_DEFAULT


def _reply_cap_s() -> int:
    """What is left of this reply's time: the client's cap, less what a batch already used."""
    cap = _client_reply_cap_s()
    dl = _REPLY_DEADLINE.get()
    if dl is not None:
        cap = min(cap, int(dl - time.monotonic()))
    return max(5, cap)

mcp = MCPServer(
    name="redfin-mcp",
    title="Redfin iOS_Pixel5 MCP",
    description=(
        "OAuth-protected MCP server for redfin-pa, redfin-ctx, docs, screenshots, "
        "sandboxed files, and background builds."
    ),
    instructions=(
        "Call redfin_guide() first if unfamiliar. Conserve per-turn tool calls: use batch_read(calls=[...]) for "
        "read-only batches (fs_read/fs_search/fs_list/ctx_run/redfin_doc) and batch(calls=[...]) when mixing writes/pa_run/run_shell. Prefer ctx_run(args, root='repo'|'TASK'|'redfin-build') "
        "over chunked fs_read, and fs_search before fs_read. Pass task='TASK' on pa_run/pa_start_job/pa_shot for "
        "multi-agent attribution, and use job('status', job_id, wait_s=90) to wait on builds/jobs (never short polls or shell sleep loops)."
    ),
    auth_server_provider=provider,
    auth=AuthSettings(
        issuer_url=AnyHttpUrl(config.ISSUER_URL),
        resource_server_url=AnyHttpUrl(config.RESOURCE_SERVER_URL),
        client_registration_options=ClientRegistrationOptions(
            enabled=True,
            valid_scopes=None,
            default_scopes=["redfin"],
        ),
        revocation_options=RevocationOptions(enabled=True),
        required_scopes=[],
        validate_token_resource=False,
    ),
)


def _summarize_args(kwargs: dict[str, Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, v in kwargs.items():
        if k in ("content", "replacement", "target") and isinstance(v, str) and len(v) > 120:
            out[k] = f"<{len(v)} chars>"
        elif k == "calls" and isinstance(v, list):
            out[k] = [
                {
                    "tool": c.get("tool"),
                    "args": _summarize_args(c.get("args") or {}) if isinstance(c.get("args"), dict) else c.get("args"),
                }
                if isinstance(c, dict)
                else c
                for c in v
            ]
        else:
            out[k] = v
    return out


def _write_audit_entry(
    *,
    tool: str,
    args: dict[str, Any],
    ok: bool,
    duration_ms: float,
    error: str | None = None,
    extra: dict[str, Any] | None = None,
) -> None:
    try:
        tok = get_access_token()
        client_id = tok.client_id if tok else None
    except Exception:
        client_id = None

    record = {
        "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "client_id": client_id,
        "tool": tool,
        "args": _summarize_args(args),
        "ok": ok,
        "duration_ms": round(duration_ms, 1),
    }
    if extra:
        record.update(extra)
    if error:
        record["error"] = error[:400]
    try:
        config.AUDIT_LOG_FILE.parent.mkdir(parents=True, exist_ok=True)
        with open(config.AUDIT_LOG_FILE, "a", encoding="utf-8") as f:
            f.write(json.dumps(record, default=str) + "\n")
    except Exception:
        pass


def audited(fn):
    """Log every MCP tool invocation to AUDIT_LOG_FILE and convert operational errors to ToolError."""

    @functools.wraps(fn)
    def wrapper(*args: Any, **kwargs: Any) -> Any:
        t0 = time.monotonic()
        meta: dict[str, Any] = {}
        meta_token = _CALL_META.set(meta)
        try:
            res = fn(*args, **kwargs)
            # out_chars: what the client had to take in; exit: the command's exit code where one ran
            if isinstance(res, str):
                meta["out_chars"] = len(res)
            elif isinstance(res, list):
                meta["out_chars"] = sum(len(getattr(c, "text", "") or "") for c in res)
            _write_audit_entry(
                tool=fn.__name__,
                args=kwargs,
                ok=True,
                duration_ms=(time.monotonic() - t0) * 1000.0,
                extra=meta,
            )
            return res
        except ToolError as exc:
            _write_audit_entry(
                tool=fn.__name__,
                args=kwargs,
                ok=False,
                duration_ms=(time.monotonic() - t0) * 1000.0,
                error=str(exc),
            )
            raise
        except (
            ValueError,
            FileNotFoundError,
            FileExistsError,
            NotADirectoryError,
            PermissionError,
            KeyError,
            RuntimeError,
            OSError,
        ) as exc:
            _write_audit_entry(
                tool=fn.__name__,
                args=kwargs,
                ok=False,
                duration_ms=(time.monotonic() - t0) * 1000.0,
                error=str(exc),
            )
            raise ToolError(str(exc)) from exc
        except Exception as exc:
            _write_audit_entry(
                tool=fn.__name__,
                args=kwargs,
                ok=False,
                duration_ms=(time.monotonic() - t0) * 1000.0,
                error=str(exc),
            )
            raise
        finally:
            _CALL_META.reset(meta_token)

    return wrapper


def _spill_output(text: str, label: str) -> str:
    safe_label = re.sub(r"[^a-zA-Z0-9_-]", "_", label)[:24] or "out"
    stamp = time.strftime("%m%d-%H%M%S")
    fname = f"{safe_label}-{stamp}-{secrets.token_hex(2)}.txt"
    out_path = config.OUT_DIR / fname
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(text, encoding="utf-8")
    return f"pf:logs/mcp-out/{fname}"


def _cap_output(
    text: str,
    *,
    label: str,
    limit: int = MAX_OUTPUT_CHARS,
    full: bool = False,
) -> str:
    if full:
        if len(text) <= MAX_FULL_OUTPUT_CHARS:
            return text
        ref = _spill_output(text, label)
        head = MAX_FULL_OUTPUT_CHARS // 2
        tail = MAX_FULL_OUTPUT_CHARS - head
        return f"{text[:head]}\n\n... [truncated; full -> {ref}] ...\n\n{text[-tail:]}"

    lines = text.splitlines(keepends=True)
    long_line = any(len(ln.rstrip("\r\n")) > MAX_LINE_CHARS for ln in lines)
    if len(text) <= limit and not long_line:
        return text

    spill_needed = len(text) > limit or len(text) > 4_000
    ref = _spill_output(text, label) if spill_needed else ""
    if long_line:
        wrapped = []
        for ln in lines:
            ending = "\n" if ln.endswith("\n") else ""
            body = ln.rstrip("\r\n")
            if len(body) > MAX_LINE_CHARS:
                wrapped.append(body[:MAX_LINE_CHARS] + " …" + ending)
            else:
                wrapped.append(ln)
        text = "".join(wrapped)

    if len(text) <= limit:
        suffix = f"[long lines trimmed; full -> {ref}]" if ref else "[long lines trimmed]"
        return f"{text.rstrip()}\n{suffix}"

    head = limit // 2
    tail = limit - head
    omitted = len(text) - limit
    return f"{text[:head]}\n\n... [{omitted} chars omitted; full -> {ref}] ...\n\n{text[-tail:]}"


def _fmt_size(num: int) -> str:
    if num < 1024:
        return f"{num}B"
    if num < 1024 * 1024:
        return f"{num / 1024:.1f}K"
    return f"{num / (1024 * 1024):.1f}M"


def _resolve_root(root: str) -> tuple[str, Path]:
    """Root name -> (name, path). Also accepts a worktree's branch (task/TEL-11, TEL-11) or 'wt-' + its name."""
    roots = config.get_roots()
    if root in roots:
        return root, roots[root]
    want = root.strip().lower()
    lowered = {k.lower(): k for k in roots}
    aliases = config.get_root_aliases()
    for cand in (want, want.removeprefix("wt-").removeprefix("wt/"), want.removeprefix("task/")):
        if cand in lowered:
            return lowered[cand], roots[lowered[cand]]
        if cand in aliases and aliases[cand] in roots:
            return aliases[cand], roots[aliases[cand]]
    close = difflib.get_close_matches(want, list(lowered) + list(aliases), n=5, cutoff=0.5)
    names = list(dict.fromkeys(lowered.get(c) or aliases.get(c) for c in close))
    hint = f" Closest: {names}." if names else ""
    raise ValueError(
        f"Unknown root '{root}'.{hint} Roots: pf, repo, and {len(roots) - 2} git worktrees by directory name "
        "or branch (e.g. root='GPU-01' or 'task/GPU-01')."
    )


def _git_out(args: list[str], cwd: Path, timeout: float = 5) -> str | None:
    try:
        res = subprocess.run(["git", *args], cwd=str(cwd), capture_output=True, text=True, encoding="utf-8",
                             errors="replace", timeout=timeout)
    except (subprocess.TimeoutExpired, OSError):
        return None
    return res.stdout if res.returncode == 0 else None


def _not_found_hint(root: str, rel_path: str) -> str:
    """Where a missing path might be instead: another root, a git branch, or a file with the same name."""
    rel = (rel_path or "").strip().strip("/")
    if not rel or rel == ".":
        return ""
    hints: list[str] = []
    for name in ("pf", "repo"):
        if name != root and (config.ROOTS[name] / rel).exists():
            hints.append(f"it exists in root '{name}'")
    repo = config.REPO_ROOT
    if root != "pf":
        log = _git_out(["log", "--all", "-1", "--format=%h %D", "--", rel], repo, timeout=4)
        if log and log.strip():
            hints.append(f"in git history ({log.strip()[:80]}): fs_read(root='repo', path='{rel}', ref='<branch>')")
    base = Path(rel).name
    if base and not hints:
        found = _git_out(["ls-files", "--", base, f"*/{base}"], repo, timeout=4)
        files = [f for f in (found or "").splitlines() if f][:5]
        if files:
            hints.append(f"same name in repo: {files}")
        elif root == "pf" and "/" in rel:
            parent = rel.rsplit("/", 1)[0]
            if not (config.PF_ROOT / parent).exists():
                hints.append(f"folder '{parent}' does not exist either; docs and tasks live in root 'repo' "
                             "(docs/, tasks/), the workspace 'pf' holds data only")
    return (" Hint: " + "; ".join(hints) + ".") if hints else ""


def _git_rel(root: str, target: Path) -> tuple[Path, str]:
    """(git checkout dir, path relative to it) for a target under a git root ('repo' or a worktree)."""
    name, base = _resolve_root(root)
    if name == "pf":
        raise ValueError("ref= works on root 'repo' or a worktree, not 'pf' (the workspace is not a git checkout).")
    rel = target.relative_to(base).as_posix() if target != base else ""
    return base, rel


def _check_ref(ref: str) -> None:
    if not re.fullmatch(r"[A-Za-z0-9._/@^~{}+-]{1,120}", ref) or ref.startswith("-"):
        raise ValueError(f"Bad ref '{ref}'.")


def _git_show(root: str, target: Path, ref: str) -> str:
    _check_ref(ref)
    base, rel = _git_rel(root, target)
    res = subprocess.run(["git", "show", f"{ref}:{rel}"], cwd=str(base), capture_output=True, text=True,
                         encoding="utf-8", errors="replace", timeout=20)
    if res.returncode != 0:
        raise FileNotFoundError(f"Not on {ref}: {rel} ({res.stderr.strip()[:160]})")
    return res.stdout


def _resolve_safe_path(root: str, rel_path: str) -> Path:
    root, base = _resolve_root(root)
    rel = (rel_path or ".").strip()
    if rel.startswith("/") or rel.startswith("\\") or (len(rel) >= 2 and rel[1] == ":"):
        raise ValueError("Absolute paths are not allowed; provide a path relative to the root.")
    target = (base / rel).resolve()
    if target != base and not target.is_relative_to(base):
        raise ValueError(f"Path '{rel_path}' escapes root '{root}'.")
    return target


def _check_writable_root(root: str) -> tuple[str, Path]:
    root_name, base = _resolve_root(root)
    if root_name in config.READONLY_ROOTS:
        raise PermissionError(f"Root '{root_name}' is read-only.")
    return root_name, base


_TASK_ID_RE = re.compile(r"^[A-Za-z][A-Za-z0-9_-]{1,31}$")
_NO_TASK_TOKENS = {"all", "status", "list", "help", "clear", "test", "on", "off", "klog", "default", "latest"}


def _clean_task_token(val: str) -> str:
    v = (val or "").strip()
    if not v or v.startswith("-") or v.lower() in _NO_TASK_TOKENS:
        return ""
    return v if _TASK_ID_RE.match(v) else ""


def _infer_task_and_agent(args: list[str]) -> tuple[str, str]:
    """Extract (task, agent) from pa CLI args so concurrent MCP callers don't collide on PA_ACTOR='mcp'."""
    if not args:
        return "", ""
    act = args[0]
    agent = ""
    task = ""
    for i, tok in enumerate(args):
        if tok == "--agent" and i + 1 < len(args):
            agent = args[i + 1].strip()
        elif tok.startswith("--agent="):
            agent = tok.split("=", 1)[1].strip()
        elif tok == "--task" and i + 1 < len(args):
            task = _clean_task_token(args[i + 1])
        elif tok.startswith("--task="):
            task = _clean_task_token(tok.split("=", 1)[1])

    if not task:
        if act in ("start", "end", "checkpoint", "newtask") and len(args) >= 2:
            task = _clean_task_token(args[1])
        elif act == "overlay" and len(args) >= 3 and args[1] in ("add", "put", "set", "drop", "suspend", "resume", "promote"):
            task = _clean_task_token(args[2])
        elif act == "train" and len(args) >= 3 and args[1] in ("enqueue", "drop"):
            task = _clean_task_token(args[2])
        elif act == "lease" and len(args) >= 3 and args[1] in ("acquire", "renew", "release"):
            task = _clean_task_token(args[2])
    return task, agent


def _prepare_pa_call(
    args: list[str],
    *,
    task: str = "",
    actor: str = "",
) -> tuple[list[str], dict[str, str]]:
    """Compute effective pa args and env_extra (PA_ACTOR) for multi-agent MCP safety."""
    eff_args = list(args)
    inferred_task, inferred_agent = _infer_task_and_agent(eff_args)
    eff_task = _clean_task_token(task) or inferred_task
    if not eff_task and "/" in actor:
        eff_task = _clean_task_token(actor.split("/", 1)[0])

    # Forward explicit task= into bare `pa end` and into `pa run` without --task.
    if eff_args == ["end"] and eff_task:
        eff_args = ["end", eff_task]
    elif (
        eff_args
        and eff_args[0] == "run"
        and eff_task
        and "--task" not in eff_args
        and not any(a.startswith("--task=") for a in eff_args)
    ):
        ins = eff_args.index("--") if "--" in eff_args else 1
        eff_args = eff_args[:ins] + ["--task", eff_task] + eff_args[ins:]

    eff_actor = (actor or "").strip()
    if not eff_actor:
        if eff_task:
            eff_actor = f"{eff_task}/{inferred_agent or 'mcp'}"
        elif inferred_agent:
            eff_actor = inferred_agent

    env_extra: dict[str, str] = {}
    if eff_actor:
        env_extra["PA_ACTOR"] = eff_actor
    meta = _CALL_META.get()
    if meta is not None:
        if eff_task:
            meta["task"] = eff_task
        if eff_actor:
            meta["actor"] = eff_actor
    return eff_args, env_extra


def _parse_flag_value(args: list[str], flag: str) -> str:
    for i, tok in enumerate(args):
        if tok == "--":
            break
        if tok == flag and i + 1 < len(args):
            return args[i + 1]
        if tok.startswith(flag + "="):
            return tok.split("=", 1)[1]
    return ""


def _is_long_pa(args: list[str]) -> bool:
    if not args:
        return False
    act = args[0]
    if act in LONG_PA_ACTIONS:
        return True
    if act == "train" and len(args) > 1:
        if args[1] == "boot" and "-h" not in args and "--help" not in args:
            return True
        if args[1] == "enqueue" and "--skip-prebuild" not in args and "-h" not in args and "--help" not in args:
            return True
    if act == "test" and len(args) > 1:
        if args[1] == "submit" and "--wait" in args:
            return True
        if args[1] == "wait" and "-h" not in args and "--help" not in args:
            # Bounded waits (<= LONG_PA_WAIT_S) run inline to avoid double job-id indirection.
            if len(args) >= 4 and args[3].isdigit() and int(args[3]) <= LONG_PA_WAIT_S:
                return False
            return True
    if act == "run":
        cls = _parse_flag_value(args, "--class").strip().lower()
        if cls in ("perf", "reboot", "train"):
            return True
    return False


def _default_pa_timeout(args: list[str]) -> int:
    if not args:
        return 60
    if args[0] == "test" and len(args) >= 4 and args[1] == "wait" and args[3].isdigit():
        return min(300, max(15, int(args[3]) + 15))
    if args[0] in LOCK_WAIT_PA_ACTIONS:
        return LOCK_WAIT_DEFAULT_TIMEOUT_S
    return 60


def _check_safe_pa_args(args: list[str], *, allow_long: bool) -> None:
    if not args:
        raise ValueError("args must not be empty")
    if not allow_long and _is_long_pa(args):
        raise ValueError(
            f"'pa {' '.join(args[:2])}' is long-running; use pa_start_job(args={args!r}) instead of pa_run."
        )
    joined = " ".join(args)
    if _FORBIDDEN_FLASH_RE.search(joined):
        raise ValueError("Blocked: flashing firmware partitions or locking bootloader is forbidden.")


def _check_safe_shell(command: str, cwd_path: Path) -> None:
    if not command or not command.strip():
        raise ValueError("command must not be empty")
    if _FORBIDDEN_FLASH_RE.search(command):
        raise ValueError("Blocked: flashing firmware partitions or locking bootloader is forbidden.")
    # pushes: tools/hooks/pre-push (core.hooksPath) refuses private camera content for every client alike


def _client_ip(request: Request) -> str:
    xff = request.headers.get("x-forwarded-for", "").strip()
    if xff:
        return xff.split(",")[0].strip()
    if request.client and request.client.host:
        return request.client.host
    return "unknown"


def _render_login_html(
    *,
    req_id: str,
    client_name: str,
    redirect_uri: str,
    scopes: list[str],
    error_msg: str = "",
) -> str:
    err_html = (
        f'<div class="error">{html.escape(error_msg)}</div>' if error_msg else ""
    )
    scope_str = ", ".join(scopes) if scopes else "redfin"
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Authorize redfin-mcp</title>
  <style>
    body {{ font-family: system-ui, -apple-system, sans-serif; background: #0f172a; color: #e2e8f0;
           display: flex; align-items: center; justify-content: center; min-height: 100vh; margin: 0; }}
    .card {{ background: #1e293b; border: 1px solid #334155; border-radius: 12px; padding: 28px;
             max-width: 440px; width: 92%; box-shadow: 0 12px 32px rgba(0,0,0,0.4); }}
    h1 {{ margin: 0 0 8px; font-size: 1.3rem; color: #f8fafc; }}
    p.sub {{ margin: 0 0 18px; color: #94a3b8; font-size: 0.92rem; }}
    .meta {{ background: #0f172a; border: 1px solid #334155; border-radius: 8px; padding: 12px;
             font-size: 0.85rem; margin-bottom: 18px; word-break: break-all; }}
    .meta div {{ margin: 4px 0; }}
    .label {{ color: #94a3b8; }}
    label {{ display: block; font-size: 0.9rem; margin-bottom: 6px; color: #cbd5e1; }}
    input[type=password] {{ width: 100%; box-sizing: border-box; padding: 10px 12px; border-radius: 8px;
                            border: 1px solid #475569; background: #0f172a; color: #f8fafc; font-size: 0.95rem; }}
    .actions {{ display: flex; flex-direction: row-reverse; gap: 10px; margin-top: 18px; }}
    button {{ flex: 1; padding: 10px 14px; border: 0; border-radius: 8px; font-weight: 600;
              cursor: pointer; font-size: 0.95rem; }}
    .approve {{ background: #2563eb; color: #fff; }}
    .deny {{ background: #334155; color: #e2e8f0; }}
    .error {{ background: #7f1d1d; border: 1px solid #ef4444; color: #fecaca; padding: 10px 12px;
              border-radius: 8px; margin-bottom: 14px; font-size: 0.88rem; }}
  </style>
</head>
<body>
  <div class="card">
    <h1>Authorize redfin-mcp Access</h1>
    <p class="sub">Grant an AI client access to iOS_Pixel5 (<code>pa</code>, <code>ctx</code>, files, and builds).</p>
    {err_html}
    <div class="meta">
      <div><span class="label">Client:</span> <strong>{html.escape(client_name)}</strong></div>
      <div><span class="label">Scopes:</span> <code>{html.escape(scope_str)}</code></div>
      <div><span class="label">Redirect:</span> <code>{html.escape(redirect_uri)}</code></div>
    </div>
    <form method="post" action="/oauth/login">
      <input type="hidden" name="req" value="{html.escape(req_id)}" />
      <label for="secret">Owner Passphrase (<code>REDFIN_MCP_AUTH_SECRET</code>)</label>
      <input id="secret" name="secret" type="password" autocomplete="current-password" autofocus />
      <div class="actions">
        <button class="approve" type="submit" name="decision" value="approve">Approve</button>
        <button class="deny" type="submit" name="decision" value="deny">Deny</button>
      </div>
    </form>
  </div>
</body>
</html>"""


@mcp.custom_route("/health", methods=["GET"])
async def health_check(_request: Request) -> Response:
    return JSONResponse(
        {
            "status": "ok",
            "service": "redfin-mcp",
            "issuer": config.ISSUER_URL,
            "resource": config.RESOURCE_SERVER_URL,
            "roots": list(config.ROOTS),
        }
    )


@mcp.custom_route("/oauth/login", methods=["GET", "POST"])
async def oauth_login(request: Request) -> Response:
    if request.method == "GET":
        req_id = request.query_params.get("req", "")
        pending = provider.get_pending_request(req_id)
        if pending is None:
            return HTMLResponse(
                "<h3>Authorization request not found or expired.</h3>",
                status_code=400,
            )
        client_name = pending.client.client_name or pending.client.client_id or "Unknown Client"
        scopes = pending.params.scopes or provider.default_scopes
        return HTMLResponse(
            _render_login_html(
                req_id=req_id,
                client_name=client_name,
                redirect_uri=str(pending.params.redirect_uri),
                scopes=scopes,
            )
        )

    ip = _client_ip(request)
    retry_after = provider.check_login_rate_limit(ip)
    if retry_after is not None:
        return HTMLResponse(
            f"<h3>Too many failed login attempts. Retry after {retry_after} seconds.</h3>",
            status_code=429,
            headers={"Retry-After": str(retry_after)},
        )

    form = await request.form()
    req_id = str(form.get("req", ""))
    decision = str(form.get("decision", "deny"))
    secret = str(form.get("secret", ""))

    pending = provider.get_pending_request(req_id)
    if pending is None:
        return HTMLResponse(
            "<h3>Authorization request not found or expired.</h3>",
            status_code=400,
        )

    client_name = pending.client.client_name or pending.client.client_id or "Unknown Client"
    if decision != "approve":
        logger.info("OAuth login DENIED for client %s (%s)", client_name, pending.client.client_id)
        redirect_to = provider.complete_authorization(req_id, approved=False)
        return RedirectResponse(url=redirect_to, status_code=303)

    if not provider.verify_passphrase(secret):
        provider.record_login_failure(ip)
        scopes = pending.params.scopes or provider.default_scopes
        return HTMLResponse(
            _render_login_html(
                req_id=req_id,
                client_name=client_name,
                redirect_uri=str(pending.params.redirect_uri),
                scopes=scopes,
                error_msg="Invalid passphrase. Access not granted.",
            ),
            status_code=403,
        )

    provider.clear_login_failures(ip)
    logger.info("OAuth login APPROVED for client %s (%s)", client_name, pending.client.client_id)
    redirect_to = provider.complete_authorization(req_id, approved=True)
    return RedirectResponse(url=redirect_to, status_code=303)


@mcp.resource(
    "redfin://docs/{doc}",
    name="redfin-docs",
    description="Project documentation: 'agents', 'common', 'tools', 'boot', 'build', 'state', 'status', 'pa' or 'ctx'.",
    mime_type="text/markdown",
)
def read_redfin_doc_resource(doc: str) -> str:
    if doc not in config.DOCS_MAP:
        raise ValueError(f"Unknown doc '{doc}'. Available: {list(config.DOCS_MAP)}")
    doc_path = config.DOCS_MAP[doc]
    if not doc_path.is_file():
        raise FileNotFoundError(f"Doc file missing: {doc_path}")
    return doc_path.read_text(encoding="utf-8", errors="replace")


def _run_subprocess(
    cmd: list[str] | str,
    *,
    cwd: str,
    timeout_s: int,
    shell: bool = False,
    env_extra: dict[str, str] | None = None,
    label: str = "cmd",
    full: bool = False,
) -> str:
    proc_env = os.environ.copy()
    if env_extra:
        proc_env.update(env_extra)
    try:
        res = subprocess.run(
            cmd,
            cwd=cwd,
            shell=shell,
            executable="/bin/bash" if shell else None,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            env=proc_env,
        )
        meta = _CALL_META.get()
        if meta is not None:
            meta["exit"] = res.returncode
        parts: list[str] = []
        if res.returncode != 0:
            parts.append(f"[exit {res.returncode}]")
        if res.stdout:
            parts.append(res.stdout.rstrip("\n"))
        if res.stderr and res.stderr.strip():
            parts.append(f"[stderr]\n{res.stderr.rstrip()}")
        combined = "\n".join(parts) if parts else "(ok, exit 0)"
        return _cap_output(combined, label=label, full=full)
    except subprocess.TimeoutExpired as exc:
        meta = _CALL_META.get()
        if meta is not None:
            meta["exit"] = "timeout"
        out_raw = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err_raw = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        combined = f"[timed out after {timeout_s}s]\n{out_raw.rstrip()}"
        if err_raw.strip():
            combined += f"\n[stderr]\n{err_raw.rstrip()}"
        return _cap_output(combined, label=label, full=full)


def _run_capped(
    cmd: list[str] | str,
    *,
    cwd: str,
    timeout_s: int,
    shell: bool = False,
    env_extra: dict[str, str] | None = None,
    label: str = "cmd",
    full: bool = False,
) -> str:
    """_run_subprocess, but never blocks past the client's reply cap (HK-07). A command allowed to run longer
    starts as a job bounded by timeout_s; if it is still going at the cap, the reply hands back the job id."""
    cap = _reply_cap_s()
    if timeout_s <= cap:
        return _run_subprocess(cmd, cwd=cwd, timeout_s=timeout_s, shell=shell, env_extra=env_extra, label=label,
                               full=full)
    if shell:
        job_cmd: list[str] | str = f"timeout -k 10 {int(timeout_s)} /bin/bash -c {shlex.quote(str(cmd))}"
    else:
        job_cmd = ["timeout", "-k", "10", str(int(timeout_s)), *cmd]
    info = job_manager.start(job_cmd, cwd=cwd, shell=shell, label=label, env=env_extra or None)
    jid = info["job_id"]
    deadline = time.monotonic() + max(2, cap - 3)
    st = job_manager.status(jid, tail_lines=0)
    while st["status"] == "running" and time.monotonic() < deadline:
        time.sleep(0.2)
        st = job_manager.status(jid, tail_lines=0)
    meta = _CALL_META.get()
    if st["status"] == "running":
        if meta is not None:
            meta["exit"] = "job"
        tail = job_manager.status(jid, tail_lines=15, delta=True).get("log_tail") or ""
        tail = "\n".join(l for l in tail.splitlines() if not l.startswith("[redfin-mcp] started="))
        head = (f"[still running after {cap} s, this client's reply limit; it goes on as {jid} for up to "
                f"{timeout_s} s: job('status', '{jid}', wait_s={cap})]")
        return _cap_output(f"{head}\n{tail}".rstrip(), label=label, full=full)
    try:
        text = Path(st["log_path"]).read_text(encoding="utf-8", errors="replace")
    except OSError:
        text = ""
    lines = text.splitlines()
    if lines and lines[0].startswith("[redfin-mcp] started="):
        lines = lines[1:]
    rc = st["returncode"]
    job_manager.forget(jid)  # finished inside the reply: no job left behind
    if meta is not None:
        meta["exit"] = "timeout" if rc in (124, 137) else rc
    body = "\n".join(lines).rstrip("\n")
    if rc in (124, 137):
        return _cap_output(f"[timed out after {timeout_s}s]\n{body}".rstrip(), label=label, full=full)
    parts = ([f"[exit {rc}]"] if rc else []) + ([body] if body else [])
    return _cap_output("\n".join(parts) if parts else "(ok, exit 0)", label=label, full=full)


def _load_image_contents(image_path: Path, meta: dict[str, Any]) -> list[TextContent | ImageContent]:
    if not image_path.is_file():
        raise FileNotFoundError(f"Image file not found: {image_path}")
    mime = IMAGE_MIME_TYPES.get(image_path.suffix.lower())
    if mime is None:
        raise ValueError(
            f"Unsupported image extension '{image_path.suffix}'. Supported: {list(IMAGE_MIME_TYPES)}"
        )
    raw = image_path.read_bytes()
    if len(raw) > MAX_IMAGE_BYTES:
        raise ValueError(f"Image exceeds {MAX_IMAGE_BYTES} byte limit ({len(raw)} bytes).")
    b64 = base64.b64encode(raw).decode("ascii")
    payload = {**meta, "bytes": len(raw), "mime_type": mime}
    return [
        TextContent(type="text", text=json.dumps(payload)),
        ImageContent(type="image", data=b64, mime_type=mime),
    ]


_RO_ANNOT = ToolAnnotations(read_only_hint=True, destructive_hint=False, idempotent_hint=True, open_world_hint=False)
_RO_SHOT_ANNOT = ToolAnnotations(read_only_hint=True, destructive_hint=False, idempotent_hint=False, open_world_hint=False)
_WRITE_ANNOT = ToolAnnotations(read_only_hint=False, destructive_hint=False, idempotent_hint=False, open_world_hint=False)
_WRITE_IDEM_ANNOT = ToolAnnotations(read_only_hint=False, destructive_hint=False, idempotent_hint=True, open_world_hint=False)
_DESTR_ANNOT = ToolAnnotations(read_only_hint=False, destructive_hint=True, idempotent_hint=False, open_world_hint=False)


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def redfin_guide() -> str:
    """Return compact project orientation, roots, hints, and safety rules."""
    all_roots = config.get_roots()
    wt_count = sum(1 for k in all_roots if k not in config.ROOTS)
    lines = ["Roots:"]
    for name, path in config.ROOTS.items():
        ro = " (ro)" if name in config.READONLY_ROOTS else ""
        lines.append(f"  {name}: {path}{ro}")
    lines.append(f"  + {wt_count} git worktrees, by dir or branch (root='TEL-11' or 'task/TEL-11')")
    lines.extend(
        [
            f"Docs: {', '.join(config.DOCS_MAP)} (redfin_doc or redfin://docs/{{doc}})",
            "Tools:",
            "  ctx_run(['running'|'find'|'show'|'outline'|'sysctl'|'patches'|'notes'...], root='repo'|'TASK'|'redfin-build')",
            "  batch_read(calls) / batch(calls, stop_on_error=False): <=10 calls/turn (batch_read=RO).",
            "  pa_run(args, task='TASK'): phone ops (pass task= so PA_ACTOR does not collide on 'mcp').",
            "    Read/log: ['snap','--short'] | ['ui','[--wait-idle]'] | ['tap-ui','LABEL'] | ['klog'|'digest'|'oslog'|'sh'|'locks']",
            "    Overlay: ['overlay','put','[--no-restart]','TASK','LOCAL','REMOTE','[MODE]'] | status/drop (redfin_doc('state'))",
            "    Kernel trains: ['train','enqueue','TASK','--ref','task/TASK'] + ['train','boot'] (or ['cycle',...])",
            "    Tests: ['test','submit','--task','TASK',...] -> ['test','wait',JOB,'60'] / ['test','result',JOB]",
            "    Locks: ['run','--class','screen|perf','--task','TASK','--','CMD'] (never hold across turns)",
            "    Long ops (build, cycle, trace, session, fpsbench, train, test --wait, perf/reboot) return job_id <=90s: job('status', job_id, wait_s=90)",
            "  pa_shot(name, wake=True, task='TASK') | fs_list/read/read_image/write/edit/manage/search | run_shell",
            "  fs_read / fs_search with ref='main' (any branch/sha) read committed files: state/redfin.toml, tasks/, docs/",
            "Hints:",
            "  Userland env: source ~/ios-redfin/tools/agent/localbuild/env.sh && export PATH=\"$LBIN:$PATH\"",
            "  Scratch: use root='scratch' (fast ext4), not /tmp or git worktrees.",
            "  Logs: avoid recursive grep over logs/; use pa_run(['klog'|'digest',...]) or fs_search on one file.",
            "Safety:",
            "  Session: pa_run(['start','TASK','--agent','<you>'], task='TASK') + ['snap','--short']; finish: ['overlay','drop','TASK'] + ['end','TASK'].",
            "  Never flash ABL/XBL/TZ/modem/firmware or relock bootloader. Pushes checked by tools/hooks/pre-push.",
            "  Flash only via pa_run(['flash-boot',NAME]) after owner runs `pa approve flash-boot NAME`; never fastboot flash.",
        ]
    )
    return "\n".join(lines)


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def redfin_doc(doc: str = "list", full: bool = False) -> str:
    """Read core project docs ('list', 'agents', 'common', 'tools', 'boot', 'build', 'state', 'status', 'pa', 'ctx')."""
    if doc == "list":
        rows = [
            f"{name}: redfin://docs/{name} ({path})"
            for name, path in config.DOCS_MAP.items()
        ]
        return "\n".join(rows)
    if doc not in config.DOCS_MAP:
        raise ValueError(f"Unknown doc '{doc}'. Available: ['list', {', '.join(repr(k) for k in config.DOCS_MAP)}]")
    doc_path = config.DOCS_MAP[doc]
    if not doc_path.is_file():
        raise FileNotFoundError(f"Doc file missing: {doc_path}")
    text = doc_path.read_text(encoding="utf-8", errors="replace")
    if doc == "pa" and not full:
        text = re.sub(
            r"\n## pa session:.*?(?=\n## 2026-11-20:)",
            "\n\n[pa session details omitted; call redfin_doc('pa', full=True) if needed]\n\n",
            text,
            flags=re.DOTALL,
        )
    return _cap_output(text, label=f"doc-{doc}", limit=MAX_READ_BYTES, full=full)


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def ctx_run(args: list[str], root: str = "repo", full: bool = False) -> str:
    """Run ~/bin/ctx (running, map, outline, find, refs, grep, show, sysctl, patches, notes).
    Pass root='<worktree>' (e.g. 'DSP-15') or 'redfin-build' to inspect that directory via --dir."""
    if not args:
        raise ValueError("args must not be empty")
    root_name, root_path = _resolve_root(root)
    eff_args = list(args)
    if (
        root_name != "repo"
        and "--dir" not in eff_args
        and "--ref" not in eff_args
        and not any(a.startswith(("--dir=", "--ref=")) for a in eff_args)
        and eff_args[0] not in ("running", "fetch", "help", "-h", "--help")
    ):
        eff_args.extend(["--dir", str(root_path)])
    env_extra = {"CTX_FULL": "1"} if full else None
    return _run_subprocess(
        [config.CTX_BIN, *eff_args],
        cwd=str(root_path if root_name != "pf" else config.REPO_ROOT),
        timeout_s=60,
        env_extra=env_extra,
        label=f"ctx-{eff_args[0]}",
        full=full,
    )


_DETACHED_BUILD_RE = re.compile(r"started\s+pid\s+(\d+)\s*->\s*(\S+)")


def _start_pa_job(
    eff_args: list[str],
    *,
    env_extra: dict[str, str] | None = None,
    label: str = "",
) -> tuple[dict[str, Any] | None, str | None]:
    """Start a long `pa` command as a managed job.
    For `pa build TARGET [REF]`, `pa` spawns a detached lb.sh daemon and exits immediately;
    capture its PID and build log path and attach it directly to job_manager so `job('status', wait_s=90)`
    actually waits for the build."""
    cmd_label = label or f"pa {' '.join(eff_args)}"
    if (
        eff_args
        and eff_args[0] == "build"
        and len(eff_args) >= 2
        and "-h" not in eff_args
        and "--help" not in eff_args
    ):
        proc_env = os.environ.copy()
        if env_extra:
            proc_env.update(env_extra)
        res = subprocess.run(
            [config.PA_BIN, *eff_args],
            cwd=str(config.PF_ROOT),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
            env=proc_env,
        )
        combined = ((res.stdout or "") + ("\n" + res.stderr if res.stderr else "")).strip()
        m = _DETACHED_BUILD_RE.search(combined)
        if res.returncode == 0 and m:
            pid = int(m.group(1))
            rel_log = m.group(2).strip()
            log_path = Path(rel_log)
            if not log_path.is_absolute():
                log_path = (config.PF_ROOT / rel_log).resolve()
            info = job_manager.attach(
                pid=pid,
                log_path=log_path,
                cwd=str(config.PF_ROOT),
                cmd_display=f"pa {' '.join(eff_args)}",
                label=cmd_label,
            )
            return info, None
        meta = _CALL_META.get()
        if meta is not None:
            meta["exit"] = res.returncode
        return None, (f"[exit {res.returncode}]\n{combined}" if res.returncode != 0 else combined) or "(ok, exit 0)"

    info = job_manager.start(
        [config.PA_BIN, *eff_args],
        cwd=str(config.PF_ROOT),
        shell=False,
        label=cmd_label,
        env=env_extra or None,
    )
    return info, None


@mcp.tool(structured_output=False, annotations=_WRITE_ANNOT)
@audited
def pa_run(
    args: list[str],
    timeout_s: int = 0,
    full: bool = False,
    task: str = "",
    actor: str = "",
) -> str:
    """Run ~/bin/pa and return its output (supports concurrent sessions, overlay, train, test, run --class, locks).
    Pass task='TASK' (or actor='TASK/agent') so concurrent MCP agents get distinct PA_ACTOR attribution.
    Long actions (build, cycle, session, trace, fpsbench, train enqueue/boot, test submit --wait, test wait >90s,
    run --class perf|reboot) wait up to 90 s via job_manager then return a job_id for job('status', job_id, wait_s=90).
    No call waits past the client's reply limit (45 s for Claude, 90 s otherwise): a longer one comes back as a job id.
    Bounded `pa test wait JOB_ID SECS` (SECS <= 90) runs inline without double job-id indirection.
    Lock-taking commands default to 180 s timeout so they queue cleanly behind an in-progress train reboot."""
    eff_args, env_extra = _prepare_pa_call(args, task=task, actor=actor)
    if full:
        env_extra["PA_FULL"] = "1"
    if eff_args and _is_long_pa(eff_args):
        _check_safe_pa_args(eff_args, allow_long=True)
        info, direct_out = _start_pa_job(eff_args, env_extra=env_extra or None)
        if info is None:
            return _cap_output(direct_out or "", label=f"pa-{eff_args[0]}", full=full)
        return _job_report(info["job_id"], min(LONG_PA_WAIT_S, _reply_cap_s() - 3), 0)
    _check_safe_pa_args(eff_args, allow_long=False)
    raw_timeout = timeout_s if timeout_s > 0 else _default_pa_timeout(eff_args)
    clamped_timeout = max(5, min(raw_timeout, 300))
    return _run_capped(
        [config.PA_BIN, *eff_args],
        cwd=str(config.PF_ROOT),
        timeout_s=clamped_timeout,
        env_extra=env_extra or None,
        label=f"pa-{eff_args[0]}",
        full=full,
    )


@mcp.tool(structured_output=False, annotations=_WRITE_ANNOT)
@audited
def pa_start_job(args: list[str], label: str = "", task: str = "", actor: str = "") -> str:
    """Start ~/bin/pa in background for long tasks (build, cycle, trace, session, fpsbench, train enqueue/boot, test wait, run --class perf|reboot).
    For `pa build TARGET [REF]`, attaches directly to the detached lb.sh build PID and log so job('status', job_id, wait_s=90) tracks it."""
    eff_args, env_extra = _prepare_pa_call(args, task=task, actor=actor)
    _check_safe_pa_args(eff_args, allow_long=True)
    info, direct_out = _start_pa_job(eff_args, env_extra=env_extra or None, label=label)
    if info is None:
        return _cap_output(direct_out or "", label=f"pa-{eff_args[0]}")
    return f"job_id={info['job_id']} pid={info['pid']} status={info['status']}\nlog={info['log_path']}"


@mcp.tool(structured_output=False, annotations=_RO_SHOT_ANNOT)
@audited
def pa_shot(
    name: str = "mcp",
    full_res: bool = False,
    task: str = "",
    actor: str = "",
    wake: bool = False,
    timeout_s: int = LOCK_WAIT_DEFAULT_TIMEOUT_S,
) -> list[TextContent | ImageContent]:
    """Capture a phone screenshot via 'pa shot' and return viewable MCP ImageContent.
    Pass wake=True to run wake + shot atomically under a single screen.lock; pass task='TASK' for multi-agent attribution.
    Default timeout is 180 s so screenshots queue cleanly behind an in-progress kernel train reboot."""
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", name):
        raise ValueError("name must match [A-Za-z0-9._-]{1,64}")
    shots_dir = config.PF_ROOT / "logs" / "shots"
    before = set(shots_dir.iterdir()) if shots_dir.exists() else set()
    _, env_extra = _prepare_pa_call(["shot", name], task=task, actor=actor)
    proc_env = os.environ.copy()
    proc_env.update(env_extra)
    clamped_timeout = max(15, min(timeout_s, 300))
    if wake:
        eff_task = _clean_task_token(task) or (_clean_task_token(actor.split("/", 1)[0]) if "/" in actor else "")
        cmd = [config.PA_BIN, "run", "--class", "screen"]
        if eff_task:
            cmd += ["--task", eff_task]
        cmd += ["--", f"{shlex.quote(config.PA_BIN)} wake >/dev/null && {shlex.quote(config.PA_BIN)} shot {shlex.quote(name)}"]
    else:
        cmd = [config.PA_BIN, "shot", name]
    res = subprocess.run(
        cmd,
        cwd=str(config.PF_ROOT),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=clamped_timeout,
        env=proc_env,
    )
    if res.returncode != 0:
        raise RuntimeError(f"pa shot failed (exit {res.returncode}): {res.stderr or res.stdout}")

    png_path: Path | None = None
    m = re.search(r"((?:logs/shots/)?[\w./-]+\.png)", res.stdout + "\n" + res.stderr)
    if m:
        candidate = Path(m.group(1))
        if not candidate.is_absolute():
            candidate = config.PF_ROOT / candidate
        if candidate.is_file():
            png_path = candidate

    if png_path is None and shots_dir.exists():
        new_pngs = sorted(
            [p for p in shots_dir.iterdir() if p not in before and p.suffix == ".png"],
            key=lambda p: p.stat().st_mtime,
            reverse=True,
        )
        if new_pngs:
            png_path = new_pngs[0]

    if png_path is None:
        raise FileNotFoundError(f"Could not locate screenshot .png in pa shot output: {res.stdout}")

    thumb_path = png_path.with_suffix(".thumb.jpg")
    chosen = png_path if (full_res or not thumb_path.is_file()) else thumb_path
    rel = str(chosen.relative_to(config.PF_ROOT)) if chosen.is_relative_to(config.PF_ROOT) else str(chosen)
    return _load_image_contents(
        chosen,
        {
            "path": f"pf:{rel}",
            "full_png": str(png_path.relative_to(config.PF_ROOT)) if png_path.is_relative_to(config.PF_ROOT) else str(png_path),
            "stdout": res.stdout.strip(),
        },
    )


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def fs_list(
    root: str = "pf",
    path: str = ".",
    max_entries: int = 80,
    glob: str = "",
) -> str:
    """List directory entries under a root ('pf', 'repo', or worktree dirname), with optional glob filter."""
    target = _resolve_safe_path(root, path)
    if not target.exists():
        raise FileNotFoundError(f"Path does not exist: {path}.{_not_found_hint(root, path)}")
    if not target.is_dir():
        raise NotADirectoryError(f"Path is not a directory: {path}")

    limit = max(1, min(max_entries, 300))
    all_items = sorted(target.iterdir(), key=lambda p: (not p.is_dir(), p.name.lower()))
    if glob:
        all_items = [p for p in all_items if fnmatch.fnmatch(p.name, glob)]
    shown = all_items[:limit]

    header = f"[{root}:{path} ({len(shown)}/{len(all_items)} entries"
    if glob:
        header += f", glob={glob}"
    header += ")]"

    lines = [header]
    for item in shown:
        if item.is_dir():
            lines.append(f"d {item.name}/")
        else:
            try:
                sz = _fmt_size(item.stat().st_size)
                lines.append(f"f {item.name} ({sz})")
            except OSError:
                lines.append(f"f {item.name}")
    if len(all_items) > limit:
        lines.append(f"... [{len(all_items) - limit} more; pass glob=... or higher max_entries]")
    return "\n".join(lines)


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def fs_read(
    root: str = "pf",
    path: str = "",
    start_line: int = 1,
    end_line: int = 120,
    ref: str = "",
) -> str:
    """Read a bounded line range from a text file under a configured root. ref='main' (or any branch/sha) reads
    the file as committed on that git ref instead of the checkout (roots 'repo' and worktrees)."""
    if not path:
        raise ValueError("path is required")
    target = _resolve_safe_path(root, path)
    if ref:
        text = _git_show(root, target, ref)
        source: Any = io.StringIO(text)
    else:
        if not target.is_file():
            raise FileNotFoundError(f"File not found: {path}.{_not_found_hint(root, path)}")
        source = open(target, "r", encoding="utf-8", errors="replace")

    start = max(1, start_line)
    requested_end = max(start, end_line)
    effective_end = min(requested_end, start + MAX_READ_LINES - 1)

    lines_out: list[str] = []
    byte_count = 0
    total_lines = 0
    byte_limited = False

    with source as f:
        for idx, line in enumerate(f, start=1):
            total_lines = idx
            if idx < start or idx > effective_end:
                continue
            formatted = f"{idx}: {line}"
            encoded_len = len(formatted.encode("utf-8"))
            if byte_count + encoded_len > MAX_READ_BYTES and lines_out:
                byte_limited = True
                break
            lines_out.append(formatted)
            byte_count += encoded_len

    end_ret = start + len(lines_out) - 1 if lines_out else start - 1
    where = f"{root}:{path}" + (f"@{ref}" if ref else "")
    header = f"[{where} L{start}-{end_ret}/{total_lines}]"
    if not lines_out:
        return header + "\n(empty range)"
    body = "".join(lines_out).rstrip("\n")
    if byte_limited or total_lines > end_ret:
        body += f"\n... [next: start_line={end_ret + 1}]"
    return f"{header}\n{body}"


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def fs_read_image(
    root: str = "pf",
    path: str = "",
) -> list[TextContent | ImageContent]:
    """Read a .png/.jpg/.webp image file under a configured root as viewable ImageContent."""
    if not path:
        raise ValueError("path is required")
    target = _resolve_safe_path(root, path)
    return _load_image_contents(target, {"path": f"{root}:{path}"})


@mcp.tool(structured_output=False, annotations=_WRITE_IDEM_ANNOT)
@audited
def fs_write(
    root: str = "pf",
    path: str = "",
    content: str = "",
    overwrite: bool = False,
) -> str:
    """Create or overwrite a file under a configured root."""
    if not path:
        raise ValueError("path is required")
    _check_writable_root(root)
    target = _resolve_safe_path(root, path)
    if target.exists() and not overwrite:
        raise FileExistsError(f"File already exists and overwrite=False: {path}")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(content, encoding="utf-8")
    return f"wrote {root}:{path} ({len(content.encode('utf-8'))} bytes)"


@mcp.tool(structured_output=False, annotations=_WRITE_ANNOT)
@audited
def fs_edit(
    root: str = "pf",
    path: str = "",
    target: str = "",
    replacement: str = "",
    replace_all: bool = False,
) -> str:
    """Replace exact text in a file under a configured root."""
    if not path:
        raise ValueError("path is required")
    if not target:
        raise ValueError("target text must not be empty")
    _check_writable_root(root)
    file_path = _resolve_safe_path(root, path)
    if not file_path.is_file():
        raise FileNotFoundError(f"File not found: {path}")

    original = file_path.read_text(encoding="utf-8")
    count = original.count(target)
    if count == 0:
        raise ValueError("Target text not found in file.")
    if count > 1 and not replace_all:
        raise ValueError(
            f"Target text matched {count} times; pass a more specific target or replace_all=True."
        )

    updated = (
        original.replace(target, replacement)
        if replace_all
        else original.replace(target, replacement, 1)
    )
    file_path.write_text(updated, encoding="utf-8")
    n = count if replace_all else 1
    return f"edited {root}:{path} ({n} replacement{'s' if n != 1 else ''})"


@mcp.tool(structured_output=False, annotations=_DESTR_ANNOT)
@audited
def fs_manage(
    action: Literal["move", "delete"],
    root: str = "pf",
    path: str = "",
    dst: str = "",
    overwrite: bool = False,
    recursive: bool = False,
) -> str:
    """Move or delete a file or directory within a configured root."""
    if not path:
        raise ValueError("path is required")
    _, base = _check_writable_root(root)
    target = _resolve_safe_path(root, path)
    if target == base:
        raise ValueError(f"Cannot {action} the root directory itself.")

    if action == "move":
        if not dst:
            raise ValueError("dst is required for action='move'")
        dst_path = _resolve_safe_path(root, dst)
        if not target.exists():
            raise FileNotFoundError(f"Source does not exist: {path}")
        if dst_path.exists() and not overwrite:
            raise FileExistsError(f"Destination already exists and overwrite=False: {dst}")
        dst_path.parent.mkdir(parents=True, exist_ok=True)
        if dst_path.exists() and overwrite:
            if dst_path.is_dir() and not dst_path.is_symlink():
                shutil.rmtree(dst_path)
            else:
                dst_path.unlink()
        shutil.move(str(target), str(dst_path))
        return f"moved {root}:{path} -> {root}:{dst}"

    if not target.exists() and not target.is_symlink():
        raise FileNotFoundError(f"Path does not exist: {path}")
    if target.is_dir() and not target.is_symlink():
        if not recursive:
            target.rmdir()
        else:
            shutil.rmtree(target)
        return f"deleted dir {root}:{path}"
    target.unlink()
    return f"deleted file {root}:{path}"


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def fs_search(
    root: str = "pf",
    pattern: str = "",
    path: str = ".",
    max_hits: int = 50,
    case_insensitive: bool = False,
    ref: str = "",
) -> str:
    """Search with extended regex in a file or directory under a configured root. Directory searches skip bulky
    data (builds, Stock, archives, images); a slow search returns the hits found so far. ref='main' (or any
    branch/sha) searches that git ref instead of the checkout (roots 'repo' and worktrees)."""
    if not pattern:
        raise ValueError("pattern is required")
    target = _resolve_safe_path(root, path)
    limit = max(1, min(max_hits, 200))
    if ref:
        _check_ref(ref)
        base, rel = _git_rel(root, target)
        cmd = ["git", "grep", "-nIE" + ("i" if case_insensitive else ""), "-e", pattern, ref, "--", rel or "."]
        cwd = str(base)
    else:
        if not target.exists():
            raise FileNotFoundError(f"Path does not exist: {path}.{_not_found_hint(root, path)}")
        flags = "-nHEI" + ("i" if case_insensitive else "")
        if target.is_file():
            cmd = ["grep", flags, "-m", str(limit), "--", pattern, target.name]
            cwd = str(target.parent)
        else:
            cmd = ["grep", f"-r{flags[1:]}", "-m", str(limit)]
            root_name = _resolve_root(root)[0]
            extra_excl = (
                PF_SEARCH_EXCLUDE_DIRS if root_name == "pf"
                else BUILD_SEARCH_EXCLUDE_DIRS if root_name == "redfin-build"
                else ()
            )
            excl = SEARCH_EXCLUDE_DIRS + extra_excl
            cmd += [f"--exclude-dir={d}" for d in excl]
            cmd += [f"--exclude={g}" for g in SEARCH_EXCLUDE_FILES]
            cmd += ["--", pattern, "."]
            cwd = str(target)

    # Stream the output: stop at `limit` hits, and on timeout keep what was found instead of failing.
    proc = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                            encoding="utf-8", errors="replace")
    timed_out = False

    def _kill() -> None:
        nonlocal timed_out
        timed_out = True
        proc.kill()

    timer = threading.Timer(SEARCH_TIMEOUT_S, _kill)
    timer.start()
    hits: list[str] = []
    try:
        assert proc.stdout is not None
        for line in proc.stdout:
            hits.append(line.rstrip("\n"))
            if len(hits) >= limit:
                break
    finally:
        timer.cancel()
        if proc.poll() is None:
            proc.kill()
        proc.wait()

    where = f"{root}:{path}" + (f"@{ref}" if ref else "")
    header = f"[{where} pattern={pattern!r} hits={len(hits)}"
    if len(hits) >= limit:
        header += f" (stopped at max_hits={limit})"
    if timed_out:
        header += f" (partial: stopped after {SEARCH_TIMEOUT_S}s; narrow path= to search the rest)"
    header += "]"
    if not hits:
        return header
    return _cap_output(header + "\n" + "\n".join(hits), label="fs_search")


@mcp.tool(structured_output=False, annotations=_DESTR_ANNOT)
@audited
def run_shell(
    command: str,
    root: str = "repo",
    subpath: str = ".",
    timeout_s: int = 60,
    background: bool = False,
    label: str = "",
) -> str:
    """Run a bash command in root/subpath synchronously or as a background job. A command still running at the
    client's reply limit (45 s for Claude, 90 s otherwise) goes on as a job: the reply names it. Don't `sleep N`
    to wait; job('status', job_id, wait_s=...) waits and reports in one call."""
    cwd_path = _resolve_safe_path(root, subpath)
    if not cwd_path.is_dir():
        raise NotADirectoryError(f"Working directory is not a directory: {subpath}")
    _check_safe_shell(command, cwd_path)

    if background:
        info = job_manager.start(
            command,
            cwd=str(cwd_path),
            shell=True,
            label=label or command[:60],
        )
        return f"job_id={info['job_id']} pid={info['pid']} status={info['status']}\nlog={info['log_path']}"

    clamped_timeout = max(5, min(timeout_s, 300))
    out = _run_capped(
        command,
        cwd=str(cwd_path),
        timeout_s=clamped_timeout,
        shell=True,
        label=label or "shell",
    )
    hint = _shell_hint(command)
    if hint:
        meta = _CALL_META.get()
        if meta is not None:
            meta["hint"] = hint[0]
        out += f"\n[hint] {hint[1]}"
    return out


# Simple one-step shell commands that a dedicated tool does with less output and fewer follow-ups.
# A hint, never a refusal: a refused call costs a whole tool call, and Gemini web is limited by calls per turn.
_SHELL_HINTS: tuple[tuple[str, re.Pattern[str], str], ...] = (
    ("pa", re.compile(r"^(~/bin/pa|\S*/bin/pa|pa)\s"),
     "pa_run([...]) runs pa directly; long actions come back as a job id."),
    ("sleep", re.compile(r"^sleep\s+\d+\s*$"),
     "to wait for a job use job('status', job_id, wait_s=90): it waits and reports in one call."),
    ("git-show", re.compile(r"^git\s+(-C\s+\S+\s+)?show\s+[^\s:]+:\S+(\s*\|\s*(head|tail|sed -n)\b.*)?$"),
     "fs_read(root='repo', path=..., ref='BRANCH') reads a file as committed on a branch."),
    ("read", re.compile(r"^(cat|head|tail|nl|sed\s+-n)\b[^|;&]*$"),
     "fs_read(root, path, start_line, end_line), or ctx_run(['show', 'FILE:SYMBOL']) for one function."),
    ("search", re.compile(r"^(grep|egrep|git\s+(-C\s+\S+\s+)?grep)\b[^;&]*$"),
     "fs_search (skips bulky data, returns partial hits instead of timing out) or ctx_run(['grep'|'refs'|'find', ...])."),
    ("list", re.compile(r"^(ls|find)\b[^;&]*$"),
     "fs_list(root, path, glob=...) or ctx_run(['map', PATH])."),
)


_ABS_PATH_RE = re.compile(r"(?:^|[\s'\"=])(/(?:home|mnt|tmp|var|etc|usr|opt|proc|sys|dev)/\S+)")


def _has_out_of_root_path(cmd: str) -> bool:
    """True if cmd references an absolute filesystem path outside all configured roots."""
    roots = list(config.get_roots().values())
    for m in _ABS_PATH_RE.finditer(cmd):
        raw = m.group(1).rstrip("'\"`,;)")
        if raw.startswith("/dev/"):
            continue
        p = Path(raw)
        if not any(p == r or p.is_relative_to(r) for r in roots):
            return True
    return False


def _shell_hint(command: str) -> tuple[str, str] | None:
    """(kind, hint) when the whole command is one plain read/search/list/pa/sleep step."""
    cmd = command.strip()
    cmd = re.sub(r"^(cd\s+\S+\s*(&&|;)\s*)", "", cmd)
    if "\n" in cmd or "<<" in cmd or "$(" in cmd:
        return None
    for kind, pattern, hint in _SHELL_HINTS:
        if pattern.search(cmd):
            if kind == "pa" and re.search(r"[;&|]", cmd):
                return None  # pa chained with other steps: one shell call is the cheaper way
            if kind in ("read", "search", "list") and _has_out_of_root_path(cmd):
                return None  # path outside configured MCP roots: fs_* cannot reach it
            return kind, hint
    return None


@mcp.tool(structured_output=False, annotations=_WRITE_IDEM_ANNOT)
@audited
def job(
    action: Literal["status", "list", "kill"] = "list",
    job_id: str = "",
    tail_lines: int = 0,
    wait_s: int = 0,
    limit: int = 20,
    delta: bool = True,
) -> str:
    """Manage background jobs: action='list' | 'status' (prefer one wait_s up to the reply limit, 45 s Claude / 90 s others, over short polls; delta=True skips
    unchanged log tails while running; tail_lines=0 uses 15 while running / 40 when finished) | 'kill'."""
    if action == "list":
        jobs = job_manager.list_jobs(limit=limit)
        if not jobs:
            return "(no background jobs)"
        return "\n".join(
            f"{j['job_id']} [{j['status']} rc={j['returncode']} {j['elapsed_s']}s] {j['label']}"
            for j in jobs
        )

    if not job_id:
        raise ValueError(f"job_id is required for action='{action}'")

    if action == "kill":
        j = job_manager.kill(job_id)
        return f"{j['job_id']} [{j['status']} rc={j['returncode']} {j['elapsed_s']}s] log={j['log_path']}"

    return _job_report(job_id, wait_s, tail_lines, delta=delta)


def _job_report(job_id: str, wait_s: int, tail_lines: int, *, delta: bool = True) -> str:
    wait_clamped = max(0, min(wait_s, JOB_WAIT_MAX_S, _reply_cap_s() - 3))
    deadline = time.monotonic() + wait_clamped
    info = job_manager.status(job_id, tail_lines=0)
    while wait_clamped > 0 and info["status"] == "running" and time.monotonic() < deadline:
        time.sleep(min(0.5, max(0.05, deadline - time.monotonic())))
        info = job_manager.status(job_id, tail_lines=0)

    eff_tail = tail_lines if tail_lines > 0 else (15 if info["status"] == "running" else 40)
    info = job_manager.status(job_id, tail_lines=eff_tail, delta=delta)
    if eff_tail and not info.get("log_tail") and not info.get("log_unchanged"):
        time.sleep(0.3)  # a job that ended within a second: let its log land
        info = job_manager.status(job_id, tail_lines=eff_tail, delta=delta)
    header = (
        f"{info['job_id']} [{info['status']} rc={info['returncode']} {info['elapsed_s']}s] "
        f"log={info['log_path']}"
    )
    if info["status"] == "running":
        header += f"\nstill running: job('status', '{info['job_id']}', wait_s={_client_reply_cap_s()})"
    if info.get("log_unchanged"):
        return f"{header}\n(no new log output since last check)"
    tail = (info.get("log_tail") or "").rstrip("\n")
    if not tail:
        return header
    return _cap_output(f"{header}\n{tail}", label=f"job-{job_id}")


MAX_BATCH_CALLS = 10
_BATCH_READ_ALLOWED_TOOLS: dict[str, Any] = {
    "redfin_guide": redfin_guide,
    "redfin_doc": redfin_doc,
    "ctx_run": ctx_run,
    "fs_list": fs_list,
    "fs_read": fs_read,
    "fs_search": fs_search,
}
_BATCH_ALLOWED_TOOLS: dict[str, Any] = {
    **_BATCH_READ_ALLOWED_TOOLS,
    "pa_run": pa_run,
    "pa_start_job": pa_start_job,
    "fs_write": fs_write,
    "fs_edit": fs_edit,
    "fs_manage": fs_manage,
    "run_shell": run_shell,
    "job": job,
}


def _run_batch(
    calls: list[dict[str, Any]],
    allowed_tools: dict[str, Any],
    *,
    label: str,
    stop_on_error: bool = False,
) -> str:
    if not isinstance(calls, list) or not calls:
        raise ValueError("calls must be a non-empty list of {'tool': ..., 'args': {...}} objects.")
    if len(calls) > MAX_BATCH_CALLS:
        raise ValueError(f"{label} supports at most {MAX_BATCH_CALLS} calls per request (got {len(calls)}).")

    meta = _CALL_META.get()
    if meta is not None:
        meta["batch_n"] = len(calls)
        meta["batch_tools"] = [c.get("tool") if isinstance(c, dict) else "?" for c in calls]

    sections: list[str] = []
    n = len(calls)
    # HK-07: the whole batch is one reply; each call gets what is left of the client's reply limit.
    deadline = time.monotonic() + _client_reply_cap_s()
    dl_token = _REPLY_DEADLINE.set(deadline)
    try:
        return _run_batch_calls(calls, allowed_tools, label=label, stop_on_error=stop_on_error, n=n,
                                sections=sections, deadline=deadline)
    finally:
        _REPLY_DEADLINE.reset(dl_token)


def _run_batch_calls(
    calls: list[dict[str, Any]],
    allowed_tools: dict[str, Any],
    *,
    label: str,
    stop_on_error: bool,
    n: int,
    sections: list[str],
    deadline: float,
) -> str:
    slack = min(8.0, (deadline - time.monotonic()) * 0.2)  # leave room to send the reply
    for idx, item in enumerate(calls, start=1):
        if deadline - time.monotonic() < slack:
            left = ", ".join(str(c.get("tool", "?")) if isinstance(c, dict) else "?" for c in calls[idx - 1:])
            sections.append(f"[{label}: not run, this reply's time is used up: calls {idx}..{n} ({left}); send them again]")
            break
        if not isinstance(item, dict):
            msg = f"=== [{idx}/{n}] ERROR: call entry must be a dict ==="
            sections.append(msg)
            if stop_on_error:
                sections.append(f"[{label} stopped on error at {idx}/{n}]")
                break
            continue
        tool_name = str(item.get("tool", "")).strip()
        call_args = item.get("args")
        if call_args is None:
            call_args = {}
        if not isinstance(call_args, dict):
            sections.append(f"=== [{idx}/{n}] {tool_name} ERROR ===\nargs must be a dict")
            if stop_on_error:
                sections.append(f"[{label} stopped on error at {idx}/{n}]")
                break
            continue
        fn = allowed_tools.get(tool_name)
        if fn is None:
            allowed = ", ".join(sorted(allowed_tools))
            sections.append(f"=== [{idx}/{n}] {tool_name} ERROR ===\nUnsupported {label} tool '{tool_name}'. Allowed: {allowed}")
            if stop_on_error:
                sections.append(f"[{label} stopped on error at {idx}/{n}]")
                break
            continue

        raw_fn = getattr(fn, "__wrapped__", fn)
        try:
            res = raw_fn(**call_args)
            res_str = str(res) if not isinstance(res, str) else res
            sections.append(f"=== [{idx}/{n}] {tool_name} ===\n{res_str}")
            if stop_on_error and (res_str.startswith("[exit ") or res_str.startswith("[timed out ")):
                sections.append(f"[{label} stopped on non-zero exit at {idx}/{n}]")
                break
        except Exception as exc:
            sections.append(f"=== [{idx}/{n}] {tool_name} ERROR ===\n{exc}")
            if stop_on_error:
                sections.append(f"[{label} stopped on error at {idx}/{n}]")
                break

    return _cap_output("\n\n".join(sections), label=label, limit=MAX_OUTPUT_CHARS * 2)


@mcp.tool(structured_output=False, annotations=_RO_ANNOT)
@audited
def batch_read(
    calls: list[dict[str, Any]],
    stop_on_error: bool = False,
) -> str:
    """Read-only batch: run up to 10 strictly read-only MCP tool calls in one round-trip.
    Each item is {"tool": "<name>", "args": {...}} (supports ONLY: redfin_guide, redfin_doc,
    ctx_run, fs_list, fs_read, fs_search). Prefer this over batch() for pure reads/searches."""
    return _run_batch(calls, _BATCH_READ_ALLOWED_TOOLS, label="batch_read", stop_on_error=stop_on_error)


@mcp.tool(structured_output=False, annotations=_WRITE_ANNOT)
@audited
def batch(
    calls: list[dict[str, Any]],
    stop_on_error: bool = False,
) -> str:
    """Run up to 10 MCP tool calls in one round-trip to conserve per-turn tool-call limits.
    Each item is {"tool": "<name>", "args": {...}} (supports redfin_guide, redfin_doc, ctx_run, pa_run,
    pa_start_job, fs_list, fs_read, fs_write, fs_edit, fs_manage, fs_search, run_shell, job).
    Use batch_read() when all calls are read-only; set stop_on_error=True for dependent sequences."""
    return _run_batch(calls, _BATCH_ALLOWED_TOOLS, label="batch", stop_on_error=stop_on_error)


def main() -> None:
    allowed_hosts = config.get_allowed_hosts()
    logger.info("Starting redfin-mcp on http://%s:%d/mcp", config.HOST, config.PORT)
    logger.info("Issuer URL: %s", config.ISSUER_URL)
    logger.info("Allowed hosts: %s", allowed_hosts)
    logger.info("Roots: %s (+ worktrees)", {k: str(v) for k, v in config.ROOTS.items()})
    logger.info("Audit log: %s", config.AUDIT_LOG_FILE)
    logger.info(
        "Streamable HTTP transport: stateless_http=%s, json_response=%s",
        config.STATELESS_HTTP,
        config.JSON_RESPONSE,
    )
    if config.AUTH_SECRET_GENERATED:
        logger.warning(
            "Generated new REDFIN_MCP_AUTH_SECRET (saved to %s): %s",
            config.SECRET_FILE,
            config.AUTH_SECRET,
        )
    else:
        logger.info("Using configured REDFIN_MCP_AUTH_SECRET (from env or %s)", config.SECRET_FILE)

    starlette_app = mcp.streamable_http_app(
        streamable_http_path="/mcp",
        json_response=config.JSON_RESPONSE,
        stateless_http=config.STATELESS_HTTP,
        transport_security=TransportSecuritySettings(
            enable_dns_rebinding_protection=True,
            allowed_hosts=allowed_hosts,
        ),
        host=config.HOST,
    )
    uv_config = uvicorn.Config(
        starlette_app,
        host=config.HOST,
        port=config.PORT,
        log_level="info",
        proxy_headers=True,
        forwarded_allow_ips="*",
        timeout_keep_alive=75,
    )
    uv_server = uvicorn.Server(uv_config)
    asyncio.run(uv_server.serve())


if __name__ == "__main__":
    main()
