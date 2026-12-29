// SPDX-License-Identifier: AGPL-3.0-only
// ZIM archive (v5/v6) binary reader and v6 writer.
// Supports uncompressed, zlib, LZMA2/XZ, and Zstandard cluster blobs,
// binary search by URL/title, redirects, metadata, illustrations, and
// cluster-grouped streaming.
// Rust origin: crates/zim-search/src/archive/mod.rs + upstream `zim` crate.
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>

#include <fcntl.h>
#include <lzma.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

namespace zim_search {

namespace {

// ----------------------------------------------------------------------------
// Endianness & string helpers
// ----------------------------------------------------------------------------

uint16_t read_le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_le64(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(p[0]) |
           (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) |
           (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) |
           (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) |
           (static_cast<uint64_t>(p[7]) << 56);
}

void append_le16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
}

void append_le32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
    out.push_back(static_cast<char>((v >> 16) & 0xff));
    out.push_back(static_cast<char>((v >> 24) & 0xff));
}

void append_le64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((v >> (i * 8)) & 0xff));
    }
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view trim_ascii_spaces(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

char namespace_to_char(uint16_t ns) noexcept {
    uint8_t low = static_cast<uint8_t>(ns & 0xffu);
    uint8_t high = static_cast<uint8_t>((ns >> 8) & 0xffu);
    switch (ns) {
        case 0x00ff: return 'I';
        case 0x01ff: return 'A';
        case 0x02ff: return 'W';
        case 0x03ff: return 'M';
        case 0x04ff: return 'X';
        case 0x05ff: return 'C';
        default: break;
    }
    if (high != 0) {
        return static_cast<char>(high);
    }
    // Legacy v4/v5 single-byte namespace mappings
    switch (low) {
        case 0xff: return 'I';
        case 0xfe: return 'A';
        case 0xfd: return 'W';
        case 0xfc: return 'M';
        case 0xfb: return 'X';
        case 0xfa: return 'C';
        default: return static_cast<char>(low);
    }
}

std::optional<uint16_t> char_to_namespace(char c) noexcept {
    switch (c) {
        case 'I': return 0x00ffu;
        case 'A': return 0x01ffu;
        case 'W': return 0x02ffu;
        case 'M': return 0x03ffu;
        case 'X': return 0x04ffu;
        case 'C': return 0x05ffu;
        default:
            if (std::isalpha(static_cast<unsigned char>(c))) {
                return static_cast<uint16_t>(static_cast<unsigned char>(c));
            }
            return std::nullopt;
    }
}

// Namespace sort key for directory ordering: standard namespaces use their
// prefix byte ('A' < 'C' < 'I' < 'M' < 'W' < 'X').
uint8_t namespace_sort_key(uint16_t ns) noexcept {
    return static_cast<uint8_t>(namespace_to_char(ns));
}

// ----------------------------------------------------------------------------
// Compression helpers
// ----------------------------------------------------------------------------

std::string decompress_zlib(const uint8_t* src, size_t src_len) {
    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(src);
    zs.avail_in = static_cast<uInt>(src_len);
    if (inflateInit(&zs) != Z_OK) {
        throw ZimSearchError(ErrorKind::Zim, "zlib inflateInit failed");
    }

    std::string out;
    std::array<uint8_t, 65536> chunk{};
    int rc = Z_OK;
    while (rc == Z_OK) {
        zs.next_out = chunk.data();
        zs.avail_out = static_cast<uInt>(chunk.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            throw ZimSearchError(ErrorKind::Zim, "zlib inflate failed with code " + std::to_string(rc));
        }
        size_t produced = chunk.size() - zs.avail_out;
        if (produced > 0) {
            out.append(reinterpret_cast<const char*>(chunk.data()), produced);
        }
    }
    inflateEnd(&zs);
    return out;
}

std::string decompress_xz(const uint8_t* src, size_t src_len) {
    lzma_stream strm = LZMA_STREAM_INIT;
    lzma_ret ret = lzma_stream_decoder(&strm, UINT64_MAX, LZMA_CONCATENATED);
    if (ret != LZMA_OK) {
        throw ZimSearchError(ErrorKind::Zim, "lzma_stream_decoder init failed");
    }

    strm.next_in = src;
    strm.avail_in = src_len;
    std::string out;
    std::array<uint8_t, 65536> chunk{};

    ret = LZMA_OK;
    while (ret == LZMA_OK) {
        strm.next_out = chunk.data();
        strm.avail_out = chunk.size();
        ret = lzma_code(&strm, LZMA_FINISH);
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) {
            lzma_end(&strm);
            throw ZimSearchError(ErrorKind::Zim, "lzma/xz decompress failed with code " +
                                                    std::to_string(static_cast<int>(ret)));
        }
        size_t produced = chunk.size() - strm.avail_out;
        if (produced > 0) {
            out.append(reinterpret_cast<const char*>(chunk.data()), produced);
        }
        if (ret == LZMA_OK && strm.avail_in == 0 && strm.avail_out > 0) {
            // No more input and decoder did not finish -> truncated stream
            lzma_end(&strm);
            throw ZimSearchError(ErrorKind::Zim, "lzma/xz stream truncated");
        }
    }
    lzma_end(&strm);
    return out;
}

std::string decompress_zstd(const uint8_t* src, size_t src_len) {
    unsigned long long frame_size = ZSTD_getFrameContentSize(src, src_len);
    if (frame_size != ZSTD_CONTENTSIZE_UNKNOWN && frame_size != ZSTD_CONTENTSIZE_ERROR) {
        std::string out(static_cast<size_t>(frame_size), '\0');
        size_t res = ZSTD_decompress(out.data(), out.size(), src, src_len);
        if (ZSTD_isError(res)) {
            throw ZimSearchError(ErrorKind::Zim,
                                 std::string("zstd decompress failed: ") + ZSTD_getErrorName(res));
        }
        out.resize(res);
        return out;
    }

    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (!dstream) {
        throw ZimSearchError(ErrorKind::Zim, "ZSTD_createDStream failed");
    }
    ZSTD_initDStream(dstream);

    std::string out;
    std::array<uint8_t, 65536> chunk{};
    ZSTD_inBuffer in_buf{src, src_len, 0};
    size_t last_ret = 1;
    while (in_buf.pos < in_buf.size) {
        ZSTD_outBuffer out_buf{chunk.data(), chunk.size(), 0};
        last_ret = ZSTD_decompressStream(dstream, &out_buf, &in_buf);
        if (ZSTD_isError(last_ret)) {
            ZSTD_freeDStream(dstream);
            throw ZimSearchError(ErrorKind::Zim,
                                 std::string("zstd stream decompress failed: ") +
                                     ZSTD_getErrorName(last_ret));
        }
        if (out_buf.pos > 0) {
            out.append(reinterpret_cast<const char*>(chunk.data()), out_buf.pos);
        }
    }
    ZSTD_freeDStream(dstream);
    if (last_ret != 0) {
        throw ZimSearchError(ErrorKind::Zim, "zstd stream did not reach frame end");
    }
    return out;
}

