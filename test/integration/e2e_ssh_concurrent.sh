#!/usr/bin/env bash
# Concurrent multi-stream SSH forwarding stress test + local_port=0 / omitted
# ephemeral port allocation E2E test — NO MOCKS.
#
# Opens ONE SSH tunnel via PRAGMA tunnel_import(local_port=0) to the Docker
# sshd bastion -> http-service:8000, reads back the OS-assigned local_port and
# healthy=true from tunnels(), then fires 6 simultaneous HTTP requests through
# that single LIBSSH2_SESSION* to prove the session lock's thread-safety and zero
# data races/corruption. Also verifies omitted local_port works end-to-end.
#
# Usage:
#   make test_up
#   test/integration/e2e_ssh_concurrent.sh [path-to-quack_tunnel.duckdb_extension]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EXT="${1:-$(ls "$REPO_ROOT"/build/release/repository/*/*/quack_tunnel.duckdb_extension 2>/dev/null | head -1)}"
DUCKDB_BIN="${DUCKDB_BIN:-$(command -v duckdb || echo "$REPO_ROOT/build/release/duckdb")}"
SSH_HOST="${ERPL_SSH_HOST:-127.0.0.1}"
SSH_PORT="${ERPL_SSH_PORT:-2222}"
SSH_USER="${ERPL_SSH_USER:-root}"
SSH_PASSWORD="${ERPL_SSH_PASSWORD:-testpass}"

if [[ ! -f "$EXT" ]]; then echo "FAIL: extension not found: $EXT" >&2; exit 2; fi

PIPE="$(mktemp -u)"; mkfifo "$PIPE"
OUT="$(mktemp)"
TMPDIR_CURL="$(mktemp -d)"
DUCK_PID=""
cleanup() {
  [[ -n "$DUCK_PID" ]] && kill -9 "$DUCK_PID" 2>/dev/null || true
  exec 9>&- 2>/dev/null || true
  rm -rf "$PIPE" "$OUT" "$TMPDIR_CURL"
}
trap cleanup EXIT

exec 9<>"$PIPE"
"$DUCKDB_BIN" -unsigned -noheader -list < "$PIPE" > "$OUT" 2>&1 &
DUCK_PID=$!

cat >&9 <<SQL
LOAD '$EXT';
CREATE SECRET bastion (TYPE ssh_tunnel, ssh_host '$SSH_HOST', ssh_port '$SSH_PORT',
    ssh_user '$SSH_USER', password '$SSH_PASSWORD', auth_method 'password');
PRAGMA tunnel_import(secret='bastion', remote_host='http-service', remote_port=8000,
    local_port=0, timeout=30);
SELECT 'PORT1=' || local_port || '|HEALTHY=' || healthy || '|BIND=' || bind_addr
FROM tunnels() ORDER BY tunnel_id LIMIT 1;
PRAGMA tunnel_import(secret='bastion', remote_host='http-service', remote_port=8000,
    timeout=30);
SELECT 'PORT2=' || local_port || '|HEALTHY=' || healthy || '|BIND=' || bind_addr
FROM tunnels() ORDER BY tunnel_id DESC LIMIT 1;
SELECT 'TUNNELS_READY';
SQL

READY_WAIT_SECONDS=40
for _ in $(seq 1 $((READY_WAIT_SECONDS * 2))); do
  grep -q TUNNELS_READY "$OUT" 2>/dev/null && break
  sleep 0.5
done
grep -q TUNNELS_READY "$OUT" || { echo "FAIL: tunnels did not become ready"; cat "$OUT"; exit 1; }

LINE1="$(grep '^PORT1=' "$OUT" | head -1)"
LINE2="$(grep '^PORT2=' "$OUT" | head -1)"
PORT1="$(echo "$LINE1" | sed -E 's/^PORT1=([0-9]+)\|.*$/\1/')"
HEALTHY1="$(echo "$LINE1" | sed -E 's/^.*\|HEALTHY=([^|]+)\|.*$/\1/')"
BIND1="$(echo "$LINE1" | sed -E 's/^.*\|BIND=(.*)$/\1/')"
PORT2="$(echo "$LINE2" | sed -E 's/^PORT2=([0-9]+)\|.*$/\1/')"
HEALTHY2="$(echo "$LINE2" | sed -E 's/^.*\|HEALTHY=([^|]+)\|.*$/\1/')"
BIND2="$(echo "$LINE2" | sed -E 's/^.*\|BIND=(.*)$/\1/')"

