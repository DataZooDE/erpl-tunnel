#!/usr/bin/env bash
# quack_tunnel_shim_directory on a host whose /tmp is mounted noexec. NO MOCKS.
#
# Runs the real duckdb + mesh-enabled extension inside an unprivileged user+mount
# namespace in which /tmp is a fresh noexec tmpfs, then:
#   1. default (setting empty): the shim is extracted to /tmp and cannot be mapped
#      executable, so PRAGMA tunnel_mesh_activate fails;
#   2. quack_tunnel_shim_directory -> an exec-allowed directory: activation succeeds,
#      and the extracted file is unlinked again after loading (directory is empty).
#
# Needs Linux with unprivileged user namespaces (unshare -rm). Skips (exit 0)
# where that is not available. duckdb and the extension must not live under /tmp.
#
# Usage: test/integration/shim_directory_noexec.sh <ext.duckdb_extension> [duckdb-bin]
set -uo pipefail

EXT="${1:?path to quack_tunnel.duckdb_extension required}"
DUCKDB_BIN="${2:-${DUCKDB_BIN:-$(command -v duckdb)}}"
[[ -f "$EXT" ]] || { echo "FAIL: extension not found: $EXT"; exit 2; }
EXT="$(cd "$(dirname "$EXT")" && pwd)/$(basename "$EXT")"
DUCKDB_BIN="$(cd "$(dirname "$DUCKDB_BIN")" && pwd)/$(basename "$DUCKDB_BIN")"

if [[ "$(uname -s)" != Linux ]] || ! unshare -rm true 2>/dev/null; then
  echo "SKIP: needs Linux with unprivileged user+mount namespaces (unshare -rm)"
  exit 0
fi
case "$EXT$DUCKDB_BIN" in /tmp/*) echo "FAIL: duckdb/extension must not be under /tmp"; exit 2;; esac

# The exec-allowed shim directory lives next to the extension (a build directory,
# which we know allows exec because duckdb itself runs from one).
SHIM_DIR="$(mktemp -d "$(dirname "$EXT")/shimdir.XXXXXX")"
OUT="$(mktemp -d "$(dirname "$EXT")/shimout.XXXXXX")"
trap 'rm -rf "$SHIM_DIR" "$OUT"' EXIT
chmod 0700 "$SHIM_DIR"

# run_noexec <sql> <outfile>: run duckdb with /tmp replaced by a noexec tmpfs.
run_noexec() {
  unshare -rm sh -c '
    mount -t tmpfs -o noexec tmpfs /tmp || exit 99
    "$1" -unsigned -c "$2"' _ "$DUCKDB_BIN" "$1" > "$2" 2>&1
}

# Sanity: the namespace really gives us a noexec /tmp.
unshare -rm sh -c 'mount -t tmpfs -o noexec tmpfs /tmp && grep -E " /tmp .*noexec" /proc/self/mounts' >/dev/null \
  || { echo "FAIL: could not mount a noexec tmpfs over /tmp in a user namespace"; exit 1; }

# 1. Default: extraction to the noexec /tmp must fail to load.
run_noexec "LOAD '$EXT'; PRAGMA tunnel_mesh_activate('tailscale');" "$OUT/default.txt"
rc=$?
if [[ $rc -ne 0 ]] && grep -q "failed to load the Tailscale shim" "$OUT/default.txt"; then
  echo "PASS: default shim location on a noexec /tmp fails to load, as expected"
else
  echo "FAIL: expected activation to fail on a noexec /tmp (rc=$rc)"; cat "$OUT/default.txt"; exit 1
fi

# 2. Setting points at an exec-allowed directory: activation succeeds.
run_noexec "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$SHIM_DIR'; PRAGMA tunnel_mesh_activate('tailscale');" "$OUT/shimdir.txt"
rc=$?
if [[ $rc -eq 0 ]] && grep -q "Tailscale" "$OUT/shimdir.txt"; then
  echo "PASS: with quack_tunnel_shim_directory='$SHIM_DIR' the shim loads despite noexec /tmp"
else
  echo "FAIL: activation with quack_tunnel_shim_directory failed (rc=$rc)"; cat "$OUT/shimdir.txt"; exit 1
fi

# The extracted file must be unlinked again once it is mapped.
if [[ -z "$(ls -A "$SHIM_DIR")" ]]; then
  echo "PASS: the extracted shim was unlinked after loading"
else
  echo "FAIL: leftover files in the shim directory:"; ls -la "$SHIM_DIR"; exit 1
fi

echo "SHIM-DIRECTORY OK — a host with a noexec /tmp can redirect the mesh shim."