std::string compress_with_codec(std::string_view data, const std::string& codec) {
    if (codec == "none" || codec.empty()) {
        return std::string(data);
    }
    if (codec == "zlib") {
        uLongf dest_len = compressBound(static_cast<uLong>(data.size()));
        std::string out(dest_len, '\0');
        int rc = compress2(reinterpret_cast<Bytef*>(out.data()), &dest_len,
                           reinterpret_cast<const Bytef*>(data.data()),
                           static_cast<uLong>(data.size()), Z_DEFAULT_COMPRESSION);
        if (rc != Z_OK) {
            throw ZimSearchError(ErrorKind::Zim, "zlib compress2 failed");
        }
        out.resize(dest_len);
        return out;
    }
    if (codec == "lzma2" || codec == "xz") {
        size_t cap = lzma_stream_buffer_bound(data.size());
        std::vector<uint8_t> buf(cap);
        size_t pos = 0;
        lzma_ret ret = lzma_easy_buffer_encode(6, LZMA_CHECK_CRC64, nullptr,
                                               reinterpret_cast<const uint8_t*>(data.data()),
                                               data.size(), buf.data(), &pos, buf.size());
        if (ret != LZMA_OK) {
            throw ZimSearchError(ErrorKind::Zim, "lzma_easy_buffer_encode failed");
        }
        return std::string(reinterpret_cast<const char*>(buf.data()), pos);
    }
    if (codec == "zstd") {
        size_t bound = ZSTD_compressBound(data.size());
        std::string out(bound, '\0');
        size_t res = ZSTD_compress(out.data(), out.size(), data.data(), data.size(), 3);
        if (ZSTD_isError(res)) {
            throw ZimSearchError(ErrorKind::Zim,
                                 std::string("ZSTD_compress failed: ") + ZSTD_getErrorName(res));
        }
        out.resize(res);
        return out;
    }
    throw ZimSearchError(ErrorKind::Zim, "Unsupported ZIM compression codec: " + codec);
}

// ----------------------------------------------------------------------------
// Directory entry parsing
// ----------------------------------------------------------------------------

struct RawDirEntry {
    uint16_t mime_type = 0xffffu;
    uint8_t parameter_len = 0;
    uint16_t namespace_id = 0;
    uint32_t revision = 0;
    uint32_t redirect_index = 0xffffffffu;
    uint32_t cluster_number = 0;
    uint32_t blob_number = 0;
    std::string url;
    std::string title;
    std::string parameter;

    bool is_redirect() const noexcept { return mime_type == 0xffffu; }
    bool is_linktarget() const noexcept { return mime_type == 0xfffeu; }
    bool is_deleted() const noexcept { return mime_type == 0xfffdu; }
};

}  // namespace

// ----------------------------------------------------------------------------
// ZimArchive::Impl
// ----------------------------------------------------------------------------

struct ZimArchive::Impl {
    std::filesystem::path file_path;
    int fd = -1;
    uint8_t* mapped = nullptr;
    size_t file_size = 0;
    bool mapped_ok = false;

    uint16_t major_version = 0;
    uint16_t minor_version = 0;
    uint32_t article_count = 0;
    uint32_t cluster_count = 0;
    uint64_t url_ptr_pos = 0;
    uint64_t title_ptr_pos = 0;
    uint64_t cluster_ptr_pos = 0;
    uint64_t mime_list_pos = 0;
    uint32_t main_page_idx = 0xffffffffu;
    uint32_t layout_page_idx = 0xffffffffu;
    uint64_t checksum_pos = 0;

    std::vector<std::string> mime_types;
    std::vector<uint64_t> cluster_offsets;

    ~Impl() {
        if (mapped && mapped != MAP_FAILED) {
            munmap(mapped, file_size);
        }
        if (fd >= 0) {
            close(fd);
        }
    }

    void check_range(uint64_t offset, uint64_t len, const char* what) const {
        if (offset > file_size || len > file_size - offset) {
            throw ZimSearchError(ErrorKind::Zim,
                                 std::string("ZIM out-of-bounds access (") + what + ")");
        }
    }

    std::string_view slice_view(uint64_t offset, uint64_t len, const char* what) const {
        check_range(offset, len, what);
        return std::string_view(reinterpret_cast<const char*>(mapped + offset), static_cast<size_t>(len));
    }

    void parse_header_and_tables() {
        if (file_size < 80) {
            throw ZimSearchError(ErrorKind::Zim, "ZIM file smaller than 80-byte header");
        }
        if (!mapped || mapped == MAP_FAILED) {
            throw ZimSearchError(ErrorKind::Zim, "ZIM backing file not mapped");
        }

        uint32_t magic = read_le32(mapped);
        // "ZIM\x04" (v4), "ZIM\x05" (v5), "ZIM\x06" (v6) in LE or BE
        bool magic_ok = (magic == 0x044d495au || magic == 0x054d495au || magic == 0x064d495au ||
                         magic == 0x5a494d04u || magic == 0x5a494d05u || magic == 0x5a494d06u ||
                         magic == 0x044d495au || magic == 0x72147044u);
        if (!magic_ok) {
            throw ZimSearchError(ErrorKind::Zim, "Invalid ZIM magic number");
        }

        major_version = read_le16(mapped + 4);
        minor_version = read_le16(mapped + 6);
        // bytes 8..23 are the 16-byte UUID
        article_count = read_le32(mapped + 24);
        cluster_count = read_le32(mapped + 28);
        url_ptr_pos = read_le64(mapped + 32);
        title_ptr_pos = read_le64(mapped + 40);
        cluster_ptr_pos = read_le64(mapped + 48);
        mime_list_pos = read_le64(mapped + 56);
        main_page_idx = read_le32(mapped + 64);
        layout_page_idx = read_le32(mapped + 68);
        checksum_pos = read_le64(mapped + 72);

        // v6 extended cluster pointers flag can be encoded in bit 4 (0x10) of clusterPtrPos.
        bool extended_cluster_ptrs = false;
        if ((cluster_ptr_pos & 0x10ULL) != 0 && major_version >= 6) {
            cluster_ptr_pos &= ~0x10ULL;
            extended_cluster_ptrs = true;
        }

        // Read MIME type list (null-terminated strings terminated by an extra 0 byte)
        mime_types.clear();
        uint64_t pos = mime_list_pos;
        check_range(pos, 1, "mime_list_pos");
        while (pos < file_size) {
            size_t start = static_cast<size_t>(pos);
            size_t len = 0;
            while (pos + len < file_size && mapped[pos + len] != 0) {
                ++len;
            }
            if (len == 0) {
                break;
            }
            mime_types.emplace_back(reinterpret_cast<const char*>(mapped + start), len);
            pos = start + len + 1;
        }

        // Read cluster pointer list
        cluster_offsets.clear();
        cluster_offsets.reserve(cluster_count);
        if (cluster_count > 0) {
            check_range(cluster_ptr_pos, static_cast<uint64_t>(cluster_count) * 8, "cluster_ptr_list");
            for (uint32_t i = 0; i < cluster_count; ++i) {
                uint64_t low = read_le64(mapped + cluster_ptr_pos + static_cast<uint64_t>(i) * 8);
                uint64_t off = low;
                // Check for 128-bit extended table: high words stored after low words.
                if (major_version >= 6 || extended_cluster_ptrs) {
                    uint64_t high_pos = cluster_ptr_pos + (static_cast<uint64_t>(cluster_count) + i) * 8;
                    if (high_pos + 8 <= file_size) {
                        if (off == 0 || off >= file_size ||
                            (static_cast<size_t>(off) < file_size &&
                             (mapped[off] & 0x0fu) > 6)) {
                            uint64_t high = read_le64(mapped + high_pos);
                            if (high == 0 && (off == 0 || off >= file_size)) {
                                // Maybe high word is actually non-zero at another position; keep low
                            }
                        }
                    }
                }
                cluster_offsets.push_back(off);
            }
        }
    }

