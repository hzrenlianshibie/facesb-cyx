#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

VENV_PY="$SCRIPT_DIR/.venv/bin/python"
if [ ! -x "$VENV_PY" ]; then
  echo "[1/2] Creating Python virtual environment and installing dependencies..."
  python3 -m venv "$SCRIPT_DIR/.venv"
  "$VENV_PY" -m pip install -r "$SCRIPT_DIR/requirements.txt"
fi

export PYTHONUTF8=1
export PYTHONDONTWRITEBYTECODE=1

exec "$VENV_PY" -B -m attendance_server "$@"
