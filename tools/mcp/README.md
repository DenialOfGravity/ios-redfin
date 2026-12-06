# redfin-mcp

Unified OAuth 2.1 Streamable HTTP MCP server for `iOS_Pixel5`. It exposes `redfin-ctx` (`~/bin/ctx`), `redfin-pa` (`~/bin/pa`), device screenshots, project docs, sandboxed file management, and restart-safe background build/shell jobs so any MCP-compatible AI client (Gemini web, Antigravity, Claude, CLI harnesses) can work on the project consistently.

## Quick Start

### GUI Launcher (Windows, saves settings)
Double-click `D:\ClaudeProjects\iOS_Pixel5\Launch-Redfin-MCP.cmd` (it runs `launcher_gui.pyw` from this folder).
Settings (mode, host/port, public URL, allowed hosts, tunnel name, passphrase, extra roots, stateless/JSON toggles) are saved automatically to `%APPDATA%\redfin-mcp\launcher_settings.json`.

### Localhost only
```powershell
\\wsl.localhost\Ubuntu\home\<user>\ios-redfin\tools\mcp\start.ps1
```
Or inside WSL:
```bash
~/ios-redfin/tools/mcp/start.sh
```
Default MCP endpoint: `http://127.0.0.1:8787/mcp`

### Public HTTPS via Cloudflare Tunnel (for Gemini web / remote clients)
```powershell
\\wsl.localhost\Ubuntu\home\<user>\ios-redfin\tools\mcp\start.ps1 -Cloudflare
```
This launches a Cloudflare Quick Tunnel (`https://<random>.trycloudflare.com`), configures `REDFIN_MCP_ISSUER_URL` and `REDFIN_MCP_ALLOWED_HOSTS` automatically, and prints:
- the **MCP URL** (`https://<random>.trycloudflare.com/mcp`) to paste into Gemini web
- your **Owner Passphrase** to enter on the `/oauth/login` approval page

For a permanent named Cloudflare Tunnel:
```powershell
\\wsl.localhost\Ubuntu\home\<user>\ios-redfin\tools\mcp\start.ps1 -Cloudflare -TunnelName my-tunnel -PublicUrl https://mcp.example.com
```

## OAuth & Security

- **Discovery**: `/.well-known/oauth-protected-resource/mcp` (RFC 9728) and `/.well-known/oauth-authorization-server` (RFC 8414).
- **Dynamic Client Registration**: `POST /register` (RFC 7591).
- **Static Client Fallback**: For clients that do not support DCR, pre-register them in `~/.config/redfin-mcp/static_clients.json` (JSON array of `{ "client_id": "...", "client_secret": "...", "redirect_uris": ["..."], "client_name": "..." }`) or `REDFIN_MCP_STATIC_CLIENTS`.
- **Login Rate Limiting**: `/oauth/login` locks out an IP for 15 minutes (`429 Too Many Requests`) after 5 failed passphrase attempts.
- **Audit Log**: Every MCP tool call is logged as JSONL to `logs/mcp-audit.jsonl` (override with `REDFIN_MCP_AUDIT_LOG`).

## Environment Variables

| Variable | Default | Purpose |
|---|---|---|
| `REDFIN_MCP_HOST` | `127.0.0.1` | Bind host |
| `REDFIN_MCP_PORT` | `8787` | Bind port |
| `REDFIN_MCP_ISSUER_URL` | `http://127.0.0.1:8787` | Public base URL advertised in OAuth metadata |
| `REDFIN_MCP_AUTH_SECRET` | `~/.config/redfin-mcp/secret.txt` | Passphrase required on `/oauth/login` |
| `REDFIN_MCP_ALLOWED_HOSTS` | `127.0.0.1:*`, `localhost:*`, `[::1]:*`, issuer host | Comma-separated `Host` allowlist for DNS-rebinding protection |
| `REDFIN_MCP_EXTRA_ROOTS` | empty | Optional extra roots: `name1=/path1,name2=/path2` |
| `REDFIN_MCP_STATIC_CLIENTS` | empty | JSON array of static OAuth client definitions |
| `REDFIN_MCP_STATE_DIR` | `~/.config/redfin-mcp` | Directory for `oauth_state.json`, `static_clients.json`, `secret.txt` |
| `REDFIN_MCP_JOBS_DIR` | `/mnt/d/ClaudeProjects/iOS_Pixel5/logs/mcp-jobs` | Background job logs and persistent `jobs.json` |
| `REDFIN_MCP_OUT_DIR` | `/mnt/d/ClaudeProjects/iOS_Pixel5/logs/mcp-out` | Full outputs saved when tool responses are truncated |
| `REDFIN_MCP_AUDIT_LOG` | `/mnt/d/ClaudeProjects/iOS_Pixel5/logs/mcp-audit.jsonl` | Tool call audit trail |

