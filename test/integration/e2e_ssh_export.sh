#!/usr/bin/env bash
# Real end-to-end export test — NO MOCKS. The mirror image of
# e2e_http_over_tunnel.sh: instead of pulling a remote service to a local port,
# it publishes a LOCAL service onto the SSH server and fetches it from there.
#
#   host: python http_server.py on $LOCAL_PORT
#     -> PRAGMA tunnel_export(secret='bastion', local_port=$LOCAL_PORT, remote_port=$REMOTE_PORT)
#        -> sshd binds $REMOTE_PORT inside the container
#           -> curl (run INSIDE the container) hits 127.0.0.1:$REMOTE_PORT
#
# The curl runs inside the bastion, so a pass means bytes traversed
# forwarded-tcpip channels in the direction only an export can produce. M0
# (ssh_export_matrix.sh) established that every GatewayPorts x bind-address
# combination routes, so this uses the default bind (remote_host omitted).
#
# Usage:
#   make test_up
#   test/integration/e2e_ssh_export.sh [path-to-quack_tunnel.duckdb_extension]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EXT="${1:-$(ls "$REPO_ROOT"/build/release/repository/*/*/quack_tunnel.duckdb_extension 2>/dev/null | head -1)}"
DUCKDB_BIN="${DUCKDB_BIN:-$(command -v duckdb || echo "$REPO_ROOT/build/release/duckdb")}"
SSH_HOST="${ERPL_SSH_HOST:-127.0.0.1}"
SSH_PORT="${ERPL_SSH_PORT:-2222}"
SSH_USER="${ERPL_SSH_USER:-root}"
SSH_PASSWORD="${ERPL_SSH_PASSWORD:-testpass}"
LOCAL_PORT="${LOCAL_PORT:-9081}"
REMOTE_PORT="${REMOTE_PORT:-18081}"
# A second export, of a service that replies only once its client is done sending.
LATE_PORT=$((LOCAL_PORT + 1))
WILDCARD_PORT=$((REMOTE_PORT + 1))
# The compose service name of the sshd container we exec curl inside.
SSH_CONTAINER="${SSH_CONTAINER:-}"

if [[ ! -f "$EXT" ]]; then echo "FAIL: extension not found: $EXT" >&2; exit 2; fi

# Resolve the sshd container. Hardcoding a name breaks whenever compose changes
# its project prefix, so find it by the published SSH port instead.
if [[ -z "$SSH_CONTAINER" ]]; then
  SSH_CONTAINER="$(docker ps --filter "publish=$SSH_PORT" --format '{{.Names}}' | head -1)"
fi
if [[ -z "$SSH_CONTAINER" ]]; then
  echo "FAIL: no running container publishes port $SSH_PORT — run 'make test_up' first" >&2
  exit 2
fi

# The bastion image ships without curl (an M0 lesson: its absence made every
# case look like a routing failure, rc=127 read as 'no route'). Verify a fetch
# tool exists BEFORE the test, so a missing tool fails loudly as setup, never
# silently as "the export did not work".
FETCH=""
if docker exec "$SSH_CONTAINER" sh -c 'command -v curl' >/dev/null 2>&1; then
  FETCH="curl -s --max-time 5"
elif docker exec "$SSH_CONTAINER" sh -c 'command -v wget' >/dev/null 2>&1; then
  FETCH="wget -q -O - -T 5"
else
  echo "FAIL: neither curl nor wget inside $SSH_CONTAINER — cannot verify the export" >&2
  exit 2
fi

PIPE="$(mktemp -u)"; mkfifo "$PIPE"
OUT="$(mktemp)"
DUCK_PID=""; HTTP_PID=""; LATE_PID=""
cleanup() {
  [[ -n "$DUCK_PID" ]] && kill -9 "$DUCK_PID" 2>/dev/null || true
  [[ -n "$HTTP_PID" ]] && kill -9 "$HTTP_PID" 2>/dev/null || true
  [[ -n "$LATE_PID" ]] && kill -9 "$LATE_PID" 2>/dev/null || true
  exec 9>&- 2>/dev/null || true
  rm -f "$PIPE" "$OUT"
}
trap cleanup EXIT

# The local service to publish — the same server the import test consumes.
python3 "$REPO_ROOT/test/integration/http_server.py" "$LOCAL_PORT" >/dev/null 2>&1 &
HTTP_PID=$!
python3 - "$LATE_PORT" <<'PY' &
import socket, sys, time
server = socket.create_server(("127.0.0.1", int(sys.argv[1])))
while True:
    conn, _ = server.accept()
    request = b"".join(iter(lambda: conn.recv(4096), b""))
    time.sleep(0.3)
    if request:  # not the probe of tunnel_export
        conn.sendall(b"reply to " + request)
    conn.close()
PY
LATE_PID=$!
for _ in $(seq 1 20); do
  curl -s --max-time 1 "http://127.0.0.1:$LOCAL_PORT/" >/dev/null 2>&1 && break
  sleep 0.5
done
curl -s --max-time 2 "http://127.0.0.1:$LOCAL_PORT/" >/dev/null || {
  echo "FAIL: local http server never came up on $LOCAL_PORT"; exit 1; }

exec 9<>"$PIPE"
"$DUCKDB_BIN" -unsigned < "$PIPE" > "$OUT" 2>&1 &
DUCK_PID=$!

cat >&9 <<SQL
LOAD '$EXT';
CREATE SECRET bastion (TYPE ssh_tunnel, ssh_host '$SSH_HOST', ssh_port '$SSH_PORT',
    ssh_user '$SSH_USER', password '$SSH_PASSWORD', auth_method 'password');