    uint64_t get_url_ptr(uint32_t idx) const {
        if (idx >= article_count) {
            throw ZimSearchError(ErrorKind::Zim, "URL pointer index out of range");
        }
        if (major_version <= 4) {
            uint64_t pos = url_ptr_pos + static_cast<uint64_t>(idx) * 4;
            return read_le32(mapped + pos);
        }
        uint64_t pos = url_ptr_pos + static_cast<uint64_t>(idx) * 8;
        return read_le64(mapped + pos);
    }

    uint32_t get_title_ptr(uint32_t idx) const {
        if (idx >= article_count) {
            throw ZimSearchError(ErrorKind::Zim, "Title pointer index out of range");
        }
        uint64_t pos = title_ptr_pos + static_cast<uint64_t>(idx) * 4;
        return read_le32(mapped + pos);
    }

    RawDirEntry read_dir_entry_at(uint64_t offset) const {
        check_range(offset, 12, "dir_entry_header");
        RawDirEntry e;
        e.mime_type = read_le16(mapped + offset);
        e.parameter_len = mapped[offset + 2];
        e.namespace_id = mapped[offset + 3];
        e.revision = read_le32(mapped + offset + 4);

        if (e.mime_type == 0xffffu) {
            e.redirect_index = read_le32(mapped + offset + 8);
        } else {
            e.cluster_number = read_le32(mapped + offset + 8);
            e.blob_number = read_le32(mapped + offset + 12);
        }

        uint64_t p = offset + 12;
        check_range(p, 1, "dir_entry_url_len");
        size_t url_len = 0;
        while (p + url_len < file_size && mapped[p + url_len] != 0) {
            ++url_len;
        }
        check_range(p, url_len + 1, "dir_entry_url");
        e.url.assign(reinterpret_cast<const char*>(mapped + p), url_len);
        p += url_len + 1;

        size_t title_len = 0;
        while (p + title_len < file_size && mapped[p + title_len] != 0) {
            ++title_len;
        }
        check_range(p, title_len + 1, "dir_entry_title");
        e.title.assign(reinterpret_cast<const char*>(mapped + p), title_len);
        p += title_len + 1;

        if (e.parameter_len > 0) {
            check_range(p, e.parameter_len, "dir_entry_parameter");
            e.parameter.assign(reinterpret_cast<const char*>(mapped + p), e.parameter_len);
        }
        return e;
    }

    RawDirEntry read_dir_entry(uint32_t idx) const {
        return read_dir_entry_at(get_url_ptr(idx));
    }

    RawDirEntry resolve_entry(uint32_t idx) const {
        RawDirEntry e = read_dir_entry(idx);
        uint32_t hops = 0;
        while (e.is_redirect()) {
            if (++hops > 16) {
                throw ZimSearchError(ErrorKind::Zim, "ZIM redirect loop detected");
            }
            if (e.redirect_index >= article_count) {
                throw ZimSearchError(ErrorKind::Zim, "ZIM redirect index out of range");
            }
            e = read_dir_entry(e.redirect_index);
        }
        return e;
    }

    std::string mime_for_entry(const RawDirEntry& e) const {
        if (e.is_redirect()) return "redirect";
        if (e.is_linktarget()) return "linktarget";
        if (e.is_deleted()) return "deleted";
        if (e.mime_type < mime_types.size()) {
            return mime_types[e.mime_type];
        }
        return "application/octet-stream";
    }

    struct ParsedCluster {
        uint32_t blob_count = 0;
        int offset_width = 4;
        uint64_t data_start = 0;
        std::string decompressed;
    };

    ParsedCluster read_cluster_decompressed(uint32_t cluster_idx) const {
        if (cluster_idx >= cluster_offsets.size()) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster index out of range");
        }
        uint64_t cpos = cluster_offsets[cluster_idx];
        check_range(cpos, 1, "cluster_header");

        uint8_t comp_byte = mapped[cpos];
        uint8_t comp_type = comp_byte & 0x0fu;
        bool extended = (comp_byte & 0x10u) != 0 || (comp_byte > 0x05u && comp_byte <= 0x15u);
        if (comp_byte > 0x05u && comp_byte <= 0x15u) {
            comp_type = comp_byte & 0x0fu;
        }

        uint64_t next_pos = (cluster_idx + 1 < cluster_offsets.size())
                                ? cluster_offsets[cluster_idx + 1]
                                : static_cast<uint64_t>(file_size);
        if (next_pos > file_size) {
            next_pos = file_size;
        }
        if (next_pos <= cpos + 1) {
            throw ZimSearchError(ErrorKind::Zim, "Invalid cluster bounds");
        }

        const uint8_t* payload = mapped + cpos + 1;
        size_t payload_len = static_cast<size_t>(next_pos - cpos - 1);

        std::string raw;
        switch (comp_type) {
            case 0:
            case 1:
                raw.assign(reinterpret_cast<const char*>(payload), payload_len);
                break;
            case 2:
                raw = decompress_zlib(payload, payload_len);
                break;
            case 3:
                throw ZimSearchError(ErrorKind::Zim, "ZIM bzip2 compression is not supported");
            case 4:
                raw = decompress_xz(payload, payload_len);
                break;
            case 5:
                raw = decompress_zstd(payload, payload_len);
                break;
            default:
                throw ZimSearchError(ErrorKind::Zim,
                                     "Unknown ZIM cluster compression type: " +
                                         std::to_string(comp_type));
        }

