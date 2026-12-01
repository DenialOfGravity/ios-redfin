"""redfin-mcp: Unified OAuth 2.1 Streamable HTTP MCP server for iOS_Pixel5."""

from __future__ import annotations

import asyncio
import os as _os
_os.environ.setdefault("PA_ACTOR_DEFAULT", "mcp")  # the journal names MCP callers (tools/agent/phonelog.py)
import base64
import fnmatch
import functools
import html
import json
import logging
import os
import re
import secrets
import shutil
import subprocess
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
from mcp.types import ImageContent, TextContent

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

LONG_PA_ACTIONS = {"build", "cycle", "session", "trace"}
LONG_PA_WAIT_S = 90  # pa_run waits this long for a long action, then hands back a job id
JOB_WAIT_MAX_S = 90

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

mcp = MCPServer(
    name="redfin-mcp",
    title="Redfin iOS_Pixel5 MCP",
    description=(
        "OAuth-protected MCP server for redfin-pa, redfin-ctx, docs, screenshots, "
        "sandboxed files, and background builds."
    ),
    instructions=(
        "Call redfin_guide() first if unfamiliar. Prefer ctx_run over whole-file reads, "
        "pa_run/pa_start_job for phone & builds, and pa_shot/fs_read_image for visuals."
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
        try:
            res = fn(*args, **kwargs)
            _write_audit_entry(
                tool=fn.__name__,
                args=kwargs,
                ok=True,
                duration_ms=(time.monotonic() - t0) * 1000.0,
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

    ref = _spill_output(text, label)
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
        return f"{text.rstrip()}\n[long lines trimmed; full -> {ref}]"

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


def _resolve_safe_path(root: str, rel_path: str) -> Path:
    roots = config.get_roots()
    if root not in roots:
        raise ValueError(f"Unknown root '{root}'. Available roots: {list(roots)}")
    base = roots[root]
    rel = (rel_path or ".").strip()
    if rel.startswith("/") or rel.startswith("\\") or (len(rel) >= 2 and rel[1] == ":"):
        raise ValueError("Absolute paths are not allowed; provide a path relative to the root.")
    target = (base / rel).resolve()
    if target != base and not target.is_relative_to(base):
        raise ValueError(f"Path '{rel_path}' escapes root '{root}'.")
    return target


def _check_safe_pa_args(args: list[str], *, allow_long: bool) -> None:
    if not args:
        raise ValueError("args must not be empty")
    if not allow_long and args[0] in LONG_PA_ACTIONS:
        raise ValueError(
            f"'pa {args[0]}' is long-running; use pa_start_job(args={args!r}) instead of pa_run."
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
    description="Project documentation: 'agents', 'common', 'tools', 'boot', 'build', 'status', 'pa' or 'ctx'.",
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
        out_raw = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err_raw = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        combined = f"[timed out after {timeout_s}s]\n{out_raw.rstrip()}"
        if err_raw.strip():
            combined += f"\n[stderr]\n{err_raw.rstrip()}"
        return _cap_output(combined, label=label, full=full)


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


@mcp.tool(structured_output=False)
@audited
def redfin_guide() -> str:
    """Return compact project orientation, roots, hints, and safety rules."""
    all_roots = config.get_roots()
    wt_count = sum(1 for k in all_roots if k not in config.ROOTS)
    lines = ["Roots:"]
    for name, path in config.ROOTS.items():
        lines.append(f"  {name}: {path}")
    lines.append("  + each git worktree, by its directory name (e.g. root='TEL-11'); fs_list('repo', '.') to look")
    lines.extend(
        [
            f"Docs: {', '.join(config.DOCS_MAP)} (via redfin_doc or redfin://docs/{{doc}})",
            "Tools:",
            "  ctx_run(['running'|'find'|'show'|'outline'|'sysctl'|'patches'|'notes'...])",
            "  pa_run(['snap','--short']|['klog',...]|['digest',...]|['oslog',...]|['sh',...]|['put',...])",
            "  pa_run(['build'|'cycle'|'trace'|'session',...]) waits up to 90 s, then gives a job id: job('status', job_id, wait_s=90)",
            "  pa_shot() | fs_list / fs_read / fs_read_image / fs_write / fs_edit / fs_manage / fs_search | run_shell",
            "Hints:",
            "  Userland build env: source ~/ios-redfin/tools/agent/localbuild/env.sh && export PATH=\"$LBIN:$PATH\"",
            "  Log queries: avoid recursive grep over logs/; use pa_run(['klog','--grep',...]), pa_run(['digest','klog',...]), or fs_search on one file.",
            "Safety:",
            "  Before phone work: pa_run(['start','TASK','--agent','gemini']) and pa_run(['snap','--short']); after: pa_run(['end']). pa_run(['log']) shows what happened before you.",
            "  Never flash ABL/XBL/TZ/modem/firmware, never relock bootloader. Pushes are checked by tools/hooks/pre-push",
            "  (keeps private/camera content off GitHub).",
            "  Flash only via pa_run(['flash-boot',NAME]) after the owner ran `pa approve flash-boot NAME`; never fastboot flash.",
        ]
    )
    return "\n".join(lines)


@mcp.tool(structured_output=False)
@audited
def redfin_doc(doc: str = "list", full: bool = False) -> str:
    """Read core project docs ('list', 'agents', 'common', 'tools', 'boot', 'build', 'status', 'pa', 'ctx')."""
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


@mcp.tool(structured_output=False)
@audited
def ctx_run(args: list[str], full: bool = False) -> str:
    """Run ~/bin/ctx (running, map, outline, find, refs, grep, show, sysctl, patches, notes)."""
    if not args:
        raise ValueError("args must not be empty")
    env_extra = {"CTX_FULL": "1"} if full else None
    return _run_subprocess(
        [config.CTX_BIN, *args],
        cwd=str(config.REPO_ROOT),
        timeout_s=60,
        env_extra=env_extra,
        label=f"ctx-{args[0]}",
        full=full,
    )


@mcp.tool(structured_output=False)
@audited
def pa_run(args: list[str], timeout_s: int = 60, full: bool = False) -> str:
    """Run ~/bin/pa and return its output. Long actions (build, cycle, session, trace) wait up to 90 s and, if still
    running, return a job id to poll with job('status', job_id, wait_s=90)."""
    if args and args[0] in LONG_PA_ACTIONS:
        _check_safe_pa_args(args, allow_long=True)
        info = job_manager.start([config.PA_BIN, *args], cwd=str(config.PF_ROOT), shell=False, label=f"pa {' '.join(args)}")
        return _job_report(info["job_id"], LONG_PA_WAIT_S, 80)
    _check_safe_pa_args(args, allow_long=False)
    clamped_timeout = max(5, min(timeout_s, 300))
    env_extra = {"PA_FULL": "1"} if full else None
    return _run_subprocess(
        [config.PA_BIN, *args],
        cwd=str(config.PF_ROOT),
        timeout_s=clamped_timeout,
        env_extra=env_extra,
        label=f"pa-{args[0]}",
        full=full,
    )


@mcp.tool(structured_output=False)
@audited
def pa_start_job(args: list[str], label: str = "") -> str:
    """Start ~/bin/pa in background for long tasks (build, cycle, trace, session)."""
    _check_safe_pa_args(args, allow_long=True)
    info = job_manager.start(
        [config.PA_BIN, *args],
        cwd=str(config.PF_ROOT),
        shell=False,
        label=label or f"pa {' '.join(args)}",
    )
    return f"job_id={info['job_id']} pid={info['pid']} status={info['status']}\nlog={info['log_path']}"


@mcp.tool(structured_output=False)
@audited
def pa_shot(name: str = "mcp", full_res: bool = False) -> list[TextContent | ImageContent]:
    """Capture a phone screenshot via 'pa shot' and return viewable MCP ImageContent."""
    shots_dir = config.PF_ROOT / "logs" / "shots"
    before = set(shots_dir.iterdir()) if shots_dir.exists() else set()
    res = subprocess.run(
        [config.PA_BIN, "shot", name],
        cwd=str(config.PF_ROOT),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=45,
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


@mcp.tool(structured_output=False)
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
        raise FileNotFoundError(f"Path does not exist: {path}")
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


@mcp.tool(structured_output=False)
@audited
def fs_read(
    root: str = "pf",
    path: str = "",
    start_line: int = 1,
    end_line: int = 120,
) -> str:
    """Read a bounded line range from a text file under a configured root."""
    if not path:
        raise ValueError("path is required")
    target = _resolve_safe_path(root, path)
    if not target.is_file():
        raise FileNotFoundError(f"File not found: {path}")

    start = max(1, start_line)
    requested_end = max(start, end_line)
    effective_end = min(requested_end, start + MAX_READ_LINES - 1)

    lines_out: list[str] = []
    byte_count = 0
    total_lines = 0
    byte_limited = False

    with open(target, "r", encoding="utf-8", errors="replace") as f:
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
    header = f"[{root}:{path} L{start}-{end_ret}/{total_lines}]"
    if not lines_out:
        return header + "\n(empty range)"
    body = "".join(lines_out).rstrip("\n")
    if byte_limited or total_lines > end_ret:
        body += f"\n... [next: start_line={end_ret + 1}]"
    return f"{header}\n{body}"


@mcp.tool(structured_output=False)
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


@mcp.tool(structured_output=False)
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
    target = _resolve_safe_path(root, path)
    if target.exists() and not overwrite:
        raise FileExistsError(f"File already exists and overwrite=False: {path}")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(content, encoding="utf-8")
    return f"wrote {root}:{path} ({len(content.encode('utf-8'))} bytes)"


@mcp.tool(structured_output=False)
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


@mcp.tool(structured_output=False)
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
    target = _resolve_safe_path(root, path)
    base = config.get_roots()[root]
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


@mcp.tool(structured_output=False)
@audited
def fs_search(
    root: str = "pf",
    pattern: str = "",
    path: str = ".",
    max_hits: int = 50,
    case_insensitive: bool = False,
) -> str:
    """Search with extended regex in a file or directory under a configured root."""
    if not pattern:
        raise ValueError("pattern is required")
    target = _resolve_safe_path(root, path)
    if not target.exists():
        raise FileNotFoundError(f"Path does not exist: {path}")

    limit = max(1, min(max_hits, 200))
    flags = "-nHEI" + ("i" if case_insensitive else "")
    if target.is_file():
        cmd = ["grep", flags, "-m", str(limit), "--", pattern, target.name]
        cwd = str(target.parent)
    else:
        cmd = [
            "grep",
            f"-r{flags[1:]}",
            "--exclude-dir=.git",
            "--exclude-dir=__pycache__",
            "--exclude-dir=node_modules",
            "-m",
            str(limit),
            "--",
            pattern,
            ".",
        ]
        cwd = str(target)

    res = subprocess.run(
        cmd,
        cwd=cwd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=30,
    )
    lines = res.stdout.splitlines()
    hits = lines[:limit]
    header = f"[{root}:{path} pattern={pattern!r} hits={len(hits)}]"
    if not hits:
        return header
    body = "\n".join(hits)
    return _cap_output(f"{header}\n{body}", label="fs_search")


@mcp.tool(structured_output=False)
@audited
def run_shell(
    command: str,
    root: str = "repo",
    subpath: str = ".",
    timeout_s: int = 60,
    background: bool = False,
    label: str = "",
) -> str:
    """Run a bash command in root/subpath synchronously or as a background job."""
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
    return _run_subprocess(
        command,
        cwd=str(cwd_path),
        timeout_s=clamped_timeout,
        shell=True,
        label=label or "shell",
    )


@mcp.tool(structured_output=False)
@audited
def job(
    action: Literal["status", "list", "kill"] = "list",
    job_id: str = "",
    tail_lines: int = 40,
    wait_s: int = 0,
    limit: int = 20,
) -> str:
    """Manage background jobs: action='list' | 'status' (supports wait_s up to 90s) | 'kill'."""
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

    return _job_report(job_id, wait_s, tail_lines)


def _job_report(job_id: str, wait_s: int, tail_lines: int) -> str:
    wait_clamped = max(0, min(wait_s, JOB_WAIT_MAX_S))
    deadline = time.monotonic() + wait_clamped
    info = job_manager.status(job_id, tail_lines=0)
    while wait_clamped > 0 and info["status"] == "running" and time.monotonic() < deadline:
        time.sleep(min(0.5, max(0.05, deadline - time.monotonic())))
        info = job_manager.status(job_id, tail_lines=0)

    info = job_manager.status(job_id, tail_lines=tail_lines)
    if tail_lines and not info.get("log_tail"):
        time.sleep(0.3)  # a job that ended within a second: let its log land
        info = job_manager.status(job_id, tail_lines=tail_lines)
    header = (
        f"{info['job_id']} [{info['status']} rc={info['returncode']} {info['elapsed_s']}s] "
        f"log={info['log_path']}"
    )
    if info["status"] == "running":
        header += f"\nstill running: job('status', '{info['job_id']}', wait_s=90)"
    tail = (info.get("log_tail") or "").rstrip("\n")
    if not tail:
        return header
    return _cap_output(f"{header}\n{tail}", label=f"job-{job_id}")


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
