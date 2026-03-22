#!/usr/bin/env bash
set -euo pipefail

ENV_FILE="${1:-./configs/collector.env.example}"
# shellcheck disable=SC1090
source "$ENV_FILE"

./collector_bot \
	--ip "$IED_IP" \
	--port "$IED_PORT" \
	--dir "$REMOTE_DIR" \
	--out "$OUT_DIR" \
	--interval 0 \
	--hdr "$TRY_HDR"
