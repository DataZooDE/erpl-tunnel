# Getting started

Reach a service that isn't directly reachable from your DuckDB session — in three
statements.

## Install

```sql
INSTALL quack_tunnel FROM community;
LOAD quack_tunnel;
```

## The idea

`quack_tunnel` carries TCP over one of three transports (SSH, Tailscale, NetBird),
in whichever direction you need:

- **`tunnel_import`** — *consume* a service that lives elsewhere. It opens a local
  listener on `127.0.0.1:<local_port>` and forwards to a remote `host:port`. Point
  any client — `httpfs`, `erpl_rfc`, another DuckDB — at `localhost:<local_port>`.
- **`tunnel_export`** — *offer* a local port to the network, so others can reach
  in. This is how you let a peer query *this* DuckDB.

Start with import; it is the common case. Three steps, always the same shape:

1. **`CREATE SECRET`** — where to connect and how to authenticate.
2. **`PRAGMA tunnel_import(...)`** — open the tunnel.
3. **Use `localhost:<local_port>`** — query as if the service were local.

## Your first tunnel (SSH)

Say there's an HTTP service you can only reach *through* an SSH bastion:

```sql
-- 1. the credential
CREATE SECRET bastion (TYPE ssh_tunnel,
    host 'bastion.example.com', user 'jump', password 'secret',
    -- or: private_key_path '/home/me/.ssh/id_ed25519', passphrase '…'
    -- the server's host key, from: ssh-keyscan -p 22 bastion.example.com 2>/dev/null | ssh-keygen -lf -
    host_key_fingerprint 'SHA256:57vu13dj2yi7gd0ERv87El7PwaTsEfigPRyHu4v1mNo');

-- 2. open the tunnel: localhost:9000  ->  bastion  ->  internal-http:8000
PRAGMA tunnel_import(secret = 'bastion',
    remote_host = 'internal-http', remote_port = 8000, local_port = 9000);

-- 3. use it
SELECT * FROM read_csv_auto('http://localhost:9000/data.csv');
```

Without `host_key_fingerprint` the tunnel still opens, but the pragma's `message`
warns that the server's host key was not verified and shows the fingerprint to pin.
A wrong fingerprint refuses the connection before any password or key is sent —
see [Security notes](security.md#ssh-host-keys--pin-them-with-host_key_fingerprint).

Manage tunnels:

```sql
SELECT * FROM tunnels();     -- tunnel_id, backend, remote_host, local_port, bind_addr, status
PRAGMA tunnel_close(1);      -- close one
PRAGMA tunnel_close_all;     -- close all (idempotent — safe if none are open)
```

## Going through a mesh instead of a bastion

If the service is on a **Tailscale** or **NetBird** network, swap the secret — the
`tunnel_import` call is identical. The only new thing you need is one credential
that lets this DuckDB node join the network without an interactive login:

| Network | What you need | Where |
|---|---|---|
| Tailscale | an **auth key** (`tskey-auth-…`) | admin console → Settings → **Keys** → *Generate auth key…*, with **Reusable** and **Ephemeral** on, **Tags** empty at first — [step by step](tailscale.md#1-get-an-auth-key) |
| NetBird | a **setup key** (a UUID) | dashboard → **Setup Keys** → *Create Setup Key*, **Reusable**; then confirm **Access Control** allows the traffic — [step by step](netbird.md#1-get-a-setup-key) |

Both keys are shown **once**, so copy them when created. They go straight into the
secret and are redacted from `duckdb_secrets()` afterwards.

Before dialing, you can discover what's reachable:

```sql
SELECT host_name, mesh_ip, online FROM tunnel_peers(secret = 'ts');
```

## The other direction: letting others reach you

When *this* DuckDB is the thing worth reaching, export a port instead. On a mesh
there is no host to name — the service appears on your own node's address:

```sql
-- serve the quack protocol locally, then publish it on the tailnet
INSTALL quack; LOAD quack;
CALL quack_serve('quack:127.0.0.1:9494', allow_other_hostname => true);
PRAGMA tunnel_export(secret = 'ts', local_port = 9494);

SELECT * FROM tunnel_self(secret = 'ts');   -- the address to hand your peer
```

Any peer on the network can then query you:

```sql
ATTACH 'quack:100.x.y.z:9494' AS remote (TYPE quack, TOKEN '…', DISABLE_SSL true);
SELECT * FROM remote.main.my_table;
```

`DISABLE_SSL true` is required — the quack client defaults to HTTPS for a non-local
address, and the mesh already encrypts the hop.

Over SSH, `tunnel_export` is a remote-forward (`ssh -R`): the SSH server binds the
port on its loopback; `remote_host` chooses another bind address there.

## Good defaults, and how to change them

- The listener binds **loopback** (`127.0.0.1`). Pass `bind_all = true` to
  `tunnel_import` to listen on all interfaces.
- `timeout` (seconds, default 60) bounds each step of `tunnel_import`: connecting to
  the SSH server, handshake, login and waiting for the listener. Then you get an
  actionable error.
- Secrets **redact** every sensitive field in `duckdb_secrets()`.

## When something goes wrong

Errors are written to be actionable — they name the likely cause and the fix. If
you're stuck, the [troubleshooting guide](troubleshooting.md) lists the real ones
(and the mesh-specific gotchas).

Next: [Tailscale](tailscale.md) · [NetBird](netbird.md) · [discovery](discovery.md)
· [security](security.md).
