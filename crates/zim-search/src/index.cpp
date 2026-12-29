// SPDX-License-Identifier: AGPL-3.0-only
// Disk-backed Okapi BM25 inverted index with delta-varint compressed posting lists,
// memory-mapped vector store, pluggable embedders (MockEmbedder + HttpEmbedder),
// and streaming IndexBuilder.
// Rust origin: crates/zim-search/src/index/{mod,builder,tantivy_engine,vector}.rs + src/embed/mod.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "marmel/net/http.hpp"

namespace zim_search {

namespace {

// ----------------------------------------------------------------------------
// Binary serialization helpers
// ----------------------------------------------------------------------------

void write_u32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8) & 0xffu));
    out.push_back(static_cast<char>((v >> 16) & 0xffu));
    out.push_back(static_cast<char>((v >> 24) & 0xffu));
}

void write_u64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
    }
}

void write_varint(std::string& out, uint64_t v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(static_cast<char>(v & 0x7Fu));
}

uint32_t read_u32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

bool read_varint(const uint8_t* data, size_t size, size_t& pos, uint64_t& out) noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    while (pos < size) {
        uint8_t b = data[pos++];
        result |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = result;
            return true;
        }
        shift += 7u;
        if (shift >= 64u) return false;
    }
    return false;
}

void append_file_bytes(const std::filesystem::path& path, const std::string& data) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        throw ZimSearchError(ErrorKind::Io, "Failed to open output file for writing: " + path.string());
    }
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!ofs) {
        throw ZimSearchError(ErrorKind::Io, "Failed to write output file: " + path.string());
    }
}

std::string read_file_to_string(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw ZimSearchError(ErrorKind::Io, "Failed to open file for reading: " + path.string());
    }
    ifs.seekg(0, std::ios::end);
    auto sz = ifs.tellg();
    if (sz < 0) {
        throw ZimSearchError(ErrorKind::Io, "Failed to stat file: " + path.string());
    }
    ifs.seekg(0, std::ios::beg);
    std::string data(static_cast<size_t>(sz), '\0');
    if (sz > 0) {
        ifs.read(data.data(), sz);
        if (!ifs) {
            throw ZimSearchError(ErrorKind::Io, "Failed to read file: " + path.string());
        }
    }
    return data;
}

// ----------------------------------------------------------------------------
// Unicode-aware tokenizer & light English stemmer
// ----------------------------------------------------------------------------

const std::unordered_set<std::string>& english_stopwords() {
    static const std::unordered_set<std::string> words = {
        "a", "an", "and", "are", "as", "at", "be", "but", "by", "did", "do", "does",
        "for", "from", "had", "has", "have", "he", "her", "him", "his", "if", "in",
        "is", "it", "its", "me", "my", "not", "of", "on", "or", "she", "so", "than",
        "that", "the", "their", "them", "then", "there", "these", "they", "this",
        "to", "was", "we", "were", "what", "when", "where", "which", "who", "will",
        "with", "would", "you", "your"
    };
    return words;
}

