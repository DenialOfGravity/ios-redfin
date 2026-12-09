"""End-to-end localhost verification for redfin-mcp (OAuth 2.1 + Streamable HTTP + low-context tools)."""

from __future__ import annotations

import asyncio
import base64
import hashlib
import json
import os
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import httpx
import httpx2
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client

TEST_PORT = 18765
BASE_URL = f"http://127.0.0.1:{TEST_PORT}"
AUTH_SECRET = "test-passphrase-redfin-e2e"
SERVER_SCRIPT = str(Path(__file__).resolve().parent / "server.py")
# scratch inside the pf root (the workspace), independent of where this checkout lives
SCRATCH_REL = "scratch/mcp-e2e"
import sys as _sys
_sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "agent"))
from pf_env import get_pf as _get_pf
SCRATCH_ABS = Path(_get_pf()) / SCRATCH_REL

PNG_1X1_BYTES = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="
)

STATIC_CLIENT_ID = "static-test-client"
STATIC_CLIENT_SECRET = "static-test-secret"
STATIC_REDIRECT_URI = "http://127.0.0.1:9998/static-cb"

EXPECTED_TOOLS = {
    "redfin_guide",
    "redfin_doc",
    "ctx_run",
    "pa_run",
    "pa_start_job",
    "pa_shot",
    "fs_list",
    "fs_read",
    "fs_read_image",
    "fs_write",
    "fs_edit",
    "fs_manage",
    "fs_search",
    "run_shell",
    "job",
    "batch",
    "batch_read",
}


def pkce_pair() -> tuple[str, str]:
    verifier = secrets.token_urlsafe(48)
    digest = hashlib.sha256(verifier.encode("ascii")).digest()
    challenge = base64.urlsafe_b64encode(digest).decode("ascii").rstrip("=")
    return verifier, challenge


def tool_text(res) -> str:
    return "\n".join(c.text for c in res.content if getattr(c, "type", None) == "text")


