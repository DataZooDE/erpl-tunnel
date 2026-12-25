PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=quack_tunnel
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# vcpkg provides dependencies (libssh2, openssl).
VCPKG_TOOLCHAIN_PATH?=${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake

# DuckDB 2.0 requires an explicit version for release-stamped local artifacts.
# Use the checked-out release tag; CI can still override this value.
OVERRIDE_GIT_DESCRIBE ?= $(shell git -C $(PROJ_DIR)duckdb describe --tags --exact-match 2>/dev/null)

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# ---------------------------------------------------------------------------
# Convenience targets
# ---------------------------------------------------------------------------

# Run every SQL test one-by-one against the debug unittest binary (the runner
# only accepts a single test path per invocation). Integration tests self-skip
# unless the docker sshd harness is up (see test/integration/).
UNITTEST=build/debug/test/unittest
.PHONY: sql_tests
sql_tests: debug
	@for t in test/sql/*.test; do echo "== $$t =="; $(UNITTEST) --test-dir . "$$t" || exit 1; done

# Report how much of the extension's catalog surface documents itself, as an
# agent querying duckdb_functions() would see it. Report-only: always exits 0.
#
# Audits the freshly built artifact, never the installed one -- the installed
# copy is the previous release, so auditing it measures the wrong binary.
.PHONY: doc-audit
doc-audit: release
	@datazoo-banner/audit-function-docs.sh \
	  --extension $(EXT_NAME) \
	  --artifact build/release/extension/$(EXT_NAME)/$(EXT_NAME).duckdb_extension \
	  --check-examples

# Bring up / tear down the dockerised sshd + private HTTP service used by the
# SSH integration tests (real services, no mocks).
.PHONY: test_up test_down
test_up:
	cd test/integration && docker compose up -d --wait
test_down:
	cd test/integration && docker compose down -v

# SSH bastion connection details for the live integration tests (real docker
# sshd, no mocks). These are scoped to the integration targets ONLY — they are
# deliberately NOT exported globally, so the standard `make test`/`test_release`
# (which the community-extensions CI runs, with no sshd) leaves ERPL_SSH_HOST
# unset and the live-SSH sqllogictests self-skip via `require-env`. Bringing the
# harness up (`make test_up`) and running `make e2e` / `make integration_tests`
# is what exercises them. Override any of these on the command line as needed.
e2e integration_tests host_key_e2e: export ERPL_SSH_HOST ?= 127.0.0.1
e2e integration_tests host_key_e2e: export ERPL_SSH_PORT ?= 2222
e2e integration_tests host_key_e2e: export ERPL_SSH_USER ?= root
e2e integration_tests host_key_e2e: export ERPL_SSH_PASSWORD ?= testpass

# Real end-to-end payload test: forward a local port through the docker sshd
# bastion to the private HTTP service and fetch a real response with curl. Then the
# opposite: SSH servers that never answer, and a slow link that breaks. Requires
# `make test_up` first. Uses the debug build by default.
.PHONY: e2e
e2e: debug
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/e2e_http_over_tunnel.sh \
	  $(EXT_DEBUG)
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/e2e_ssh_unresponsive.sh \
	  $(EXT_DEBUG)
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/e2e_ssh_bad_link.sh \
	  $(EXT_DEBUG)

# The mirror of `e2e`: publish a local HTTP server onto the bastion with
# tunnel_export and fetch it from INSIDE the container. Requires `make test_up`.
.PHONY: ssh_export_e2e
ssh_export_e2e: debug
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/e2e_ssh_export.sh \
	  $(EXT_DEBUG)

# Host-key verification (issue #16) against the bastion's fixed host key: a wrong
# host_key_fingerprint is refused before sshd logs any authentication, a missing
# one warns with the real key, the right one connects. Requires `make test_up`.
.PHONY: host_key_e2e
host_key_e2e: debug
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/e2e_host_key.sh \
	  $(EXT_DEBUG)

# Run the SSH integration sqllogictests against the debug binary (services must be up).
.PHONY: integration_tests
integration_tests: debug
	@for t in test/sql/sap_tunnel_integration_*.test; do echo "== $$t =="; \
	  $(UNITTEST) --test-dir . "$$t" || exit 1; done

# Resolve the built extension by globbing rather than hardcoding a platform
# directory: CI resolves DUCKDB_PLATFORM to things like linux_amd64_gcc4, so a
# hardcoded .../linux_amd64/... path made these targets fail with "extension not
# found" even though the build had succeeded.
EXT_RELEASE = $(firstword $(wildcard $(PROJ_DIR)build/release/repository/*/*/quack_tunnel.duckdb_extension))
# Prefer a system duckdb, else the one we just built. CI has no duckdb on PATH, so
# a bare `command -v duckdb` yields an empty string and the harnesses end up
# mounting "" into their containers ("invalid spec: :/duckdb:ro").
DUCKDB_CLI = $(firstword $(shell command -v duckdb) $(wildcard $(PROJ_DIR)build/release/duckdb))
EXT_DEBUG   = $(firstword $(wildcard $(PROJ_DIR)build/debug/repository/*/*/quack_tunnel.duckdb_extension))

