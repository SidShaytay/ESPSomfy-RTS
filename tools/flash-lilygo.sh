#!/usr/bin/env bash
# Back up a LILYGO T-Embed CC1101 and install a build on it. See docs/flashing.md.
set -euo pipefail
repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cache="${ESPSOMFY_TOOL_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/espsomfy-lilygo}"
python="$cache/backup-python/bin/python3"
if ! "$python" -c 'import esptool, serial' 2>/dev/null; then
  command -v uv >/dev/null || { echo 'Install uv first; it sets up the pinned backup tools.' >&2; exit 1; }
  [[ -x "$python" ]] || uv venv --python 3.12.12 "$cache/backup-python"
  uv pip sync --python "$python" "$repo/tools/lilygo-backup-requirements.txt"
fi
exec "$python" "$repo/tools/flash_lilygo.py" "$@"
