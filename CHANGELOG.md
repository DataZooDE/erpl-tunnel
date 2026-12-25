# Changelog

All notable changes to `quack_tunnel` *(formerly `erpl_tunnel`)* are documented here. Versions follow
`vYYYY.MM.DD` (the date the binary set was cut). Same-day re-cuts append `.N`.

Binaries are self-distributed via [get.erpl.io](https://get.erpl.io) for
`{linux_amd64, linux_arm64, osx_amd64, osx_arm64, windows_amd64} × {DuckDB v1.5.6}`
and `{linux_amd64, linux_arm64, osx_arm64, windows_amd64} × {DuckDB v2.0.1}`. Install with:

```sql
INSTALL quack_tunnel FROM 'https://get.erpl.io';
LOAD quack_tunnel;
```

DuckDB must be started with `-unsigned` (or `allow_unsigned_extensions`) — the
self-distributed binaries are not signed with DuckDB's key. Every published
platform carries all three backends. musl and wasm are **not published** — build
from source if you need them (musl is SSH-only).

## v2026.12.25

### Changed

- **[ssh]** `tunnel_export` without `remote_host` now listens on the server's **`127.0.0.1`** only. It used to ask for
  all interfaces, which an sshd with `GatewayPorts clientspecified` grants. To keep that, pass
  `remote_host = '0.0.0.0'`. With sshd's default `GatewayPorts no`, the port was open on `::1` too, and an export
  succeeded there when another service had the port on `127.0.0.1`; now it fails.
- **[ssh]** The secret's `auth_method` is used as written. `auth_method 'key'` without `private_key_path`, or an
  unknown method, is an error before anything connects; `tunnel_export` used to send the password instead. An
  `ssh_port` that is not a number is an error too, not port 22.
- **[ssh]** `timeout` now bounds the SSH connect, handshake and login of `tunnel_import`, which could block for ever.
- **[docs]** The NetBird examples no longer set `groups` and `ephemeral`: the setup key decides both. The secret
  still accepts the fields.

### Fixed

- **[ssh/mesh]** Sockets are waited for with `poll()`, not `select()`: a process with more than 1024 open files had
  its stack overwritten by an import. A client that hangs up no longer raises `SIGPIPE` (Linux).
- **[ssh]** A failed handshake closes its socket once, not twice; the second close could hit a file opened by another
  thread. A client that cannot be accepted (out of descriptors) no longer ends the tunnel.
- **[ssh/mesh]** A client that half-closes its connection to an SSH export or a mesh import gets the whole reply.
- **[mesh]** Finished connections of an import are cleaned up while the tunnel runs, and `tunnel_close` no longer
  waits for ever for a client that stopped reading.
- **[ssh]** Imports and exports no longer hang when the link to the server is full: a packet that was sent in part
  blocked the whole tunnel, for good if the server started a key exchange at that moment. Clients of an export that
  hang up in the middle of a download no longer leave a connection to the service behind.
- **[ssh]** A lost SSH connection ends the tunnel: `tunnels()` shows `healthy = false` and the reason. It stayed
  `true`, with one core at 100%. An idle import now sends keepalives, so firewalls and sshd do not cut it.
- **[ssh/mesh]** `tunnels().status` says why the last connection through an import or an SSH export failed.
- **[ssh/mesh]** `tunnels()` is never empty by accident while another thread opens or closes a tunnel, and does not
  wait for a mesh peer that does not answer.
- **[ssh/mesh]** Bursts of more than 16 new connections are no longer refused.
- **[ssh]** On Windows another local process can no longer take over the port of an import (`SO_EXCLUSIVEADDRUSE`).
- Loading the extension into a second database of the same process no longer closes the tunnels of the first.
- A server whose host-key fingerprint cannot be computed is refused, also when none is pinned; errors no longer
  repeat the redacted `private_key_path`.
- **[mesh]** `tunnels().healthy` of a NetBird export shows the live state of the network, and a Tailscale status request
  ends after 5 s instead of blocking `tunnels()`.
- A telemetry server that hangs up no longer ends the process (`SIGPIPE`, Linux and macOS), and
  `enable_external_access = false` also stops telemetry. Nothing is sent from CI unless `DATAZOO_TELEMETRY_IN_CI=1`.

## v2026.12.20

### Changed

- **Renamed `erpl_tunnel` → `quack_tunnel` (`DataZooDE/quack-tunnel`).** Extension name, C++ header/namespace,
  Go shim modules, Claude Code plugin (`plugins/quack-tunnel/`), always-advertised Tailscale tag
  (`tag:erpl-tunnel` → **`tag:quack-tunnel`**), shim-cache directory (`DataZoo/erpl-tunnel/shims` →
  `DataZoo/quack-tunnel/shims`), and setting `erpl_tunnel_shim_directory` → **`quack_tunnel_shim_directory`**
  have all been renamed. All SQL functions, pragmas, secret types (`TYPE tunnel`, `TYPE ssh_tunnel`), and
  `erpl_telemetry_enabled` are unchanged. On `https://get.erpl.io`, `erpl_tunnel` serves a redirect stub pointing
  to `quack_tunnel`.

### Fixed

- **[ssh]** Serialized all `libssh2_*` calls on a tunnel's `LIBSSH2_SESSION*` behind `session_mutex_` after switching
  the session to non-blocking mode in `StartWorker()`. `select()` and local socket I/O stay strictly outside the
  mutex, `direct_tcpip_ex` and `libssh2_channel_write` retry on `LIBSSH2_ERROR_EAGAIN`, client half-close sends
  SSH channel EOF instead of truncating responses, and finished forwarding threads are reaped opportunistically.
  Multiple concurrent TCP/HTTP streams over a single `tunnel_import` SSH tunnel now run safely without libssh2
  races or corruption.
- **[tailscale]** A mesh call after a failed join (the 90 s `Up` timed out: control server unreachable, network
  not ready at boot) no longer starts a second `tsnet.Server` for the same node. The first one keeps running and
  retrying in the background and owns the state dir; the retry now waits on it again, so a caller can retry
  `tunnel_self` on the same secret until the node comes up.

### Added

- **[ssh/mesh]** `PRAGMA tunnel_import` now accepts `local_port = 0` or an omitted `local_port` to bind an
  OS-assigned ephemeral loopback port synchronously (`getsockname()` readback updates `tunnels().local_port`
  immediately before returning, for both SSH and Tailscale/NetBird).
- **[sql]** `tunnels()` appends a structured `healthy BOOLEAN` final column (13th column) reflecting live
  listening/exporting state without parsing status strings.
- **[mesh]** `tunnel_peers()` accepts optional named parameters `tag` (normalized `tag:` prefix, case-insensitive)
  and `online_only` (`BOOLEAN`) while preserving full compatibility with 1-argument calls.
- **[netbird]** Implemented `mesh_peers_json` using NetBird's `client.Status().ToProto().GetPeers()` so
  `tunnel_peers()` enumerates real NetBird peers (`host_name`, `dns_name`, `mesh_ip` with IPv6 fallback and CIDR
  stripping, `online`, empty `tags`).

### Security

- **[mesh]** The mesh shim's bytes are now verified against the copy embedded in the extension right before it is
  loaded, on every platform. On Windows the cached `<dir>\<hash>\{ts,nb}_shim.dll` used to be reused when only its
  size matched, so a same-size DLL planted by another local user in a shared cache directory (for example an
  `erpl_tunnel_shim_directory` under ProgramData) would have been loaded. A mismatching file is now replaced
  atomically (temp file, verified, renamed over); if it cannot be replaced, activation fails with an error naming
  the file. The verified file stays open without write/delete sharing until it is mapped, is loaded by its resolved
  final path, and its dependencies are searched in `System32` only. On Linux the extracted temp file is read back
  and loaded through its descriptor (`/proc/self/fd/N`); on macOS the path must still name the verified inode.
- **[mesh]** A non-empty `erpl_tunnel_shim_directory` on Linux/macOS must now be a real directory (not a symlink)
  owned by the DuckDB user or root and not group/other-writable unless it has the sticky bit; otherwise activation
  fails naming the directory. This closes the window on macOS where another user could swap the shim between its
  check and `dlopen`. On Windows the `<hash>` directory created under a configured root gets a protected DACL (this
  user, SYSTEM, Administrators), and an existing one is adopted only if it is a plain directory owned by them. The
  Unix temp file is created with `O_CLOEXEC` atomically (`mkostemp`), cache temp names are random and a taken name
  is skipped, and the extracted file is removed on every error path.

### Added

- **[mesh]** New setting `erpl_tunnel_shim_directory` (VARCHAR, default empty) chooses where the embedded mesh shim
  is extracted before it is loaded. Empty keeps today's behaviour (`/tmp/erpl_tunnel_meshXXXXXX` on Linux/macOS,
  `%LOCALAPPDATA%\DataZoo\erpl-tunnel\shims\<hash>` on Windows). Set it to an existing, writable, exec-allowed
  directory when `/tmp` is mounted `noexec` (where loading failed with "failed to map segment from shared object"),
  or to keep the shim inside an embedding application's own state directory. Absolute paths only (a relative one
  is rejected when set). It is read from the connection that first activates a mesh, at that moment, so a host can
  `SET GLOBAL` it and then lock the configuration, and a `SET SESSION` on another connection does not affect it.
  Errors name the directory.

