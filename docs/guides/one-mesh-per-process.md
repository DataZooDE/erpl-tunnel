# One mesh per process

A single DuckDB process can run **one** mesh backend — Tailscale **or** NetBird —
at a time. This is a hard constraint: each mesh embeds a Go runtime, and two Go
runtimes cannot coexist in one process. SSH has no such limit and uses no Go.

This is not a conservative guardrail — loading two Go shared libraries into one
process is explicitly unsupported upstream and corrupts the garbage collector
([golang/go#36628](https://github.com/golang/go/issues/36628),
[#65050](https://github.com/golang/go/issues/65050)), with Windows the most
crash-prone. The latch is what keeps you on the right side of it. For the same
reason the extension never unloads a mesh shim once activated: its Go runtime has
already started threads, and unmapping it would leave them running in freed pages.

The extension enforces it cleanly. The **first** mesh you activate wins; activating
the other in the same process is refused with an actionable message:

```
Tunnel: Tailscale is active in this DuckDB process; NetBird cannot be loaded —
start a new session for a different mesh.
```

To use the other mesh, start a new DuckDB session.

You can **preselect** the mesh for this process without enrolling a tunnel yet:

```sql
PRAGMA tunnel_mesh_activate('tailscale');   -- or 'netbird'
```

This surfaces any load problem immediately and pins the one mesh this process will
use. It reads no secret, so credentials are checked later — by `tunnel_self(secret)`
or the first `tunnel_import`/`tunnel_peers` on a mesh secret, which also load the
backend lazily.

## What this means in practice

- Mixing **SSH + one mesh** in the same session is fine.
- Two Tailscale secrets (or two NetBird secrets) in one session is fine — same mesh.
- A `both` build carries both meshes; the runtime just picks the first one you use.

## Footprint

SSH-only sessions load **no Go at all** — the mesh shim is embedded but only
`dlopen`'d the first time you use that backend. So a `both` build costs nothing
extra until you actually reach for Tailscale or NetBird.

| Build | Mesh code loaded when… |
|---|---|
| `MESH_BACKEND=ssh` | never (no Go in the artifact) |
| `both` (default), SSH-only session | never (lazy) |
| `both`, first Tailscale/NetBird use | that one shim is loaded |

See [FOOTPRINT.md](../design/FOOTPRINT.md) for sizes and the glibc floor.

## Where the shim is loaded from

The shim is embedded in the extension and written out only on first activation.

- **Linux and macOS** — extracted to a private `0700` temp file, `dlopen`'d, then
  unlinked immediately. The mapping stays valid for the life of the process and
  nothing is left on disk.
- **Windows** — a loaded DLL cannot be deleted, so the same trick is impossible.
  The shim is written instead to a content-addressed per-user cache and reused:

  ```
  %LOCALAPPDATA%\DataZoo\quack-tunnel\shims\<hash>\ts_shim.dll
  ```

  The directory name is a hash of the shim bytes, so it self-invalidates when you
  upgrade the extension. It is safe to delete when DuckDB is not running; it will
  be recreated on the next mesh activation. If endpoint protection quarantines it,
  allowlist that path — see [troubleshooting](troubleshooting.md).
- **Choosing the directory** — `SET GLOBAL quack_tunnel_shim_directory = '<dir>';`
  makes the extension extract the shim into `<dir>` instead: on Linux and macOS
  as `<dir>/quack_tunnel_meshXXXXXX` (same `0700` file, same unlink after
  `dlopen`), on Windows as `<dir>\<hash>\ts_shim.dll` in place of the
  `%LOCALAPPDATA%` cache. Use it when `/tmp` is mounted `noexec`, or when an
  application embedding DuckDB wants the shim inside its own state directory.
  The path must be absolute (a relative one is rejected when it is set). The
  directory must already exist, be writable by the process, and sit on a
  filesystem that allows executable mappings (not `noexec`). On Linux and macOS
  it must also be a real directory (not a symlink), owned by the DuckDB user or
  root, and not writable by group or others unless the sticky bit is set (as on
  `/tmp`) — otherwise activation fails naming it; a private `0700` directory is
  the right choice. On Windows the `<hash>` directory created inside it gets its
  own protected ACL (you, SYSTEM, Administrators), whatever the root allows. The
  value is read from the connection that activates the first mesh, when it does —
  so set it before then (a host can `SET GLOBAL` it and then
  `SET lock_configuration = true`). Empty (the default) keeps the locations above.
- **What is loaded is verified** — the shim file's bytes are compared with the
  copy embedded in the extension right before it is loaded, on every platform.
  On Linux the file is then loaded through the descriptor it was written and
  verified through (`/proc/self/fd/N`), so renaming another file into its place
  changes nothing; on macOS (no `/proc`) the path must still name the verified
  file, which leaves a short window between that check and `dlopen`; the
  directory checks above make sure nobody else can use it. On Windows a cached
  `ts_shim.dll` is reused only if its bytes match; a mismatching file (say, one
  planted by another user in a shared directory) is replaced atomically (temp
  file in the same directory, verified, renamed over), and if it cannot be
  replaced — read-only, locked by another process — activation fails with an
  error naming the file instead of loading it. The verified file is held open
  without write/delete sharing until `LoadLibraryExW` has mapped it, it is loaded
  by its resolved final path, and its dependencies are looked up in `System32`
  only, never in the cache directory.
