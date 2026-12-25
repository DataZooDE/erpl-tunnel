<a name="top"></a>

<h1 align="center">quack-tunnel</h1>
<p align="center"><strong>Zero-daemon SSH, Tailscale &amp; NetBird tunnels from DuckDB, in plain SQL</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <a href="https://duckdb.org"><img src="https://img.shields.io/badge/DuckDB-2.0.1-green.svg" alt="DuckDB 2.0.1"></a>
  <a href="https://github.com/DataZooDE/quack-tunnel/actions/workflows/MainDistributionPipeline.yml"><img src="https://img.shields.io/github/actions/workflow/status/DataZooDE/quack-tunnel/MainDistributionPipeline.yml?label=CI" alt="CI"></a>
  <a href="#claude-code-plugin"><img src="https://img.shields.io/badge/Claude_Code-skills_plugin-8A2BE2.svg" alt="Claude Code skills plugin"></a>
</p>

<p align="center"><img src="docs/assets/header.svg" alt="quack_tunnel connects DuckDB to private SAP, HTTP, Postgres, DuckLake, and quack-mesh targets through zero-daemon in-process SSH, Tailscale, and NetBird transports" width="880"></p>

`quack_tunnel` opens a tunnel from your DuckDB session to a service behind a firewall or NAT — an SSH bastion, a private HTTP/CSV endpoint, a Postgres database, an SAP gateway, or another DuckDB — and gives you back a plain `127.0.0.1:PORT` (or publishes a local port onto the network). No daemon, no root, no VPN client to install: everything lives inside the extension.