## v2026.11.24

### Security

- **[ssh]** SSH tunnels can verify the server's host key (#16). The new secret field `host_key_fingerprint` takes the
  server's SHA256 fingerprint exactly as `ssh-keygen -lf` prints it (`SHA256:` + 43 base64 characters; the bare
  base64 part is accepted). It is checked right after the SSH handshake: on a mismatch `tunnel_import` and
  `tunnel_export` fail **before authenticating** — no password is sent, no key is offered — and the error names
  the expected and the presented fingerprint. A malformed value is rejected at `CREATE SECRET`, and on a mesh
  secret it is an error rather than silently ignored.
- **[ssh]** Without `host_key_fingerprint` a tunnel connects as before but warns, once per tunnel, that the host key
  was not verified: in the pragma's `message` column and in DuckDB's log (level WARNING), with the
  fingerprint the server presented and how to pin it (`ssh-keyscan -p <port> <host> 2>/dev/null | ssh-keygen -lf -`).
  No trust-on-first-use; nothing is read from or written to `known_hosts`.
- **[test]** The docker bastion uses a fixed, committed test host key, so its fingerprint can be pinned. A new
  `make host_key_e2e` (in CI) shows from sshd's own log that a wrong fingerprint stops the client before any
  authentication attempt, and that the reported fingerprint matches `ssh-keygen`'s.

