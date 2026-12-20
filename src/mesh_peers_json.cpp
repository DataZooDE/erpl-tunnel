#include "mesh_peers_json.hpp"

#include "yyjson.hpp"

#include <cctype>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {

namespace {
// Length-aware: preserve the full string even if it contains an embedded NUL
// (untrusted input from the Go shim; std::string(const char*) would truncate).
std::string JsonStr(yyjson_val *obj, const char *key) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && yyjson_is_str(v)) {
        return std::string(yyjson_get_str(v), yyjson_get_len(v));
    }
    return std::string();
}
} // namespace

std::vector<MeshPeer> ParseMeshPeersJson(const std::string &json) {
    std::vector<MeshPeer> rows;
    if (json.empty()) {
        return rows;
    }
    yyjson_doc *doc = yyjson_read(json.c_str(), json.size(), 0);
    if (!doc) {
        return rows; // malformed → empty (untrusted input, defensive)
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_arr(root)) {
        size_t idx, max;
        yyjson_val *el;
        yyjson_arr_foreach(root, idx, max, el) {
            if (!yyjson_is_obj(el)) {
                continue; // skip non-object elements
            }
            MeshPeer r;
            r.backend = JsonStr(el, "backend");
            r.host_name = JsonStr(el, "host_name");
            r.dns_name = JsonStr(el, "dns_name");
            r.mesh_ip = JsonStr(el, "mesh_ip");
            yyjson_val *online = yyjson_obj_get(el, "online");
            r.online = online && yyjson_is_true(online);
            yyjson_val *tags = yyjson_obj_get(el, "tags");
            if (tags && yyjson_is_arr(tags)) {
                size_t ti, tmax;
                yyjson_val *tv;
                yyjson_arr_foreach(tags, ti, tmax, tv) {
                    if (yyjson_is_str(tv)) {
                        r.tags.emplace_back(yyjson_get_str(tv), yyjson_get_len(tv));
                    }
                }
            }
            rows.push_back(std::move(r));
        }
    }
    yyjson_doc_free(doc);
    return rows;
}

std::string NormalizeMeshTag(const std::string &raw) {
    size_t start = 0;
    while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start]))) {
        start++;
    }
    size_t end = raw.size();
    while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1]))) {
        end--;
    }
    if (start == end) {
        return std::string();
    }
    std::string normalized;
    normalized.reserve((end - start) + 4);
    for (size_t i = start; i < end; i++) {
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[i]))));
    }
    if (normalized.rfind("tag:", 0) != 0) {
        normalized.insert(0, "tag:");
    }
    if (normalized == "tag:") {
        return std::string();
    }
    return normalized;
}

std::vector<MeshPeer> FilterMeshPeers(const std::vector<MeshPeer> &rows, const std::string &tag,
                                      bool online_only) {
    const std::string wanted_tag = NormalizeMeshTag(tag);
    std::vector<MeshPeer> filtered;
    filtered.reserve(rows.size());
    for (const auto &row : rows) {
        if (online_only && !row.online) {
            continue;
        }
        if (!wanted_tag.empty()) {
            bool matched = false;
            for (const auto &t : row.tags) {
                if (NormalizeMeshTag(t) == wanted_tag) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                continue;
            }
        }
        filtered.push_back(row);
    }
    return filtered;
}

} // namespace duckdb
