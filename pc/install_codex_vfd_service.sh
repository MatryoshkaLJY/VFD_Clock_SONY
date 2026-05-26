#!/usr/bin/env bash
set -euo pipefail

SERVICE_NAME="codex-vfd-bridge.service"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PC_DIR="${SCRIPT_DIR}"
UNIT_SRC="${PC_DIR}/systemd/user/${SERVICE_NAME}"
UNIT_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/codex-vfd-bridge"
ENV_FILE="${CONFIG_DIR}/env"

if [[ ! -f "${UNIT_SRC}" ]]; then
	echo "missing unit: ${UNIT_SRC}" >&2
	exit 1
fi

systemd_quote() {
	local value="$1"
	value="${value//\\/\\\\}"
	value="${value//\"/\\\"}"
	value="${value//$'\n'/}"
	printf '"%s"' "${value}"
}

mkdir -p "${CONFIG_DIR}" "${UNIT_DIR}"
printf 'CODEX_VFD_PC_DIR=%s\n' "$(systemd_quote "${PC_DIR}")" > "${ENV_FILE}"
ln -sf "${UNIT_SRC}" "${UNIT_DIR}/${SERVICE_NAME}"

systemctl --user daemon-reload
systemctl --user enable "${SERVICE_NAME}"
systemctl --user restart "${SERVICE_NAME}"

if command -v loginctl >/dev/null 2>&1; then
	if ! loginctl enable-linger "${USER}"; then
		echo "warning: loginctl enable-linger failed; service may only start after login" >&2
	fi
fi

systemctl --user --no-pager status "${SERVICE_NAME}"