## v2026.11.23

### Fixed

- **[build]** DuckDB v1.5.6 binaries carry the release tag as their extension version instead of the short commit
  SHA: `extension_config.cmake` passes `EXTENSION_VERSION` when HEAD is on a `vX.Y.Z` tag (DuckDB 1.5.6's own
  detection quotes its `--match` pattern, so no tag ever matched).

## v2026.11.22

- **[build]** Builds, smoke-tests and publishes on **DuckDB v2.0.1** (the stable 2.0
  release; previously a 2.0 pre-release commit, build only). get.erpl.io now carries
  v2.0.1 binaries next to v1.5.6 (no osx_amd64 on 2.0: DuckDB's 2.0 tooling no longer
  builds it). The local default (`duckdb` submodule) is v2.0.1; v1.5.6 stays covered by CI.
- **[docs]** A Claude Code plugin in `plugins/erpl-tunnel/` with four skills (setup, import, export, operate);
  `make check-skills` checks it against the built extension (in CI after the mesh build). The community-extensions
  descriptor's example uses `tunnel_import` with `=` (the pragmas reject `:=`) and the SAP gateway port 3300, and
  its version is 2026.11.22.
- **[docs]** Corrected: a mesh `tunnel_export` does not probe the local port (only SSH does), and
  `tunnel_mesh_activate` loads and pins the backend without checking credentials (`tunnel_self` does).