/// Decode one UTF-8 codepoint at s[pos], advancing pos.
uint32_t decode_utf8(std::string_view s, size_t& pos) noexcept {
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80u) {
        ++pos;
        return c;
    }
    if ((c & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        uint32_t cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        uint32_t cp = ((c & 0x0Fu) << 12) |
                      ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        uint32_t cp = ((c & 0x07u) << 18) |
                      ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                      ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    ++pos;
    return 0xFFFDu;
}

/// Lowercase and fold common Latin/Cyrillic/Greek uppercase ranges for Unicode-aware matching.
uint32_t fold_codepoint(uint32_t cp) noexcept {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if ((cp >= 0x00C0u && cp <= 0x00D6u) || (cp >= 0x00D8u && cp <= 0x00DEu)) return cp + 32;
    if (cp >= 0x0391u && cp <= 0x03A1u) return cp + 32;
    if (cp >= 0x03A3u && cp <= 0x03ABu) return cp + 32;
    if (cp >= 0x0410u && cp <= 0x042Fu) return cp + 32;
    if (cp == 0x0401u) return 0x0451u;
    return cp;
}

bool is_token_codepoint(uint32_t cp) noexcept {
    if (cp < 0x80u) {
        return std::isalnum(static_cast<int>(cp)) != 0;
    }
    // Treat letters/numbers and combining marks in non-ASCII blocks as token chars
    if (cp >= 0x00C0u && cp <= 0x024Fu) return true;
    if (cp >= 0x0370u && cp <= 0x03FFu) return true;
    if (cp >= 0x0400u && cp <= 0x04FFu) return true;
    if (cp >= 0x0590u && cp <= 0x06FFu) return true;
    if (cp >= 0x0900u && cp <= 0x0DFFu) return true;
    if (cp >= 0x3040u && cp <= 0x30FFu) return true;
    if (cp >= 0x4E00u && cp <= 0x9FFFu) return true;
    if (cp >= 0xAC00u && cp <= 0xD7AFu) return true;
    return false;
}

void append_cp_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

/// Conservative ASCII English light stemmer.
std::string stem_token(const std::string& tok) {
    if (tok.size() <= 3) return tok;
    bool ascii_only = true;
    for (char c : tok) {
        if (static_cast<unsigned char>(c) >= 0x80u) {
            ascii_only = false;
            break;
        }
    }
    if (!ascii_only) return tok;

    std::string w = tok;
    auto ends_with = [](const std::string& s, const char* suf) -> bool {
        size_t n = std::strlen(suf);
        return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
    };

    if (ends_with(w, "'s") && w.size() > 4) {
        w.resize(w.size() - 2);
    }
    if (ends_with(w, "ies") && w.size() > 4) {
        w.resize(w.size() - 3);
        w.push_back('y');
    } else if (ends_with(w, "sses") && w.size() > 5) {
        w.resize(w.size() - 2);
    } else if (ends_with(w, "ches") || ends_with(w, "shes") || ends_with(w, "xes") ||
               ends_with(w, "zes")) {
        if (w.size() > 5) w.resize(w.size() - 2);
    } else if (ends_with(w, "s") && !ends_with(w, "ss") && !ends_with(w, "us") &&
               !ends_with(w, "is") && !ends_with(w, "as") && !ends_with(w, "os") &&
               w.size() > 3) {
        w.pop_back();
    }

    if (ends_with(w, "ing") && w.size() > 5) {
        w.resize(w.size() - 3);
        if (w.size() >= 2 && w[w.size() - 1] == w[w.size() - 2] &&
            w.back() != 'l' && w.back() != 's' && w.back() != 'z') {
            w.pop_back();
        }
    } else if (ends_with(w, "ied") && w.size() > 4) {
        w.resize(w.size() - 3);
        w.push_back('y');
    } else if (ends_with(w, "ed") && w.size() > 4) {
        w.resize(w.size() - 2);
        if (w.size() >= 2 && w[w.size() - 1] == w[w.size() - 2] &&
            w.back() != 'l' && w.back() != 's' && w.back() != 'z') {
            w.pop_back();
        }
    }

    return w;
}

struct TokenizedText {
    std::vector<std::string> terms;  // stemmed (with fallback raw folded)
};

TokenizedText tokenize(std::string_view text, bool filter_stopwords) {
    TokenizedText res;
    std::string cur;

    auto flush = [&]() {
        if (cur.empty()) return;
        std::string folded = cur;
        if (filter_stopwords && english_stopwords().count(folded)) {
            cur.clear();
            return;
        }
        std::string stemmed = stem_token(folded);
        if (stemmed.empty()) {
            res.terms.push_back(std::move(folded));
        } else {
            res.terms.push_back(std::move(stemmed));
        }
        cur.clear();
    };

    size_t pos = 0;
    while (pos < text.size()) {
        uint32_t cp = decode_utf8(text, pos);
        if (is_token_codepoint(cp)) {
            append_cp_utf8(cur, fold_codepoint(cp));
        } else {
            flush();
        }
    }
    flush();
    return res;
}

// ----------------------------------------------------------------------------
// Index on-disk structures
// ----------------------------------------------------------------------------

constexpr char kTermsMagic[8] = {'Z', 'I', 'M', 'B', 'M', '2', '5', '\0'};
constexpr char kDocsMagic[8] = {'Z', 'I', 'M', 'D', 'O', 'C', 'S', '\0'};
constexpr uint32_t kFormatVersion = 1;

struct Posting {
    uint32_t chunk_id = 0;
    uint32_t body_tf = 0;
    uint32_t title_tf = 0;
    std::vector<uint32_t> body_positions;
    std::vector<uint32_t> title_positions;
};

struct StoredChunkDoc {
    uint32_t chunk_id = 0;
    uint32_t doc_id = 0;
    uint32_t chunk_index = 0;
    uint32_t body_len = 0;
    uint32_t title_len = 0;
    std::string url;
    std::string title;
    std::string body_preview;
};

struct TermEntry {
    std::string term;
    uint64_t postings_offset = 0;
    uint32_t postings_len = 0;
    uint32_t df = 0;
};

struct ParsedQuery {
    struct Clause {
        bool negated = false;
        bool required = false;
        bool is_phrase = false;
        bool in_title = true;
        bool in_body = true;
        bool in_url = false;
        std::vector<std::string> terms;
    };
    std::vector<Clause> clauses;
    bool default_and = false;
};

ParsedQuery parse_query(std::string_view query) {
    ParsedQuery pq;
    size_t pos = 0;
    const size_t n = query.size();

    auto skip_ws = [&]() {
        while (pos < n && std::isspace(static_cast<unsigned char>(query[pos]))) ++pos;
    };

    bool next_is_and = false;
    while (pos < n) {
        skip_ws();
        if (pos >= n) break;

        // Boolean operators
        if (query[pos] == '+' || query[pos] == '-') {
            char op = query[pos++];
            skip_ws();
            // Handled as modifier on next token; track via direct parse below
            bool neg = (op == '-');
            bool req = (op == '+');
            if (pos >= n) break;

            // Parse rest of clause
            size_t start = pos;
            bool quoted = false;
            if (query[pos] == '"') {
                quoted = true;
                ++pos;
                while (pos < n && query[pos] != '"') ++pos;
                if (pos < n) ++pos;
            } else {
                while (pos < n && !std::isspace(static_cast<unsigned char>(query[pos]))) ++pos;
            }
            std::string_view raw = query.substr(start, pos - start);
            ParsedQuery::Clause clause;
            clause.negated = neg;
            clause.required = req;
            bool in_title = true, in_body = true, in_url = false;
            std::string_view content = raw;
            // Field prefix
            size_t colon = raw.find(':');
            if (!quoted && colon != std::string_view::npos && colon > 0) {
                std::string fld;
                for (size_t k = 0; k < colon; ++k) fld.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[k]))));
                if (fld == "title" || fld == "body" || fld == "url") {
                    in_title = (fld == "title");
                    in_body = (fld == "body");
                    in_url = (fld == "url");
                    content = raw.substr(colon + 1);
                    if (content.size() >= 2 && content.front() == '"' && content.back() == '"') {
                        quoted = true;
                        content = content.substr(1, content.size() - 2);
                    }
                }
            }
            if (quoted && content.size() >= 2 && content.front() == '"' && content.back() == '"') {
                content = content.substr(1, content.size() - 2);
            }
            clause.in_title = in_title;
            clause.in_body = in_body;
            clause.in_url = in_url;
            clause.is_phrase = quoted;
            auto toks = tokenize(content, !quoted);
            clause.terms = std::move(toks.terms);
            if (!clause.terms.empty()) {
                pq.clauses.push_back(std::move(clause));
            }
            continue;
        }

        size_t start = pos;
        bool quoted = false;
        if (query[pos] == '"') {
            quoted = true;
            ++pos;
            while (pos < n && query[pos] != '"') ++pos;
            if (pos < n) ++pos;
        } else {
            while (pos < n && !std::isspace(static_cast<unsigned char>(query[pos]))) ++pos;
        }
        std::string_view raw = query.substr(start, pos - start);

        // Check bare boolean keyword AND / OR / NOT
        if (!quoted) {
            if (raw == "AND") {
                next_is_and = true;
                if (!pq.clauses.empty()) {
                    pq.clauses.back().required = true;
                }
                continue;
            }
            if (raw == "OR") {
                next_is_and = false;
                continue;
            }
            if (raw == "NOT") {
                skip_ws();
                if (pos >= n) break;
                size_t nstart = pos;
                if (query[pos] == '"') {
                    ++pos;
                    while (pos < n && query[pos] != '"') ++pos;
                    if (pos < n) ++pos;
                } else {
                    while (pos < n && !std::isspace(static_cast<unsigned char>(query[pos]))) ++pos;
                }
                std::string_view nraw = query.substr(nstart, pos - nstart);
                if (nraw.size() >= 2 && nraw.front() == '"' && nraw.back() == '"') {
                    nraw = nraw.substr(1, nraw.size() - 2);
                }
                auto toks = tokenize(nraw, false);
                if (!toks.terms.empty()) {
                    ParsedQuery::Clause clause;
                    clause.negated = true;
                    clause.terms = std::move(toks.terms);
                    pq.clauses.push_back(std::move(clause));
                }
                continue;
            }
        }

        ParsedQuery::Clause clause;
        clause.required = next_is_and;
        next_is_and = false;
        bool in_title = true, in_body = true, in_url = false;
        std::string_view content = raw;
        if (!quoted) {
            size_t colon = raw.find(':');
            if (colon != std::string_view::npos && colon > 0) {
                std::string fld;
                for (size_t k = 0; k < colon; ++k) fld.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[k]))));
                if (fld == "title" || fld == "body" || fld == "url") {
                    in_title = (fld == "title");
                    in_body = (fld == "body");
                    in_url = (fld == "url");
                    content = raw.substr(colon + 1);
                    if (content.size() >= 2 && content.front() == '"' && content.back() == '"') {
                        quoted = true;
                        content = content.substr(1, content.size() - 2);
                    }
                }
            }
        } else {
            content = raw.substr(1, raw.size() - 2);
        }
        clause.in_title = in_title;
        clause.in_body = in_body;
        clause.in_url = in_url;
        clause.is_phrase = quoted;
        auto toks = tokenize(content, !quoted);
        clause.terms = std::move(toks.terms);
        if (!clause.terms.empty()) {
            pq.clauses.push_back(std::move(clause));
        }
    }

    // If stopword filtering eliminated every term, retry with stopwords kept
    if (pq.clauses.empty()) {
        size_t p2 = 0;
        while (p2 < n) {
            while (p2 < n && std::isspace(static_cast<unsigned char>(query[p2]))) ++p2;
            if (p2 >= n) break;
            size_t s2 = p2;
            while (p2 < n && !std::isspace(static_cast<unsigned char>(query[p2]))) ++p2;
            std::string_view raw = query.substr(s2, p2 - s2);
            if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
                raw = raw.substr(1, raw.size() - 2);
            }
            auto toks = tokenize(raw, false);
            if (!toks.terms.empty()) {
                ParsedQuery::Clause clause;
                clause.is_phrase = false;
                clause.in_title = true;
                clause.in_body = true;
                clause.terms = std::move(toks.terms);
                pq.clauses.push_back(std::move(clause));
            }
        }
    }

    return pq;
}

}  // namespace

// ============================================================================
// Error implementation
// ============================================================================

ZimSearchError::ZimSearchError(ErrorKind kind, const std::string& detail)
    : std::runtime_error([&]() {
          switch (kind) {
              case ErrorKind::Zim: return "ZIM archive error: " + detail;
              case ErrorKind::Io: return "I/O error: " + detail;
              case ErrorKind::Json: return "JSON error: " + detail;
              case ErrorKind::Embedding: return "Embedding error: " + detail;
              case ErrorKind::ArticleNotFound: return "Article not found: " + detail;
              case ErrorKind::InvalidIndex:
                  return "Invalid index file format or version mismatch: " + detail;
              case ErrorKind::Search: return "Search error: " + detail;
              case ErrorKind::Other: return "Generic error: " + detail;
          }
          return detail;
      }()),
      kind_(kind),
      detail_(detail) {}

// ============================================================================
// Embedders
// ============================================================================

void normalize_vector(std::vector<float>& vec) {
    float sum_sq = 0.0f;
    for (float v : vec) sum_sq += v * v;
    float norm = std::sqrt(sum_sq);
    if (norm > 1e-6f) {
        for (float& v : vec) v /= norm;
    }
}

void normalize_vectors(std::vector<std::vector<float>>& vectors) {
    for (auto& v : vectors) {
        normalize_vector(v);
    }
}

