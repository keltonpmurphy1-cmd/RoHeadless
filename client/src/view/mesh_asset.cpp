#include "view/mesh_asset.h"

#include "common/asset_path.h"

#include <curl/curl.h>
#include <zlib.h>

#include <draco/compression/decode.h>
#include <draco/mesh/mesh.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>

namespace rbxclient {

namespace {

std::string cookie_header(const std::string& cookie) {
    if (cookie.find('=') != std::string::npos)
        return cookie;
    return ".ROBLOSECURITY=" + cookie;
}

constexpr char kMagicV2[] = "version 2.00\n";
constexpr char kMagicV5[] = "version 5.00\n";
constexpr char kMagicV6[] = "version 6.00\n";
constexpr char kMagicV7[] = "version 7.00\n";
constexpr size_t kMagicBytes = sizeof(kMagicV2) - 1; // both versions: 13
constexpr size_t kMaxVertexBytes = 40;

uint16_t read_u16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

uint32_t read_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

float read_f32(const uint8_t* p) {
    uint32_t bits = read_u32(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void fail(std::string* error, const char* text) {
    if (error)
        *error = text;
}

bool digits_only(const std::string& text) {
    if (text.empty())
        return false;
    for (char c : text)
        if (c < '0' || c > '9')
            return false;
    return true;
}

bool asset_id_url(const std::string& uri, std::string* url) {
    constexpr char prefix[] = "rbxassetid://";
    if (uri.rfind(prefix, 0) != 0)
        return false;
    const std::string id = uri.substr(sizeof(prefix) - 1);
    if (!digits_only(id))
        return false;
    *url = "https://roblox.com" + id;
    return true;
}

// Join scripts and replicated Content values use all three spellings for
// the same asset.  Normalise the website form to the delivery endpoint so a
// MeshPart does not depend on which one the server happened to send.
bool website_asset_url(const std::string& uri, std::string* url) {
    const size_t id_at = uri.find("id=");
    if (uri.rfind("https://roblox.com", 0) != 0 &&
        uri.rfind("http://roblox.com", 0) != 0)
        return false;
    if (id_at == std::string::npos)
        return false;
    const std::string id = uri.substr(id_at + 3);
    if (!digits_only(id))
        return false;
    *url = "https://roblox.com" + id;
    return true;
}

bool roblox_asset_host(const std::string& url) {
    return url.rfind("https://roblox.com", 0) == 0;
}

bool gunzip(const std::vector<uint8_t>& in, std::vector<uint8_t>* out,
            std::string* error) {
    out->clear();
    if (in.size() < 2 || in[0] != 0x1f || in[1] != 0x8b) {
        *out = in;
        return true;
    }
    z_stream stream{};
    if (inflateInit2(&stream, 15 + 16) != Z_OK) {
        fail(error, "asset: zlib init failed");
        return false;
    }
    stream.next_in = const_cast<Bytef*>(in.data());
    stream.avail_in = uInt(in.size());
    out->resize(std::max<size_t>(in.size() * 4, 4096));
    int rc = Z_OK;
    while (rc == Z_OK) {
        if (stream.total_out == out->size())
            out->resize(out->size() * 2);
        stream.next_out = out->data() + stream.total_out;
        stream.avail_out = uInt(out->size() - stream.total_out);
        rc = inflate(&stream, Z_NO_FLUSH);
        if (rc == Z_OK && stream.avail_in == 0 && stream.avail_out > 0)
            rc = Z_BUF_ERROR;
    }
    out->resize(stream.total_out);
    inflateEnd(&stream);
    if (rc != Z_STREAM_END) {
        fail(error, "asset: gzip stream is truncated");
        out->clear();
        return false;
    }
    return true;
}

struct FetchBuffer {
    std::vector<uint8_t> bytes;
    bool overflow = false;
    static constexpr size_t kLimit = 64 * 1024 * 1024;
};

size_t curl_write(char* data, size_t size, size_t count, void* user) {
    FetchBuffer* body = static_cast<FetchBuffer*>(user);
    const size_t n = size * count;
    if (body->bytes.size() + n > FetchBuffer::kLimit) {
        body->overflow = true;
        return 0;
    }
    body->bytes.insert(body->bytes.end(), (uint8_t*)data, (uint8_t*)data + n);
    return n;
}

bool fetch_once(const std::string& url, const std::string& cookie,
                FetchBuffer* body, long* status, std::string* redirect,
                std::string* error) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        fail(error, "asset request: curl init failed");
        return false;
    }
    struct curl_slist* headers = nullptr;
    if (!cookie.empty() && roblox_asset_host(url))
        headers = curl_slist_append(
            headers, ("Cookie: " + cookie_header(cookie)).c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, body);
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    char* location = nullptr;
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
    if (location)
        *redirect = location;
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        if (error)
            *error = std::string("asset request failed: ") +
                     curl_easy_strerror(rc) +
                     (body->overflow ? " (asset too large)" : "");
        return false;
    }
    return true;
}

// Shared vertex/face reader for the v2 and v5 containers.  Both store
// position at +0, normal at +12 and UV at +24 in 36/40-byte records; v5 may
// insert per-vertex skin envelopes before the face table.
bool read_mesh_payload(const uint8_t* data, size_t size, size_t start,
                       uint32_t vertex_count, uint32_t face_count,
                       size_t vertex_stride, size_t skin_bytes, MeshAsset* out,
                       std::string* error) {
    if (vertex_stride < 32 || vertex_stride > kMaxVertexBytes)
        return false;
    if (vertex_count == 0 || face_count == 0 ||
        vertex_count > std::numeric_limits<uint32_t>::max() / vertex_stride)
        return false;
    const size_t vertex_bytes = size_t(vertex_count) * vertex_stride;
    const size_t index_bytes = size_t(face_count) * 3 * sizeof(uint32_t);
    if (start > size || vertex_bytes > size - start ||
        skin_bytes > size - start - vertex_bytes ||
        index_bytes > size - start - vertex_bytes - skin_bytes) {
        fail(error, "mesh: truncated vertex or index data");
        return false;
    }

    MeshAsset mesh;
    mesh.vertices.reserve(size_t(vertex_count) * 8);
    mesh.indices.reserve(size_t(face_count) * 3);
    mesh.min[0] = mesh.min[1] = mesh.min[2] =
        std::numeric_limits<float>::max();
    mesh.max[0] = mesh.max[1] = mesh.max[2] =
        std::numeric_limits<float>::lowest();
    const uint8_t* vertex = data + start;
    for (uint32_t i = 0; i < vertex_count; ++i, vertex += vertex_stride) {
        for (int c = 0; c < 3; ++c) {
            const float p = read_f32(vertex + c * 4);
            mesh.min[c] = std::min(mesh.min[c], p);
            mesh.max[c] = std::max(mesh.max[c], p);
            mesh.vertices.push_back(p);
        }
        // Position, normal and UV are the fields the renderer needs; the
        // remaining floats are tangent/color/padding.
        for (int c = 3; c < 8; ++c)
            mesh.vertices.push_back(read_f32(vertex + c * 4));
    }
    const uint8_t* indices =
        data + start + vertex_bytes + skin_bytes;
    for (uint32_t i = 0; i < face_count * 3; ++i) {
        const uint32_t index = read_u32(indices + size_t(i) * 4);
        if (index >= vertex_count) {
            fail(error, "mesh: index is out of range");
            return false;
        }
        mesh.indices.push_back(index);
    }
    mesh.valid = true;
    *out = std::move(mesh);
    return true;
}

bool decode_draco_mesh(const uint8_t* data, size_t size, MeshAsset* out,
                       std::string* error) {
    draco::DecoderBuffer buffer;
    buffer.Init(reinterpret_cast<const char*>(data), size);
    draco::Decoder decoder;
    auto decoded = decoder.DecodeMeshFromBuffer(&buffer);
    if (!decoded.ok()) {
        fail(error, "mesh: Draco decode failed");
        return false;
    }
    std::unique_ptr<draco::Mesh> mesh = std::move(decoded).value();
    if (!mesh || mesh->num_faces() == 0 || mesh->num_points() == 0) {
        fail(error, "mesh: Draco mesh has no geometry");
        return false;
    }

    const draco::PointAttribute* position =
        mesh->GetNamedAttribute(draco::GeometryAttribute::POSITION);
    const draco::PointAttribute* normal =
        mesh->GetNamedAttribute(draco::GeometryAttribute::NORMAL);
    const draco::PointAttribute* uv =
        mesh->GetNamedAttribute(draco::GeometryAttribute::TEX_COORD);
    if (!position || !normal || !uv) {
        // Roblox's Draco stream omits attribute names.  Position is the
        // first 3-component float attribute; the next 3-component one is the
        // normal and the 2-component one is UV.
        for (int i = 0; i < mesh->num_attributes(); ++i) {
            const draco::PointAttribute* a = mesh->attribute(i);
            if (!a || a->data_type() != draco::DT_FLOAT32)
                continue;
            if (a == position || a == normal || a == uv)
                continue;
            if (!position && a->num_components() == 3) {
                position = a;
            } else if (a->num_components() == 3 && !normal) {