- **[ci]** Release deploys write versioned paths only from tag runs (#18); the Windows mesh job builds the Go shims
  with the runner's mingw gcc, the toolchain the shipped Windows build uses (#20).

## v2026.10.20

- **[build]** Builds on **DuckDB 2.0** as well, from the same source tree as v1.4.5 LTS
  and v1.5.6 (API differences go through the header-only
  [duckdb-compat](https://github.com/DataZooDE/duckdb-compat) shims). The community
  extensions repository builds against 2.0 by default, so this keeps
  `INSTALL erpl_tunnel FROM community` working there. The self-distributed set on
  get.erpl.io is unchanged: v1.4.5 and v1.5.6.
- **[fix]** On DuckDB 2.0, `duckdb_functions()` named the positional argument of
  `tunnel_close` and `tunnel_mesh_activate` `col0`; it is now `tunnel_id` / `backend`
  on every line.
- No functional changes on v1.4.5 and v1.5.6.

## v2026.10.03

- **[build]** The v1.5 binaries are now built against **DuckDB v1.5.6** (they were built
  against v1.5.5). The v1.4.5 LTS binaries are unchanged. There are no functional changes
  in this release: it moves the published v1.5 set to the current DuckDB so that
  `INSTALL erpl_tunnel FROM 'https://get.erpl.io'` finds a build on v1.5.6. If you run
  DuckDB v1.5.5, stay on v2026.09.26.

## v2026.09.26

- **[docs]** Every function `erpl_tunnel` registers now documents itself in
  `duckdb_functions()`: 9 of 9 carry a description, a runnable example, real parameter
  names and categories, up from 3 of 9. An agent connected to a DuckDB database can only
  learn what an extension does by querying that view — a README is not reachable from a
  SQL connection.

  Six of the nine are **pragmas**, and pragmas were widely believed unable to carry a
  `FunctionDescription` — two comments in `erpl` said so outright. They can:
  `CreatePragmaFunctionInfo` derives from `CreateFunctionInfo`, and `duckdb_functions()`
  extracts `PRAGMA_FUNCTION_ENTRY` through the same generic path as every other function
  type. `tunnel_close(tunnel_id)` and `tunnel_mesh_activate(backend)` now report real
  argument names instead of `col0`.

  `tunnel_import` and `tunnel_export` deliberately set no `parameter_names`: they take
  named parameters only, and a non-empty `parameter_names` replaces the whole rendered
  list, which would have overwritten `secret`/`remote_host`/etc. with `col1`, `col2`.

## v2026.08.22

- **[tunnel]** Registering a function name the catalog already holds no longer aborts
  the whole `LOAD`. `ExtensionLoader::RegisterFunction(PragmaFunction)` and the
  `CreateTableFunctionInfo` overload leave `on_conflict` at `ERROR_ON_CONFLICT`, so a
  pre-existing entry under one of our names took the extension down with
  `Pragma Function with name "tunnel_create" already exists!` — and, once the pragmas
  alone were fixed, took it down later on the `tunnels` table function instead, leaving
  a half-registered extension reporting `loaded = false` with `tunnel_peers` and
  `tunnel_self` silently missing.

  This matters for the migration off erpl's bundled SSH tunnel. erpl is dropping it
  (DataZooDE/erpl#119) and leaving deprecation stubs under these names that point here,
  so `LOAD erpl` followed by `LOAD erpl_tunnel` — the exact path the stub message
  recommends — hit the abort. Our registrations now replace a conflicting entry instead.
  `REPLACE` rather than `IGNORE`: this extension owns these names, and ignoring would
  leave a stub that only knows how to raise "this moved".

  **Install this release before upgrading erpl**, or the two cannot be loaded together.

- **[build]** The v1.4.5 leg builds on Windows and Linux arm64 again — both were red,
  with opposing fixes. The old vcpkg pin fetches `msys2-runtime-3.5.4-2`, purged from
  every msys2 mirror, so Windows failed deterministically; upstream's newer default
  ships openssl 3.6.0, which requires Linux kernel headers the arm64 container does not
  carry. Upstream exposes a single `vcpkg_commit` with no per-platform override, so
  neither pin alone works. Resolved by taking the newer pin and holding openssl at
  3.5.0 in `vcpkg.json` — the version the old pin shipped, and the one arm64 was
  already building. Both halves are required; changing either alone turns a platform red.

- **[build]** The shipped artifact is smoke-tested on every platform, and the excluded
  architectures are matched exactly so Windows is genuinely covered rather than
  skipped (#3, #4).

## v2026.07.30 — community-extensions readiness

- **[build]** `ERPL_REQUIRE_MESH` now defaults **ON**: a build that asks for mesh
  backends and cannot produce them fails instead of quietly emitting an SSH-only
  artifact — which built green, loaded fine, and only revealed itself when
  `tunnel_peers`/`tunnel_self` turned out not to exist. The default lives in CMake
  because the case that matters is the one where the flags are not ours to set
  (community-extensions builds from `description.yml`, which cannot pass build
  options). Opt out explicitly with `MESH_BACKEND=ssh` or
  `-DERPL_REQUIRE_MESH=OFF`; musl and wasm are unaffected, since they already
  select `ssh`.
- **[docs]** The published platform matrix now states what actually ships:
  `{linux_amd64, linux_arm64, osx_amd64, osx_arm64, windows_amd64} ×
  {v1.4.5, v1.5.5}`. musl was previously listed but never reached get.erpl.io.
- **[ci]** The deploy no longer fails on annotated tags. Deriving the version ran
  `git fetch --tags`, which refuses to replace the commit-ref left by
  actions/checkout with a tag object ("would clobber existing tag") and killed the
  upload before it started.

## v2026.07.26 — first published release: import **and** export

The first binary set published to get.erpl.io.

- **[export]** New `tunnel_export` publishes a local port onto the network so
  peers can reach *in* — the direction the extension never had. Works on
  Tailscale, NetBird and SSH. The headline use is letting a peer run SQL inside
  this DuckDB over the quack protocol, which is covered by an acceptance test on
  both mesh backends (a real peer `ATTACH`es and queries across WireGuard).
  - Mesh export proxies entirely inside Go, so no file descriptor crosses the C
    ABI — `SCM_RIGHTS` has no Windows equivalent (ADR-014).
  - SSH export is a real remote-forward (`ssh -R`) via
    `libssh2_channel_forward_listen_ex`, built unconditionally so it exists in
    musl/wasm SSH-only builds too.
  - Multiple ports may be exported at once; on a mesh they share one identity.
- **[naming]** `tunnel_create` is now `tunnel_import`, with `tunnel_create` kept
  as a deprecated alias. `tunnels()` gains `direction` and `local_host`.
- **[fix]** A tunnel pragma used the secret **named** in `secret=`. The lookup
  matched by scope path, not name, and tunnel secrets carry no scope — so with
  two secrets defined, `secret='a'` could silently use secret `b`, a different
  host with different credentials and possibly a different backend.
- **[fix]** One mesh node per secret. Every `tunnel_self()`/`tunnel_peers()`/
  `tunnel_import`/`tunnel_export` used to build a **new** node and tear it down,
  so `tunnel_self()` reported an address that was not the one an export was
  published on, and each call registered another peer with the control plane.
- **[fix]** Tailscale node tags are actually applied. The `tags` secret field was
  parsed and then never read, so nodes always registered untagged. Nodes now also
  advertise `tag:erpl-tunnel`. Note that tags are *granted* by the control plane
  from the auth key: an untagged key still yields an untagged node.
- **[fix]** NetBird `tunnel_self()` reports the node's overlay address; the shim
  previously hardcoded it empty.
- **[fix]** `TunnelConnection::Close()` freed the libssh2 session before joining
  the worker threads that dereference it. Threads are now joined first.
- **[fix]** libssh2/Winsock init moved to `std::call_once` — destroying one tunnel
  used to tear the library down underneath every other live tunnel.
- **[robustness]** Bounded, non-blocking TCP connect (a blocking `connect()`
  ignored `timeout` entirely), no busy-spin on `EAGAIN`, atomic tunnel ids,
  handles closed outside the manager lock, and port-range validation on export.
- **[docs]** Guides for the SAP gateway pattern (RFC and BW/BICS) and for sharing
  a DuckLake catalog, both over quack.