- **One `localhost:PORT` for anything:** Forwards raw TCP over SSH (`libssh2`), Tailscale (`tsnet`), or NetBird (`client/embed`), so it works for SAP RFC, `httpfs`, Postgres, the DuckDB `quack` protocol, and [`quack-mesh`](https://github.com/DataZooDE/quack-mesh).
- **Nothing external to install:** `libssh2`, OpenSSL, and the embedded WireGuard mesh nodes ship inside the single extension file — no `tailscaled`, no `netbird` daemon, no kernel TUN, no root.
- **Ephemeral ports & structured health:** Omit `local_port` (or pass `0`) in `PRAGMA tunnel_import` to bind an OS-assigned loopback port synchronously, and monitor live status via `tunnels().healthy` (`BOOLEAN`) without scraping status strings.
- **Safe by default:** Listeners bind `127.0.0.1` unless `bind_all = true`, secret fields are redacted in `duckdb_secrets()`, SSH host keys can be pinned with `host_key_fingerprint`, and concurrent SSH streams share one mutex-guarded non-blocking `LIBSSH2_SESSION*`.
- **Peer-local mesh discovery:** `tunnel_peers()` enumerates reachable peers on both Tailscale (with `tag` and `online_only` filters) and NetBird (with `online_only`), with no control-plane API token.

Who it is for: data engineers querying private SAP, Postgres, HTTP, or DuckLake services from DuckDB without installing VPN daemons; teams publishing a local DuckDB/Quack gateway onto a tailnet or NetBird overlay; and AI/MCP agents or [`quack-mesh`](https://github.com/DataZooDE/quack-mesh) deployments that need scriptable, ephemeral tunnels in SQL.

<a name="claude-code-plugin"></a>
> **Built for AI pair-programming.** `quack_tunnel` ships an installable **Claude Code skills plugin** — four skills covering setup, imports, exports, and troubleshooting.
>
> Install in Claude Code: `/plugin marketplace add DataZooDE/quack-tunnel` → `/plugin install quack-tunnel@quack-tunnel`.

---

## Install & Load

```sql
-- Start DuckDB with unsigned extensions enabled when loading from get.erpl.io or a local build:
--   duckdb -unsigned
INSTALL quack_tunnel FROM 'https://get.erpl.io';
LOAD quack_tunnel;
```

`https://` matters here: the binaries are unsigned, so TLS is what protects the download. DuckDB fetches its `httpfs` extension for it by itself; where that is disabled, run `INSTALL httpfs; LOAD httpfs;` first.

> **Publication status.** [get.erpl.io](https://get.erpl.io) serves binaries for `{linux_amd64, linux_arm64, osx_arm64, windows_amd64} × {DuckDB v1.5.6, v2.0.1}` (plus `osx_amd64` on `v1.5.6`), all bundling SSH + Tailscale + NetBird. musl and wasm are **not published**; build from source for those (musl is SSH-only). The DuckDB Community Extensions submission is in progress. See [CHANGELOG.md](CHANGELOG.md) for releases.

<details>
<summary>Migrating from <code>erpl_tunnel</code>?</summary>

All SQL functions, pragmas, secret types (`TYPE tunnel`, `TYPE ssh_tunnel`), and telemetry settings (`erpl_telemetry_enabled`) are unchanged. Only the extension name, repository (`DataZooDE/quack-tunnel`), shim-directory setting (`quack_tunnel_shim_directory`), and default Tailscale tag (`tag:quack-tunnel`) changed.

- **Community channel:** `erpl_tunnel` is aliased to `quack_tunnel` (`INSTALL erpl_tunnel FROM community; LOAD erpl_tunnel;` transparently loads `quack_tunnel`).
- **`https://get.erpl.io` channel:** `erpl_tunnel` serves a redirect stub pointing to `quack_tunnel`.
- **Tailscale ACL change:** update `"tagOwners"` from `"tag:erpl-tunnel"` to **`"tag:quack-tunnel"`**.

</details>

---

## Choosing a Backend

| Backend | Secret Type | Needs daemon/root? | Peer discovery (`tunnel_peers()`) | Best for |
|---|---|---|---|---|
| **SSH** (`libssh2`) | `TYPE ssh_tunnel` | No | No | Reaching legacy bastions, jump hosts, musl/wasm builds, multiple concurrent SSH tunnels in one process |
| **Tailscale** (`tsnet`) | `TYPE tunnel` (`backend 'tailscale'`) | No | Yes (`tag` & `online_only` filters) | Zero-firewall tailnet access, exporting DuckDB/DuckLake/SAP gateways, `quack-mesh` integration |
| **NetBird** (`embed`) | `TYPE tunnel` (`backend 'netbird'`) | No | Yes (`online_only` filter; empty `tags`) | Self-hosted / enterprise NetBird overlays with group-based ACL policies |

---

## Quick Start

### 1 · SSH — reach a service behind a bastion

```sql
-- Pin the server's host key with host_key_fingerprint (see Reference below):
CREATE SECRET bastion (TYPE ssh_tunnel,
    host 'bastion.example.com', user 'jump', password '…',
    host_key_fingerprint 'SHA256:57vu13dj2yi7gd0ERv87El7PwaTsEfigPRyHu4v1mNo');

-- Omit local_port (or pass 0) for an OS-assigned ephemeral loopback port:
PRAGMA tunnel_import(secret = 'bastion',
    remote_host = 'internal-http', remote_port = 8000, local_port = 9000);

-- Now read a private CSV as if it were local:
INSTALL httpfs; LOAD httpfs;
SELECT * FROM read_csv_auto('http://localhost:9000/data.csv');

SELECT tunnel_id, local_port, healthy, status FROM tunnels();
PRAGMA tunnel_close_all;
```

### 2 · Tailscale — reach a peer on your tailnet

Get an auth key: <https://login.tailscale.com/admin/settings/keys> → **Generate auth key…** → turn on **Reusable** and **Ephemeral**, leave **Tags** empty for a first run (a tagged key is rejected without a matching `tagOwners` ACL entry). Full walkthrough: [Tailscale guide](docs/guides/tailscale.md).

```sql
CREATE SECRET ts (TYPE tunnel, backend 'tailscale',
    auth_key 'tskey-auth-…', hostname 'duckdb-eu-1', ephemeral true);

SELECT host_name, mesh_ip, online
FROM tunnel_peers(secret = 'ts', tag = 'tag:quack-tunnel', online_only = true);

PRAGMA tunnel_import(secret = 'ts',
    remote_host = 'duckdb-eu-shard3', remote_port = 4213, local_port = 0);
```

### 3 · NetBird — reach a peer on your NetBird network

Get a setup key: <https://app.netbird.io> → **Setup Keys** → **Create Setup Key** → make it **Reusable**, optionally auto-assign a group like `duckdb`. Then check **Access Control → Policies** allows that group to reach the peer (NetBird is default-deny). Full walkthrough: [NetBird guide](docs/guides/netbird.md).

```sql
CREATE SECRET nb (TYPE tunnel, backend 'netbird',
    setup_key 'A2C8E62B-38F5-…', hostname 'duckdb-eu-1');

SELECT host_name, mesh_ip, online
FROM tunnel_peers(secret = 'nb', online_only = true);

PRAGMA tunnel_import(secret = 'nb',
    remote_host = '100.x.y.z', remote_port = 8000, local_port = 9000);
```

### 4 · Export — turn this DuckDB into a SAP or DuckLake gateway

The examples above *consume* a service. The reverse publishes a DuckDB next to SAP (or a private DuckLake catalog) so colleagues can query views from anywhere on the mesh without SAP credentials, SDKs, or storage access.

**On the gateway node:**

```sql
INSTALL 'erpl' FROM 'https://get.erpl.io'; LOAD 'erpl';
CREATE SECRET sap (TYPE sap_rfc, ASHOST 'sap.internal', SYSNR '00',
    CLIENT '100', USER 'DEVELOPER', PASSWD '…', LANG 'EN');

-- Share views, not raw access: this is the contract your peers see.
CREATE VIEW flights AS SELECT * FROM sap_read_table('SFLIGHT', SECRET='sap');

INSTALL quack; LOAD quack;
CALL quack_serve('quack:127.0.0.1:9494', token => 'a-long-shared-token',
    allow_other_hostname => true);

CREATE SECRET ts (TYPE tunnel, backend 'tailscale', auth_key 'tskey-auth-…',
    hostname 'duckdb-sap-gw', ephemeral true);
PRAGMA tunnel_export(secret = 'ts', local_port = 9494);

SELECT mesh_ip FROM tunnel_self(secret = 'ts');   -- the address to share
```

**On any peer** (SQL runs on the gateway; only results cross the network):

```sql
INSTALL quack; LOAD quack;
ATTACH 'quack:100.x.y.z:9494' AS sapgw (TYPE quack,
    TOKEN 'a-long-shared-token', DISABLE_SSL true);

SELECT CARRID, count(*) FROM sapgw.main.flights GROUP BY 1 ORDER BY 2 DESC;
```

#### Sharing a DuckLake lakehouse the same way

```sql
INSTALL ducklake; LOAD ducklake;
INSTALL quack;    LOAD quack;

ATTACH 'ducklake:/srv/lake/catalog.ducklake' AS lake (DATA_PATH '/srv/lake/data/');

-- quack serves the DEFAULT catalog, so surface the lake through views in main.
CREATE VIEW measurements AS SELECT * FROM lake.measurements;

CALL quack_serve('quack:127.0.0.1:9494', token => 'a-long-shared-token',
    allow_other_hostname => true);
PRAGMA tunnel_export(secret = 'ts', local_port = 9494);
```

`DISABLE_SSL true` is required on the peer's `ATTACH` — the quack client defaults to HTTPS for non-local addresses, and the mesh already encrypts the hop.

### Use with `quack-mesh` & AI Agents / MCP

[`quack-mesh`](https://github.com/DataZooDE/quack-mesh) delegates all NAT-traversal and bastion transport to `quack_tunnel`:
- Passing `via_tunnel` on a mesh node uses `PRAGMA tunnel_import(..., local_port = 0)` and reads back the bound ephemeral port and `tunnels().healthy` directly.
- Mesh peer discovery calls `tunnel_peers(secret = 'ts', tag = 'tag:quack-tunnel', online_only = true)` (omitting `tag` automatically on NetBird).
- Concurrent gossip and federated query streams share one mutex-guarded non-blocking SSH session without stalling.
- For AI coding agents and MCP servers, every error is actionable and redacted, and `tunnels().healthy` provides a structured boolean readiness check.

More detail per backend: **[docs/guides/](docs/guides/)** — [getting started](docs/guides/getting-started.md) · [Tailscale](docs/guides/tailscale.md) · [NetBird](docs/guides/netbird.md) · [discovery](docs/guides/discovery.md) · [security](docs/guides/security.md) · [troubleshooting](docs/guides/troubleshooting.md).

---

## Claude Code Plugin

Install the bundled skills plugin in any Claude Code session:

```text
/plugin marketplace add DataZooDE/quack-tunnel
/plugin install quack-tunnel@quack-tunnel
```

| Skill | Covers |
|---|---|
| `quack-tunnel-setup` | Install, SSH / Tailscale / NetBird secrets, keys and tags, one mesh per process |
| `quack-tunnel-import` | Reaching SAP, Postgres, HTTP or a published DuckDB through a tunnel; SAP port mapping; peer discovery |
| `quack-tunnel-export` | Publishing a DuckDB (e.g. an SAP gateway) onto a mesh or via SSH reverse tunnel; security checklist |
| `quack-tunnel-operate` | `tunnels()`, closing, and the troubleshooting table |

For the SAP side, install the erpl plugin too (`/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`). `make check-skills` checks the skills against the built extension; to try local changes run `claude --plugin-dir ./plugins/quack-tunnel`.

---

## Reference

### SQL surface

| Function | Kind | What it does |
|---|---|---|
| `tunnel_import(secret, remote_host, remote_port [, local_port, timeout, bind_all])` | pragma | Bring a remote service to a local port; returns `(tunnel_id, message)`. Omitting `local_port` or passing `0` binds an OS-assigned ephemeral loopback port (read back from `tunnels().local_port`). Alias: `tunnel_create`. |
| `tunnel_export(secret, local_port [, local_host, remote_port, remote_host, timeout])` | pragma | Publish a local port onto the network; returns `(tunnel_id, remote_port, message)`. |
| `tunnels()` | table | Active tunnels both ways: `tunnel_id, backend, direction, ssh_host, ssh_port, ssh_user, remote_host, remote_port, local_port, bind_addr, local_host, status, healthy`. `healthy` is `false` once the tunnel cannot serve any more, for example because the SSH connection was lost. `status` says why, and also why the last connection through a working tunnel failed. |
| `tunnel_close(id)` / `tunnel_close_all` | pragma | Close one / all tunnels (idempotent). |
| `tunnel_peers(secret [, tag, online_only])` † | table | Mesh peers (peer-local, no API token): `backend, host_name, dns_name, mesh_ip, tags, online`. Supports both Tailscale and NetBird (`tags` is empty on NetBird, which manages access groups server-side). Optional `tag` (normalized `tag:` prefix, case-insensitive) and `online_only` filters run server-side in C++. |
| `tunnel_self(secret)` † | table | This node's own mesh identity — including the `mesh_ip` peers should dial. |
| `tunnel_mesh_activate('tailscale'\|'netbird')` † | pragma | *Advanced* — load a mesh backend now and pin this process to it. Normally automatic on first `tunnel_import`/`tunnel_peers`; use it to surface load errors early or to pin the one mesh. It does not check credentials — `tunnel_self(secret)` does. |

† Present only in **mesh-enabled builds** — the published Linux, macOS and Windows artifacts; not in musl/wasm SSH-only builds. Check what your build has with `SELECT function_name FROM duckdb_functions() WHERE function_name LIKE 'tunnel_%';`.

`tunnel_import` binds `127.0.0.1` by default; pass `bind_all = true` for all interfaces. `timeout` (seconds, default 60) bounds each step: connecting to the SSH server, handshake, login, and waiting for the listener.

### Direction: import vs export

<p align="center"><img src="docs/assets/import-vs-export.svg" alt="Comparison of tunnel_import (consuming a remote service over a local loopback port) versus tunnel_export (publishing a local DuckDB or service onto a mesh or SSH bastion)" width="880"></p>

**Import** when the data lives elsewhere and you want to query it: `remote_host`/`remote_port` are the service you want, `local_port` is the local address you get back for it (`0` or omitted requests an ephemeral port). This is `ssh -L`, applied uniformly to SSH, Tailscale, and NetBird.

**Export** when *this* DuckDB is the thing worth reaching: publish `local_port` onto your mesh address (find it with `SELECT * FROM tunnel_self(secret = 'ts');`) or onto an SSH bastion (`ssh -R`). On a mesh, `remote_host` is rejected. Over SSH, the port listens on the server's `127.0.0.1` unless you name another address in `remote_host` (and sshd's `GatewayPorts` allows it). `remote_port` defaults to `local_port`; pass `remote_port = 0` to let the server choose one and read it back from the returned row.

`tunnel_create` is a deprecated alias of `tunnel_import`, kept so existing scripts keep working.

### Secret fields

```sql
-- check:skip (field reference, not runnable as written)
-- SSH (TYPE ssh_tunnel or TYPE tunnel, backend 'ssh')
CREATE SECRET s (TYPE ssh_tunnel, host '…', port 22, user '…',
    password '…' /* or */ private_key_path '…', passphrase '…',
    host_key_fingerprint 'SHA256:…');

-- Tailscale (TYPE tunnel, backend 'tailscale')
-- Nodes always advertise tag:quack-tunnel; `tags` adds more. Tags are GRANTED from
-- the auth key, so an untagged key yields an untagged node (see the guide).
CREATE SECRET s (TYPE tunnel, backend 'tailscale', auth_key '…',
    hostname '…', tags 'duckdb-export', control_url '' /* empty = Tailscale cloud */,
    ephemeral true, state_dir '…');

-- NetBird (TYPE tunnel, backend 'netbird')
CREATE SECRET s (TYPE tunnel, backend 'netbird', setup_key '…',
    hostname '…', management_url '' /* empty = NetBird cloud */, state_dir '…');
```

Sensitive fields (`password`, `passphrase`, `private_key_path`, `auth_key`, `setup_key`) are always redacted in `duckdb_secrets()`.

#### Pinning the SSH server's host key

`host_key_fingerprint` is the server's SHA256 host-key fingerprint, exactly as `ssh-keygen -lf` prints it (`SHA256:` plus 43 base64 characters; the bare base64 part is accepted too). Get it from a machine and network you trust:

```sh
ssh-keyscan -p 22 bastion.example.com 2>/dev/null | ssh-keygen -lf -
# 256 SHA256:57vu13dj2yi7gd0ERv87El7PwaTsEfigPRyHu4v1mNo bastion.example.com (ED25519)
```

- **Set and matching:** the tunnel connects.
- **Set and different:** the tunnel is refused right after the SSH handshake, *before* authentication — no password is sent and no key is offered. The error names the expected and the presented fingerprint.
- **Not set:** the tunnel connects as before, but `tunnel_import` / `tunnel_export` return a `WARNING: the SSH host key of … was NOT verified …` in their `message` column (and in DuckDB's log, level WARNING), naming the fingerprint the server presented and how to pin it.

A malformed value (an MD5 fingerprint, a typo) is rejected at `CREATE SECRET`. There is no trust-on-first-use and nothing is written to `known_hosts`.

### One mesh per process

A DuckDB process can run **one** mesh (Tailscale *or* NetBird) at a time — a Go-runtime constraint. SSH has no such limit and needs no Go. Start a new session to switch meshes. See [the guide](docs/guides/one-mesh-per-process.md).

### Settings

| Setting | Default | Meaning |
|---|---|---|
| `quack_tunnel_shim_directory` | `''` | Directory the embedded mesh shim is extracted to before it is loaded. Empty: `/tmp` on Linux/macOS, `%LOCALAPPDATA%\DataZoo\quack-tunnel\shims` on Windows. Set it (`SET GLOBAL …`) before the first mesh use when `/tmp` is mounted `noexec`; absolute path, existing, writable, executable mappings allowed, and on Linux/macOS owned by this user or root without group/other write (unless sticky). [Details](docs/guides/one-mesh-per-process.md#where-the-shim-is-loaded-from). |
| `erpl_telemetry_enabled` | `true` | Anonymous usage telemetry, see [Telemetry](#telemetry). |
| `datazoo_banner` | `true` | The once-a-day banner in interactive terminals. |

---

## Quack Ecosystem

| Extension | What it solves | Use standalone when… | Combined in the Quack Suite |
|---|---|---|---|
| [`quack-mesh`](https://github.com/DataZooDE/quack-mesh) | Multi-hop P2P DuckDB meshes, federated semi-joins & `UNION ALL` pushdown | Joining tables across segmented networks or sharded DuckDBs as `node.schema.table` | Orchestrates peer routing & federation; delegates tunnels to `quack-tunnel` and AuthN/AuthZ to `quack-oauth` |
| [`quack-tunnel`](https://github.com/DataZooDE/quack-tunnel) | Zero-daemon TCP tunnels over SSH, Tailscale (`tsnet`), or NetBird | Reaching private SAP/HTTP/Postgres/DuckDB behind NAT/firewalls, or exporting one DuckDB/DuckLake onto a mesh | Provides `via_tunnel` links & `tunnel_peers()` discovery for `quack-mesh` |
| [`quack-oauth`](https://github.com/DataZooDE/quack-oauth) | OAuth 2.1 / OIDC JWT validation + SQL-table RBAC/ABAC & audit trail | Securing a DuckDB `quack` server or embedder with Keycloak, Entra ID, Google, or GitHub | Provides end-to-end caller JWT verification & SQL AST AuthZ (`quack_oauth_authorize_sql`) for `quack-mesh` |

For interactive mesh topology graphs and dark-mode query-flow consoles, `quack-mesh` pairs with `anofox-visualization`. SAP RFC workloads pair naturally with [`erpl`](https://github.com/DataZooDE/erpl).

---

## Feedback

If `quack_tunnel` misbehaves, does something surprising, or just doesn't do what you expected — [open an issue](https://github.com/DataZooDE/quack-tunnel/issues). Tunnelling touches SSH configs, mesh backends and firewalls we cannot reproduce here, so a report with your setup is the fastest path to a fix. Every error the extension raises ends with that link for this reason.

The first time you load the extension in an interactive terminal each day, a small banner says the same thing. It never prints when output is piped, in notebooks, or in CI. Silence it for good with `SET datazoo_banner = false;` or `DATAZOO_NO_BANNER=1`.

## Telemetry

Anonymous, opt-out usage telemetry (which backends/functions are used) — no hosts, keys, ports, or SQL ever leave the machine. Turn it off with `SET erpl_telemetry_enabled = false;`. Full details: [TELEMETRY.md](TELEMETRY.md).

## Build from Source

```sh
git clone --recurse-submodules https://github.com/DataZooDE/quack-tunnel
cd quack-tunnel
make release                    # 'both' (SSH+Tailscale+NetBird); bootstraps Go as needed
MESH_BACKEND=ssh make release   # SSH-only, no Go — fastest
```

See [docs/guides/building.md](docs/guides/building.md).

## Design & Architecture

Architecture decisions and the real-service, no-mock test suite:
[BRD](docs/design/BRD.md) · [HLD](docs/design/HLD.md) ·
[architecture decisions](docs/design/ADR.md) ·
[mesh on Windows](docs/design/ADR-013-windows-mesh.md) ·
[what is verified where](docs/design/VERIFICATION.md) ·
[footprint](docs/design/FOOTPRINT.md).

## License

BSL 1.1 (→ MPL-2.0 after the change date) — see [LICENSE](LICENSE).