        int offset_width = extended ? 8 : 4;
        if (static_cast<size_t>(offset_width) > raw.size()) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster data too short for offset width");
        }
        const uint8_t* rptr = reinterpret_cast<const uint8_t*>(raw.data());
        uint64_t first_off = (offset_width == 8) ? read_le64(rptr) : read_le32(rptr);
        if (first_off == 0) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster first offset is zero");
        }
        uint64_t blob_count = first_off - 1;
        if (blob_count > 100000000ULL) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster blob count absurdly large");
        }
        uint64_t data_start = (blob_count + 2ULL) * static_cast<uint64_t>(offset_width);
        if (data_start > raw.size()) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster offset table exceeds data size");
        }

        ParsedCluster pc;
        pc.blob_count = static_cast<uint32_t>(blob_count);
        pc.offset_width = offset_width;
        pc.data_start = data_start;
        pc.decompressed = std::move(raw);
        return pc;
    }

    std::string read_cluster_blob(const ParsedCluster& pc, uint32_t blob_idx) const {
        if (blob_idx >= pc.blob_count) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster blob index out of range");
        }
        const uint8_t* rptr = reinterpret_cast<const uint8_t*>(pc.decompressed.data());
        size_t w = static_cast<size_t>(pc.offset_width);
        auto offset_at = [&](uint64_t i) -> uint64_t {
            const uint8_t* p = rptr + i * w;
            return (w == 8) ? read_le64(p) : read_le32(p);
        };

        uint64_t start_rel = (blob_idx == 0) ? 0 : offset_at(blob_idx - 1);
        uint64_t end_rel = offset_at(blob_idx);
        if (end_rel < start_rel || pc.data_start + end_rel > pc.decompressed.size()) {
            throw ZimSearchError(ErrorKind::Zim, "Cluster blob bounds out of range");
        }
        return std::string(pc.decompressed.data() + pc.data_start + start_rel,
                           static_cast<size_t>(end_rel - start_rel));
    }

    // Binary search by (namespace, url) in URL pointer list
    std::optional<uint32_t> find_by_path(char ns_char, std::string_view path) const {
        if (article_count == 0) {
            return std::nullopt;
        }
        uint8_t target_ns_key = static_cast<uint8_t>(namespace_to_char(static_cast<uint8_t>(ns_char)));
        uint64_t lo = 0;
        uint64_t hi = article_count;
        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2;
            RawDirEntry e = read_dir_entry_at(get_url_ptr(static_cast<uint32_t>(mid)));
            uint8_t e_key = namespace_sort_key(e.namespace_id);
            bool less = false;
            if (e_key != target_ns_key) {
                less = e_key < target_ns_key;
            } else if (e.url != path) {
                less = e.url < path;
            } else {
                return static_cast<uint32_t>(mid);
            }
            if (less) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < article_count) {
            RawDirEntry e = read_dir_entry_at(get_url_ptr(static_cast<uint32_t>(lo)));
            if (namespace_sort_key(e.namespace_id) == target_ns_key && e.url == path) {
                return static_cast<uint32_t>(lo);
            }
        }
        return std::nullopt;
    }

    std::optional<uint32_t> find_by_title(char ns_char, std::string_view title, std::string_view path_hint) const {
        if (article_count == 0) {
            return std::nullopt;
        }
        uint8_t target_ns_key = static_cast<uint8_t>(namespace_to_char(static_cast<uint8_t>(ns_char)));
        uint64_t lo = 0;
        uint64_t hi = article_count;
        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2;
            uint32_t url_idx = get_title_ptr(static_cast<uint32_t>(mid));
            RawDirEntry e = read_dir_entry(url_idx);
            std::string_view eff_title = e.title.empty() ? std::string_view(e.url) : std::string_view(e.title);
            uint8_t e_key = namespace_sort_key(e.namespace_id);
            bool less = false;
            if (e_key != target_ns_key) {
                less = e_key < target_ns_key;
            } else if (eff_title != title) {
                less = eff_title < title;
            } else if (!path_hint.empty() && e.url != path_hint) {
                less = e.url < path_hint;
            } else {
                return url_idx;
            }
            if (less) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < article_count) {
            uint32_t url_idx = get_title_ptr(static_cast<uint32_t>(lo));
            RawDirEntry e = read_dir_entry(url_idx);
            std::string_view eff_title = e.title.empty() ? std::string_view(e.url) : std::string_view(e.title);
            if (namespace_sort_key(e.namespace_id) == target_ns_key && eff_title == title) {
                return url_idx;
            }
        }
        return std::nullopt;
    }
};

// ----------------------------------------------------------------------------
// ZimArchive public methods
// ----------------------------------------------------------------------------

ZimArchive::~ZimArchive() = default;

ZimArchive::ZimArchive(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::shared_ptr<ZimArchive> ZimArchive::open(const std::filesystem::path& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        throw ZimSearchError(ErrorKind::Io,
                             "Failed to open ZIM file '" + path.string() + "': " + std::strerror(errno));
    }

    struct stat st{};
    if (fstat(fd, &st) != 0) {
        ::close(fd);
        throw ZimSearchError(ErrorKind::Io,
                             "Failed to stat ZIM file '" + path.string() + "': " + std::strerror(errno));
    }

    auto impl = std::make_unique<Impl>();
    impl->file_path = path;
    impl->fd = fd;
    impl->file_size = static_cast<size_t>(st.st_size);

    if (impl->file_size == 0) {
        throw ZimSearchError(ErrorKind::Zim, "ZIM file is empty: " + path.string());
    }

    void* m = ::mmap(nullptr, impl->file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) {
        throw ZimSearchError(ErrorKind::Io,
                             "Failed to mmap ZIM file '" + path.string() + "': " + std::strerror(errno));
    }
    impl->mapped = static_cast<uint8_t*>(m);
    impl->mapped_ok = true;
    impl->parse_header_and_tables();

    return std::shared_ptr<ZimArchive>(new ZimArchive(std::move(impl)));
}

const std::filesystem::path& ZimArchive::path() const noexcept {
    return impl_->file_path;
}