fail=0
if [[ "$PORT1" =~ ^[0-9]+$ ]] && (( PORT1 > 0 )) && [[ "$HEALTHY1" == "true" ]] && [[ "$BIND1" == "127.0.0.1" ]]; then
  echo "PASS: local_port=0 bound $BIND1:$PORT1 healthy=$HEALTHY1"
else
  echo "FAIL: local_port=0 row invalid: '$LINE1'"; cat "$OUT"; fail=1
fi

if [[ "$PORT2" =~ ^[0-9]+$ ]] && (( PORT2 > 0 )) && (( PORT2 != PORT1 )) && [[ "$HEALTHY2" == "true" ]] && [[ "$BIND2" == "127.0.0.1" ]]; then
  echo "PASS: omitted local_port bound distinct $BIND2:$PORT2 healthy=$HEALTHY2"
else
  echo "FAIL: omitted local_port row invalid: '$LINE2' (port1=$PORT1)"; cat "$OUT"; fail=1
fi

[[ $fail -eq 0 ]] || exit 1

# Fetch a sequential baseline for /data.csv to compare every concurrent response against.
EXPECTED_CSV="$TMPDIR_CURL/expected.csv"
curl -sf --max-time 10 "http://127.0.0.1:$PORT1/data.csv" -o "$EXPECTED_CSV" || {
  echo "FAIL: baseline CSV fetch failed on port $PORT1"; exit 1;
}

# Fire 6 concurrent HTTP streams over ONE SSH tunnel (PORT1).
pids=()
for i in 1 2 3 4 5 6; do
  if (( i % 2 == 1 )); then
    (curl -sf --max-time 15 "http://127.0.0.1:$PORT1/" -o "$TMPDIR_CURL/resp_$i" 2>"$TMPDIR_CURL/err_$i") &
  else
    (curl -sf --max-time 15 "http://127.0.0.1:$PORT1/data.csv" -o "$TMPDIR_CURL/resp_$i" 2>"$TMPDIR_CURL/err_$i") &
  fi
  pids+=($!)
done

for i in 1 2 3 4 5 6; do
  idx=$((i - 1))
  if ! wait "${pids[$idx]}"; then
    echo "FAIL: concurrent stream $i failed: $(cat "$TMPDIR_CURL/err_$i" 2>/dev/null)"
    fail=1
    continue
  fi
  if (( i % 2 == 1 )); then
    body="$(cat "$TMPDIR_CURL/resp_$i")"
    if [[ "$body" == "Hello from service" ]]; then
      echo "PASS: concurrent stream $i (/) OK"
    else
      echo "FAIL: concurrent stream $i (/) corrupted: '$body'"; fail=1
    fi
  else
    if cmp -s "$EXPECTED_CSV" "$TMPDIR_CURL/resp_$i"; then
      echo "PASS: concurrent stream $i (/data.csv) matches baseline byte-for-byte"
    else
      echo "FAIL: concurrent stream $i (/data.csv) corrupted"; fail=1
    fi
  fi
done

# Also verify the second (omitted local_port) tunnel forwards real traffic.
body2="$(curl -sf --max-time 10 "http://127.0.0.1:$PORT2/" || true)"
if [[ "$body2" == "Hello from service" ]]; then
  echo "PASS: omitted local_port tunnel ($PORT2) forwarded HTTP response"
else
  echo "FAIL: omitted local_port tunnel ($PORT2) unexpected response: '$body2'"; fail=1
fi

if [[ $fail -eq 0 ]]; then
  echo "E2E CONCURRENT SSH OK — 6 simultaneous streams + local_port=0 + omitted local_port"
fi
exit $fail