# --- Mesh backend spikes / proofs (need MESH_BACKEND != ssh) ----------------
# Standalone dlopen spike (BRD R1): build the Tailscale shim and prove a Go
# c-shared library loads and executes via dlopen. No DuckDB, no network.
.PHONY: spike
spike:
	cd shim/ts && CGO_ENABLED=1 GOFLAGS=-mod=mod GOTOOLCHAIN=local \
	  go build -buildmode=c-shared -o ts_shim.so .
	cc -o shim/spike_dlopen shim/spike_dlopen.c -ldl
	shim/spike_dlopen shim/ts/ts_shim.so

# Lazy-dlopen + zero-Go proof against the built extension (HLD §6.5/§8.8).
# Requires a mesh build, e.g.:  MESH_BACKEND=tailscale make debug lazy_load_test
.PHONY: lazy_load_test
lazy_load_test:
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/lazy_mesh_load.sh \
	  $(EXT_DEBUG)

# quack_tunnel_shim_directory on a noexec /tmp: the default extraction fails, the
# setting pointing at an exec-allowed directory makes activation work. Runs in an
# unprivileged user+mount namespace (unshare -rm); skips where that is unavailable.
# Needs a mesh build:  MESH_BACKEND=tailscale make debug shim_dir_test
.PHONY: shim_dir_test
shim_dir_test:
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/shim_directory_noexec.sh \
	  $(EXT_DEBUG)

# quack_tunnel_shim_directory: the value set at session start is used, relative
# paths are rejected, and (Unix) a shared directory without the sticky bit or a
# symlinked one is refused. Needs a mesh build:  MESH_BACKEND=tailscale make debug shim_dir_checks_test
.PHONY: shim_dir_checks_test
shim_dir_checks_test:
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/shim_directory_checks.sh \
	  $(EXT_DEBUG)

# Real Tailscale enrollment against a hermetic Headscale (ADR-009). Needs a
# tailscale build:  MESH_BACKEND=tailscale make debug mesh_e2e
.PHONY: mesh_e2e mesh_up mesh_down
mesh_up:
	cd test/integration/headscale && docker compose up -d --wait
mesh_down:
	cd test/integration/headscale && docker compose down -v
mesh_e2e:
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/mesh_e2e_headscale.sh \
	  $(EXT_DEBUG)

# Single-mesh latch proof (ADR-011). Needs a 'both' build:
#   MESH_BACKEND=both make debug latch_test
.PHONY: latch_test
latch_test:
	DUCKDB_BIN=$(PROJ_DIR)build/debug/duckdb \
	  test/integration/single_mesh_latch.sh \
	  $(EXT_DEBUG)