std::optional<std::string> ZimArchive::get_metadata_string(std::string_view key) const {
    auto idx_opt = impl_->find_by_path('M', key);
    if (!idx_opt) {
        return std::nullopt;
    }
    try {
        RawDirEntry e = impl_->resolve_entry(*idx_opt);
        if (e.cluster_number >= impl_->cluster_offsets.size()) {
            return std::nullopt;
        }
        auto cluster = impl_->read_cluster_decompressed(e.cluster_number);
        std::string blob = impl_->read_cluster_blob(cluster, e.blob_number);
        return std::string(trim_ascii_spaces(blob));
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::string> ZimArchive::get_illustration() const {
    auto v = get_metadata_string("Illustration_48x48@1");
    if (v && !v->empty()) {
        return v;
    }
    return std::nullopt;
}

ArchiveMetadata ZimArchive::metadata() const {
    ArchiveMetadata m;
    auto title = get_metadata_string("Title");
    if (!title || title->empty()) {
        std::string stem = impl_->file_path.stem().string();
        m.title = stem.empty() ? "Untitled ZIM" : stem;
    } else {
        m.title = *title;
    }
    m.creator = get_metadata_string("Creator").value_or("");
    m.date = get_metadata_string("Date").value_or("");
    m.description = get_metadata_string("Description").value_or("");
    auto lang = get_metadata_string("Language");
    m.language = (!lang.has_value() || lang->empty()) ? "unknown" : *lang;
    m.tags = get_metadata_string("Tags").value_or("");
    m.total_entries = impl_->article_count;
    m.has_illustration = get_illustration().has_value();
    return m;
}

uint32_t ZimArchive::total_entries() const noexcept {
    return impl_->article_count;
}

std::pair<std::string, std::string> ZimArchive::get_entry_meta_by_index(uint32_t idx) const {
    RawDirEntry resolved = impl_->resolve_entry(idx);
    std::string title = resolved.title.empty() ? resolved.url : resolved.title;
    return {resolved.url, title};
}

std::pair<std::string, std::string> ZimArchive::read_entry_bytes_by_index(uint32_t idx) const {
    RawDirEntry resolved = impl_->resolve_entry(idx);
    std::string mime = impl_->mime_for_entry(resolved);
    if (resolved.is_linktarget() || resolved.is_deleted() || resolved.is_redirect()) {
        throw ZimSearchError(ErrorKind::ArticleNotFound,
                             "No content in entry index " + std::to_string(idx));
    }
    if (resolved.cluster_number >= impl_->cluster_offsets.size()) {
        throw ZimSearchError(ErrorKind::ArticleNotFound,
                             "Entry index " + std::to_string(idx) + " has invalid cluster number");
    }
    auto cluster = impl_->read_cluster_decompressed(resolved.cluster_number);
    std::string blob = impl_->read_cluster_blob(cluster, resolved.blob_number);
    return {mime, std::move(blob)};
}

namespace {

std::string normalize_url_path(std::string_view url) {
    while (!url.empty() && url.front() == '/') {
        url.remove_prefix(1);
    }
    // Also strip leading "./" if present
    if (url.size() >= 2 && url[0] == '.' && url[1] == '/') {
        url.remove_prefix(2);
    }
    return std::string(url);
}

}  // namespace

std::optional<std::pair<std::string, std::string>> ZimArchive::read_by_url(std::string_view url) const {
    std::string clean_url = normalize_url_path(url);

    // 1. Try direct find in UserContent (ZIM 6.x)
    if (auto idx = impl_->find_by_path('C', clean_url)) {
        return read_entry_bytes_by_index(*idx);
    }

    // 2. Try Articles namespace (ZIM 5.x)
    if (auto idx = impl_->find_by_path('A', clean_url)) {
        return read_entry_bytes_by_index(*idx);
    }

    // 3. Try stripping leading namespace character if present (e.g. "C/...", "A/...")
    auto slash = clean_url.find('/');
    if (slash != std::string::npos && slash > 0) {
        std::string prefix = to_lower_ascii(std::string_view(clean_url).substr(0, slash));
        std::string rest = clean_url.substr(slash + 1);
        std::optional<char> ns;
        if (prefix == "c") ns = 'C';
        else if (prefix == "a") ns = 'A';
        else if (prefix == "i") ns = 'I';
        else if (prefix == "m") ns = 'M';
        else if (prefix == "w") ns = 'W';
        if (ns) {
            if (auto idx = impl_->find_by_path(*ns, rest)) {
                return read_entry_bytes_by_index(*idx);
            }
        }
    }

    // 4. Try metadata namespace for metadata keys (convenient fallback)
    if (!clean_url.empty()) {
        if (auto idx = impl_->find_by_path('M', clean_url)) {
            return read_entry_bytes_by_index(*idx);
        }
    }

    return std::nullopt;
}

std::optional<std::pair<std::string, std::string>> ZimArchive::find_entry_meta_by_url(std::string_view url) const {
    std::string clean_url = normalize_url_path(url);
    for (char ns : {'C', 'A', 'M'}) {
        if (auto idx = impl_->find_by_path(ns, clean_url)) {
            return get_entry_meta_by_index(*idx);
        }
    }
    auto slash = clean_url.find('/');
    if (slash != std::string::npos && slash > 0) {
        std::string prefix = to_lower_ascii(std::string_view(clean_url).substr(0, slash));
        std::string rest = clean_url.substr(slash + 1);
        std::optional<char> ns;
        if (prefix == "c") ns = 'C';
        else if (prefix == "a") ns = 'A';
        else if (prefix == "i") ns = 'I';
        else if (prefix == "m") ns = 'M';
        else if (prefix == "w") ns = 'W';
        if (ns) {
            if (auto idx = impl_->find_by_path(*ns, rest)) {
                return get_entry_meta_by_index(*idx);
            }
        }
    }
    return std::nullopt;
}

std::optional<ArticleDocument> ZimArchive::main_page() const {
    if (impl_->main_page_idx == 0xffffffffu || impl_->main_page_idx >= impl_->article_count) {
        return std::nullopt;
    }
    try {
        RawDirEntry resolved = impl_->resolve_entry(impl_->main_page_idx);
        std::string mime = impl_->mime_for_entry(resolved);
        if (mime == "redirect" || mime == "linktarget" || mime == "deleted") {
            mime = "text/html";
        }
        if (resolved.cluster_number >= impl_->cluster_offsets.size()) {
            return std::nullopt;
        }
        auto cluster = impl_->read_cluster_decompressed(resolved.cluster_number);
        std::string blob = impl_->read_cluster_blob(cluster, resolved.blob_number);
        ArticleDocument doc;
        doc.index = 0;
        doc.url = resolved.url;
        doc.title = resolved.title;
        doc.mime_type = mime;
        doc.raw_content = std::move(blob);
        return doc;
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<ClusterGroup> ZimArchive::collect_cluster_groups() const {
    std::map<uint32_t, std::vector<ClusterBlobTarget>> map;
    uint32_t total = impl_->article_count;

    for (uint32_t i = 0; i < total; ++i) {
        RawDirEntry entry;
        try {
            entry = impl_->read_dir_entry(i);
        } catch (...) {
            continue;
        }

        // Match upstream: UserContent ('C'), Articles ('A'), or CategoriesArticle ('W')
        char ns_char = namespace_to_char(entry.namespace_id);
        if (ns_char != 'C' && ns_char != 'A' && ns_char != 'W') {
            continue;
        }

        if (entry.is_redirect() || entry.is_linktarget() || entry.is_deleted()) {
            continue;
        }

        std::string mime_str = impl_->mime_for_entry(entry);
        bool indexable_mime = mime_str.rfind("text/html", 0) == 0 ||
                              mime_str.rfind("text/plain", 0) == 0 ||
                              mime_str.rfind("application/xhtml", 0) == 0;
        if (!indexable_mime) {
            continue;
        }

        if (entry.url.size() >= 3 &&
            (entry.url.substr(entry.url.size() - 3) == ".js" ||
             entry.url.substr(entry.url.size() - 4) == ".css")) {
            continue;
        }
        if (entry.url.find(".js") != std::string::npos ||
            entry.url.find(".css") != std::string::npos ||
            entry.url.find("_cover") != std::string::npos) {
            continue;
        }

        RawDirEntry resolved;
        try {
            resolved = impl_->resolve_entry(i);
        } catch (...) {
            continue;
        }
        if (resolved.is_linktarget() || resolved.is_deleted() || resolved.is_redirect()) {
            continue;
        }

        if (resolved.cluster_number < impl_->cluster_offsets.size()) {
            std::string title = resolved.title.empty() ? resolved.url : resolved.title;
            map[resolved.cluster_number].push_back(ClusterBlobTarget{
                i, resolved.url, std::move(title), std::move(mime_str), resolved.blob_number});
        }
    }

    std::vector<ClusterGroup> groups;
    groups.reserve(map.size());
    for (auto& [cluster_idx, targets] : map) {
        groups.push_back(ClusterGroup{cluster_idx, std::move(targets)});
    }
    return groups;
}

size_t ZimArchive::stream_indexable_batches(
    size_t batch_size,
    const std::function<void(std::vector<ArticleDocument>&)>& callback) const {
    auto groups = collect_cluster_groups();
    std::vector<ArticleDocument> batch;
    batch.reserve(batch_size);
    size_t total_processed = 0;

    for (const auto& group : groups) {
        try {
            auto cluster = impl_->read_cluster_decompressed(group.cluster_idx);
            for (const auto& target : group.targets) {
                try {
                    std::string blob = impl_->read_cluster_blob(cluster, target.blob_idx);
                    batch.push_back(ArticleDocument{
                        target.index, target.url, target.title, target.mime_type, std::move(blob)});
                    if (batch.size() >= batch_size) {
                        total_processed += batch.size();
                        callback(batch);
                        batch.clear();
                        batch.reserve(batch_size);
                    }
                } catch (...) {
                    continue;
                }
            }
        } catch (...) {
            continue;
        }
    }

    if (!batch.empty()) {
        total_processed += batch.size();
        callback(batch);
    }
    return total_processed;
}

std::vector<ArticleDocument> ZimArchive::collect_indexable_articles() const {
    std::vector<ArticleDocument> articles;
    stream_indexable_batches(500, [&](std::vector<ArticleDocument>& batch) {
        for (auto& d : batch) {
            articles.push_back(std::move(d));
        }
    });
    return articles;
}

std::vector<EntrySummary> ZimArchive::list_entries(std::optional<std::string_view> filter, size_t limit) const {
    std::vector<EntrySummary> list;
    if (limit == 0) {
        return list;
    }
    std::optional<std::string> filter_lower;
    if (filter && !filter->empty()) {
        filter_lower = to_lower_ascii(*filter);
    }

    for (uint32_t idx = 0; idx < impl_->article_count; ++idx) {
        RawDirEntry entry;
        try {
            entry = impl_->read_dir_entry(idx);
        } catch (...) {
            continue;
        }

        std::string mime = impl_->mime_for_entry(entry);
        bool matches = true;
        if (filter_lower) {
            std::string url_l = to_lower_ascii(entry.url);
            std::string title_l = to_lower_ascii(entry.title);
            matches = url_l.find(*filter_lower) != std::string::npos ||
                      title_l.find(*filter_lower) != std::string::npos;
        }
        if (matches) {
            list.push_back(EntrySummary{
                idx,
                namespace_to_char(entry.namespace_id),
                entry.url,
                entry.title,
                std::move(mime),
                entry.is_redirect()});
            if (list.size() >= limit) {
                break;
            }
        }
    }
    return list;
}

// ----------------------------------------------------------------------------
// ZimWriter: builds valid ZIM v5/v6 archive files
// ----------------------------------------------------------------------------

namespace {

struct WritePlanEntry {
    char ns_char = 'C';
    uint16_t ns_id = 0x05ffu;
    std::string url;
    std::string title;
    uint16_t mime_idx = 0xffffu;
    std::string content;
    std::string param;
    bool is_redirect = false;
    uint32_t redirect_to_url_idx = 0;  // url index of target entry
    uint32_t cluster_idx = 0;
    uint32_t blob_idx = 0;
    uint32_t orig_order = 0;
};

}  // namespace

void ZimWriter::write(const std::filesystem::path& path,
                      const std::vector<ZimWriteEntry>& entries,
                      const ZimWriteOptions& options) {
    // 1. Collect MIME types
    std::vector<std::string> mime_list;
    auto mime_index_for = [&](const std::string& m) -> uint16_t {
        for (size_t i = 0; i < mime_list.size(); ++i) {
            if (mime_list[i] == m) {
                return static_cast<uint16_t>(i);
            }
        }
        mime_list.push_back(m);
        return static_cast<uint16_t>(mime_list.size() - 1);
    };

    // 2. Build directory entries list:
    //    - User entries (with redirects turned into 0xffff entries)
    //    - Separately track redirects so we can resolve their target URL to sorted url index
    //    - Metadata entries from options.metadata + illustration
    struct PendingEntry {
        char ns_char = 'C';
        uint16_t ns_id = 0x05ffu;
        std::string url;
        std::string title;
        uint16_t mime_idx = 0xffffu;
        std::string content;
        std::optional<std::string> redirect_url;
    };

    std::vector<PendingEntry> pending;
    pending.reserve(entries.size() + options.metadata.size() + 2);

    auto add_metadata = [&](const std::string& key, const std::string& val) {
        PendingEntry p;
        p.ns_char = 'M';
        p.ns_id = 0x03ffu;
        p.url = key;
        p.title = "";
        p.mime_idx = mime_index_for("text/plain");
        p.content = val;
        pending.push_back(std::move(p));
    };

    // Add metadata entries first
    for (const auto& [k, v] : options.metadata) {
        add_metadata(k, v);
    }
    if (options.illustration_png && !options.illustration_png->empty()) {
        PendingEntry p;
        p.ns_char = 'M';
        p.ns_id = 0x03ffu;
        p.url = "Illustration_48x48@1";
        p.title = "";
        p.mime_idx = mime_index_for("image/png");
        p.content = *options.illustration_png;
        pending.push_back(std::move(p));
    }

    // Add user entries
    for (const auto& e : entries) {
        PendingEntry p;
        p.ns_char = e.namespace_id;
        p.ns_id = char_to_namespace(e.namespace_id).value_or(0x05ffu);
        p.url = e.url;
        p.title = e.title;
        if (e.redirect_url) {
            p.mime_idx = 0xffffu;
            p.redirect_url = *e.redirect_url;
        } else {
            p.mime_idx = mime_index_for(e.mime_type);
            p.content = e.content;
        }
        pending.push_back(std::move(p));
    }

    // Remove duplicate (ns, url) entries by keeping the last one? Or sort and dedupe.
    // Sort by (ns_key, url)
    std::sort(pending.begin(), pending.end(), [](const PendingEntry& a, const PendingEntry& b) {
        uint8_t ka = namespace_sort_key(a.ns_id);
        uint8_t kb = namespace_sort_key(b.ns_id);
        if (ka != kb) return ka < kb;
        return a.url < b.url;
    });

    // Resolve redirect targets: find target URL index by (target_ns, target_url)
    auto find_sorted_index = [&](char ns_c, const std::string& url) -> std::optional<uint32_t> {
        uint8_t key = static_cast<uint8_t>(ns_c);
        for (size_t i = 0; i < pending.size(); ++i) {
            if (namespace_sort_key(pending[i].ns_id) == key && pending[i].url == url) {
                return static_cast<uint32_t>(i);
            }
        }
        return std::nullopt;
    };

    // Assign cluster & blob indices for non-redirect entries.
    // Group by namespace 'C' / 'A' / 'W' + others fine; pack into clusters of ~16 blobs for realistic testing.
    // Actually pack articles into clusters of up to 8 blobs, grouped by namespace so C/A/W live together.
    std::vector<std::vector<uint32_t>> clusters_entries;  // list of pending indices per cluster
    const size_t max_blobs_per_cluster = 8;
    std::vector<uint32_t> cur_cluster;
    for (uint32_t i = 0; i < pending.size(); ++i) {
        if (pending[i].mime_idx == 0xffffu) {
            continue;  // redirect, no blob
        }
        cur_cluster.push_back(i);
        if (cur_cluster.size() >= max_blobs_per_cluster) {
            clusters_entries.push_back(std::move(cur_cluster));
            cur_cluster.clear();
        }
    }
    if (!cur_cluster.empty()) {
        clusters_entries.push_back(std::move(cur_cluster));
    }

    std::vector<uint32_t> entry_cluster(pending.size(), 0);
    std::vector<uint32_t> entry_blob(pending.size(), 0);
    for (uint32_t c = 0; c < clusters_entries.size(); ++c) {
        for (uint32_t b = 0; b < clusters_entries[c].size(); ++b) {
            uint32_t eidx = clusters_entries[c][b];
            entry_cluster[eidx] = c;
            entry_blob[eidx] = b;
        }
    }

    // Build clusters serialized blobs
    uint8_t compression_code = 1;  // none
    if (options.compression == "zlib") compression_code = 2;
    else if (options.compression == "lzma2" || options.compression == "xz") compression_code = 4;
    else if (options.compression == "zstd") compression_code = 5;
    else if (options.compression != "none" && !options.compression.empty()) {
        throw ZimSearchError(ErrorKind::Zim, "Unsupported ZIM writer compression: " + options.compression);
    }

    std::vector<std::string> serialized_clusters;
    serialized_clusters.reserve(clusters_entries.size());
    for (const auto& c_entries : clusters_entries) {
        std::string cluster_raw;
        uint32_t blob_count = static_cast<uint32_t>(c_entries.size());
        std::vector<uint32_t> offsets;
        offsets.reserve(blob_count);
        std::string blob_data;
        for (uint32_t eidx : c_entries) {
            const std::string& content = pending[eidx].content;
            blob_data.append(content);
            offsets.push_back(static_cast<uint32_t>(blob_data.size()));
        }
        // First 4 bytes: blob_count + 1
        append_le32(cluster_raw, blob_count + 1);
        for (uint32_t off : offsets) {
            append_le32(cluster_raw, off);
        }
        cluster_raw.append(blob_data);

        std::string compressed = compress_with_codec(cluster_raw, options.compression);
        std::string cluster_blob;
        cluster_blob.push_back(static_cast<char>(compression_code));
        cluster_blob.append(compressed);
        serialized_clusters.push_back(std::move(cluster_blob));
    }

    // Resolve main page index in sorted pending array
    uint32_t main_page_idx = 0xffffffffu;
    if (options.main_page) {
        std::string mp = *options.main_page;
        while (!mp.empty() && mp.front() == '/') mp.erase(mp.begin());
        if (auto idx = find_sorted_index('C', mp)) {
            main_page_idx = *idx;
        } else if (auto idx2 = find_sorted_index('A', mp)) {
            main_page_idx = *idx2;
        } else {
            // Look for any entry with empty URL under C
            if (auto idx3 = find_sorted_index('C', "")) {
                main_page_idx = *idx3;
            }
        }
    }

    // Build title pointer list: indices 0..N-1 sorted by (ns_key, title_or_url, url)
    std::vector<uint32_t> title_order(pending.size());
    for (uint32_t i = 0; i < pending.size(); ++i) {
        title_order[i] = i;
    }
    std::sort(title_order.begin(), title_order.end(), [&](uint32_t a, uint32_t b) {
        uint8_t ka = namespace_sort_key(pending[a].ns_id);
        uint8_t kb = namespace_sort_key(pending[b].ns_id);
        if (ka != kb) return ka < kb;
        const std::string& ta = pending[a].title.empty() ? pending[a].url : pending[a].title;
        const std::string& tb = pending[b].title.empty() ? pending[b].url : pending[b].title;
        if (ta != tb) return ta < tb;
        return pending[a].url < pending[b].url;
    });

    // Layout file sections:
    // 0..80: header
    // 80..: mimeList (null-terminated strings + terminating \0)
    // mimeListPos = 80
    // After mimeList: urlPtrList (article_count * 8)
    // After urlPtrList: titlePtrList (article_count * 4)
    // After titlePtrList: directory entries
    // After dir entries: cluster pointer list (cluster_count * 8)
    // After cluster ptrs: cluster data blobs
    // After cluster data: checksumPos
    std::string mime_section;
    for (const auto& m : mime_list) {
        mime_section.append(m);
        mime_section.push_back('\0');
    }
    mime_section.push_back('\0');

    uint64_t mime_list_pos = 80;
    uint64_t url_ptr_pos = mime_list_pos + mime_section.size();
    uint64_t title_ptr_pos = url_ptr_pos + static_cast<uint64_t>(pending.size()) * 8;
    uint64_t dir_entries_pos = title_ptr_pos + static_cast<uint64_t>(pending.size()) * 4;

    // Serialize directory entries and record their offsets
    std::string dir_section;
    std::vector<uint64_t> dir_offsets(pending.size(), 0);
    for (size_t i = 0; i < pending.size(); ++i) {
        dir_offsets[i] = dir_entries_pos + dir_section.size();
        const auto& p = pending[i];
        append_le16(dir_section, p.mime_idx);
        dir_section.push_back(static_cast<char>(p.url.size() & 0xffu));
        dir_section.push_back(p.ns_char);
        // revision (LE32) = 0
        append_le32(dir_section, 0);
        if (p.mime_idx == 0xffffu) {
            uint32_t redir_idx = 0;
            if (p.redirect_url) {
                if (auto tidx = find_sorted_index('C', *p.redirect_url)) {
                    redir_idx = *tidx;
                } else if (auto tidx2 = find_sorted_index('A', *p.redirect_url)) {
                    redir_idx = *tidx2;
                }
            }
            append_le32(dir_section, redir_idx);
        } else {
            append_le32(dir_section, entry_cluster[i]);
            append_le32(dir_section, entry_blob[i]);
        }
        dir_section.append(p.url);
        dir_section.push_back('\0');
        dir_section.append(p.title);
        dir_section.push_back('\0');
    }

    uint64_t cluster_ptr_pos = dir_entries_pos + dir_section.size();
    uint64_t data_start_pos = cluster_ptr_pos + static_cast<uint64_t>(serialized_clusters.size()) * 8;

    // Build cluster pointer table & cluster data
    std::string cluster_ptrs_section;
    std::string cluster_data_section;
    std::vector<uint64_t> cluster_section_offsets;
    cluster_section_offsets.reserve(serialized_clusters.size());
    uint64_t cur_off = data_start_pos;
    for (const auto& cb : serialized_clusters) {
        cluster_section_offsets.push_back(cur_off);
        append_le64(cluster_ptrs_section, cur_off);
        cluster_data_section.append(cb);
        cur_off += cb.size();
    }

    uint64_t checksum_pos = cur_off;

    // Assemble complete file
    std::string file_buf;
    file_buf.reserve(static_cast<size_t>(checksum_pos + 32));

    // 1. 80-byte header
    // Magic "ZIM\x05" (v5/v6 layout: major=6, minor=1)
    file_buf.append("ZIM", 3);
    file_buf.push_back('\x05');
    append_le16(file_buf, 6);  // majorVersion
    append_le16(file_buf, 1);  // minorVersion
    // uuid (16 bytes)
    for (int i = 0; i < 16; ++i) {
        file_buf.push_back(static_cast<char>((i * 17 + 3) & 0xff));
    }
    append_le32(file_buf, static_cast<uint32_t>(pending.size()));          // articleCount (offset 24)
    append_le32(file_buf, static_cast<uint32_t>(serialized_clusters.size())); // clusterCount (offset 28)
    append_le64(file_buf, url_ptr_pos);                                   // urlPtrPos (offset 32)
    append_le64(file_buf, title_ptr_pos);                                 // titlePtrPos (offset 40)
    append_le64(file_buf, cluster_ptr_pos);                               // clusterPtrPos (offset 48)
    append_le64(file_buf, mime_list_pos);                                 // mimeListPos (offset 56)
    append_le32(file_buf, main_page_idx);                                 // mainPage (offset 64)
    append_le32(file_buf, 0xffffffffu);                                   // layoutPage (offset 68)
    append_le64(file_buf, checksum_pos);                                  // checksumPos (offset 72)

    // 2. MIME list
    file_buf.append(mime_section);

    // 3. URL pointer list
    for (size_t i = 0; i < pending.size(); ++i) {
        append_le64(file_buf, dir_offsets[i]);
    }

    // 4. Title pointer list
    for (uint32_t url_idx : title_order) {
        append_le32(file_buf, url_idx);
    }

    // 5. Directory entries
    file_buf.append(dir_section);

    // 6. Cluster pointer list
    file_buf.append(cluster_ptrs_section);

    // 7. Cluster data
    file_buf.append(cluster_data_section);

    // 8. MD5 checksum (16 bytes + 16 bytes zero padding = 32 bytes per spec)
    // Compute MD5 over the entire preceding file content using a compact RFC 1321 implementation.
    auto md5_bytes = [](const uint8_t* data, size_t len) -> std::array<uint8_t, 16> {
        static constexpr uint32_t S[64] = {
            7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
            5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
            4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
            6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
        };
        static constexpr uint32_t K[64] = {
            0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
            0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
            0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
            0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
            0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
            0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
            0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
            0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
        };
        uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
        size_t padded_len = ((len + 8) / 64 + 1) * 64;
        std::vector<uint8_t> msg(padded_len, 0);
        if (len > 0) std::memcpy(msg.data(), data, len);
        msg[len] = 0x80;
        uint64_t bit_len = static_cast<uint64_t>(len) * 8;
        for (int i = 0; i < 8; ++i) {
            msg[padded_len - 8 + i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xff);
        }
        for (size_t off = 0; off < padded_len; off += 64) {
            uint32_t M[16];
            for (int j = 0; j < 16; ++j) {
                M[j] = read_le32(msg.data() + off + j * 4);
            }
            uint32_t A = a0, B = b0, C = c0, D = d0;
            for (int i = 0; i < 64; ++i) {
                uint32_t F, g;
                if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
                else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) % 16; }
                else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) % 16; }
                else { F = C ^ (B | (~D)); g = (7 * i) % 16; }
                F = F + A + K[i] + M[g];
                A = D; D = C; C = B;
                B = B + ((F << S[i]) | (F >> (32 - S[i])));
            }
            a0 += A; b0 += B; c0 += C; d0 += D;
        }
        std::array<uint8_t, 16> digest{};
        uint32_t vals[4] = {a0, b0, c0, d0};
        for (int i = 0; i < 4; ++i) {
            for (int b = 0; b < 4; ++b) {
                digest[i * 4 + b] = static_cast<uint8_t>((vals[i] >> (b * 8)) & 0xff);
            }
        }
        return digest;
    };

    auto md5 = md5_bytes(reinterpret_cast<const uint8_t*>(file_buf.data()), file_buf.size());
    file_buf.append(reinterpret_cast<const char*>(md5.data()), md5.size());
    // 16 bytes zero padding after checksum (ZIM spec 32-byte checksum block)
    file_buf.append(16, '\0');

    // Atomic write: write to temp file then rename
    std::filesystem::path tmp_path = path;
    tmp_path += ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            throw ZimSearchError(ErrorKind::Io, "Failed to create ZIM file: " + tmp_path.string());
        }
        ofs.write(file_buf.data(), static_cast<std::streamsize>(file_buf.size()));
        ofs.flush();
        if (!ofs) {
            throw ZimSearchError(ErrorKind::Io, "Failed to write ZIM file: " + tmp_path.string());
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        throw ZimSearchError(ErrorKind::Io, "Failed to finalize ZIM file '" + path.string() + "'");
    }
}

} // namespace zim_search
