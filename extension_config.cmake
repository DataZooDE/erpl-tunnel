# This file is included by DuckDB's build system. It specifies which extension to load.

# GCC 14+ (the rolling ci-tools Linux image) emits STB_GNU_UNIQUE defs for ODR-used
# DuckDB class statics, which collide with core's strong defs at link (fails duckdb's
# own tools/plan_serializer). Apply -fno-gnu-unique globally on GCC so they become weak
# COMDAT defs. Kept here (not only in MainDistributionPipeline.yml) so builders that
# don't pass extra_extension_config — notably duckdb/community-extensions — also get it.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-gnu-unique")
endif()

# Mesh backend bundle selection (ADR-012), per platform:
#   glibc Linux + macOS + Windows -> 'both' (ssh + tailscale + netbird; the runtime
#                          picks one mesh via the single-mesh latch and loads its
#                          shim lazily).
#   musl / wasm          -> 'ssh'  (no Go cgo c-shared there).
#
# Windows carried 'ssh' until the stream pair stopped depending on AF_UNIX
# socketpair (shim/meshpair) and the loader learned LoadLibraryW. Without a
# mingw-w64 gcc for cgo the build now FAILS rather than quietly producing an
# SSH-only artifact (ERPL_REQUIRE_MESH defaults ON — see CMakeLists.txt); ask for
# SSH-only explicitly with ERPL_DISABLE_WINDOWS_MESH or MESH_BACKEND=ssh.
# One extension name, per-platform backend set. Override with `MESH_BACKEND=... make`.
if(DEFINED ENV{MESH_BACKEND})
    set(_erpl_mesh "$ENV{MESH_BACKEND}")
else()
    set(_erpl_mesh "both")
    if((WIN32 OR CMAKE_SYSTEM_NAME MATCHES "Windows") AND DEFINED ENV{ERPL_DISABLE_WINDOWS_MESH})
        set(_erpl_mesh "ssh")
    endif()
    # musl / wasm targets have no Go cgo c-shared — SSH-only there too.
    if("$ENV{DUCKDB_PLATFORM}" MATCHES "musl|wasm" OR "${DUCKDB_PLATFORM}" MATCHES "musl|wasm")
        set(_erpl_mesh "ssh")
    endif()
endif()
set(MESH_BACKEND "${_erpl_mesh}" CACHE STRING "mesh backends to bundle" FORCE)
message(STATUS "quack_tunnel: MESH_BACKEND=${MESH_BACKEND} (platform=${CMAKE_SYSTEM_NAME}/$ENV{DUCKDB_PLATFORM})")

# DuckDB v1.5.6 stamps the short commit SHA instead of the release tag: its duckdb_extension_generate_version
# passes --match '${VERSIONING_TAG_MATCH}' with literal single quotes, so no tag ever matches. Pass the version
# explicitly when HEAD is on a vX.Y.Z tag (2.0.x detects it correctly too; this keeps both lines identical).
set(QUACK_TUNNEL_EXT_VERSION "")
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --always --match "v*.*.*"
        WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
        RESULT_VARIABLE QUACK_TUNNEL_GIT_RESULT
        OUTPUT_VARIABLE QUACK_TUNNEL_GIT_DESCRIBE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(QUACK_TUNNEL_GIT_RESULT EQUAL 0 AND QUACK_TUNNEL_GIT_DESCRIBE MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+(-[a-zA-Z0-9\\.]+)?$")
        set(QUACK_TUNNEL_EXT_VERSION "${QUACK_TUNNEL_GIT_DESCRIBE}")
    endif()
endif()

# Extension from this repo
if(QUACK_TUNNEL_EXT_VERSION STREQUAL "")
    duckdb_extension_load(quack_tunnel
        SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    )
else()
    message(STATUS "quack_tunnel extension version ${QUACK_TUNNEL_EXT_VERSION}")
    duckdb_extension_load(quack_tunnel
        SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
        EXTENSION_VERSION ${QUACK_TUNNEL_EXT_VERSION}
    )
endif()
