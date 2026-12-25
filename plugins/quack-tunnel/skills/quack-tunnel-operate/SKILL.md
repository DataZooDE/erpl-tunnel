---
name: quack-tunnel-operate
description: >
  Operating and troubleshooting quack_tunnel: listing tunnels with tunnels() (direction, backend, bind_addr,
  status), closing them with tunnel_close / tunnel_close_all, and fixing common failures — secret not found, SSH
  agent auth, port in use, Tailscale control-plane timeouts and untagged nodes, Headscale DERP over plain HTTP,
  NetBird default-drop firewall (NB_FORCE_USERSPACE_FIREWALL), export with nothing listening, GatewayPorts, quack
  token and DISABLE_SSL errors, one mesh per process — plus telemetry opt-out. Use when a tunnel does not connect,
  traffic does not flow, an export is unreachable, or tunnels need cleaning up.
user-invocable: false
---

# quack_tunnel — Operations & Troubleshooting Cheat Sheet

## Status and cleanup

```sql
-- check:offline
LOAD quack_tunnel;
SELECT tunnel_id, backend, direction, remote_host, remote_port, local_port, bind_addr, status, healthy FROM tunnels();
```

Closing (both idempotent):

```text
PRAGMA tunnel_close(<tunnel_id>);   -- one tunnel
PRAGMA tunnel_close_all;            -- every import and export of this process
```

Tunnels live as long as the DuckDB process.

## Symptoms

| Symptom | Cause | Fix |
|---|---|---|
| `Tunnel: secret 'X' not found` | Secret not created (or other name) | `CREATE SECRET X (TYPE tunnel, …)` first |
| `SSH agent authentication is not supported` | Agent auth | `auth_method 'key'` + `private_key_path`, or `'password'` |
| `host key verification FAILED … expected SHA256:…, but the server presented SHA256:…` | Server key differs from `host_key_fingerprint` (interception, or the key changed); nothing was sent | Confirm the new key with the server's admin, then update the secret |
| `WARNING: the SSH host key of … was NOT verified` in the pragma `message` | Secret has no `host_key_fingerprint` | Check the shown fingerprint out-of-band (`ssh-keyscan … \| ssh-keygen -lf -`), add it to the secret |
| `Invalid host_key_fingerprint` | MD5 or truncated value | The `SHA256:…` form `ssh-keygen -lf` prints |
| `local port N is already in use` | Port taken | Another `local_port`, and re-point the client (SAP: `GWSERV`) |
| `tsnet.Up: context deadline exceeded` | Control server unreachable | Check `control_url`; from a container `127.0.0.1` is the container |
| Tailscale registration refused, or tags missing | `tag:quack-tunnel` (or a role tag) not owned in `tagOwners` / not on the key | Own the tags, regenerate the key with them; check `tunnel_self(...).tags` |
| Enrolled but no traffic (Headscale) | Embedded DERP is plain HTTP | Same-subnet direct connections work; front Headscale with TLS |
| NetBird `Connected` but nothing flows | Default-drop iptables firewall without `ip_set_hash_net` | `NB_FORCE_USERSPACE_FIREWALL=true` in the process environment |
| NetBird `groups` / `ephemeral` have no effect | Both come from the setup key | Set them on the key |
| `nothing is listening on 127.0.0.1:N` (SSH export) | Local service not started | Start it, then export. Mesh exports do not check — start the service first anyway |
| `remote_host applies only to the ssh backend` | Mesh export | Drop `remote_host`; peers use `tunnel_self` |
| SSH server refused the remote port | sshd forwarding policy, taken port, port < 1024 | `AllowTcpForwarding yes`, free port > 1024, or `remote_port = 0` |
| `healthy` is false, `status` says `the SSH connection to … was lost` | Server restarted or network cut; a tunnel does not reconnect | `tunnel_close` it, then open a new one |
| `status` ends with `the last connection failed: …` | The tunnel works, but its target refused or did not answer | Fix the target; the next connection that works clears it |
| Export reachable only on the SSH server | Default, and `GatewayPorts no` | `GatewayPorts clientspecified` + `remote_host = '0.0.0.0'` (or `GatewayPorts yes`) |
| Peer: TLS/handshake error on quack `ATTACH` | quack defaults to HTTPS remotely | `DISABLE_SSL true` |
| Peer: `schema "lake" does not exist` | quack serves only the default catalog | Views in `main` |
| Error mentioning the other mesh | One mesh per process | Separate processes for Tailscale and NetBird |

## Telemetry

Anonymous usage telemetry (no hosts, credentials or SQL) is on by default; turn it off with
`SET erpl_telemetry_enabled = false;` or `DATAZOO_DISABLE_TELEMETRY=1`.

This table follows the quack-tunnel troubleshooting guide:
https://github.com/DataZooDE/quack-tunnel/blob/main/docs/guides/troubleshooting.md

See also: `quack-tunnel-setup`, `quack-tunnel-import`, `quack-tunnel-export`.
