#!/usr/bin/env bash
set -euo pipefail

SERVICE_USER="comtrade"
SERVICE_GROUP="comtrade"

APP_DIR="/opt/comtrade-collector"
BIN_NAME="collector_bot"
BIN_SRC="./collector_bot"
BIN_DST="${APP_DIR}/${BIN_NAME}"

ETC_DIR="/etc/comtrade-collector"
ENV_DST="${ETC_DIR}/collector.env"

DATA_DIR="/var/lib/comtrade-collector"
OUT_DIR="${DATA_DIR}/out"

UNIT_SRC="./systemd/comtrade-collector.service"
UNIT_DST="/etc/systemd/system/comtrade-collector.service"

echo "[1/9] Checking service user..."
if ! id "${SERVICE_USER}" >/dev/null 2>&1; then
	echo "[1/9] Creating service user: ${SERVICE_USER}"
	useradd --system --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin "${SERVICE_USER}"
else
	echo "[1/9] Service user already exists: ${SERVICE_USER}"
fi

echo "[2/9] Creating application directory..."
mkdir -p "${APP_DIR}"

echo "[3/9] Installing binary..."
if [[ ! -f "${BIN_SRC}" ]]; then
echo "[3/9] ERROR:Binary not found at ${BIN_SRC}. Run . ./scripts/build.sh first."
exit 1
fi
install -m 0755 "${BIN_SRC}" "${BIN_DST}"

echo "[4/9] Creating data directories..."
mkdir -p "${OUT_DIR}"

echo "[5/9] Setting ownership and permissions..."
chown -R "${SERVICE_USER}:${SERVICE_GROUP}" "${DATA_DIR}"
chmod -R 0750 "${DATA_DIR}"

echo "[6/9] Installing env file..."
mkdir -p "${ETC_DIR}"
if [[ ! -f "${ENV_DST}" ]]; then
	echo "[6/9] Creating default env file at ${ENV_DST}"
	install -m 0640 ./configs/collector.env.example "${ENV_DST}"
	chown root :"${SERVICE_GROUP}" "${ENV_DST}"
else
	echo "[6/9] Env file already exists : ${ENV_DST} - not overwrinting"
fi

echo "[7/9] Installing systemd unit..."
install -m 0644 "${UNIT_SRC}" "${UNIT_DST}"

echo "[8/9] Realoading systemd..."
systemctl daemon-reload

echo "[9/9] Enabling and starting service..."
systemctl enable --now comtrade-collector

echo "[done] Installation complete."
echo "[done] Check status with: systemctl status comtrade-collector"
echo "[done] Follow logs with: journalctl -u comtrade-collector -f"