PRAGMA tunnel_export(secret='bastion', local_port='$LOCAL_PORT', remote_port='$REMOTE_PORT', timeout='30');
PRAGMA tunnel_export(secret='bastion', local_port='$LATE_PORT', remote_port='$WILDCARD_PORT',
    remote_host='0.0.0.0', timeout='30');
PRAGMA tunnel_export(secret='bastion', local_port='$LOCAL_PORT', remote_port='$WILDCARD_PORT', timeout='30');
SELECT 'EXPORT_READY' AS marker;
SQL

# Wait at least as long as the export may legitimately take to come up. The pragma above is given
# timeout='30', so a 10 s loop could report failure while the call was still inside its own budget.
# A debug build starting on a cold CI runner can print nothing for well over 10 s, which is the likely
# cause of the flake seen on release tags. 40 s = the 30 s budget plus slack; a real hang still fails.
READY_WAIT_SECONDS=40
for _ in $(seq 1 $((READY_WAIT_SECONDS * 2))); do
  grep -q EXPORT_READY "$OUT" 2>/dev/null && break
  sleep 0.5
done
grep -q EXPORT_READY "$OUT" || { echo "FAIL: export did not become ready"; cat "$OUT"; exit 1; }

fail=0

# Without remote_host the export must listen on the server's loopback only, also when
# sshd lets the client choose (GatewayPorts clientspecified); with it, where it says.
listen_addr() { # the IPv4 address(es) sshd listens on for port $1, as /proc/net/tcp writes them
  docker exec "$SSH_CONTAINER" cat /proc/net/tcp |
    awk -v port="$(printf ':%04X' "$1")" '$4 == "0A" && substr($2, 9) == port { print substr($2, 1, 8) }'
}
if [[ "$(listen_addr "$REMOTE_PORT")" == "0100007F" ]]; then
  echo "PASS: without remote_host the export listens on the server's 127.0.0.1 only"
else
  echo "FAIL: export without remote_host listens on '$(listen_addr "$REMOTE_PORT")', not on 127.0.0.1"; fail=1
fi
if [[ "$(listen_addr "$WILDCARD_PORT")" == "00000000" ]]; then
  echo "PASS: remote_host='0.0.0.0' listens on all interfaces"
else
  echo "FAIL: remote_host='0.0.0.0' listens on '$(listen_addr "$WILDCARD_PORT")'"; fail=1
fi

# The third export wants a port that is taken on 127.0.0.1. It must not settle for ::1, or
# clients of 127.0.0.1 reach the other service.
if grep -q "refused to bind remote port $WILDCARD_PORT" "$OUT"; then
  echo "PASS: an export to a port that is taken on 127.0.0.1 fails"
else
  echo "FAIL: an export to a port that is taken on 127.0.0.1 opened"; cat "$OUT"; fail=1
fi

root_resp="$(docker exec "$SSH_CONTAINER" sh -c "$FETCH http://127.0.0.1:$REMOTE_PORT/" 2>/dev/null || true)"
if [[ "$root_resp" == "Hello from service" ]]; then
  echo "PASS: bastion fetched the exported service: '$root_resp'"
else
  echo "FAIL: unexpected response from the exported service: '$root_resp'"; fail=1
fi

csv_first="$(docker exec "$SSH_CONTAINER" sh -c "$FETCH http://127.0.0.1:$REMOTE_PORT/data.csv" 2>/dev/null | sed -n '2p' || true)"
if [[ "$csv_first" == "1,Alice,New York,30" ]]; then
  echo "PASS: CSV payload over the export, first row: '$csv_first'"
else
  echo "FAIL: unexpected CSV first row over the export: '$csv_first'"; fail=1
fi

# A second request must also work: it opens a NEW forwarded-tcpip channel, so
# this is what catches an accept loop that only ever serves one connection.
second="$(docker exec "$SSH_CONTAINER" sh -c "$FETCH http://127.0.0.1:$REMOTE_PORT/" 2>/dev/null || true)"
if [[ "$second" == "Hello from service" ]]; then
  echo "PASS: second connection also served (accept loop is not one-shot)"
else
  echo "FAIL: second connection failed: '$second'"; fail=1
fi

# A client that shuts down its sending side after the request still gets the reply.
half="$(docker exec "$SSH_CONTAINER" python3 -c "
import socket
s = socket.create_connection(('127.0.0.1', $WILDCARD_PORT), 5)
s.sendall(b'request')
s.shutdown(socket.SHUT_WR)
print(b''.join(iter(lambda: s.recv(4096), b'')).decode())" 2>/dev/null || true)"
if [[ "$half" == "reply to request" ]]; then
  echo "PASS: a client that is done sending gets the reply"
else
  echo "FAIL: a client that is done sending got: '$half'"; fail=1
fi

# The export must survive teardown cleanly — tunnels() should still list it, and
# closing must not hang (the join-before-free ordering in SshExporter::Close).
cat >&9 <<'SQL'
SELECT 'DIRECTION=' || direction AS d FROM tunnels() WHERE direction = 'export';
SQL
sleep 2
if grep -q "DIRECTION=export" "$OUT"; then
  echo "PASS: tunnels() reports the export"
else
  echo "FAIL: tunnels() did not report the export"; cat "$OUT"; fail=1
fi

if [[ $fail -eq 0 ]]; then echo "E2E OK — real HTTP payload served FROM DuckDB over an SSH remote-forward"; fi
exit $fail
