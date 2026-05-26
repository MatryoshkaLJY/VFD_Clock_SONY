#!/usr/bin/env bash
set -euo pipefail

SERVICE_NAME="codex-vfd-mqtt-subscriber.service"
OLD_SERVICE_NAME="codex-vfd-bridge.service"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PC_DIR="${SCRIPT_DIR}"
UNIT_SRC="${PC_DIR}/systemd/user/${SERVICE_NAME}"
UNIT_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/codex-vfd-bridge"
ENV_FILE="${CONFIG_DIR}/subscriber.env"

MQTT_URL="${CODEX_VFD_MQTT_URL:-}"
DEVICE_PREFIX="${CODEX_VFD_DEVICE_PREFIX:-Quasar-DPA}"
MONITOR_PAGE="${CODEX_VFD_MONITOR_PAGE:-1}"
EXTRA_ARGS="${CODEX_VFD_EXTRA_ARGS:-}"

usage() {
	cat <<EOF
Usage: $0 --mqtt-url URL [options]

Options:
  --mqtt-url URL        MQTT broker URL, for example mqtts://USER:PASS@HOST:8883/codex/vfd/notify
  --device-prefix NAME  BLE device name prefix. Default: ${DEVICE_PREFIX}
  --monitor-page PAGE   Firmware monitor page. Default: ${MONITOR_PAGE}
  --extra-args ARGS     Extra arguments appended to codex_vfd_bridge.py, for example "--no-monitor"
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--mqtt-url)
			MQTT_URL="$2"
			shift 2
			;;
		--device-prefix)
			DEVICE_PREFIX="$2"
			shift 2
			;;
		--monitor-page)
			MONITOR_PAGE="$2"
			shift 2
			;;
		--extra-args)
			EXTRA_ARGS="$2"
			shift 2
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

if ! python3 -c 'import paho.mqtt.client' >/dev/null 2>&1; then
	echo "warning: paho-mqtt is not installed; run: python3 -m pip install -r ${PC_DIR}/requirements.txt" >&2
fi

if ! python3 -c 'import dbus_next' >/dev/null 2>&1; then
	echo "warning: dbus-next is not installed; run: python3 -m pip install -r ${PC_DIR}/requirements.txt" >&2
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
	write_env_line CODEX_VFD_MQTT_URL "${MQTT_URL}"
	write_env_line CODEX_VFD_DEVICE_PREFIX "${DEVICE_PREFIX}"
	write_env_line CODEX_VFD_MONITOR_PAGE "${MONITOR_PAGE}"
	write_env_line CODEX_VFD_EXTRA_ARGS "${EXTRA_ARGS}"
} > "${ENV_FILE}"
chmod 600 "${ENV_FILE}"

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
