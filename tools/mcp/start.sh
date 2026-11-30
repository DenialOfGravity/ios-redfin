#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VENV_PY="${HOME}/.venvs/redfin-mcp/bin/python"

if [[ ! -x "${VENV_PY}" ]]; then
  echo "Missing venv at ${VENV_PY}. Create it first:" >&2
  echo "  python3 -m venv ~/.venvs/redfin-mcp && ~/.venvs/redfin-mcp/bin/pip install -r ${SCRIPT_DIR}/requirements.txt" >&2
  exit 1
fi

export PATH="${HOME}/bin:${PATH}"
exec "${VENV_PY}" "${SCRIPT_DIR}/server.py"
