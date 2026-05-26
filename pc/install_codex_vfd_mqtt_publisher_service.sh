#!/usr/bin/env bash
set -euo pipefail

SERVICE_NAME="codex-vfd-mqtt-publisher.service"
OLD_SERVICE_NAME="codex-vfd-bridge.service"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PC_DIR="${SCRIPT_DIR}"
UNIT_SRC="${PC_DIR}/systemd/user/${SERVICE_NAME}"
UNIT_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/codex-vfd-bridge"
ENV_FILE="${CONFIG_DIR}/publisher.env"
FORWARDER="${PC_DIR}/codex_event_forwarder.py"

MQTT_URL="${CODEX_VFD_MQTT_URL:-}"
HOST="${CODEX_VFD_HOST:-127.0.0.1}"
PORT="${CODEX_VFD_PORT:-8765}"
EXTRA_ARGS="${CODEX_VFD_EXTRA_ARGS:-}"
CONFIGURE_CODEX=1

usage() {
	cat <<EOF
Usage: $0 --mqtt-url URL [options]

Options:
  --mqtt-url URL       MQTT broker URL, for example mqtts://USER:PASS@HOST:8883/codex/vfd/notify
  --host HOST          Local HTTP bind host for Codex events. Default: ${HOST}
  --port PORT          Local HTTP bind port for Codex events. Default: ${PORT}
  --extra-args ARGS    Extra arguments appended to codex_vfd_bridge.py
  --skip-codex-config  Do not update ~/.codex/config.toml or ~/.codex/hooks.json
  -h, --help           Show this help
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--mqtt-url)
			MQTT_URL="$2"
			shift 2
			;;
		--host)
			HOST="$2"
			shift 2
			;;
		--port)
			PORT="$2"
			shift 2
			;;
		--extra-args)
			EXTRA_ARGS="$2"
			shift 2
			;;
		--skip-codex-config)
			CONFIGURE_CODEX=0
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			echo "unknown argument: $1" >&2
			usage >&2
			exit 2
			;;
	esac
done

if [[ -z "${MQTT_URL}" ]]; then
	read -r -p "MQTT URL: " MQTT_URL
fi

if [[ -z "${MQTT_URL}" ]]; then
	echo "MQTT URL is required" >&2
	exit 2
fi

if [[ ! -f "${UNIT_SRC}" ]]; then
	echo "missing unit: ${UNIT_SRC}" >&2
	exit 1
fi

if [[ ! -f "${FORWARDER}" ]]; then
	echo "missing forwarder: ${FORWARDER}" >&2
	exit 1
fi

if ! python3 -c 'import paho.mqtt.client' >/dev/null 2>&1; then
	echo "warning: paho-mqtt is not installed; run: python3 -m pip install -r ${PC_DIR}/requirements.txt" >&2
fi

systemd_quote() {
	local value="$1"
	value="${value//\\/\\\\}"
	value="${value//\"/\\\"}"
	value="${value//$'\n'/}"
	printf '"%s"' "${value}"
}

write_env_line() {
	printf '%s=%s\n' "$1" "$(systemd_quote "$2")"
}

mkdir -p "${CONFIG_DIR}" "${UNIT_DIR}"
{
	write_env_line CODEX_VFD_PC_DIR "${PC_DIR}"
	write_env_line CODEX_VFD_HOST "${HOST}"
	write_env_line CODEX_VFD_PORT "${PORT}"
	write_env_line CODEX_VFD_MQTT_URL "${MQTT_URL}"
	write_env_line CODEX_VFD_EXTRA_ARGS "${EXTRA_ARGS}"
} > "${ENV_FILE}"
chmod 600 "${ENV_FILE}"

if [[ "${CONFIGURE_CODEX}" -eq 1 ]]; then
	CODEX_SIGNAL_URL="http://${HOST}:${PORT}" FORWARDER_PATH="${FORWARDER}" python3 - <<'PY'
from __future__ import annotations

import json
import os
import re
import shlex
from datetime import datetime
from pathlib import Path


def backup(path: Path) -> Path | None:
    if not path.exists():
        return None
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    backup_path = path.with_name(f"{path.name}.bak-{stamp}")
    backup_path.write_bytes(path.read_bytes())
    return backup_path


def toml_array(values: list[str]) -> str:
    return "[" + ", ".join(json.dumps(value) for value in values) + "]"


codex_dir = Path.home() / ".codex"
config_path = codex_dir / "config.toml"
hooks_path = codex_dir / "hooks.json"
forwarder = os.environ["FORWARDER_PATH"]
base_url = os.environ["CODEX_SIGNAL_URL"]

codex_dir.mkdir(parents=True, exist_ok=True)

notify_values = ["env", f"CODEX_SIGNAL_URL={base_url}", "python3", forwarder, "notify"]
notify_line = f"notify = {toml_array(notify_values)}"
config_backup = backup(config_path)
config_text = config_path.read_text(encoding="utf-8") if config_path.exists() else ""
notify_re = re.compile(r"^notify\s*=.*$", re.MULTILINE)
if notify_re.search(config_text):
    config_text = notify_re.sub(notify_line, config_text, count=1)
elif config_text.strip():
    config_text = config_text.rstrip() + "\n" + notify_line + "\n"
else:
    config_text = notify_line + "\n"
config_path.write_text(config_text, encoding="utf-8")

hooks_backup = backup(hooks_path)
if hooks_path.exists():
    hooks_data = json.loads(hooks_path.read_text(encoding="utf-8"))
else:
    hooks_data = {}
hooks = hooks_data.setdefault("hooks", {})


def command(event_name: str) -> str:
    return " ".join(
        [
            "env",
            shlex.quote(f"CODEX_SIGNAL_URL={base_url}"),
            "python3",
            shlex.quote(forwarder),
            "hook",
            shlex.quote(event_name),
        ]
    )


def command_exists(entries: list, target: str) -> bool:
    for entry in entries:
        for hook in entry.get("hooks", []):
            if hook.get("type") == "command" and hook.get("command") == target:
                return True
    return False


def add_hook(codex_event: str, event_name: str) -> None:
    entries = hooks.setdefault(codex_event, [])
    target = command(event_name)
    if command_exists(entries, target):
        return
    entries.append(
        {
            "matcher": "*",
            "hooks": [
                {
                    "type": "command",
                    "command": target,
                }
            ],
        }
    )


add_hook("PermissionRequest", "permission")
add_hook("Stop", "stop")
hooks_path.write_text(json.dumps(hooks_data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

print(f"updated {config_path}")
if config_backup:
    print(f"backup {config_backup}")
print(f"updated {hooks_path}")
if hooks_backup:
    print(f"backup {hooks_backup}")
PY
fi

ln -sf "${UNIT_SRC}" "${UNIT_DIR}/${SERVICE_NAME}"
systemctl --user daemon-reload
systemctl --user disable --now "${OLD_SERVICE_NAME}" >/dev/null 2>&1 || true
systemctl --user enable "${SERVICE_NAME}"
systemctl --user restart "${SERVICE_NAME}"

if command -v loginctl >/dev/null 2>&1; then
	if ! loginctl enable-linger "${USER}"; then
		echo "warning: loginctl enable-linger failed; service may only start after login" >&2
	fi
fi

systemctl --user --no-pager status "${SERVICE_NAME}"