async def run_tests() -> None:
    tmp_dir = Path(tempfile.mkdtemp(prefix="redfin-mcp-test-"))
    audit_log_path = tmp_dir / "mcp-audit.jsonl"
    jobs_dir = tmp_dir / "jobs"
    out_dir = tmp_dir / "mcp-out"

    env = os.environ.copy()
    env["REDFIN_MCP_HOST"] = "127.0.0.1"
    env["REDFIN_MCP_PORT"] = str(TEST_PORT)
    env["REDFIN_MCP_ISSUER_URL"] = BASE_URL
    env["REDFIN_MCP_AUTH_SECRET"] = AUTH_SECRET
    env["REDFIN_MCP_STATE_DIR"] = str(tmp_dir)
    env["REDFIN_MCP_OAUTH_STATE_FILE"] = str(tmp_dir / "oauth_state.json")
    env["REDFIN_MCP_JOBS_DIR"] = str(jobs_dir)
    env["REDFIN_MCP_OUT_DIR"] = str(out_dir)
    env["REDFIN_MCP_AUDIT_LOG"] = str(audit_log_path)
    env["REDFIN_SCRATCH_ROOT"] = str(tmp_dir / "redfin-scratch")
    env["REDFIN_MCP_STATIC_CLIENTS"] = json.dumps(
        [
            {
                "client_id": STATIC_CLIENT_ID,
                "client_secret": STATIC_CLIENT_SECRET,
                "client_name": "Static Test Harness",
                "redirect_uris": [STATIC_REDIRECT_URI],
            }
        ]
    )
    env["PATH"] = f"{Path.home() / 'bin'}:{env.get('PATH', '')}"

    proc = subprocess.Popen(
        [sys.executable, SERVER_SCRIPT],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    try:
        async with httpx.AsyncClient(base_url=BASE_URL, follow_redirects=False, timeout=15.0) as http:
            # 1. Wait for /health
            for _ in range(40):
                try:
                    r = await http.get("/health")
                    if r.status_code == 200:
                        break
                except Exception:
                    await asyncio.sleep(0.25)
            else:
                out = proc.stdout.read() if proc.stdout else ""
                raise RuntimeError(f"Server failed to start on {BASE_URL}. Output:\n{out}")

            assert r.json()["status"] == "ok"
            print("[PASS] 1. GET /health -> 200 OK")

            # 2. Unauthenticated /mcp -> 401
            r_unauth = await http.post("/mcp", json={"jsonrpc": "2.0", "id": 1, "method": "initialize"})
            assert r_unauth.status_code == 401 and "Bearer" in r_unauth.headers.get("www-authenticate", "")
            print("[PASS] 2. Unauthenticated POST /mcp -> 401 + WWW-Authenticate")

            # 3. OAuth discovery endpoints
            assert (await http.get("/.well-known/oauth-protected-resource/mcp")).status_code == 200
            r_asm = await http.get("/.well-known/oauth-authorization-server")
            assert r_asm.status_code == 200 and "S256" in r_asm.json()["code_challenge_methods_supported"]
            print("[PASS] 3. OAuth RFC 9728 & RFC 8414 discovery endpoints")

            # 4. Static client pre-registration
            _, s_chal = pkce_pair()
            r_sauth = await http.get(
                "/authorize",
                params={
                    "client_id": STATIC_CLIENT_ID,
                    "redirect_uri": STATIC_REDIRECT_URI,
                    "response_type": "code",
                    "code_challenge": s_chal,
                    "code_challenge_method": "S256",
                    "state": "static1",
                },
            )
            assert r_sauth.status_code in (302, 303, 307)
            print("[PASS] 4. Static pre-registered OAuth client accepted by /authorize")

            # 5. DCR + brute-force rate limiting + PKCE S256 token issuance
            redirect_uri = "http://127.0.0.1:9999/callback"
            r_reg = await http.post(
                "/register",
                json={
                    "client_name": "redfin-e2e-test-client",
                    "redirect_uris": [redirect_uri],
                    "grant_types": ["authorization_code", "refresh_token"],
                    "response_types": ["code"],
                    "token_endpoint_auth_method": "client_secret_post",
                },
            )
            assert r_reg.status_code == 201
            client_id = r_reg.json()["client_id"]
            client_secret = r_reg.json()["client_secret"]

            verifier, challenge = pkce_pair()
            state = secrets.token_urlsafe(12)
            r_auth = await http.get(
                "/authorize",
                params={
                    "client_id": client_id,
                    "redirect_uri": redirect_uri,
                    "response_type": "code",
                    "code_challenge": challenge,
                    "code_challenge_method": "S256",
                    "state": state,
                },
            )
            req_id = parse_qs(urlparse(r_auth.headers["location"]).query)["req"][0]

            bf_headers = {"X-Forwarded-For": "203.0.113.55"}
            for _ in range(5):
                r_bad = await http.post(
                    "/oauth/login",
                    headers=bf_headers,
                    data={"req": req_id, "secret": "wrong-passphrase", "decision": "approve"},
                )
                assert r_bad.status_code == 403
            r_throttled = await http.post(
                "/oauth/login",
                headers=bf_headers,
                data={"req": req_id, "secret": AUTH_SECRET, "decision": "approve"},
            )
            assert r_throttled.status_code == 429 and "Retry-After" in r_throttled.headers
            print("[PASS] 5a. /oauth/login brute-force rate limit -> 429 after 5 failures")

            r_ok = await http.post(
                "/oauth/login",
                data={"req": req_id, "secret": AUTH_SECRET, "decision": "approve"},
            )
            assert r_ok.status_code in (302, 303)
            cb_qs = parse_qs(urlparse(r_ok.headers["location"]).query)
            assert cb_qs["state"][0] == state
            auth_code = cb_qs["code"][0]

            r_tok = await http.post(
                "/token",
                data={
                    "grant_type": "authorization_code",
                    "code": auth_code,
                    "redirect_uri": redirect_uri,
                    "client_id": client_id,
                    "client_secret": client_secret,
                    "code_verifier": verifier,
                },
            )
            assert r_tok.status_code == 200
            access_token = r_tok.json()["access_token"]
            refresh_token = r_tok.json()["refresh_token"]
            print("[PASS] 5b. Dynamic registration + PKCE S256 + token issuance")

            # 6. Connect MCP Streamable HTTP client with Bearer token
            async with httpx2.AsyncClient(
                headers={"Authorization": f"Bearer {access_token}"},
                timeout=30.0,
            ) as mcp_http:
                async with streamable_http_client(f"{BASE_URL}/mcp", http_client=mcp_http) as (
                    read_stream,
                    write_stream,
                ):
                    async with ClientSession(read_stream, write_stream) as session:
                        await session.initialize()

                        tools_resp = await session.list_tools()
                        tool_names = {t.name for t in tools_resp.tools}
                        assert tool_names == EXPECTED_TOOLS, f"Got {tool_names}, expected {EXPECTED_TOOLS}"
                        tools_by_name = {t.name: t for t in tools_resp.tools}
                        for tname, tdef in tools_by_name.items():
                            assert tdef.annotations is not None, f"Missing annotations on {tname}"
                            assert tdef.annotations.open_world_hint is False, f"open_world_hint should be False on {tname}"
                        for ro in ("redfin_guide", "redfin_doc", "ctx_run", "fs_list", "fs_read", "fs_read_image", "fs_search", "pa_shot", "batch_read"):
                            assert tools_by_name[ro].annotations.read_only_hint is True, f"{ro} should be read_only_hint=True"
                        print(f"[PASS] 6a. MCP list_tools ({len(tool_names)} tools + ToolAnnotations)")

                        # Compact redfin_guide & no structured_content duplication
                        res = await session.call_tool("redfin_guide", {})
                        assert not res.is_error and res.structured_content is None
                        gtxt = tool_text(res)
                        assert len(gtxt) < 2200 and "git worktree" in gtxt and "pre-push" in gtxt, f"Guide too big: {len(gtxt)}"
                        for kw in ("overlay", "train", "test", "locks", "task='TASK'"):
                            assert kw in gtxt, f"Missing HK-05 keyword {kw!r} in redfin_guide()"

                        # Compact vs full redfin_doc('pa') + new 'state' doc + resource
                        res_pa_short = await session.call_tool("redfin_doc", {"doc": "pa"})
                        res_pa_full = await session.call_tool("redfin_doc", {"doc": "pa", "full": True})
                        assert not res_pa_short.is_error and not res_pa_full.is_error
                        assert len(tool_text(res_pa_short)) < len(tool_text(res_pa_full))
                        res_state_doc = await session.call_tool("redfin_doc", {"doc": "state"})
                        assert not res_state_doc.is_error and "overlay" in tool_text(res_state_doc).lower()

                        rres = await session.read_resource("redfin://docs/ctx")
                        assert any("ctx running" in getattr(c, "text", "") for c in rres.contents)
                        rres_st = await session.read_resource("redfin://docs/state")
                        assert any("overlay" in getattr(c, "text", "").lower() for c in rres_st.contents)
                        print("[PASS] 6b. Compact redfin_guide, redfin_doc('pa'/'state'), and resources")

                        # ctx_run & pa_run plain-text output (no duplicate structured_content)
                        res = await session.call_tool("ctx_run", {"args": ["running"]})
                        assert not res.is_error and res.structured_content is None
                        assert "kernel:" in tool_text(res)

                        res = await session.call_tool("pa_run", {"args": ["help", "--brief"]})
                        assert not res.is_error and res.structured_content is None
                        assert "pa klog" in tool_text(res)
                        print("[PASS] 6c. ctx_run and pa_run plain-text output")

                        # pa_run runs long actions as a job and waits for it (pa build without a target only prints usage)
                        res = await session.call_tool("pa_run", {"args": ["build"]})
                        t = tool_text(res)
                        assert not res.is_error and "TARGET:" in t, repr(t) + " LOG=" + repr(open(t.split("log=")[1].split()[0]).read() if "log=" in t else "")
                        print("[PASS] 6d. pa_run(['build']) runs as a job and returns its output when it finishes")

                        # HK-05/HK-06: locks, overlay status, train status, test list, and per-task PA_ACTOR attribution
                        for subargs in (["locks"], ["overlay", "status"], ["train", "status"], ["test", "list"]):
                            r_sub = await session.call_tool("pa_run", {"args": subargs, "task": "HK06E2E"})
                            assert not r_sub.is_error, f"{subargs}: {tool_text(r_sub)}"
                        # Verify PA_ACTOR is stamped via task= inside pa run --class shared
                        r_env = await session.call_tool(
                            "pa_run",
                            {"args": ["run", "--class", "shared", "--", "echo ACTOR=$PA_ACTOR"], "task": "HK06E2E"},
                        )
                        assert not r_env.is_error and "ACTOR=HK06E2E/mcp" in tool_text(r_env), tool_text(r_env)
                        # Bounded pa test wait <= 90s runs inline (no job_manager wrapper); missing job returns exit 1 inline
                        r_tw = await session.call_tool("pa_run", {"args": ["test", "wait", "NO-SUCH-JOB", "5"], "task": "HK06E2E"})
                        tw_txt = tool_text(r_tw)
                        assert not r_tw.is_error and "job-" not in tw_txt and "unknown job" in tw_txt, tw_txt
                        print("[PASS] 6d2. HK-05 pa_run (locks/overlay/train/test/run + PA_ACTOR + inline bounded test wait)")

                        # fs_write -> fs_edit -> fs_manage(move) -> fs_read -> fs_list(glob) -> fs_search -> fs_manage(delete)
                        res = await session.call_tool(
                            "fs_write",
                            {
                                "root": "pf",
                                "path": f"{SCRATCH_REL}/demo.txt",
                                "content": "alpha\nbeta\ngamma\n",
                                "overwrite": True,
                            },
                        )
                        assert not res.is_error

                        res = await session.call_tool(
                            "fs_edit",
                            {
                                "root": "pf",
                                "path": f"{SCRATCH_REL}/demo.txt",
                                "target": "beta",
                                "replacement": "BETA_UPDATED",
                            },
                        )
                        assert not res.is_error

                        res = await session.call_tool(
                            "fs_manage",
                            {
                                "action": "move",
                                "root": "pf",
                                "path": f"{SCRATCH_REL}/demo.txt",
                                "dst": f"{SCRATCH_REL}/moved.txt",
                            },
                        )
                        assert not res.is_error and "moved" in tool_text(res)

                        res = await session.call_tool(
                            "fs_read",
                            {"root": "pf", "path": f"{SCRATCH_REL}/moved.txt", "start_line": 1, "end_line": 10},
                        )
                        assert not res.is_error and "2: BETA_UPDATED" in tool_text(res)

                        # Write sibling and test fs_list glob + single-file extended regex fs_search
                        res = await session.call_tool(
                            "fs_write",
                            {
                                "root": "pf",
                                "path": f"{SCRATCH_REL}/sibling.log",
                                "content": "alpha_only_in_sibling\n",
                                "overwrite": True,
                            },
                        )
                        assert not res.is_error

                        res = await session.call_tool(
                            "fs_list",
                            {"root": "pf", "path": SCRATCH_REL, "glob": "*.txt"},
                        )
                        ltxt = tool_text(res)
                        assert "moved.txt" in ltxt and "sibling.log" not in ltxt, ltxt

                        res = await session.call_tool(
                            "fs_search",
                            {
                                "root": "pf",
                                "pattern": "alpha_only_in_sibling|beta_updated",
                                "path": f"{SCRATCH_REL}/moved.txt",
                                "case_insensitive": True,
                            },
                        )
                        stxt = tool_text(res)
                        assert "hits=1" in stxt and "moved.txt:2:BETA_UPDATED" in stxt, stxt

                        for fn in ("moved.txt", "sibling.log"):
                            res = await session.call_tool(
                                "fs_manage",
                                {"action": "delete", "root": "pf", "path": f"{SCRATCH_REL}/{fn}"},
                            )
                            assert not res.is_error
                        print("[PASS] 6e. fs_write / fs_edit / fs_manage / fs_read / fs_list(glob) / fs_search")

                        # fs_read_image returning ImageContent
                        SCRATCH_ABS.mkdir(parents=True, exist_ok=True)
                        (SCRATCH_ABS / "tiny.png").write_bytes(PNG_1X1_BYTES)
                        res = await session.call_tool(
                            "fs_read_image",
                            {"root": "pf", "path": f"{SCRATCH_REL}/tiny.png"},
                        )
                        assert not res.is_error
                        img_blocks = [c for c in res.content if getattr(c, "type", None) == "image"]
                        assert len(img_blocks) == 1 and img_blocks[0].mime_type == "image/png"
                        assert base64.b64decode(img_blocks[0].data) == PNG_1X1_BYTES
                        print("[PASS] 6f. fs_read_image returns valid MCP ImageContent")

                        # Output spill-to-file truncation check
                        res = await session.call_tool(
                            "run_shell",
                            {"command": "python3 -c \"print('X'*200 + '\\n' * 100, end='')\"", "root": "repo"},
                        )
                        # Generate > MAX_OUTPUT_CHARS (24000) chars
                        res = await session.call_tool(
                            "run_shell",
                            {"command": "python3 -c \"print('\\n'.join(f'line_{i}_' + 'a'*40 for i in range(1000)))\"", "root": "repo"},
                        )
                        spill_txt = tool_text(res)
                        assert "pf:logs/mcp-out/" in spill_txt and len(spill_txt) < 26000, len(spill_txt)
                        assert len(list(out_dir.glob("*.txt"))) >= 1
                        print("[PASS] 6g. Output cap spills full text to logs/mcp-out/")

                        # Guardrails
                        assert (await session.call_tool("fs_list", {"root": "pf", "path": "nonexistent/dir"})).is_error
                        assert (await session.call_tool("fs_read", {"root": "pf", "path": "../../etc/passwd"})).is_error
                        assert (await session.call_tool("run_shell", {"command": "fastboot flash abl abl.img", "root": "pf"})).is_error
                        print("[PASS] 6h. Path traversal and fastboot flash guardrails")

                        # HK-03: committed reads (ref=), root aliases, not-found hints, shell hints
                        res = await session.call_tool(
                            "fs_read", {"root": "repo", "path": "AGENTS.md", "end_line": 1, "ref": "main"}
                        )
                        assert not res.is_error and "AGENTS.md@main L1-1" in tool_text(res), tool_text(res)
                        res = await session.call_tool(
                            "fs_search", {"root": "repo", "pattern": "^# ", "path": "AGENTS.md", "ref": "main"}
                        )
                        assert not res.is_error and "main:AGENTS.md:1:" in tool_text(res), tool_text(res)
                        res = await session.call_tool("fs_read", {"root": "repo", "path": "AGENTS.md", "ref": "--output=x"})
                        assert res.is_error
                        res = await session.call_tool("fs_read", {"root": "pf", "path": "nope/AGENTS.md"})
                        assert res.is_error and "same name in repo" in tool_text(res), tool_text(res)
                        res = await session.call_tool("fs_list", {"root": "no-such-root-xyz", "path": "."})
                        assert res.is_error and "git worktrees" in tool_text(res), tool_text(res)
                        res = await session.call_tool("run_shell", {"command": "head -n 1 AGENTS.md", "root": "repo"})
                        assert "[hint] fs_read(" in tool_text(res), tool_text(res)
                        res = await session.call_tool("run_shell", {"command": "head -n 1 AGENTS.md | wc -l; true", "root": "repo"})
                        assert "[hint]" not in tool_text(res), tool_text(res)
                        res = await session.call_tool("run_shell", {"command": "head -n 1 /etc/hostname", "root": "repo"})
                        assert "[hint]" not in tool_text(res), tool_text(res)
                        print("[PASS] 6h2. ref= reads, root/not-found hints, shell hints (incl. out-of-root suppression)")

                        # Read-only redfin-build root + ctx_run(root=...)
                        rb_dir = Path.home() / "redfin-build"
                        if rb_dir.is_dir():
                            res = await session.call_tool("fs_list", {"root": "redfin-build", "path": "."})
                            assert not res.is_error, tool_text(res)
                            res = await session.call_tool(
                                "fs_write",
                                {"root": "redfin-build", "path": "_mcp_ro_test.txt", "content": "nope"},
                            )
                            assert res.is_error and "read-only" in tool_text(res), tool_text(res)
                            res = await session.call_tool(
                                "ctx_run",
                                {"args": ["map", ".", "--depth", "1"], "root": "redfin-build"},
                            )
                            assert not res.is_error, tool_text(res)
                            print("[PASS] 6h3. redfin-build read-only root + ctx_run(root=...)")

                        # Background job + job('status', wait_s=5) single-call wait
                        res = await session.call_tool(
                            "run_shell",
                            {
                                "command": "sleep 1 && echo bg_done",
                                "root": "repo",
                                "background": True,
                                "label": "e2e-bg",
                            },
                        )
                        assert not res.is_error
                        m = re.search(r"job_id=(\S+)", tool_text(res))
                        assert m, tool_text(res)
                        job_id = m.group(1)

                        st_res = await session.call_tool(
                            "job",
                            {"action": "status", "job_id": job_id, "wait_s": 5, "tail_lines": 20},
                        )
                        st_txt = tool_text(st_res)
                        assert "[completed rc=0" in st_txt and "bg_done" in st_txt, st_txt
                        jobs_json = json.loads((jobs_dir / "jobs.json").read_text(encoding="utf-8"))
                        assert job_id in jobs_json and jobs_json[job_id]["returncode"] == 0

                        # Delta-aware job('status') skips unchanged log tails while running
                        res_d = await session.call_tool(
                            "run_shell",
                            {
                                "command": "echo first_line; sleep 2; echo second_line",
                                "root": "repo",
                                "background": True,
                                "label": "e2e-delta",
                            },
                        )
                        assert not res_d.is_error
                        djid = re.search(r"job_id=(\S+)", tool_text(res_d)).group(1)
                        await asyncio.sleep(0.3)
                        st1 = tool_text(await session.call_tool("job", {"action": "status", "job_id": djid, "wait_s": 0}))
                        assert "first_line" in st1 and "[running" in st1, st1
                        st2 = tool_text(await session.call_tool("job", {"action": "status", "job_id": djid, "wait_s": 0}))
                        assert "(no new log output since last check)" in st2, st2
                        st3 = tool_text(await session.call_tool("job", {"action": "status", "job_id": djid, "wait_s": 5}))
                        assert "[completed rc=0" in st3 and "second_line" in st3, st3
                        print("[PASS] 6i. Background job + delta-aware job('status') + jobs.json")

                        # batch() multi-call round-trip + stop_on_error + max cap
                        b_res = await session.call_tool(
                            "batch",
                            {
                                "calls": [
                                    {"tool": "fs_read", "args": {"root": "repo", "path": "AGENTS.md", "end_line": 2, "ref": "main"}},
                                    {"tool": "pa_run", "args": {"args": ["locks"], "task": "HK06E2E"}},
                                    {"tool": "ctx_run", "args": {"args": ["running"]}},
                                ]
                            },
                        )
                        b_txt = tool_text(b_res)
                        assert not b_res.is_error and "=== [1/3] fs_read ===" in b_txt and "=== [2/3] pa_run ===" in b_txt and "=== [3/3] ctx_run ===" in b_txt, b_txt
                        b_stop = await session.call_tool(
                            "batch",
                            {
                                "calls": [
                                    {"tool": "fs_read", "args": {"root": "pf", "path": "no-such-file-xyz.txt"}},
                                    {"tool": "fs_read", "args": {"root": "repo", "path": "AGENTS.md", "end_line": 1}},
                                ],
                                "stop_on_error": True,
                            },
                        )
                        bs_txt = tool_text(b_stop)
                        assert not b_stop.is_error and "[batch stopped on error at 1/2]" in bs_txt and "[2/2]" not in bs_txt, bs_txt
                        b_over = await session.call_tool(
                            "batch",
                            {"calls": [{"tool": "fs_list", "args": {"root": "repo", "path": "."}}] * 11},
                        )
                        assert b_over.is_error, tool_text(b_over)
                        br_res = await session.call_tool(
                            "batch_read",
                            {
                                "calls": [
                                    {"tool": "fs_read", "args": {"root": "repo", "path": "AGENTS.md", "start_line": 1, "end_line": 2}},
                                    {"tool": "ctx_run", "args": {"args": ["running"]}},
                                    {"tool": "run_shell", "args": {"command": "echo should-not-run"}},
                                    {"tool": "pa_run", "args": {"args": ["status"]}},
                                ],
                            },
                        )
                        br_txt = tool_text(br_res)
                        assert (
                            not br_res.is_error
                            and "=== [1/4] fs_read ===" in br_txt
                            and "=== [2/4] ctx_run ===" in br_txt
                            and "Unsupported batch_read tool 'run_shell'" in br_txt
                            and "Unsupported batch_read tool 'pa_run'" in br_txt
                            and "should-not-run" not in br_txt
                        ), br_txt
                        print("[PASS] 6j. batch() & batch_read() multi-call, read-only enforcement, stop_on_error, and cap")

                        # Writable WSL-native scratch root
                        sw = await session.call_tool(
                            "fs_write",
                            {"root": "scratch", "path": "e2e/hello.txt", "content": "ext4-scratch-ok\n", "overwrite": True},
                        )
                        assert not sw.is_error, tool_text(sw)
                        sr = await session.call_tool(
                            "fs_read",
                            {"root": "scratch", "path": "e2e/hello.txt"},
                        )
                        assert not sr.is_error and "ext4-scratch-ok" in tool_text(sr), tool_text(sr)
                        print("[PASS] 6k. scratch root (WSL ext4) writable + readable via fs_*")

            # 7. Audit log verification
            audit_lines = [
                json.loads(line)
                for line in audit_log_path.read_text(encoding="utf-8").splitlines()
                if line.strip()
            ]
            assert any(e["tool"] == "ctx_run" and e["client_id"] == client_id and e["ok"] for e in audit_lines)
            assert any(e["tool"] == "pa_run" and e["ok"] for e in audit_lines)
            assert any(e["tool"] == "pa_run" and e.get("task") == "HK06E2E" and e.get("actor") == "HK06E2E/mcp" for e in audit_lines)
            assert any(e["tool"] == "run_shell" and not e["ok"] for e in audit_lines)  # the refused fastboot flash (6h)
            assert any(e["tool"] == "run_shell" and e.get("exit") == 0 and "out_chars" in e for e in audit_lines)
            assert any(e.get("hint") == "read" for e in audit_lines)
            print(f"[PASS] 7. Audit log recorded {len(audit_lines)} tool calls")

            # 8. Refresh & revoke
            r_ref = await http.post(
                "/token",
                data={
                    "grant_type": "refresh_token",
                    "refresh_token": refresh_token,
                    "client_id": client_id,
                    "client_secret": client_secret,
                },
            )
            assert r_ref.status_code == 200
            new_access = r_ref.json()["access_token"]
            assert new_access != access_token

            r_rev = await http.post(
                "/revoke",
                data={
                    "token": new_access,
                    "client_id": client_id,
                    "client_secret": client_secret,
                },
            )
            assert r_rev.status_code == 200
            assert (
                await http.post(
                    "/mcp",
                    headers={"Authorization": f"Bearer {new_access}"},
                    json={"jsonrpc": "2.0", "id": 2, "method": "initialize"},
                )
            ).status_code == 401
            print("[PASS] 8. Token refresh rotation & revocation -> 401")

    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        if SCRATCH_ABS.exists():
            shutil.rmtree(SCRATCH_ABS, ignore_errors=True)
        shutil.rmtree(tmp_dir, ignore_errors=True)

    # 9. Unit check: JobManager.attach() tracks a detached process + log until it finishes
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from jobs import JobManager

    attach_dir = Path(tempfile.mkdtemp(prefix="redfin-mcp-attach-"))
    try:
        jm = JobManager(attach_dir)
        dlog = attach_dir / "detached.log"
        dlog.write_text("build started\n", encoding="utf-8")
        dproc = subprocess.Popen(
            ["bash", "-c", f"sleep 0.8; echo build_done >> {dlog}"],
            start_new_session=True,
        )
        ainfo = jm.attach(
            pid=dproc.pid,
            log_path=dlog,
            cwd=str(attach_dir),
            cmd_display="pa build hmetal-mesa task/TEST",
            label="e2e-attach",
        )
        assert ainfo["status"] == "running" and ainfo["pid"] == dproc.pid, ainfo
        dproc.wait(timeout=5)
        afin = jm.status(ainfo["job_id"], tail_lines=10)
        assert afin["status"] == "finished" and "build_done" in afin["log_tail"], afin
        print("[PASS] 9. JobManager.attach() tracks detached build PID -> finished + log tail")
    finally:
        shutil.rmtree(attach_dir, ignore_errors=True)

    print("ALL E2E TESTS PASSED")


if __name__ == "__main__":
    asyncio.run(run_tests())