# Zero-dependency proof (NFR-1/M5): the loadable file links only glibc, and loads
# in a bare, network-isolated container. Needs a RELEASE build: `make release`.
.PHONY: zero_dep
zero_dep:
	DUCKDB_BIN=$(DUCKDB_CLI) \
	  test/integration/zero_dependency.sh \
	  $(EXT_RELEASE)

# Tailscale data-plane test (Tier 2): real WireGuard traffic to an official
# kernel-TUN tailscale peer. Needs a RELEASE tailscale/both build + docker.
#   MESH_BACKEND=tailscale make release ts_dataplane
.PHONY: ts_dataplane
ts_dataplane:
	DUCKDB_BIN=$(DUCKDB_CLI) \
	  test/integration/mesh_dataplane_tailscale.sh \
	  $(EXT_RELEASE)

# NetBird data-plane test (Tier 2): real WireGuard to an official kernel-TUN peer,
# no-IdP self-hosted control plane (seeded store). Builds the seeder if needed.
# Needs a RELEASE netbird/both build + docker.
#   MESH_BACKEND=netbird make release nb_dataplane
.PHONY: nb_dataplane nb_seeder
nb_seeder:
	cd test/integration/netbird/seeder && \
	  CGO_ENABLED=1 GOFLAGS=-mod=mod GOTOOLCHAIN=local go build -o seeder .
nb_dataplane: nb_seeder
	DUCKDB_BIN=$(DUCKDB_CLI) \
	  test/integration/mesh_dataplane_netbird.sh \
	  $(EXT_RELEASE)

# THE acceptance test for tunnel_export: a peer on the tailnet ATTACHes to this
# DuckDB over the quack protocol and runs a real query. Needs a RELEASE
# tailscale/both build, docker, and network access to fetch quack once.
#   MESH_BACKEND=tailscale make release quack_export
.PHONY: quack_export
quack_export:
	DUCKDB_BIN=$(DUCKDB_CLI) \
	  test/integration/quack_over_mesh.sh \
	  $(EXT_RELEASE)

# The same acceptance test on NetBird. Separate from quack_export because NetBird
# adds inbound access policy, which the Tailscale run never exercises.
#   MESH_BACKEND=netbird make release nb_seeder quack_export_netbird
.PHONY: quack_export_netbird
quack_export_netbird: nb_seeder
	DUCKDB_BIN=$(DUCKDB_CLI) \
	  test/integration/quack_over_netbird.sh \
	  $(EXT_RELEASE)

# Fast, DuckDB-free C++ unit tests (Catch2, bundled with duckdb): the pure
# mesh-peers JSON parser, the verified mesh-shim cache (real files) and the socket
# helpers. Seconds; no vcpkg, no docker — just needs the duckdb submodule.
.PHONY: core_tests
core_tests:
	mkdir -p build
	g++ -std=c++17 -O0 -g \
	    -Iduckdb/src/include -Isrc/include -Iduckdb/third_party/yyjson/include -Iduckdb/third_party/catch \
	    test/cpp/test_mesh_peers_json.cpp src/mesh_peers_json.cpp duckdb/third_party/yyjson/yyjson.cpp \
	    -o build/core_tests
	build/core_tests
	g++ -std=c++17 -O0 -g \
	    -Isrc/include -Iduckdb/third_party/catch \
	    test/cpp/test_shim_cache.cpp src/shim_cache.cpp \
	    -o build/core_tests_shim_cache
	build/core_tests_shim_cache
	g++ -std=c++17 -O0 -g -fsanitize=address \
	    -Isrc/include -Iduckdb/third_party/catch \
	    test/cpp/test_socket_compat.cpp \
	    -o build/core_tests_socket_compat
	build/core_tests_socket_compat

# Check the Claude Code plugin (plugins/quack-tunnel/) and README against the built
# extension: every tunnel_* name registered, every skill reference resolves, every
# tunnel secret accepted, every `-- check:offline` fence runs. Offline. Needs a
# mesh-enabled build (MESH_BACKEND=both); CI runs it in mesh-tests.yml.
.PHONY: check-skills
check-skills: release
	python3 scripts/check_skill_docs.py
