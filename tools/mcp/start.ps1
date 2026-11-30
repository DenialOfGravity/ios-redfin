param(
    [switch]$Cloudflare,
    [int]$Port = 8787,
    [string]$TunnelName = "",
    [string]$PublicUrl = ""
)

$ErrorActionPreference = "Stop"

$env:REDFIN_MCP_PORT = "$Port"
if (-not $env:REDFIN_MCP_HOST) {
    $env:REDFIN_MCP_HOST = "127.0.0.1"
}

$tunnelProc = $null
$tunnelLog = $null
$tunnelErrLog = $null

function Add-WslEnvVars {
    param([string[]]$Names)
    $existing = if ($env:WSLENV) { $env:WSLENV.Split(":") | Where-Object { $_ } } else { @() }
    foreach ($n in $Names) {
        if ((Test-Path "Env:$n") -and ($existing -notcontains $n)) {
            $existing += $n
        }
    }
    $env:WSLENV = ($existing -join ":")
}

try {
    if ($Cloudflare) {
        $cfCmd = Get-Command cloudflared -ErrorAction SilentlyContinue
        if (-not $cfCmd) {
            throw "cloudflared not found in PATH. Install Cloudflare Tunnel or run without -Cloudflare."
        }

        if ($TunnelName) {
            if (-not $PublicUrl) {
                throw "When using -TunnelName, also pass -PublicUrl (e.g. https://mcp.yourdomain.com)."
            }
            $tunnelUrl = $PublicUrl.TrimEnd("/")
            $tunnelErrLog = [System.IO.Path]::GetTempFileName()
            $tunnelProc = Start-Process -FilePath $cfCmd.Source -ArgumentList @("tunnel", "run", "--url", "http://127.0.0.1:$Port", $TunnelName) -NoNewWindow -RedirectStandardError $tunnelErrLog -PassThru
        } else {
            $tunnelLog = [System.IO.Path]::GetTempFileName()
            $tunnelErrLog = [System.IO.Path]::GetTempFileName()
            Write-Host "Starting Cloudflare Quick Tunnel to http://127.0.0.1:$Port ..." -ForegroundColor Cyan
            $tunnelProc = Start-Process -FilePath $cfCmd.Source -ArgumentList @("tunnel", "--no-autoupdate", "--url", "http://127.0.0.1:$Port", "--logfile", $tunnelLog) -NoNewWindow -RedirectStandardError $tunnelErrLog -PassThru

            $tunnelUrl = $null
            for ($i = 0; $i -lt 40; $i++) {
                Start-Sleep -Milliseconds 500
                if ($tunnelProc.HasExited) {
                    $logTxt = if (Test-Path $tunnelLog) { Get-Content $tunnelLog -Raw } else { "" }
                    throw "cloudflared exited unexpectedly (code $($tunnelProc.ExitCode)):`n$logTxt"
                }
                if (Test-Path $tunnelLog) {
                    $txt = Get-Content $tunnelLog -Raw -ErrorAction SilentlyContinue
                    if ($txt -match "https://[a-z0-9-]+\.trycloudflare\.com") {
                        $tunnelUrl = $Matches[0]
                        break
                    }
                }
            }
            if (-not $tunnelUrl) {
                throw "Timed out waiting for trycloudflare.com URL in $tunnelLog"
            }
        }

        $uri = [System.Uri]$tunnelUrl
        $env:REDFIN_MCP_ISSUER_URL = $tunnelUrl
        $env:REDFIN_MCP_ALLOWED_HOSTS = $uri.Host

        $secretDisplay = $env:REDFIN_MCP_AUTH_SECRET
        if (-not $secretDisplay) {
            $secretDisplay = (wsl bash -lc "cat ~/.config/redfin-mcp/secret.txt 2>/dev/null || true").Trim()
        }

        Write-Host ""
        Write-Host "==========================================================" -ForegroundColor Green
        Write-Host " Cloudflare Tunnel Ready" -ForegroundColor Green
        Write-Host " MCP URL:          $tunnelUrl/mcp" -ForegroundColor White
        if ($secretDisplay) {
            Write-Host " Owner Passphrase: $secretDisplay" -ForegroundColor White
        } else {
            Write-Host " Owner Passphrase: (will be generated & printed below)" -ForegroundColor Yellow
        }
        Write-Host "==========================================================" -ForegroundColor Green
        Write-Host ""
    }

    $forwardVars = @(
        "REDFIN_MCP_HOST",
        "REDFIN_MCP_PORT",
        "REDFIN_MCP_STATELESS",
        "REDFIN_MCP_JSON_RESPONSE",
        "REDFIN_MCP_ISSUER_URL",
        "REDFIN_MCP_AUTH_SECRET",
        "REDFIN_MCP_ALLOWED_HOSTS",
        "REDFIN_MCP_STATE_DIR",
        "REDFIN_MCP_OAUTH_STATE_FILE",
        "REDFIN_MCP_STATIC_CLIENTS_FILE",
        "REDFIN_MCP_STATIC_CLIENTS",
        "REDFIN_MCP_EXTRA_ROOTS",
        "REDFIN_MCP_JOBS_DIR",
        "REDFIN_MCP_OUT_DIR",
        "REDFIN_MCP_AUDIT_LOG"
    )
    Add-WslEnvVars -Names $forwardVars

    wsl bash /mnt/d/ClaudeProjects/iOS_Pixel5/mcp-server/start.sh
}
finally {
    if ($tunnelProc -and -not $tunnelProc.HasExited) {
        Write-Host "Stopping Cloudflare Tunnel..." -ForegroundColor Yellow
        Stop-Process -Id $tunnelProc.Id -Force -ErrorAction SilentlyContinue
    }
    if ($tunnelLog -and (Test-Path $tunnelLog)) {
        Remove-Item $tunnelLog -Force -ErrorAction SilentlyContinue
    }
    if ($tunnelErrLog -and (Test-Path $tunnelErrLog)) {
        Remove-Item $tunnelErrLog -Force -ErrorAction SilentlyContinue
    }
}
