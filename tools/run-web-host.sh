#!/usr/bin/env bash
#
# run-web-host.sh - chạy webd cùng các daemon ở chế độ giả lập trên máy host, Ctrl+C để dừng.
#
# Cách dùng:
#   tools/run-web-host.sh
#
# Tuỳ biến qua biến môi trường:
#   BUILD_DIR  thư mục build host (mặc định <repo>/build)
#   WEB_DIR    thư mục sensornode-web (mặc định <repo>/../sensornode-web)
#   WORK_DIR   socket, DB, log (mặc định /tmp/sn-web, đường dẫn socket phải ngắn hơn 108 byte)
#   PORT       cổng HTTP (mặc định 8090)
#
# Cần mosquitto trên host. Mở http://127.0.0.1:PORT/
#
set -euo pipefail

source "$(dirname "${BASH_SOURCE[0]}")/common.sh"

case "${1:-}" in
    -h|--help|help) usage; exit 0 ;;
esac

BUILD_DIR="${BUILD_DIR:-${HOST_BUILD_DIR}}"
WEB_DIR="${WEB_DIR:-${REPO_ROOT}/../sensornode-web}"
WORK_DIR="${WORK_DIR:-/tmp/sn-web}"
PORT="${PORT:-8090}"
MQTT_PORT=18830

for b in src/telemetryd/sensornode-telemetryd src/settingsd/sensornode-settingsd src/otad/sensornode-otad \
         src/powerd/sensornode-powerd src/webd/sensornode-webd; do
    [[ -x "${BUILD_DIR}/${b}" ]] || die "missing ${BUILD_DIR}/${b}, build on host first"
done
[[ -f "${WEB_DIR}/index.html" ]] || die "missing ${WEB_DIR}/index.html"
command -v mosquitto >/dev/null || [[ -x /usr/sbin/mosquitto ]] || die "mosquitto not installed"

rm -rf "${WORK_DIR}"
mkdir -p "${WORK_DIR}/ota" "${WORK_DIR}/logs" "${WORK_DIR}/upload"
python3 "${REPO_ROOT}/tests/otad/otadenv.py" "${WORK_DIR}/ota" --sw-version 0.1.3 >/dev/null

pids=()
cleanup() {
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

start() {
    local name="$1"; shift
    "$@" >"${WORK_DIR}/logs/${name}.log" 2>&1 &
    pids+=("$!")
}

printf 'listener %s 127.0.0.1\nallow_anonymous true\n' "${MQTT_PORT}" >"${WORK_DIR}/mosquitto.conf"
start mosquitto "$(command -v mosquitto || echo /usr/sbin/mosquitto)" -c "${WORK_DIR}/mosquitto.conf"

start settingsd "${BUILD_DIR}/src/settingsd/sensornode-settingsd" \
    -s "${WORK_DIR}/settings.sock" -S "${WORK_DIR}/settings.json"
sleep 0.3
start telemetryd "${BUILD_DIR}/src/telemetryd/sensornode-telemetryd" -f \
    -s "${WORK_DIR}/telemetry.sock" -d "${WORK_DIR}/telemetry.db" \
    --settings-socket "${WORK_DIR}/settings.sock" -m 127.0.0.1 -p "${MQTT_PORT}" -n hostnode
start otad "${BUILD_DIR}/src/otad/sensornode-otad" -f -m 127.0.0.1 -P "${MQTT_PORT}" -n hostnode \
    -r true -S "${WORK_DIR}/settings.sock" -u "${WORK_DIR}/upload" $(python3 -c "import sys; sys.path.insert(0, '${REPO_ROOT}/tests/otad'); import otadenv; print(' '.join(otadenv.otad_args('${WORK_DIR}/ota')))")
start powerd "${BUILD_DIR}/src/powerd/sensornode-powerd" -s "${WORK_DIR}/power.sock" -r true
sleep 0.5
start webd "${BUILD_DIR}/src/webd/sensornode-webd" -p "${PORT}" -w "${WEB_DIR}" -d "${WORK_DIR}/telemetry.db" \
    --telemetry-socket "${WORK_DIR}/telemetry.sock" --settings-socket "${WORK_DIR}/settings.sock" \
    --ota-socket "${WORK_DIR}/ota/ota.sock" --power-socket "${WORK_DIR}/power.sock" \
    --data-dir "${WORK_DIR}" --upload-dir "${WORK_DIR}/upload" --wpa-local "${WORK_DIR}"

ok "http://127.0.0.1:${PORT}/  (log: ${WORK_DIR}/logs)"
log "Manifest giả: mosquitto_pub -p ${MQTT_PORT} -r -t ota/latest -m '{\"version\":\"0.2.0\",\"url\":\"http://host/x-0.2.0.swu\",\"size\":47127040}'"
log "Press Ctrl+C to stop"
wait -n "${pids[@]}" || true
err "a process exited, see ${WORK_DIR}/logs"
