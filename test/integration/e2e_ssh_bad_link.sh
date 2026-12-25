#!/usr/bin/env bash
# SSH tunnels on a bad link — NO MOCKS. A slow proxy stands between DuckDB and the
# bastion; an export and an import are chained, so each byte crosses both:
#
#   client -> tunnel_import -> bastion:$REMOTE_PORT -> tunnel_export -> service
#
#   1. Many connections on a link that is always full, with key exchanges (RekeyLimit in
#      sshd_config): every one finishes, with the right data.
#   2. Clients that hang up in the middle of a download leave nothing behind.
#   3. status says why the last connection failed, and stops when one works again.
#   4. When the link breaks, both tunnels are healthy = false.
#
# Usage:
#   make test_up
#   test/integration/e2e_ssh_bad_link.sh [path-to-quack_tunnel.duckdb_extension]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EXT="${1:-$(ls "$REPO_ROOT"/build/release/repository/*/*/quack_tunnel.duckdb_extension 2>/dev/null | head -1)}"
[[ -f "$EXT" ]] || { echo "FAIL: extension not found: $EXT" >&2; exit 2; }
export EXT DUCKDB_BIN="${DUCKDB_BIN:-$(command -v duckdb || echo "$REPO_ROOT/build/release/duckdb")}"

exec python3 -u - <<'PY'
import os, socket, subprocess, sys, threading, time

env = os.environ.get
BASTION = (env("ERPL_SSH_HOST", "127.0.0.1"), int(env("ERPL_SSH_PORT", "2222")))
REMOTE_PORT = int(env("REMOTE_PORT", "18085"))
RATE = 3e6  # bytes/s from DuckDB to the bastion
SIZE = 1_000_000

def start(target, *args):
    threading.Thread(target=target, args=args, daemon=True).start()

def serve(handler):
    server = socket.create_server(("127.0.0.1", 0), backlog=100)
    def loop():
        while True:
            start(handler, server.accept()[0])
    start(loop)
    return server.getsockname()[1]

serving = set()
def service(conn):  # b"D": send SIZE bytes; b"F": send for ever; b"E": echo
    serving.add(conn)
    try:
        what = conn.recv(1)
        if what == b"D":
            conn.sendall(b"y" * SIZE)
        while what == b"F":
            conn.sendall(b"y" * 65536)
        while what == b"E" and (data := conn.recv(65536)):
            conn.sendall(data)
    except OSError:
        pass
    conn.close()
    serving.discard(conn)

links = []
def slow_link(conn):
    server = socket.create_connection(BASTION)
    links.extend((conn, server))
    def copy(source, target, rate):
        try:
            while data := source.recv(16384):
                target.sendall(data)
                time.sleep(len(data) / rate)
        except OSError:
            pass
    start(copy, server, conn, float("inf"))
    copy(conn, server, RATE)

duckdb = subprocess.Popen([env("DUCKDB_BIN"), "-unsigned", "-noheader", "-list"], text=True, bufsize=1,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
start(lambda: (time.sleep(150), duckdb.kill()))  # nothing here may take that long
def sql(query):
    duckdb.stdin.write(query + "\nSELECT 'DO' || 'NE';\n")
    lines = []
    for line in duckdb.stdout:
        if line.strip() == "DONE":
            return lines
        lines.append(line.strip())
    sys.exit("FAIL: DuckDB ended: " + "\n".join(lines))

failed = False
def check(ok, what, detail=""):
    global failed
    failed = failed or not ok
    print(f"PASS: {what}" if ok else f"FAIL: {what}: {detail}")

def wait_for(condition, seconds=10):
    deadline = time.time() + seconds
    while not condition() and time.time() < deadline:
        time.sleep(0.1)
    return condition()

service_port = serve(service)
out = sql(f"""LOAD '{env("EXT")}';
CREATE SECRET bastion (TYPE ssh_tunnel, ssh_host '127.0.0.1', ssh_port {serve(slow_link)},
    ssh_user '{env("ERPL_SSH_USER", "root")}', password '{env("ERPL_SSH_PASSWORD", "testpass")}');
PRAGMA tunnel_export(secret='bastion', local_port={service_port}, remote_port={REMOTE_PORT}, timeout=30);
PRAGMA tunnel_import(secret='bastion', remote_host='127.0.0.1', remote_port={REMOTE_PORT}, timeout=30);
PRAGMA tunnel_import(secret='bastion', remote_host='127.0.0.1', remote_port=1, timeout=30);""")
def tunnels(where="true"):
    return sql(f"SELECT tunnel_id, local_port, healthy, status FROM tunnels() WHERE {where} ORDER BY tunnel_id;")
if len(tunnels()) != 3:
    sys.exit("FAIL: the tunnels did not open: " + "\n".join(out))
port = int(tunnels("tunnel_id = 2")[0].split("|")[1])

def connect(request):
    conn = socket.create_connection(("127.0.0.1", port), 10)
    conn.settimeout(20)
    conn.sendall(request)
    return conn

# 1. A full link. Echo streams keep both directions busy.
results = []
def transfer(kind):
    got = 0
    try:
        conn = connect(kind)
        if kind == b"E":
            start(lambda: (conn.sendall(b"y" * SIZE), conn.shutdown(socket.SHUT_WR)))
        while data := conn.recv(65536):
            got += len(data) if data.strip(b"y") == b"" else 0
    except OSError:
        pass
    results.append(got)
def client(kind):
    for _ in range(2):
        transfer(kind)
clients = [threading.Thread(target=client, args=(kind,), daemon=True) for kind in [b"D"] * 8 + [b"E"] * 4]
for thread in clients:
    thread.start()
for thread in clients:
    thread.join()
check(results == [SIZE] * len(results), f"{len(results)} transfers on a full link",
      f"{sum(got != SIZE for got in results)} of {len(results)} stopped early: {sorted(results)}")

# 2. Clients that hang up.
for _ in range(5):
    try:
        conn = connect(b"F")
        conn.recv(65536)
        conn.close()
    except OSError as error:
        check(False, "a new connection after the load", error)
        break
check(wait_for(lambda: not serving), "clients that hang up leave no connection behind", f"{len(serving)} left")

# 3. The error of the last connection. tunnel_import itself makes the first one.
check(wait_for(lambda: tunnels("tunnel_id = 3 AND healthy AND status LIKE '%connection failed: 127.0.0.1:1: %'")),
      "status says why the last connection failed", tunnels())
check(len(tunnels("healthy AND status NOT LIKE '%failed%'")) == 2, "... and only there", tunnels())

# 4. The link breaks.
for link in links:
    link.shutdown(socket.SHUT_RDWR)
check(wait_for(lambda: len(tunnels("NOT healthy AND status LIKE '%connection to 127.0.0.1 was lost%'")) == 3),
      "tunnels() reports a broken link", tunnels())

duckdb.stdin.close()
check(wait_for(lambda: duckdb.poll() is not None), "DuckDB exits at once", "still running")
duckdb.kill()
if not failed:
    print("E2E OK — SSH tunnels on a bad link")
sys.exit(failed)
PY