## Tools & Resources

- **Orientation & Docs**:
  - `redfin_guide()` — compact roots, build/log hints, and safety rules
  - `redfin_doc(doc='list'|'pa'|'ctx'|'common'|'agents', full=False)`
  - Resource `redfin://docs/{doc}`
- **Context (`redfin-ctx`)**:
  - `ctx_run(args, full=False)`
- **Phone & Builds (`redfin-pa`)**:
  - `pa_run(args, timeout_s=60, full=False)` — short commands (`snap`, `status`, `klog`, `digest`, `oslog`, `sh`, `overlay`, `put`, `get`, `revert`, `locks`, `wake`, `sleep`, `tap`, `crashdump`, `test status/result/list`, `train status`). Long actions (`build`, `cycle`, `session`, `trace`, `fpsbench`, `train boot`, `test wait` / `test submit --wait`) auto-start via `job_manager` and wait up to 90 s.
  - `pa_start_job(args, label='')` — background jobs for `build`, `cycle`, `session`, `trace`, `fpsbench`, `train boot`, `test submit --wait`.
  - `pa_shot(name='mcp', full_res=False)` — captures a phone screenshot and returns viewable MCP `ImageContent` (360 px `.thumb.jpg` by default).
- **Files (sandboxed to `pf`, `repo`, active git worktrees, plus `REDFIN_MCP_EXTRA_ROOTS`)**:
  - `fs_list(root, path, max_entries=80, glob='')`, `fs_read(root, path, start_line=1, end_line=120)`, `fs_read_image`, `fs_write`, `fs_edit`, `fs_manage(action='move'|'delete', ...)`, `fs_search` (extended regex `a|b`, single-file support)
- **Shell & Restart-Safe Jobs**:
  - `run_shell(command, root='repo', subpath='.', timeout_s=60, background=False, label='')` — blocks destructive `fastboot` flashes and `git push` from private branches (`privr-*`, `stall-det`, `wake-combo`) to `origin`.
  - `job(action='status'|'list'|'kill', job_id='', tail_lines=40, wait_s=0, limit=20)` — supports `wait_s` (up to 45 s) so builds can be waited on and tailed in one call.

## Exposing via Home Server (nginx)

If you already have a home server running `nginx` with TLS and a public domain (e.g., `https://mcp.yourdomain.com`):

1. **Forward port `8787` from this PC to your home server** using either:
   - **SSH reverse tunnel** (works behind NAT, no router port-forwarding needed):
     ```bash
     ssh -N -o ServerAliveInterval=30 -R 127.0.0.1:8787:127.0.0.1:8787 user@your-homeserver
     ```
   - **Direct LAN / Tailscale / WireGuard IP**: run the server with `REDFIN_MCP_HOST=0.0.0.0` (or bind to your Tailscale IP) and point `nginx` `proxy_pass` at `http://<pc-ip>:8787`.

2. **Start `redfin-mcp` with your public domain**:
   ```powershell
   $env:REDFIN_MCP_ISSUER_URL = "https://mcp.yourdomain.com"
   $env:REDFIN_MCP_ALLOWED_HOSTS = "mcp.yourdomain.com"
   \\wsl.localhost\Ubuntu\home\<user>\ios-redfin\tools\mcp\start.ps1
   ```

3. **Add an `nginx` virtual host** on your home server:
   ```nginx
   server {
       listen 443 ssl http2;
       server_name mcp.yourdomain.com;

       # ssl_certificate / ssl_certificate_key ...

       location / {
           proxy_pass http://127.0.0.1:8787;
           proxy_http_version 1.1;
           proxy_set_header Host $host;
           proxy_set_header X-Real-IP $remote_addr;
           proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
           proxy_set_header X-Forwarded-Proto $scheme;
           proxy_buffering off;
           proxy_read_timeout 300s;
       }
   }
   ```
   Then connect clients to `https://mcp.yourdomain.com/mcp`.

## Running the Localhost E2E Test

```bash
~/.venvs/redfin-mcp/bin/python ~/ios-redfin/tools/mcp/test_e2e.py
```
