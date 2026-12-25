#!/usr/bin/env bash
# An SSH "server" that does not speak SSH — NO MOCKS, plain local TCP listeners.
#
#   1. A listener that accepts and stays silent: tunnel_import and tunnel_export must
#      fail within their timeout instead of blocking for ever.
#   2. A listener that answers garbage: the handshake fails, and the socket must be
#      closed ONCE. A second close() can hit a descriptor another thread opened in
#      between, e.g. a database file. An LD_PRELOAD counts close() calls that fail
#      with EBADF (Linux only).
#
# Needs neither docker nor a bastion.
#
# Usage: test/integration/e2e_ssh_unresponsive.sh [path-to-quack_tunnel.duckdb_extension]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EXT="${1:-$(ls "$REPO_ROOT"/build/release/repository/*/*/quack_tunnel.duckdb_extension 2>/dev/null | head -1)}"
DUCKDB_BIN="${DUCKDB_BIN:-$(command -v duckdb || echo "$REPO_ROOT/build/release/duckdb")}"
[[ -f "$EXT" ]] || { echo "FAIL: extension not found: $EXT" >&2; exit 2; }

DIR="$(mktemp -d)"
SERVER_PID=""
cleanup() {
  [[ -n "$SERVER_PID" ]] && kill "$SERVER_PID" 2>/dev/null || true
  rm -rf "$DIR"
}
trap cleanup EXIT

python3 -u - > "$DIR/ports" <<'PY' &
import socket, threading, time
def serve(answer):
    s = socket.create_server(("127.0.0.1", 0))
    def loop():
        keep = []
        while True:
            c, _ = s.accept()
            keep.append(c)
            if answer:
                c.sendall(answer)
                c.shutdown(socket.SHUT_WR)
    threading.Thread(target=loop, daemon=True).start()
    return s.getsockname()[1]
print(serve(b""), serve(b"HTTP/1.0 400 Bad Request\r\n\r\n"))
time.sleep(300)
PY
SERVER_PID=$!
for _ in $(seq 1 50); do [[ -s "$DIR/ports" ]] && break; sleep 0.1; done
read -r SILENT GARBAGE < "$DIR/ports"

run() { # $1 = port of the "SSH server", $2 = the pragma; prints the output, fails if it takes over 20 s
  # verify_asan_link_order: a debug DuckDB has ASan and refuses other preloads without it.
  env -u AI_AGENT ${PRELOAD:+LD_PRELOAD="$PRELOAD" ASAN_OPTIONS=verify_asan_link_order=0} timeout 20 "$DUCKDB_BIN" -unsigned -c "LOAD '$EXT';
CREATE SECRET s (TYPE ssh_tunnel, host '127.0.0.1', port $1, user 'u', password 'p');
PRAGMA $2;" 2>&1
}

fail=0
for pragma in "tunnel_import(secret='s', remote_host='h', remote_port=80, timeout=2)" \
              "tunnel_export(secret='s', local_port=$SILENT, timeout=2)"; do
  rc=0; out="$(run "$SILENT" "$pragma")" || rc=$?
  if [[ $rc -ne 124 ]] && grep -q "SSH handshake" <<<"$out"; then
    echo "PASS: ${pragma%%(*} gives up on a silent server"
  else
    echo "FAIL: ${pragma%%(*} on a silent server: rc=$rc (124 = still blocked after 20 s): $out"; fail=1
  fi
done

if [[ "$(uname)" == Linux ]]; then
  cat > "$DIR/ebadf.c" <<'C'
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>
int close(int fd) {
    int rc = (int)syscall(SYS_close, fd);
    if (rc != 0 && errno == EBADF) {
        dprintf(2, "CLOSE_EBADF fd=%d\n", fd);
        errno = EBADF;
    }
    return rc;
}
C
  cc -shared -fPIC -o "$DIR/ebadf.so" "$DIR/ebadf.c"
  out="$(PRELOAD="$DIR/ebadf.so" run "$GARBAGE" "tunnel_import(secret='s', remote_host='h', remote_port=80, timeout=5)")" || true
  if grep -q "SSH handshake" <<<"$out" && ! grep -q CLOSE_EBADF <<<"$out"; then
    echo "PASS: a failed handshake closes its socket once"
  else
    echo "FAIL: a failed handshake: $out"; fail=1
  fi
fi

if [[ $fail -eq 0 ]]; then echo "E2E OK — unresponsive SSH servers"; fi
exit $fail
