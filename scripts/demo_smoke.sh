#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${1:-$ROOT_DIR/build/release}"

if [[ ! -x "$BUILD_DIR/connectx_server" || ! -x "$BUILD_DIR/connectx_cli" ]]; then
  echo "Binaries not found in $BUILD_DIR. Build first with: cmake --preset release && cmake --build --preset release"
  exit 1
fi

WORK_DIR="$(mktemp -d)"
cleanup() {
  if [[ -n "${SRV_PID:-}" ]] && kill -0 "$SRV_PID" 2>/dev/null; then
    kill -TERM "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
  fi
  rm -rf "$WORK_DIR"
}
trap cleanup EXIT

"$ROOT_DIR/scripts/gen_certs.sh" "$WORK_DIR/certs"
DB_PATH="$WORK_DIR/connectx.db"
SRV_LOG="$WORK_DIR/server.log"

"$BUILD_DIR/connectx_server" \
  --host 127.0.0.1 \
  --port 0 \
  --db "$DB_PATH" \
  --cert "$WORK_DIR/certs/server.crt" \
  --key "$WORK_DIR/certs/server.key" >"$SRV_LOG" 2>&1 &
SRV_PID=$!

PORT=""
for _ in $(seq 1 50); do
  if grep -q "CONNECTX_SERVER_LISTENING" "$SRV_LOG" 2>/dev/null; then
    PORT="$(grep "CONNECTX_SERVER_LISTENING" "$SRV_LOG" | head -n1 | awk -F: '{print $NF}')"
    break
  fi
  sleep 0.1
done

if [[ -z "$PORT" ]]; then
  echo "Server failed to bind. Log:"
  cat "$SRV_LOG"
  exit 1
fi

echo "Server listening on 127.0.0.1:$PORT"

# Register Raj, Rahul, Sneha via real CLI process
"$BUILD_DIR/connectx_cli" --host 127.0.0.1 --port "$PORT" --ca "$WORK_DIR/certs/ca.crt" --hostname localhost <<'EOF' >"$WORK_DIR/reg.out" 2>&1
/register Raj
RajPass123
/register Rahul
RahulPass123
/register Sneha
SnehaPass123
/quit
EOF

grep -q "Registered Raj" "$WORK_DIR/reg.out"
grep -q "Registered Rahul" "$WORK_DIR/reg.out"
grep -q "Registered Sneha" "$WORK_DIR/reg.out"
echo "CLI registration verified for Raj, Rahul, Sneha."

# Raj logs in, sends DM to offline Rahul, creates group 'team', posts message
"$BUILD_DIR/connectx_cli" --host 127.0.0.1 --port "$PORT" --ca "$WORK_DIR/certs/ca.crt" --hostname localhost <<'EOF' >"$WORK_DIR/raj.out" 2>&1
/login Raj
RajPass123
/msg Rahul Hello Rahul while offline!
/group create team
/g team Group msg before Sneha joins
/metrics
/quit
EOF

grep -q "Signed in as Raj" "$WORK_DIR/raj.out"
grep -q "STORED" "$WORK_DIR/raj.out"
echo "CLI Raj messaging & metrics verified."

# Clean server restart on same SQLite DB
kill -TERM "$SRV_PID"
wait "$SRV_PID"
SRV_PID=""

"$BUILD_DIR/connectx_server" \
  --host 127.0.0.1 \
  --port 0 \
  --db "$DB_PATH" \
  --cert "$WORK_DIR/certs/server.crt" \
  --key "$WORK_DIR/certs/server.key" >"$SRV_LOG" 2>&1 &
SRV_PID=$!

PORT2=""
for _ in $(seq 1 50); do
  if grep -q "CONNECTX_SERVER_LISTENING" "$SRV_LOG" 2>/dev/null; then
    PORT2="$(grep "CONNECTX_SERVER_LISTENING" "$SRV_LOG" | head -n1 | awk -F: '{print $NF}')"
    break
  fi
  sleep 0.1
done

# Rahul signs in after restart, receives replayed offline DM, Sneha rejected on team history
"$BUILD_DIR/connectx_cli" --host 127.0.0.1 --port "$PORT2" --ca "$WORK_DIR/certs/ca.crt" --hostname localhost <<'EOF' >"$WORK_DIR/rahul.out" 2>&1
/login Rahul
RahulPass123
/read private Raj
/quit
EOF

"$BUILD_DIR/connectx_cli" --host 127.0.0.1 --port "$PORT2" --ca "$WORK_DIR/certs/ca.crt" --hostname localhost <<'EOF' >"$WORK_DIR/sneha.out" 2>&1
/login Sneha
SnehaPass123
/history group team
/quit
EOF

grep -q "Hello Rahul while offline!" "$WORK_DIR/rahul.out"
grep -q "FORBIDDEN" "$WORK_DIR/sneha.out"
echo "CLI end-to-end smoke test PASSED across server restart!"