std::vector<float> Embedder::embed_query(std::string_view query) const {
    std::vector<std::string_view> batch = {query};
    auto results = embed_batch(batch);
    if (results.empty()) {
        throw ZimSearchError(ErrorKind::Embedding, "No embedding returned for query");
    }
    return std::move(results.front());
}

MockEmbedder::MockEmbedder(size_t dim) : dim_(dim > 0 ? dim : 64), name_("MockHashEmbedder") {}

size_t MockEmbedder::dimension() const {
    return dim_;
}

const std::string& MockEmbedder::model_name() const {
    return name_;
}

std::vector<std::vector<float>> MockEmbedder::embed_batch(
    const std::vector<std::string_view>& texts) const {
    std::vector<std::vector<float>> results;
    results.reserve(texts.size());
    for (std::string_view text : texts) {
        std::vector<float> vec(dim_, 0.0f);
        size_t pos = 0;
        const size_t n = text.size();
        while (pos < n) {
            while (pos < n && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
            if (pos >= n) break;
            size_t start = pos;
            while (pos < n && !std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
            uint64_t hash = 5381ULL;
            for (size_t i = start; i < pos; ++i) {
                hash = ((hash << 5) + hash) + static_cast<unsigned char>(text[i]);
            }
            size_t idx = static_cast<size_t>(hash % dim_);
            vec[idx] += 1.0f;
        }
        float sum_sq = 0.0f;
        for (float v : vec) sum_sq += v * v;
        float norm = std::sqrt(sum_sq);
        if (norm > 1e-6f) {
            for (float& v : vec) v /= norm;
        }
        results.push_back(std::move(vec));
    }
    return results;
}

namespace {

}  // namespace

HttpEmbedder::HttpEmbedder(std::string endpoint_url, std::string model, size_t dimension)
    : endpoint_url_(std::move(endpoint_url)),
      model_(std::move(model)),
      dim_(dimension > 0 ? dimension : 384) {}

size_t HttpEmbedder::dimension() const {
    return dim_;
}

const std::string& HttpEmbedder::model_name() const {
    return model_;
}

std::vector<std::vector<float>> HttpEmbedder::embed_batch(
    const std::vector<std::string_view>& texts) const {
    if (texts.empty()) return {};

    marmel::Json payload = marmel::Json::object({
        {"model", marmel::Json(model_)},
        {"input", marmel::Json::array({})},
    });
    auto& arr = payload["input"].as_array();
    arr.reserve(texts.size());
    for (std::string_view t : texts) {
        arr.emplace_back(std::string(t));
    }

    marmel::net::HttpClientOptions opts;
    opts.connect_timeout = std::chrono::milliseconds(5000);
    opts.total_timeout = std::chrono::milliseconds(60000);

    std::vector<std::string> headers = {"Content-Type: application/json"};
    auto resp = marmel::net::http_post(endpoint_url_, headers, payload.dump(), opts);
    if (!resp.ok_transport() || resp.status_code < 200 || resp.status_code >= 300) {
        std::string reason = !resp.transport_error.empty()
                                 ? resp.transport_error
                                 : ("HTTP " + std::to_string(resp.status_code));
        throw ZimSearchError(ErrorKind::Embedding, "HTTP embedding request failed: " + reason);
    }

    auto parsed = marmel::Json::try_parse(resp.body);
    if (!parsed) {
        throw ZimSearchError(ErrorKind::Embedding, "Failed to parse embedding endpoint JSON response");
    }

    std::vector<std::vector<float>> vectors;
    // OpenAI-compatible: {"data": [{"embedding": [...]}, ...]}
    if (const auto* data = parsed->get("data"); data && data->is_array()) {
        for (const auto& item : data->as_array()) {
            const auto* emb = item.get("embedding");
            if (emb && emb->is_array()) {
                std::vector<float> vec;
                for (const auto& v : emb->as_array()) {
                    vec.push_back(static_cast<float>(v.as_double(0.0)));
                }
                vectors.push_back(std::move(vec));
            }
        }
    } else if (const auto* embs = parsed->get("embeddings"); embs && embs->is_array()) {
        for (const auto& emb : embs->as_array()) {
            if (emb.is_array()) {
                std::vector<float> vec;
                for (const auto& v : emb.as_array()) {
                    vec.push_back(static_cast<float>(v.as_double(0.0)));
                }
                vectors.push_back(std::move(vec));
            }
        }
    }

    if (vectors.size() != texts.size()) {
        throw ZimSearchError(ErrorKind::Embedding,
                             "Embedding endpoint returned unexpected vector count");
    }
    normalize_vectors(vectors);
    if (!vectors.empty() && !vectors[0].empty() && vectors[0].size() != dim_) {
        const_cast<HttpEmbedder*>(this)->dim_ = vectors[0].size();
    }
    return vectors;
}

std::shared_ptr<Embedder> make_http_embedder(const std::string& endpoint_url,
                                             const std::string& model,
                                             size_t dimension) {
    return std::make_shared<HttpEmbedder>(endpoint_url, model, dimension);
}

std::shared_ptr<Embedder> default_embedder() {
    const char* endpoint = std::getenv("ZIM_EMBED_ENDPOINT");
    if (endpoint && endpoint[0] != '\0') {
        const char* model_env = std::getenv("ZIM_EMBED_MODEL");
        const char* dim_env = std::getenv("ZIM_EMBED_DIM");
        std::string model = (model_env && model_env[0] != '\0') ? model_env : "default";
        size_t dim = 384;
        if (dim_env && dim_env[0] != '\0') {
            try {
                size_t parsed = std::stoull(dim_env);
                if (parsed > 0) dim = parsed;
            } catch (...) {
            }
        }
        return std::make_shared<HttpEmbedder>(endpoint, model, dim);
    }
    throw ZimSearchError(
        ErrorKind::Embedding,
        "No semantic embedding endpoint configured (set ZIM_EMBED_ENDPOINT, or pass --mock-embedder for offline testing)");
}

// ============================================================================
// VectorIndex & DiskVectorIndex
// ============================================================================

VectorIndex VectorIndex::from_flat(std::vector<float> data, size_t dim, std::vector<uint32_t> chunk_ids) {
    VectorIndex vi;
    vi.dim_ = dim;
    vi.count_ = (dim > 0) ? (data.size() / dim) : 0;
    vi.chunk_ids_ = std::move(chunk_ids);
    vi.data_ = std::move(data);
    return vi;
}

VectorIndex VectorIndex::from_vectors(std::vector<std::vector<float>> vectors, size_t dim) {
    VectorIndex vi;
    vi.dim_ = dim;
    vi.count_ = vectors.size();
    vi.chunk_ids_.resize(vi.count_);
    std::iota(vi.chunk_ids_.begin(), vi.chunk_ids_.end(), 0u);
    vi.data_.reserve(vi.count_ * dim);
    for (auto& vec : vectors) {
        if (vec.size() != dim) vec.resize(dim, 0.0f);
        vi.data_.insert(vi.data_.end(), vec.begin(), vec.end());
    }
    return vi;
}

std::optional<std::vector<float>> VectorIndex::get_vector(size_t idx) const {
    if (idx >= count_ || dim_ == 0) return std::nullopt;
    size_t start = idx * dim_;
    return std::vector<float>(data_.begin() + static_cast<std::ptrdiff_t>(start),
                              data_.begin() + static_cast<std::ptrdiff_t>(start + dim_));
}

std::vector<std::pair<uint32_t, float>> VectorIndex::search(const std::vector<float>& query_vec,
                                                            size_t limit) const {
    if (count_ == 0 || dim_ == 0 || query_vec.size() != dim_) {
        return {};
    }
    std::vector<std::pair<uint32_t, float>> scores;
    scores.reserve(count_);
    for (size_t idx = 0; idx < count_; ++idx) {
        const float* doc_vec = data_.data() + idx * dim_;
        float dot = 0.0f;
        for (size_t d = 0; d < dim_; ++d) {
            dot += query_vec[d] * doc_vec[d];
        }
        uint32_t cid = (idx < chunk_ids_.size()) ? chunk_ids_[idx] : static_cast<uint32_t>(idx);
        scores.emplace_back(cid, dot);
    }
    std::sort(scores.begin(), scores.end(), [](const auto& a, const auto& b) {
        return a.second > b.second;
    });
    if (scores.size() > limit) scores.resize(limit);
    return scores;
}

struct DiskVectorIndex::Impl {
    int data_fd = -1;
    uint8_t* data_mapped = nullptr;
    size_t data_size = 0;

    int refs_fd = -1;
    uint8_t* refs_mapped = nullptr;
    size_t refs_size = 0;

    DiskVectorMeta meta;

    ~Impl() {
        if (data_mapped && data_mapped != MAP_FAILED) munmap(data_mapped, data_size);
        if (data_fd >= 0) close(data_fd);
        if (refs_mapped && refs_mapped != MAP_FAILED) munmap(refs_mapped, refs_size);
        if (refs_fd >= 0) close(refs_fd);
    }
};

DiskVectorIndex::~DiskVectorIndex() = default;

DiskVectorIndex::DiskVectorIndex(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

const DiskVectorMeta& DiskVectorIndex::meta() const noexcept {
    return impl_->meta;
}

void DiskVectorIndex::write_meta_file(const std::filesystem::path& dir, const DiskVectorMeta& meta) {
    marmel::Json obj = marmel::Json::object({
        {"model", marmel::Json(meta.model)},
        {"dim", marmel::Json(meta.dim)},
        {"count", marmel::Json(meta.count)},
        {"lead_only", marmel::Json(meta.lead_only)},
    });
    append_file_bytes(dir / "vectors.meta.json", obj.dump_pretty(2));
}

std::optional<std::shared_ptr<DiskVectorIndex>> DiskVectorIndex::open(const std::filesystem::path& dir) {
    std::filesystem::path meta_path = dir / "vectors.meta.json";
    std::filesystem::path data_path = dir / "vectors.bin";
    if (!std::filesystem::exists(meta_path) || !std::filesystem::exists(data_path)) {
        return std::nullopt;
    }

    std::string meta_str = read_file_to_string(meta_path);
    auto parsed = marmel::Json::try_parse(meta_str);
    if (!parsed || !parsed->is_object()) {
        throw ZimSearchError(ErrorKind::Other, "Failed to parse vectors.meta.json");
    }

    DiskVectorMeta meta;
    meta.model = parsed->str_or("model", "");
    meta.dim = static_cast<size_t>(parsed->value("dim", marmel::Json(0)).as_u64(0));
    meta.count = static_cast<size_t>(parsed->value("count", marmel::Json(0)).as_u64(0));
    meta.lead_only = parsed->value("lead_only", marmel::Json(false)).as_bool(false);

    auto impl = std::make_unique<Impl>();
    impl->meta = meta;

    // mmap vectors.bin
    {
        int fd = ::open(data_path.c_str(), O_RDONLY);
        if (fd < 0) {
            throw ZimSearchError(ErrorKind::Io, "Failed to open " + data_path.string());
        }
        struct stat st{};
        if (fstat(fd, &st) != 0) {
            ::close(fd);
            throw ZimSearchError(ErrorKind::Io, "Failed to stat " + data_path.string());
        }
        impl->data_fd = fd;
        impl->data_size = static_cast<size_t>(st.st_size);
        if (impl->data_size > 0) {
            void* m = ::mmap(nullptr, impl->data_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (m == MAP_FAILED) {
                throw ZimSearchError(ErrorKind::Io, "Failed to mmap " + data_path.string());
            }
            impl->data_mapped = static_cast<uint8_t*>(m);
        }
    }

    // Optional mmap vectors_refs.bin
    {
        std::filesystem::path refs_path = dir / "vectors_refs.bin";
        if (std::filesystem::exists(refs_path)) {
            int fd = ::open(refs_path.c_str(), O_RDONLY);
            if (fd >= 0) {
                struct stat st{};
                if (fstat(fd, &st) == 0 && st.st_size > 0) {
                    void* m = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
                    if (m != MAP_FAILED) {
                        impl->refs_fd = fd;
                        impl->refs_size = static_cast<size_t>(st.st_size);
                        impl->refs_mapped = static_cast<uint8_t*>(m);
                    } else {
                        ::close(fd);
                    }
                } else {
                    ::close(fd);
                }
            }
        }
    }

    return std::shared_ptr<DiskVectorIndex>(new DiskVectorIndex(std::move(impl)));
}

std::vector<VectorHit> DiskVectorIndex::search(const std::vector<float>& query_vec, size_t limit) const {
    if (impl_->meta.count == 0 || impl_->meta.dim == 0 || query_vec.size() != impl_->meta.dim) {
        return {};
    }
    const size_t total_floats = impl_->meta.count * impl_->meta.dim;
    const size_t expected_bytes = total_floats * sizeof(float);
    if (impl_->data_size < expected_bytes || !impl_->data_mapped) {
        return {};
    }

    const float* floats = reinterpret_cast<const float*>(impl_->data_mapped);
    const bool has_refs = impl_->refs_mapped &&
                          impl_->refs_size >= impl_->meta.count * sizeof(VectorChunkRef);

    std::vector<VectorHit> hits;
    hits.reserve(impl_->meta.count);
    for (size_t idx = 0; idx < impl_->meta.count; ++idx) {
        const float* doc_vec = floats + idx * impl_->meta.dim;
        // SIMD-friendly unrolled dot product
        float dot0 = 0.0f, dot1 = 0.0f, dot2 = 0.0f, dot3 = 0.0f;
        size_t d = 0;
        for (; d + 3 < impl_->meta.dim; d += 4) {
            dot0 += query_vec[d] * doc_vec[d];
            dot1 += query_vec[d + 1] * doc_vec[d + 1];
            dot2 += query_vec[d + 2] * doc_vec[d + 2];
            dot3 += query_vec[d + 3] * doc_vec[d + 3];
        }
        float dot = (dot0 + dot1) + (dot2 + dot3);
        for (; d < impl_->meta.dim; ++d) {
            dot += query_vec[d] * doc_vec[d];
        }

        uint32_t chunk_id = static_cast<uint32_t>(idx);
        uint32_t doc_id = static_cast<uint32_t>(idx);
        if (has_refs) {
            const uint8_t* rp = impl_->refs_mapped + idx * sizeof(VectorChunkRef);
            chunk_id = read_u32(rp);
            doc_id = read_u32(rp + 4);
        }
        hits.push_back(VectorHit{chunk_id, doc_id, dot});
    }

    std::sort(hits.begin(), hits.end(), [](const VectorHit& a, const VectorHit& b) {
        return a.score > b.score;
    });
    if (hits.size() > limit) hits.resize(limit);
    return hits;
}

// ============================================================================
// Bm25Index
// ============================================================================

struct Bm25Index::Impl {
    std::filesystem::path dir;
    size_t doc_count = 0;
    size_t chunk_count = 0;
    double total_body_len = 0.0;
    double total_title_len = 0.0;
    double avg_body_len = 1.0;
    double avg_title_len = 1.0;

    std::vector<TermEntry> terms;  // sorted lexicographically by term
    std::string postings_blob;
    std::vector<StoredChunkDoc> docs;
    std::unordered_map<uint32_t, uint32_t> chunk_id_to_row;

    std::shared_ptr<DiskVectorIndex> vector_index;
    std::shared_ptr<ZimArchive> archive;

    const TermEntry* find_term(std::string_view term) const {
        auto it = std::lower_bound(terms.begin(), terms.end(), term,
                                   [](const TermEntry& e, std::string_view t) {
                                       return e.term < t;
                                   });
        if (it != terms.end() && it->term == term) {
            return &(*it);
        }
        return nullptr;
    }

    std::vector<Posting> decode_postings(const TermEntry& te) const {
        std::vector<Posting> out;
        out.reserve(te.df);
        const uint8_t* blob = reinterpret_cast<const uint8_t*>(postings_blob.data());
        size_t pos = static_cast<size_t>(te.postings_offset);
        const size_t end = std::min(postings_blob.size(), pos + static_cast<size_t>(te.postings_len));
        if (pos + 4 > end) return out;

        uint32_t count = read_u32(blob + pos);
        pos += 4;

        uint32_t prev_chunk_id = 0;
        for (uint32_t i = 0; i < count && pos < end; ++i) {
            uint64_t delta = 0;
            if (!read_varint(blob, end, pos, delta)) break;
            uint32_t cid = prev_chunk_id + static_cast<uint32_t>(delta);
            prev_chunk_id = cid;

            uint64_t body_tf = 0, title_tf = 0, num_bpos = 0, num_tpos = 0;
            if (!read_varint(blob, end, pos, body_tf)) break;
            if (!read_varint(blob, end, pos, title_tf)) break;
            if (!read_varint(blob, end, pos, num_bpos)) break;
            if (!read_varint(blob, end, pos, num_tpos)) break;

            Posting p;
            p.chunk_id = cid;
            p.body_tf = static_cast<uint32_t>(body_tf);
            p.title_tf = static_cast<uint32_t>(title_tf);
            p.body_positions.reserve(std::min<uint64_t>(num_bpos, 4096));
            uint64_t prev_pos = 0;
            for (uint64_t k = 0; k < num_bpos && pos < end; ++k) {
                uint64_t pd = 0;
                if (!read_varint(blob, end, pos, pd)) break;
                prev_pos += pd;
                p.body_positions.push_back(static_cast<uint32_t>(prev_pos));
            }
            p.title_positions.reserve(std::min<uint64_t>(num_tpos, 4096));
            prev_pos = 0;
            for (uint64_t k = 0; k < num_tpos && pos < end; ++k) {
                uint64_t pd = 0;
                if (!read_varint(blob, end, pos, pd)) break;
                prev_pos += pd;
                p.title_positions.push_back(static_cast<uint32_t>(prev_pos));
            }
            out.push_back(std::move(p));
        }
        return out;
    }

    std::vector<Bm25Hit> search_parsed(const ParsedQuery& pq,
                                       bool force_in_title,
                                       bool force_in_body,
                                       bool force_in_url,
                                       size_t limit) const {
        if (pq.clauses.empty() || chunk_count == 0 || limit == 0) {
            return {};
        }

        const double N = static_cast<double>(chunk_count);
        const double k1 = 1.2;
        const double b = 0.75;
        const double title_boost = 2.0;

        auto bm25f_score_posting = [&](const Posting& p, double idf,
                                       bool in_title, bool in_body, bool in_url) -> double {
            const auto it = chunk_id_to_row.find(p.chunk_id);
            if (it == chunk_id_to_row.end()) return 0.0;
            const StoredChunkDoc& d = docs[it->second];

            double score = 0.0;
            if (in_body && p.body_tf > 0) {
                double dl = (d.body_len > 0) ? static_cast<double>(d.body_len) : 1.0;
                double tf = static_cast<double>(p.body_tf);
                double norm = tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * (dl / avg_body_len)));
                score += idf * norm;
            }
            if (in_title && p.title_tf > 0) {
                double dl = (d.title_len > 0) ? static_cast<double>(d.title_len) : 1.0;
                double tf = static_cast<double>(p.title_tf);
                double norm = tf * (k1 + 1.0) / (tf + k1 * (1.0 - b + b * (dl / avg_title_len)));
                score += title_boost * idf * norm;
            }
            if (in_url) {
                // URL term boost is applied in the caller using the actual term string.
            }
            return score;
        };

        std::vector<double> scores(chunk_count, 0.0);
        std::vector<bool> matched(chunk_count, false);
        std::vector<bool> prohibited(chunk_count, false);
        std::vector<uint32_t> required_matches(chunk_count, 0);
        uint32_t required_count = 0;

        for (const auto& clause : pq.clauses) {
            bool in_title = force_in_title || force_in_body || force_in_url ? force_in_title : clause.in_title;
            bool in_body = force_in_title || force_in_body || force_in_url ? force_in_body : clause.in_body;
            bool in_url = force_in_title || force_in_body || force_in_url ? force_in_url : clause.in_url;

            if (clause.negated) {
                for (const auto& term : clause.terms) {
                    const TermEntry* te = find_term(term);
                    if (!te) continue;
                    auto postings = decode_postings(*te);
                    for (const auto& p : postings) {
                        if (p.chunk_id < chunk_count) prohibited[p.chunk_id] = true;
                    }
                }
                continue;
            }

            if (clause.required) {
                ++required_count;
            }

            if (clause.is_phrase && clause.terms.size() > 1) {
                // Phrase query: load postings for each term and intersect by chunk_id + contiguous positions
                std::vector<std::vector<Posting>> all_postings;
                std::vector<double> idfs;
                all_postings.reserve(clause.terms.size());
                idfs.reserve(clause.terms.size());

                bool all_found = true;
                for (const auto& term : clause.terms) {
                    const TermEntry* te = find_term(term);
                    if (!te) {
                        all_found = false;
                        break;
                    }
                    double idf = std::log(1.0 + (N - static_cast<double>(te->df) + 0.5) /
                                                    (static_cast<double>(te->df) + 0.5));
                    idfs.push_back(idf);
                    all_postings.push_back(decode_postings(*te));
                }
                if (!all_found) continue;

                // Index first term postings by chunk_id
                std::unordered_map<uint32_t, const Posting*> first_map;
                for (const auto& p : all_postings[0]) {
                    first_map[p.chunk_id] = &p;
                }

                for (size_t idx = 1; idx < all_postings.size(); ++idx) {
                    std::unordered_map<uint32_t, const Posting*> next_map;
                    for (const auto& p : all_postings[idx]) {
                        auto it = first_map.find(p.chunk_id);
                        if (it == first_map.end()) continue;

                        bool pos_match = false;
                        const auto& prev_positions = in_title && !in_body
                                                         ? it->second->title_positions
                                                         : it->second->body_positions;
                        const auto& cur_positions = in_title && !in_body
                                                        ? p.title_positions
                                                        : p.body_positions;
                        // Check contiguous sequence offset == idx
                        for (uint32_t pp : prev_positions) {
                            uint32_t target = pp + static_cast<uint32_t>(idx);
                            if (std::binary_search(cur_positions.begin(), cur_positions.end(), target)) {
                                pos_match = true;
                                break;
                            }
                        }
                        if (pos_match) {
                            next_map[p.chunk_id] = &p;
                        }
                    }
                    first_map = std::move(next_map);
                    if (first_map.empty()) break;
                }

                double sum_idf = 0.0;
                for (double idf : idfs) sum_idf += idf;
                for (const auto& [cid, _] : first_map) {
                    if (cid >= chunk_count) continue;
                    scores[cid] += sum_idf * 2.0;
                    matched[cid] = true;
                    if (clause.required) ++required_matches[cid];
                }
            } else {
                for (const auto& term : clause.terms) {
                    const TermEntry* te = find_term(term);
                    if (!te) continue;
                    double idf = std::log(1.0 + (N - static_cast<double>(te->df) + 0.5) /
                                                    (static_cast<double>(te->df) + 0.5));
                    auto postings = decode_postings(*te);
                    for (const auto& p : postings) {
                        if (p.chunk_id >= chunk_count) continue;
                        double s = bm25f_score_posting(p, idf, in_title, in_body, in_url);
                        if (in_url) {
                            const auto it = chunk_id_to_row.find(p.chunk_id);
                            if (it != chunk_id_to_row.end()) {
                                std::string url_l = docs[it->second].url;
                                for (char& c : url_l) {
                                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                                }
                                if (url_l.find(term) != std::string::npos) {
                                    s += idf * 1.5;
                                }
                            }
                        }
                        if (s > 0.0) {
                            scores[p.chunk_id] += s;
                            matched[p.chunk_id] = true;
                            if (clause.required) ++required_matches[p.chunk_id];
                        }
                    }
                }
            }
        }

        std::vector<Bm25Hit> hits;
        hits.reserve(std::min<size_t>(chunk_count, 256));
        for (uint32_t row = 0; row < chunk_count; ++row) {
            if (!matched[row] || prohibited[row]) continue;
            if (required_count > 0 && required_matches[row] < required_count) continue;
            if (scores[row] <= 0.0) continue;
            const StoredChunkDoc& d = docs[row];
            hits.push_back(Bm25Hit{
                d.chunk_id,
                d.doc_id,
                d.url,
                d.title,
                d.chunk_index,
                static_cast<float>(scores[row]),
                d.body_preview,
            });
        }

        std::sort(hits.begin(), hits.end(), [](const Bm25Hit& lhs, const Bm25Hit& rhs) {
            if (lhs.score != rhs.score) return lhs.score > rhs.score;
            return lhs.chunk_id < rhs.chunk_id;
        });
        if (hits.size() > limit) hits.resize(limit);
        return hits;
    }
};

Bm25Index::~Bm25Index() = default;

Bm25Index::Bm25Index(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

std::shared_ptr<Bm25Index> Bm25Index::open(const std::filesystem::path& dir) {
    std::filesystem::path terms_path = dir / "terms.bin";
    std::filesystem::path postings_path = dir / "postings.bin";
    std::filesystem::path docs_path = dir / "docs.bin";
    std::filesystem::path meta_path = dir / "meta.json";

    if (!std::filesystem::exists(terms_path) || !std::filesystem::exists(docs_path) ||
        !std::filesystem::exists(postings_path) || !std::filesystem::exists(meta_path)) {
        throw ZimSearchError(ErrorKind::InvalidIndex,
                             "Missing required index files in " + dir.string());
    }

    auto impl = std::make_unique<Impl>();
    impl->dir = dir;

    // Parse meta.json
    {
        auto parsed = marmel::Json::try_parse(read_file_to_string(meta_path));
        if (!parsed || !parsed->is_object()) {
            throw ZimSearchError(ErrorKind::InvalidIndex, "Invalid meta.json");
        }
        impl->doc_count = static_cast<size_t>(parsed->value("doc_count", marmel::Json(0)).as_u64(0));
        impl->chunk_count = static_cast<size_t>(parsed->value("chunk_count", marmel::Json(0)).as_u64(0));
        impl->total_body_len = parsed->value("total_body_len", marmel::Json(0.0)).as_double(0.0);
        impl->total_title_len = parsed->value("total_title_len", marmel::Json(0.0)).as_double(0.0);
        impl->avg_body_len = impl->chunk_count > 0 ? (static_cast<double>(impl->total_body_len) / static_cast<double>(impl->chunk_count)) : 1.0;
        impl->avg_title_len = impl->chunk_count > 0 ? (static_cast<double>(impl->total_title_len) / static_cast<double>(impl->chunk_count)) : 1.0;
        if (impl->avg_body_len < 1.0) impl->avg_body_len = 1.0;
        if (impl->avg_title_len < 1.0) impl->avg_title_len = 1.0;
    }

    // Load postings.bin into memory
    impl->postings_blob = read_file_to_string(postings_path);

    // Load terms.bin
    {
        std::string terms_data = read_file_to_string(terms_path);
        if (terms_data.size() < 24 || std::memcmp(terms_data.data(), kTermsMagic, 8) != 0) {
            throw ZimSearchError(ErrorKind::InvalidIndex, "Invalid terms.bin magic");
        }
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(terms_data.data());
        uint32_t version = read_u32(ptr + 8);
        if (version != kFormatVersion) {
            throw ZimSearchError(ErrorKind::InvalidIndex, "Unsupported terms.bin version");
        }
        uint32_t num_terms = read_u32(ptr + 12);
        size_t pos = 16;
        const size_t total = terms_data.size();
        impl->terms.reserve(num_terms);
        for (uint32_t i = 0; i < num_terms; ++i) {
            if (pos + 4 > total) {
                throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated terms.bin");
            }
            uint32_t tlen = read_u32(ptr + pos);
            pos += 4;
            if (pos + tlen + 16 > total) {
                throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated term entry in terms.bin");
            }
            TermEntry te;
            te.term.assign(reinterpret_cast<const char*>(ptr + pos), tlen);
            pos += tlen;
            te.postings_offset = read_u64(ptr + pos);
            pos += 8;
            te.postings_len = read_u32(ptr + pos);
            pos += 4;
            te.df = read_u32(ptr + pos);
            pos += 4;
            impl->terms.push_back(std::move(te));
        }
    }

    // Load docs.bin
    {
        std::string docs_data = read_file_to_string(docs_path);
        if (docs_data.size() < 16 || std::memcmp(docs_data.data(), kDocsMagic, 8) != 0) {
            throw ZimSearchError(ErrorKind::InvalidIndex, "Invalid docs.bin magic");
        }
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(docs_data.data());
        uint32_t version = read_u32(ptr + 8);
        if (version != kFormatVersion) {
            throw ZimSearchError(ErrorKind::InvalidIndex, "Unsupported docs.bin version");
        }
        uint32_t count = read_u32(ptr + 12);
        size_t pos = 16;
        const size_t total = docs_data.size();
        impl->docs.reserve(count);
        impl->chunk_id_to_row.reserve(count);

        for (uint32_t i = 0; i < count; ++i) {
            if (pos + 20 > total) {
                throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated docs.bin");
            }
            StoredChunkDoc d;
            d.chunk_id = read_u32(ptr + pos); pos += 4;
            d.doc_id = read_u32(ptr + pos); pos += 4;
            d.chunk_index = read_u32(ptr + pos); pos += 4;
            d.body_len = read_u32(ptr + pos); pos += 4;
            d.title_len = read_u32(ptr + pos); pos += 4;

            uint32_t url_len = read_u32(ptr + pos); pos += 4;
            if (pos + url_len > total) throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated doc url");
            d.url.assign(reinterpret_cast<const char*>(ptr + pos), url_len);
            pos += url_len;

            uint32_t title_len = read_u32(ptr + pos); pos += 4;
            if (pos + title_len > total) throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated doc title");
            d.title.assign(reinterpret_cast<const char*>(ptr + pos), title_len);
            pos += title_len;

            uint32_t prev_len = read_u32(ptr + pos); pos += 4;
            if (pos + prev_len > total) throw ZimSearchError(ErrorKind::InvalidIndex, "Truncated doc preview");
            d.body_preview.assign(reinterpret_cast<const char*>(ptr + pos), prev_len);
            pos += prev_len;

            impl->chunk_id_to_row[d.chunk_id] = i;
            impl->docs.push_back(std::move(d));
        }
    }

    // Optionally attach DiskVectorIndex
    try {
        auto vi = DiskVectorIndex::open(dir);
        if (vi) {
            impl->vector_index = *vi;
        }
    } catch (...) {
        impl->vector_index.reset();
    }

    return std::shared_ptr<Bm25Index>(new Bm25Index(std::move(impl)));
}

bool Bm25Index::has_vectors() const noexcept {
    return impl_->vector_index != nullptr;
}

std::shared_ptr<DiskVectorIndex> Bm25Index::vector_index() const noexcept {
    return impl_->vector_index;
}

void Bm25Index::attach_archive(std::shared_ptr<ZimArchive> archive) {
    impl_->archive = std::move(archive);
}

std::shared_ptr<ZimArchive> Bm25Index::archive() const noexcept {
    return impl_->archive;
}

size_t Bm25Index::doc_count() const noexcept {
    return impl_->doc_count;
}

size_t Bm25Index::chunk_count() const noexcept {
    return impl_->chunk_count;
}

std::vector<Bm25Hit> Bm25Index::search(std::string_view query, size_t limit) const {
    ParsedQuery pq = parse_query(query);
    return impl_->search_parsed(pq, false, false, false, limit);
}

std::vector<Bm25Hit> Bm25Index::search_field(std::string_view query,
                                             bool in_title,
                                             bool in_body,
                                             bool in_url,
                                             size_t limit) const {
    ParsedQuery pq = parse_query(query);
    return impl_->search_parsed(pq, in_title, in_body, in_url, limit);
}

std::vector<VectorHit> Bm25Index::vector_search(const std::vector<float>& query_vec, size_t limit) const {
    if (!impl_->vector_index) return {};
    return impl_->vector_index->search(query_vec, limit);
}

std::optional<Bm25Hit> Bm25Index::lookup_chunk(uint32_t chunk_id) const {
    auto it = impl_->chunk_id_to_row.find(chunk_id);
    if (it == impl_->chunk_id_to_row.end()) return std::nullopt;
    const StoredChunkDoc& d = impl_->docs[it->second];
    return Bm25Hit{
        d.chunk_id, d.doc_id, d.url, d.title, d.chunk_index, 0.0f, d.body_preview,
    };
}

// ============================================================================
// Bm25Builder
// ============================================================================

struct Bm25Builder::State {
    std::unordered_map<std::string, std::vector<Posting>> postings_by_term;
    std::vector<StoredChunkDoc> docs;
    std::unordered_set<uint32_t> seen_chunk_ids;
    std::unordered_set<uint32_t> seen_doc_ids;
    uint64_t total_body_len = 0;
    uint64_t total_title_len = 0;
};

Bm25Builder::Bm25Builder(const std::filesystem::path& output_dir)
    : output_dir_(output_dir), state_(std::make_unique<State>()) {}

Bm25Builder::~Bm25Builder() = default;

void Bm25Builder::add_document(uint32_t chunk_id,
                               uint32_t doc_id,
                               std::string_view url,
                               std::string_view title,
                               uint32_t chunk_index,
                               std::string_view body) {
    if (!state_->seen_chunk_ids.insert(chunk_id).second) {
        return;  // ignore duplicate chunk_id
    }
    state_->seen_doc_ids.insert(doc_id);

    // Tokenize title and body consistently with query tokenizer
    // For title/body positions: single-pass tokenization retaining positions
    auto tokenize_with_positions = [&](std::string_view text, bool filter_stop) {
        std::vector<std::pair<std::string, uint32_t>> out;
        std::string cur;
        uint32_t pos_counter = 0;
        auto flush = [&]() {
            if (cur.empty()) return;
            if (filter_stop && english_stopwords().count(cur)) {
                cur.clear();
                return;
            }
            std::string stemmed = stem_token(cur);
            out.emplace_back(stemmed.empty() ? cur : stemmed, pos_counter++);
            cur.clear();
        };
        size_t pos = 0;
        while (pos < text.size()) {
            uint32_t cp = decode_utf8(text, pos);
            if (is_token_codepoint(cp)) {
                append_cp_utf8(cur, fold_codepoint(cp));
            } else {
                flush();
            }
        }
        flush();
        return out;
    };

    auto title_toks = tokenize_with_positions(title, false);
    auto body_toks = tokenize_with_positions(body, false);

    uint32_t body_len = static_cast<uint32_t>(body_toks.size());
    uint32_t title_len = static_cast<uint32_t>(title_toks.size());
    state_->total_body_len += body_len;
    state_->total_title_len += title_len;

    // Index title terms
    std::unordered_map<std::string, std::pair<uint32_t, std::vector<uint32_t>>> title_aggr;
    for (const auto& [term, pos] : title_toks) {
        auto& entry = title_aggr[term];
        ++entry.first;
        entry.second.push_back(pos);
    }
    for (auto& [term, tf_pos] : title_aggr) {
        Posting p;
        p.chunk_id = chunk_id;
        p.body_tf = 0;
        p.title_tf = tf_pos.first;
        p.title_positions = std::move(tf_pos.second);
        state_->postings_by_term[term].push_back(std::move(p));
    }

    // Index body terms
    std::unordered_map<std::string, std::pair<uint32_t, std::vector<uint32_t>>> body_aggr;
    for (const auto& [term, pos] : body_toks) {
        auto& entry = body_aggr[term];
        ++entry.first;
        entry.second.push_back(pos);
    }
    for (auto& [term, tf_pos] : body_aggr) {
        auto& list = state_->postings_by_term[term];
        if (!list.empty() && list.back().chunk_id == chunk_id) {
            list.back().body_tf = tf_pos.first;
            list.back().body_positions = std::move(tf_pos.second);
        } else {
            Posting p;
            p.chunk_id = chunk_id;
            p.body_tf = tf_pos.first;
            p.title_tf = 0;
            p.body_positions = std::move(tf_pos.second);
            list.push_back(std::move(p));
        }
    }

    // Store truncated body preview (up to 512 bytes on a valid UTF-8 boundary)
    size_t preview_len = std::min<size_t>(body.size(), 512);
    if (preview_len < body.size()) {
        while (preview_len > 0 && (static_cast<unsigned char>(body[preview_len]) & 0xC0u) == 0x80u) {
            --preview_len;
        }
    }

    StoredChunkDoc doc;
    doc.chunk_id = chunk_id;
    doc.doc_id = doc_id;
    doc.chunk_index = chunk_index;
    doc.body_len = body_len;
    doc.title_len = title_len;
    doc.url = std::string(url);
    doc.title = std::string(title);
    doc.body_preview = std::string(body.substr(0, preview_len));
    state_->docs.push_back(std::move(doc));
}

size_t Bm25Builder::commit() {
    std::error_code ec;
    std::filesystem::create_directories(output_dir_, ec);
    if (ec) {
        throw ZimSearchError(ErrorKind::Io,
                             "Failed to create index directory '" + output_dir_.string() + "': " + ec.message());
    }

    // Sort terms lexicographically
    std::vector<std::string> sorted_terms;
    sorted_terms.reserve(state_->postings_by_term.size());
    for (const auto& [t, _] : state_->postings_by_term) {
        sorted_terms.push_back(t);
    }
    std::sort(sorted_terms.begin(), sorted_terms.end());

    // Serialize postings.bin & collect term entries
    std::string postings_blob;
    postings_blob.reserve(sorted_terms.size() * 16 + state_->docs.size() * 32);
    std::vector<TermEntry> term_entries;
    term_entries.reserve(sorted_terms.size());

    for (const auto& term : sorted_terms) {
        auto& plist = state_->postings_by_term[term];
        std::sort(plist.begin(), plist.end(), [](const Posting& a, const Posting& b) {
            return a.chunk_id < b.chunk_id;
        });

        uint64_t offset = postings_blob.size();
        write_u32(postings_blob, static_cast<uint32_t>(plist.size()));
        uint32_t prev_cid = 0;
        for (const auto& p : plist) {
            uint32_t delta = (p.chunk_id >= prev_cid) ? (p.chunk_id - prev_cid) : 0;
            prev_cid = p.chunk_id;
            write_varint(postings_blob, delta);
            write_varint(postings_blob, p.body_tf);
            write_varint(postings_blob, p.title_tf);
            write_varint(postings_blob, p.body_positions.size());
            write_varint(postings_blob, p.title_positions.size());
            uint32_t prev_pos = 0;
            for (uint32_t pos : p.body_positions) {
                write_varint(postings_blob, pos >= prev_pos ? (pos - prev_pos) : 0);
                prev_pos = pos;
            }
            prev_pos = 0;
            for (uint32_t pos : p.title_positions) {
                write_varint(postings_blob, pos >= prev_pos ? (pos - prev_pos) : 0);
                prev_pos = pos;
            }
        }
        uint32_t plen = static_cast<uint32_t>(postings_blob.size() - offset);
        term_entries.push_back(TermEntry{term, offset, plen, static_cast<uint32_t>(plist.size())});
    }

    // Serialize terms.bin
    std::string terms_blob;
    terms_blob.reserve(16 + term_entries.size() * 32);
    terms_blob.append(kTermsMagic, 8);
    write_u32(terms_blob, kFormatVersion);
    write_u32(terms_blob, static_cast<uint32_t>(term_entries.size()));
    for (const auto& te : term_entries) {
        write_u32(terms_blob, static_cast<uint32_t>(te.term.size()));
        terms_blob.append(te.term);
        write_u64(terms_blob, te.postings_offset);
        write_u32(terms_blob, te.postings_len);
        write_u32(terms_blob, te.df);
    }

    // Serialize docs.bin
    std::string docs_blob;
    docs_blob.reserve(16 + state_->docs.size() * 64);
    docs_blob.append(kDocsMagic, 8);
    write_u32(docs_blob, kFormatVersion);
    write_u32(docs_blob, static_cast<uint32_t>(state_->docs.size()));
    for (const auto& d : state_->docs) {
        write_u32(docs_blob, d.chunk_id);
        write_u32(docs_blob, d.doc_id);
        write_u32(docs_blob, d.chunk_index);
        write_u32(docs_blob, d.body_len);
        write_u32(docs_blob, d.title_len);
        write_u32(docs_blob, static_cast<uint32_t>(d.url.size()));
        docs_blob.append(d.url);
        write_u32(docs_blob, static_cast<uint32_t>(d.title.size()));
        docs_blob.append(d.title);
        write_u32(docs_blob, static_cast<uint32_t>(d.body_preview.size()));
        docs_blob.append(d.body_preview);
    }

    // Write all files atomically via temp files
    auto atomic_write = [&](const std::string& name, const std::string& content) {
        std::filesystem::path target = output_dir_ / name;
        std::filesystem::path tmp = output_dir_ / (name + ".tmp");
        append_file_bytes(tmp, content);
        std::filesystem::rename(tmp, target, ec);
        if (ec) {
            throw ZimSearchError(ErrorKind::Io, "Failed to rename index file " + target.string());
        }
    };

    atomic_write("postings.bin", postings_blob);
    atomic_write("terms.bin", terms_blob);
    atomic_write("docs.bin", docs_blob);

    // Compute stats for meta.json
    size_t chunk_count = state_->docs.size();
    size_t doc_count = state_->seen_doc_ids.size();
    marmel::Json meta = marmel::Json::object({
        {"format_version", marmel::Json(kFormatVersion)},
        {"doc_count", marmel::Json(doc_count)},
        {"chunk_count", marmel::Json(chunk_count)},
        {"total_body_len", marmel::Json(state_->total_body_len)},
        {"total_title_len", marmel::Json(state_->total_title_len)},
        {"k1", marmel::Json(1.2)},
        {"b", marmel::Json(0.75)},
        {"title_boost", marmel::Json(2.0)},
    });
    atomic_write("meta.json", meta.dump_pretty(2));

    return chunk_count;
}

// ============================================================================
// IndexMode helpers
// ============================================================================

IndexMode parse_index_mode(std::string_view s) {
    std::string lower;
    lower.reserve(s.size());
    for (char c : s) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "bm25" || lower == "bm25only" || lower == "keyword" || lower == "lexical") {
        return IndexMode::BM25Only;
    }
    if (lower == "semantic" || lower == "semanticonly" || lower == "vector") {
        return IndexMode::SemanticOnly;
    }
    if (lower == "hybrid" || lower == "both") {
        return IndexMode::Hybrid;
    }
    throw std::invalid_argument("Invalid index mode: '" + lower +
                                "'. Expected 'bm25', 'semantic', or 'hybrid'");
}

std::string index_mode_to_string(IndexMode mode) {
    switch (mode) {
        case IndexMode::BM25Only: return "bm25";
        case IndexMode::SemanticOnly: return "semantic";
        case IndexMode::Hybrid: return "hybrid";
    }
    return "bm25";
}

// ============================================================================
// IndexBuilder
// ============================================================================

IndexBuilder::IndexBuilder(IndexBuilderConfig config) : config_(config) {}

IndexBuilder& IndexBuilder::with_mode(IndexMode mode) {
    config_.mode = mode;
    return *this;
}

IndexBuilder& IndexBuilder::with_chunk_size(size_t target_words, size_t overlap_words) {
    config_.target_chunk_words = target_words;
    config_.overlap_words = overlap_words;
    return *this;
}

IndexBuilder& IndexBuilder::with_batch_size(size_t batch_size) {
    config_.batch_size = batch_size;
    return *this;
}

IndexBuilder& IndexBuilder::with_max_chunks_per_article(std::optional<size_t> max_chunks) {
    config_.max_chunks_per_article = max_chunks;
    return *this;
}

IndexBuilder& IndexBuilder::with_semantic_lead_only(bool lead_only) {
    config_.semantic_lead_only = lead_only;
    return *this;
}

IndexBuilder& IndexBuilder::with_max_semantic_chunks(std::optional<size_t> max_chunks) {
    config_.max_semantic_chunks = max_chunks;
    return *this;
}

IndexBuilder& IndexBuilder::with_progress(bool show_progress) {
    config_.show_progress = show_progress;
    return *this;
}

size_t IndexBuilder::build_bm25_stage(const ZimArchive& archive,
                                      const std::filesystem::path& output_dir) const {
    std::error_code ec;
    if (std::filesystem::exists(output_dir, ec)) {
        std::filesystem::remove_all(output_dir, ec);
    }
    std::filesystem::create_directories(output_dir, ec);

    Bm25Builder builder(output_dir);
    uint32_t current_chunk_id = 0;
    size_t total_chunks = 0;

    // Stream in batches grouped by cluster to avoid redundant cluster decompression
    archive.stream_indexable_batches(256, [&](std::vector<ArticleDocument>& batch) {
        for (const auto& art : batch) {
            std::string text = art.raw_content;
            bool is_html = art.mime_type.rfind("text/html", 0) == 0 ||
                           art.mime_type.rfind("application/xhtml", 0) == 0;
            std::string cleaned = is_html ? clean_html(text) : text;
            // Count whitespace-separated words
            size_t word_count = 0;
            size_t p = 0;
            const size_t n = cleaned.size();
            while (p < n) {
                while (p < n && std::isspace(static_cast<unsigned char>(cleaned[p]))) ++p;
                if (p >= n) break;
                while (p < n && !std::isspace(static_cast<unsigned char>(cleaned[p]))) ++p;
                ++word_count;
            }
            if (word_count < 15) {
                continue;
            }

            auto chunks = chunk_text(
                art.index,
                art.url,
                art.title,
                cleaned,
                config_.target_chunk_words,
                config_.overlap_words,
                config_.max_chunks_per_article,
                current_chunk_id);
            for (const auto& chunk : chunks) {
                builder.add_document(
                    chunk.id, chunk.doc_id, chunk.article_url, chunk.title, chunk.chunk_index, chunk.text);
            }
            total_chunks += chunks.size();
        }
    });

    (void)total_chunks;
    return builder.commit();
}

size_t IndexBuilder::populate_semantic_stage(const ZimArchive& archive,
                                             const std::filesystem::path& output_dir,
                                             const Embedder& embedder) const {
    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);

    std::ofstream vec_file(output_dir / "vectors.bin", std::ios::binary | std::ios::trunc);
    std::ofstream ref_file(output_dir / "vectors_refs.bin", std::ios::binary | std::ios::trunc);
    if (!vec_file || !ref_file) {
        throw ZimSearchError(ErrorKind::Io, "Failed to open vector output files in " + output_dir.string());
    }

    size_t batch_size = config_.batch_size > 0 ? config_.batch_size : 256;
    uint32_t current_chunk_id = 0;
    size_t total_embedded = 0;

    std::vector<std::string> batch_texts;
    std::vector<VectorChunkRef> batch_refs;
    batch_texts.reserve(batch_size);
    batch_refs.reserve(batch_size);

    auto flush_batch = [&]() {
        if (batch_texts.empty()) return;
        std::vector<std::string_view> views;
        views.reserve(batch_texts.size());
        for (const auto& s : batch_texts) views.push_back(s);

        auto vectors = embedder.embed_batch(views);
        for (const auto& v : vectors) {
            if (!v.empty()) {
                vec_file.write(reinterpret_cast<const char*>(v.data()),
                               static_cast<std::streamsize>(v.size() * sizeof(float)));
            }
        }
        for (const auto& r : batch_refs) {
            uint32_t pair[2] = {r.chunk_id, r.doc_id};
            ref_file.write(reinterpret_cast<const char*>(pair), sizeof(pair));
        }
        vec_file.flush();
        ref_file.flush();
        total_embedded += batch_texts.size();
        batch_texts.clear();
        batch_refs.clear();
    };

    bool capped = false;
    archive.stream_indexable_batches(128, [&](std::vector<ArticleDocument>& batch) {
        if (capped) return;
        for (const auto& art : batch) {
            if (capped) return;
            std::string text = art.raw_content;
            bool is_html = art.mime_type.rfind("text/html", 0) == 0 ||
                           art.mime_type.rfind("application/xhtml", 0) == 0;
            std::string cleaned = is_html ? clean_html(text) : text;
            size_t word_count = 0;
            size_t p = 0;
            while (p < cleaned.size()) {
                while (p < cleaned.size() && std::isspace(static_cast<unsigned char>(cleaned[p]))) ++p;
                if (p >= cleaned.size()) break;
                while (p < cleaned.size() && !std::isspace(static_cast<unsigned char>(cleaned[p]))) ++p;
                ++word_count;
            }
            if (word_count < 15) continue;

            auto chunks = chunk_text(
                art.index,
                art.url,
                art.title,
                cleaned,
                config_.target_chunk_words,
                config_.overlap_words,
                config_.max_chunks_per_article,
                current_chunk_id);
            for (const auto& chunk : chunks) {
                if (config_.semantic_lead_only && chunk.chunk_index != 0) continue;
                if (config_.max_semantic_chunks &&
                    total_embedded + batch_texts.size() >= *config_.max_semantic_chunks) {
                    capped = true;
                    return;
                }
                batch_texts.push_back(chunk.title + " " + chunk.text);
                batch_refs.push_back(VectorChunkRef{chunk.id, chunk.doc_id});
                if (batch_texts.size() >= batch_size) {
                    flush_batch();
                }
            }
        }
    });

    flush_batch();

    DiskVectorMeta meta;
    meta.model = embedder.model_name();
    meta.dim = embedder.dimension();
    meta.count = total_embedded;
    meta.lead_only = config_.semantic_lead_only;
    DiskVectorIndex::write_meta_file(output_dir, meta);

    return total_embedded;
}

}  // namespace zim_search
