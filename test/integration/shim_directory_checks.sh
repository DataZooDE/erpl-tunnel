#!/usr/bin/env bash
# quack_tunnel_shim_directory: how the value reaches the loader, and which
# directories the shim may be loaded from. NO MOCKS: the real duckdb + mesh-enabled
# extension, real directories with real permissions.
#
#   1. the value given when the session starts (duckdb -cmd) is the one used;
#   2. a relative path is rejected when it is set, quoting the value;
#   3. (Unix) a group/other-writable directory without the sticky bit is refused,
#      naming it, and nothing is latched, so a fixed setting then works;
#   4. (Unix) a sticky world-writable directory (like /tmp) is accepted;
#   5. (Unix) a symlink as the directory is refused, not followed;
#   6. a private directory works and is left empty (the shim is unlinked after load).
#
# Usage: test/integration/shim_directory_checks.sh <ext.duckdb_extension> [duckdb-bin]
set -uo pipefail

EXT="${1:?path to quack_tunnel.duckdb_extension required}"
DUCKDB_BIN="${2:-${DUCKDB_BIN:-$(command -v duckdb)}}"
[[ -f "$EXT" ]] || { echo "FAIL: extension not found: $EXT"; exit 2; }
EXT="$(cd "$(dirname "$EXT")" && pwd)/$(basename "$EXT")"

WORK="$(mktemp -d "$(dirname "$EXT")/shimchk.XXXXXX")"
trap 'chmod -R u+rwx "$WORK" 2>/dev/null; rm -rf "$WORK"' EXIT
fail=0
pass() { echo "PASS: $*"; }
bad() { echo "FAIL: $*"; fail=$((fail + 1)); }

# run <outfile> <sql> [duckdb args...]: one fresh process per case (the mesh latch
# is process-wide). SQL goes through stdin, so a failing statement does not stop
# the ones after it; the exit code is non-zero if any statement failed.
run() {
  local out="$1" sql="$2"; shift 2
  printf '%s\n' "$sql" | "$DUCKDB_BIN" -unsigned "$@" > "$out" 2>&1
}

# 1. The value set when the session starts is honoured (a missing directory makes
#    activation fail, naming exactly that directory).
run "$WORK/1.txt" "PRAGMA tunnel_mesh_activate('tailscale');" \
    -cmd "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$WORK/missing';"
rc=$?
if [[ $rc -ne 0 ]] && grep -q "mesh shim directory '$WORK/missing'" "$WORK/1.txt"; then
  pass "a directory set via duckdb -cmd is the one activation uses"
else
  bad "duckdb -cmd value not honoured (rc=$rc)"; cat "$WORK/1.txt"
fi

# 2. Relative paths are rejected at SET, quoting the value.
run "$WORK/2.txt" "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = 'rel/shims';"
rc=$?
if [[ $rc -ne 0 ]] && grep -q "must be an absolute path (got 'rel/shims')" "$WORK/2.txt"; then
  pass "a relative path is rejected, quoting the value"
else
  bad "relative path not rejected (rc=$rc)"; cat "$WORK/2.txt"
fi

PRIV="$WORK/private"; mkdir "$PRIV"; chmod 0700 "$PRIV"

if [[ "$(uname -s)" != MINGW* && "$(uname -s)" != CYGWIN* ]]; then
  # 3. Group/other-writable without sticky: refused, naming the directory; nothing
  #    latched, so the same process can then activate from a private directory.
  for mode in 0777 0770; do
    OPEN="$WORK/open$mode"; mkdir "$OPEN"; chmod "$mode" "$OPEN"
    run "$WORK/3.txt" "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$OPEN';
PRAGMA tunnel_mesh_activate('tailscale');
SET GLOBAL quack_tunnel_shim_directory = '$PRIV';
PRAGMA tunnel_mesh_activate('tailscale');"
    if grep -q "mesh shim directory '$OPEN'" "$WORK/3.txt" && grep -q "writable" "$WORK/3.txt" \
       && grep -q "Tailscale" "$WORK/3.txt" && [[ -z "$(ls -A "$OPEN")" ]]; then
      pass "a $mode directory is refused, naming it; a private one then works in the same process"
    else
      bad "a $mode shim directory was not refused as expected"; cat "$WORK/3.txt"
    fi
  done

  # 4. Sticky world-writable (the /tmp model) is fine.
  STICKY="$WORK/sticky"; mkdir "$STICKY"; chmod 1777 "$STICKY"
  run "$WORK/4.txt" "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$STICKY';
PRAGMA tunnel_mesh_activate('tailscale');"
  rc=$?
  if [[ $rc -eq 0 ]] && grep -q "Tailscale" "$WORK/4.txt"; then
    pass "a sticky world-writable directory is accepted"
  else
    bad "sticky directory refused (rc=$rc)"; cat "$WORK/4.txt"
  fi

  # 5. A symlink to a private directory is refused, not followed.
  ln -s "$PRIV" "$WORK/link"
  run "$WORK/5.txt" "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$WORK/link';
PRAGMA tunnel_mesh_activate('tailscale');"
  rc=$?
  if [[ $rc -ne 0 ]] && grep -q "mesh shim directory '$WORK/link'" "$WORK/5.txt"; then
    pass "a symlink as the shim directory is refused"
  else
    bad "symlinked shim directory accepted (rc=$rc)"; cat "$WORK/5.txt"
  fi
fi

# 6. Private directory: works, and nothing is left behind.
run "$WORK/6.txt" "LOAD '$EXT'; SET GLOBAL quack_tunnel_shim_directory = '$PRIV';
PRAGMA tunnel_mesh_activate('tailscale');"
rc=$?
if [[ $rc -eq 0 ]] && grep -q "Tailscale" "$WORK/6.txt" && [[ -z "$(ls -A "$PRIV")" ]]; then
  pass "a private directory works and is left empty"
else
  bad "private directory activation (rc=$rc)"; cat "$WORK/6.txt"; ls -la "$PRIV"
fi

if [[ $fail -ne 0 ]]; then
  echo "SHIM-DIRECTORY CHECKS: $fail failure(s)"
  exit 1
fi
echo "SHIM-DIRECTORY CHECKS OK"
