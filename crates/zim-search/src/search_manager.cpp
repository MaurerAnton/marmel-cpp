// SPDX-License-Identifier: AGPL-3.0-only
// SearchEngine (BM25, Semantic, Hybrid RRF/score fusion), multi-archive
// ArchiveManager with mtime-based caching, parallel multi-archive query
// execution, UTF-8 character pagination, and catalog listings.
// Rust origin: crates/zim-search/src/search/mod.rs + src/manager/mod.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <sys/stat.h>

namespace zim_search {

namespace {

std::string lower_copy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string replace_separators_with_spaces(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c == '_' || c == '-') c = ' ';
    }
    return out;
}

bool starts_with_str(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool ends_with_str(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           s.substr(s.size() - suffix.size()) == suffix;
}

std::string trim_copy(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string trim_end_zim(std::string_view s) {
    std::string t = trim_copy(s);
    if (ends_with_str(t, ".zim")) {
        t.resize(t.size() - 4);
    }
    return t;
}

bool same_archive_token(std::string_view identifier, std::string_view selector) {
    std::string a = trim_end_zim(identifier);
    std::string b = trim_end_zim(selector);
    return !a.empty() && !b.empty() && a == b;
}

bool eq_ignore_ascii_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

/// File modification time in nanoseconds since epoch (0 if unavailable).
int64_t file_mtime_ns(const std::filesystem::path& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return 0;
    }
#if defined(__APPLE__)
    return static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL +
           static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
    return static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
           static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
}

// ----------------------------------------------------------------------------
// UTF-8 character helpers for pagination (matching Rust .chars().skip().take())
// ----------------------------------------------------------------------------

size_t utf8_char_count(std::string_view s) noexcept {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

std::string utf8_slice_chars(std::string_view s, size_t offset_chars, size_t limit_chars, size_t& returned_chars) noexcept {
    size_t char_idx = 0;
    size_t byte_start = s.size();
    size_t i = 0;
    const size_t n = s.size();

    while (i < n) {
        if (char_idx == offset_chars) {
            byte_start = i;
            break;
        }
        ++i;
        while (i < n && (static_cast<unsigned char>(s[i]) & 0xC0u) == 0x80u) ++i;
        ++char_idx;
    }
    if (byte_start == s.size()) {
        if (char_idx == offset_chars) {
            byte_start = n;
        } else {
            returned_chars = 0;
            return {};
        }
    }

    size_t byte_end = byte_start;
    size_t taken = 0;
    while (byte_end < n && taken < limit_chars) {
        ++byte_end;
        while (byte_end < n && (static_cast<unsigned char>(s[byte_end]) & 0xC0u) == 0x80u) ++byte_end;
        ++taken;
    }
    returned_chars = taken;
    return std::string(s.substr(byte_start, byte_end - byte_start));
}

std::string generate_semantic_fallback_reason(bool embedder_available) {
    if (SEMANTIC_SUPPORTED || embedder_available) {
        return "semantic vectors are opt-in at index time";
    }
    return std::string("this binary was built without the 'semantic' feature — rebuild with `") +
           SEMANTIC_REBUILD_COMMAND + "` — and dense vectors are also opt-in at index time";
}

void emit_vector_mode_fallback_notice(const char* requested, bool embedder_available) {
    std::cerr << "[SearchEngine] '" << requested
              << "' requested but no usable dense vectors are available ("
              << generate_semantic_fallback_reason(embedder_available)
              << "); falling back to BM25 lexical search.\n";
}

std::shared_ptr<Embedder> load_builtin_embedder_graceful(std::string* err_out = nullptr) {
    try {
        return default_embedder();
    } catch (const std::exception& e) {
        if (err_out) *err_out = e.what();
        return nullptr;
    }
}

}  // namespace

// ============================================================================
// JSON serialization helpers for result types
// ============================================================================

marmel::Json ArchiveMetadata::to_json() const {
    return marmel::Json::object({
        {"title", marmel::Json(title)},
        {"creator", marmel::Json(creator)},
        {"date", marmel::Json(date)},
        {"description", marmel::Json(description)},
        {"language", marmel::Json(language)},
        {"tags", marmel::Json(tags)},
        {"total_entries", marmel::Json(total_entries)},
        {"has_illustration", marmel::Json(has_illustration)},
    });
}

marmel::Json EntrySummary::to_json() const {
    return marmel::Json::object({
        {"index", marmel::Json(index)},
        {"namespace", marmel::Json(std::string(1, namespace_id))},
        {"url", marmel::Json(url)},
        {"title", marmel::Json(title)},
        {"mime_type", marmel::Json(mime_type)},
        {"is_redirect", marmel::Json(is_redirect)},
    });
}

marmel::Json SearchResult::to_json() const {
    return marmel::Json::object({
        {"rank", marmel::Json(rank)},
        {"chunk_id", marmel::Json(chunk_id)},
        {"doc_id", marmel::Json(doc_id)},
        {"article_url", marmel::Json(article_url)},
        {"title", marmel::Json(title)},
        {"score", marmel::Json(score)},
        {"snippet", marmel::Json(snippet)},
        {"full_text", marmel::Json(full_text)},
    });
}

marmel::Json ManagedArchiveInfo::to_json() const {
    marmel::Json mode_json = index_mode ? marmel::Json(*index_mode) : marmel::Json(nullptr);
    marmel::Json chunks_json = chunk_count ? marmel::Json(*chunk_count) : marmel::Json(nullptr);
    return marmel::Json::object({
        {"name", marmel::Json(name)},
        {"filename", marmel::Json(filename)},
        {"zim_path", marmel::Json(zim_path.string())},
        {"index_path", marmel::Json(index_path.string())},
        {"title", marmel::Json(title)},
        {"size_bytes", marmel::Json(size_bytes)},
        {"total_entries", marmel::Json(total_entries)},
        {"is_indexed", marmel::Json(is_indexed)},
        {"index_mode", std::move(mode_json)},
        {"chunk_count", std::move(chunks_json)},
    });
}

marmel::Json MultiSearchResult::to_json() const {
    // Mirrors Rust #[serde(flatten)] result: SearchResult
    marmel::Json obj = result.to_json();
    obj["archive"] = marmel::Json(archive);
    obj["archive_title"] = marmel::Json(archive_title);
    return obj;
}

marmel::Json PaginatedSearchResults::to_json() const {
    marmel::Json arr = marmel::Json::array({});
    auto& raw = arr.as_array();
    raw.reserve(results.size());
    for (const auto& r : results) {
        raw.push_back(r.to_json());
    }
    return marmel::Json::object({
        {"total_matches", marmel::Json(total_matches)},
        {"offset", marmel::Json(offset)},
        {"limit", marmel::Json(limit)},
        {"has_more", marmel::Json(has_more)},
        {"results", std::move(arr)},
    });
}

marmel::Json PaginatedArticleContent::to_json() const {
    return marmel::Json::object({
        {"archive", marmel::Json(archive)},
        {"url", marmel::Json(url)},
        {"title", marmel::Json(title)},
        {"total_chars", marmel::Json(total_chars)},
        {"offset_chars", marmel::Json(offset_chars)},
        {"returned_chars", marmel::Json(returned_chars)},
        {"has_more", marmel::Json(has_more)},
        {"content", marmel::Json(content)},
    });
}

marmel::Json PaginatedArticleList::to_json() const {
    marmel::Json arr = marmel::Json::array({});
    auto& raw = arr.as_array();
    raw.reserve(entries.size());
    for (const auto& e : entries) {
        raw.push_back(e.to_json());
    }
    return marmel::Json::object({
        {"archive", marmel::Json(archive)},
        {"total_entries", marmel::Json(total_entries)},
        {"offset", marmel::Json(offset)},
        {"limit", marmel::Json(limit)},
        {"has_more", marmel::Json(has_more)},
        {"entries", std::move(arr)},
    });
}

// ============================================================================
// SearchMode helpers
// ============================================================================

std::optional<SearchMode> parse_search_mode(std::string_view s) {
    std::string lower = lower_copy(s);
    if (lower == "bm25" || lower == "keyword" || lower == "lexical") return SearchMode::BM25;
    if (lower == "semantic" || lower == "vector") return SearchMode::Semantic;
    if (lower == "hybrid" || lower == "both") return SearchMode::Hybrid;
    return std::nullopt;
}

std::string search_mode_to_string(SearchMode mode) {
    switch (mode) {
        case SearchMode::BM25: return "BM25";
        case SearchMode::Semantic: return "Semantic";
        case SearchMode::Hybrid: return "Hybrid";
    }
    return "BM25";
}

// ============================================================================
// SearchEngine
// ============================================================================

SearchEngine::SearchEngine(std::shared_ptr<Bm25Index> tantivy,
                           std::shared_ptr<Embedder> embedder,
                           std::shared_ptr<ZimArchive> archive)
    : tantivy_(std::move(tantivy)),
      embedder_(std::move(embedder)),
      archive_(std::move(archive)) {}

SearchEngine SearchEngine::with_archive(std::shared_ptr<ZimArchive> archive) const {
    SearchEngine copy = *this;
    copy.archive_ = std::move(archive);
    return copy;
}

bool SearchEngine::has_vectors() const noexcept {
    return tantivy_ && tantivy_->has_vectors();
}

bool SearchEngine::vectors_usable() const noexcept {
    return embedder_ != nullptr && has_vectors();
}

SearchMode SearchEngine::default_mode() const noexcept {
    return vectors_usable() ? SearchMode::Hybrid : SearchMode::BM25;
}

std::vector<SearchResult> SearchEngine::search(std::string_view query,
                                               std::optional<SearchMode> mode,
                                               size_t limit) const {
    SearchMode active = mode.value_or(default_mode());
    switch (active) {
        case SearchMode::BM25:
            return search_bm25(query, limit);
        case SearchMode::Semantic:
            return search_semantic(query, limit);
        case SearchMode::Hybrid:
            return search_hybrid(query, limit, 0.75f);
    }
    return search_bm25(query, limit);
}

std::vector<SearchResult> SearchEngine::search_bm25(std::string_view query, size_t limit) const {
    if (!tantivy_) return {};
    auto hits = tantivy_->search(query, limit);
    std::vector<SearchResult> results;
    results.reserve(hits.size());

    for (size_t i = 0; i < hits.size(); ++i) {
        const auto& h = hits[i];
        std::string snippet;
        std::string full_text;

        bool hydrated = false;
        if (archive_) {
            try {
                auto [mime, bytes] = archive_->read_entry_bytes_by_index(h.doc_id);
                (void)mime;
                bool is_html = mime.rfind("text/html", 0) == 0 ||
                               mime.rfind("application/xhtml", 0) == 0;
                full_text = is_html ? clean_html(bytes) : bytes;
                snippet = extract_snippet(full_text, query, 240);
                hydrated = true;
            } catch (...) {
            }
            if (!hydrated && !h.url.empty()) {
                try {
                    if (auto res = archive_->read_by_url(h.url)) {
                        const auto& mime = res->first;
                        const auto& bytes = res->second;
                        bool is_html = mime.rfind("text/html", 0) == 0 ||
                                       mime.rfind("application/xhtml", 0) == 0;
                        full_text = is_html ? clean_html(bytes) : bytes;
                        snippet = extract_snippet(full_text, query, 240);
                        hydrated = true;
                    }
                } catch (...) {
                }
            }
        }
        if (!hydrated) {
            snippet = h.title.empty() ? h.body_preview : h.title;
            if (snippet.empty()) snippet = h.body_preview;
        }

        results.push_back(SearchResult{
            i + 1,
            h.chunk_id,
            h.doc_id,
            h.url,
            h.title,
            h.score,
            std::move(snippet),
            std::move(full_text),
        });
    }
    return results;
}

std::vector<SearchResult> SearchEngine::search_semantic(std::string_view query, size_t limit) const {
    if (!vectors_usable()) {
        emit_vector_mode_fallback_notice("semantic", embedder_ != nullptr);
        return search_bm25(query, limit);
    }

    auto query_vec = embedder_->embed_query(query);
    auto hits = tantivy_->vector_search(query_vec, limit);
    std::vector<SearchResult> results;
    results.reserve(hits.size());

    for (size_t i = 0; i < hits.size(); ++i) {
        const auto& h = hits[i];
        std::string url;
        std::string title = "Doc #" + std::to_string(h.doc_id);
        if (archive_) {
            try {
                auto meta = archive_->get_entry_meta_by_index(h.doc_id);
                url = std::move(meta.first);
                title = std::move(meta.second);
            } catch (...) {
            }
        }

        std::string snippet = title;
        std::string full_text;
        if (archive_) {
            try {
                auto [mime, bytes] = archive_->read_entry_bytes_by_index(h.doc_id);
                bool is_html = mime.rfind("text/html", 0) == 0 ||
                               mime.rfind("application/xhtml", 0) == 0;
                full_text = is_html ? clean_html(bytes) : bytes;
                snippet = extract_snippet(full_text, query, 240);
            } catch (...) {
            }
        }

        results.push_back(SearchResult{
            i + 1,
            h.chunk_id,
            h.doc_id,
            std::move(url),
            std::move(title),
            h.score,
            std::move(snippet),
            std::move(full_text),
        });
    }
    return results;
}

std::vector<SearchResult> SearchEngine::search_hybrid(std::string_view query,
                                                      size_t limit,
                                                      float weight) const {
    if (!has_vectors() || !embedder_) {
        emit_vector_mode_fallback_notice("hybrid", embedder_ != nullptr);
        return search_bm25(query, limit);
    }

    const size_t candidate_pool_size = std::max(limit * 4, static_cast<size_t>(50));
    auto bm25_hits = tantivy_->search(query, candidate_pool_size);
    auto query_vec = embedder_->embed_query(query);
    auto vector_hits = tantivy_->vector_search(query_vec, candidate_pool_size);

    float vector_weight = std::clamp(weight, 0.0f, 1.0f);
    float bm25_weight = 1.0f - vector_weight;

    float max_bm25 = (bm25_hits.empty() ? 1.0f : bm25_hits.front().score);
    if (max_bm25 < 1e-4f) max_bm25 = 1e-4f;

    struct FusedEntry {
        uint32_t chunk_id = 0;
        uint32_t doc_id = 0;
        std::string url;
        std::string title;
        float score = 0.0f;
    };

    std::unordered_map<uint32_t, FusedEntry> candidate_map;
    candidate_map.reserve((vector_hits.size() + bm25_hits.size()) * 2);

    for (const auto& vh : vector_hits) {
        float norm_score = std::max(vh.score, 0.0f) * vector_weight;
        std::string url;
        std::string title = "Doc #" + std::to_string(vh.doc_id);
        if (archive_) {
            try {
                auto meta = archive_->get_entry_meta_by_index(vh.doc_id);
                url = std::move(meta.first);
                title = std::move(meta.second);
            } catch (...) {
            }
        }
        candidate_map[vh.chunk_id] = FusedEntry{
            vh.chunk_id, vh.doc_id, std::move(url), std::move(title), norm_score};
    }

    for (const auto& bh : bm25_hits) {
        float norm_score = std::clamp(bh.score / max_bm25, 0.0f, 1.0f) * bm25_weight;
        auto it = candidate_map.find(bh.chunk_id);
        if (it != candidate_map.end()) {
            it->second.score += norm_score;
        } else {
            candidate_map.emplace(bh.chunk_id,
                                  FusedEntry{bh.chunk_id, bh.doc_id, bh.url, bh.title, norm_score});
        }
    }

    std::vector<FusedEntry> fused;
    fused.reserve(candidate_map.size());
    for (auto& [_, entry] : candidate_map) {
        fused.push_back(std::move(entry));
    }

    std::sort(fused.begin(), fused.end(), [](const FusedEntry& a, const FusedEntry& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.chunk_id < b.chunk_id;
    });
    if (fused.size() > limit) fused.resize(limit);

    std::vector<SearchResult> results;
    results.reserve(fused.size());
    for (size_t i = 0; i < fused.size(); ++i) {
        auto& f = fused[i];
        std::string snippet = f.title;
        std::string full_text;
        if (archive_) {
            try {
                auto [mime, bytes] = archive_->read_entry_bytes_by_index(f.doc_id);
                bool is_html = mime.rfind("text/html", 0) == 0 ||
                               mime.rfind("application/xhtml", 0) == 0;
                full_text = is_html ? clean_html(bytes) : bytes;
                snippet = extract_snippet(full_text, query, 240);
            } catch (...) {
            }
        }
        results.push_back(SearchResult{
            i + 1,
            f.chunk_id,
            f.doc_id,
            std::move(f.url),
            std::move(f.title),
            f.score,
            std::move(snippet),
            std::move(full_text),
        });
    }
    return results;
}

// ============================================================================
// ArchiveManager::Impl
// ============================================================================

struct ArchiveManager::Impl {
    std::filesystem::path zim_dir;
    std::filesystem::path index_dir;

    mutable std::mutex embedder_mu;
    std::shared_ptr<Embedder> embedder;

    mutable std::mutex archives_mu;
    std::unordered_map<std::string, std::pair<int64_t, std::shared_ptr<ZimArchive>>> cached_archives;

    mutable std::mutex engines_mu;
    std::unordered_map<std::string, std::pair<int64_t, std::shared_ptr<SearchEngine>>> cached_engines;

    mutable std::mutex info_mu;
    std::unordered_map<std::string, std::tuple<int64_t, int64_t, ManagedArchiveInfo>> cached_info;

    std::shared_ptr<Embedder> get_or_init_embedder() const {
        std::lock_guard<std::mutex> lock(embedder_mu);
        if (embedder) {
            return embedder;
        }
        embedder = default_embedder();
        return embedder;
    }

    std::shared_ptr<SearchEngine> get_search_engine_for_indexed_archive(
        const ManagedArchiveInfo& arch) const {
        std::string key = arch.zim_path.string();
        int64_t current_mtime = file_mtime_ns(arch.index_path / "meta.json");

        {
            std::lock_guard<std::mutex> lock(engines_mu);
            auto it = cached_engines.find(key);
            if (it != cached_engines.end()) {
                return it->second.second;
            }
        }

        auto tantivy = Bm25Index::open(arch.index_path);
        std::shared_ptr<Embedder> emb;
        if (tantivy->has_vectors()) {
            try {
                emb = get_or_init_embedder();
            } catch (...) {
                emb = nullptr;
            }
        }

        auto engine = std::make_shared<SearchEngine>(std::move(tantivy), std::move(emb), nullptr);
        {
            std::lock_guard<std::mutex> lock(engines_mu);
            cached_engines[key] = {current_mtime, engine};
        }
        return engine;
    }
};

ArchiveManager::ArchiveManager(std::filesystem::path zim_dir, std::filesystem::path index_dir) {
    auto impl = std::make_unique<Impl>();
    impl->zim_dir = std::move(zim_dir);
    impl->index_dir = std::move(index_dir);

    std::error_code ec;
    if (!std::filesystem::exists(impl->index_dir, ec)) {
        std::filesystem::create_directories(impl->index_dir, ec);
    }
    impl_ = std::move(impl);
}

ArchiveManager::ArchiveManager(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ArchiveManager::~ArchiveManager() = default;
ArchiveManager::ArchiveManager(ArchiveManager&&) noexcept = default;
ArchiveManager& ArchiveManager::operator=(ArchiveManager&&) noexcept = default;

const std::filesystem::path& ArchiveManager::zim_dir() const noexcept {
    return impl_->zim_dir;
}

const std::filesystem::path& ArchiveManager::index_dir() const noexcept {
    return impl_->index_dir;
}

void ArchiveManager::set_embedder(std::shared_ptr<Embedder> embedder) {
    std::lock_guard<std::mutex> lock(impl_->embedder_mu);
    impl_->embedder = std::move(embedder);
}

bool ArchiveManager::semantic_supported() const noexcept {
    return SEMANTIC_SUPPORTED;
}

std::shared_ptr<Embedder> ArchiveManager::get_or_init_embedder() const {
    return impl_->get_or_init_embedder();
}

std::filesystem::path ArchiveManager::index_path_for(std::string_view filename_or_stem) const {
    return tantivy_path_for(filename_or_stem);
}

std::filesystem::path ArchiveManager::tantivy_path_for(std::string_view filename_or_stem) const {
    std::string clean = trim_end_zim(filename_or_stem);
    return impl_->index_dir / (clean + ".tantivy");
}

std::vector<ManagedArchiveInfo> ArchiveManager::list_archives() const {
    std::vector<ManagedArchiveInfo> archives;
    std::error_code ec;
    if (!std::filesystem::exists(impl_->zim_dir, ec)) {
        return archives;
    }

    for (const auto& entry : std::filesystem::directory_iterator(impl_->zim_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::filesystem::path path = entry.path();
        if (path.extension().string() != ".zim") continue;

        std::string filename = path.filename().string();
        std::string stem = path.stem().string();
        std::filesystem::path tantivy_path = tantivy_path_for(filename);

        int64_t zim_mtime = file_mtime_ns(path);
        std::filesystem::path meta_file = tantivy_path / "meta.json";
        bool is_indexed = std::filesystem::exists(meta_file, ec);
        int64_t index_mtime = is_indexed ? file_mtime_ns(meta_file) : 0;

        // Fast in-memory cache lookup
        {
            std::lock_guard<std::mutex> lock(impl_->info_mu);
            auto it = impl_->cached_info.find(filename);
            if (it != impl_->cached_info.end() &&
                std::get<0>(it->second) == zim_mtime &&
                std::get<1>(it->second) == index_mtime) {
                archives.push_back(std::get<2>(it->second));
                continue;
            }
        }

        uint64_t size_bytes = 0;
        ec.clear();
        auto fsize = std::filesystem::file_size(path, ec);
        if (!ec) size_bytes = fsize;

        std::string title = replace_separators_with_spaces(stem);
        uint32_t total_entries = 0;
        std::optional<std::string> index_mode;
        std::optional<size_t> chunk_count;

        if (is_indexed) {
            if (std::filesystem::exists(tantivy_path / "vectors.meta.json", ec)) {
                index_mode = "Hybrid";
            } else {
                index_mode = "BM25";
            }
        }

        // Try to enrich title and total_entries from cached archive or by opening header/metadata.
        bool got_meta = false;
        {
            std::string key = path.string();
            std::lock_guard<std::mutex> lock(impl_->archives_mu);
            auto it = impl_->cached_archives.find(key);
            if (it != impl_->cached_archives.end() && it->second.second) {
                auto m = it->second.second->metadata();
                title = m.title;
                total_entries = m.total_entries;
                got_meta = true;
            }
        }
        if (!got_meta) {
            try {
                auto arch = ZimArchive::open(path);
                auto m = arch->metadata();
                title = m.title;
                total_entries = m.total_entries;
            } catch (...) {
                // Keep filename-derived title for placeholder/invalid files
            }
        }

        ManagedArchiveInfo info;
        info.name = stem;
        info.filename = filename;
        info.zim_path = path;
        info.index_path = tantivy_path;
        info.title = std::move(title);
        info.size_bytes = size_bytes;
        info.total_entries = total_entries;
        info.is_indexed = is_indexed;
        info.index_mode = std::move(index_mode);
        info.chunk_count = chunk_count;

        {
            std::lock_guard<std::mutex> lock(impl_->info_mu);
            impl_->cached_info[filename] = {zim_mtime, index_mtime, info};
        }
        archives.push_back(std::move(info));
    }

    std::sort(archives.begin(), archives.end(), [](const ManagedArchiveInfo& a, const ManagedArchiveInfo& b) {
        return a.name < b.name;
    });
    return archives;
}

std::filesystem::path ArchiveManager::resolve_archive_path(std::string_view identifier) const {
    std::error_code ec;
    std::filesystem::path direct = impl_->zim_dir / std::string(identifier);
    if (std::filesystem::exists(direct, ec) && std::filesystem::is_regular_file(direct, ec)) {
        return direct;
    }

    std::filesystem::path with_ext = impl_->zim_dir / (std::string(identifier) + ".zim");
    if (std::filesystem::exists(with_ext, ec) && std::filesystem::is_regular_file(with_ext, ec)) {
        return with_ext;
    }

    for (const auto& arch : list_archives()) {
        if (eq_ignore_ascii_case(arch.filename, identifier) ||
            eq_ignore_ascii_case(arch.name, identifier) ||
            eq_ignore_ascii_case(arch.title, identifier)) {
            return arch.zim_path;
        }
    }

    throw ZimSearchError(ErrorKind::Other,
                         "ZIM archive '" + std::string(identifier) +
                             "' not found in directory '" + impl_->zim_dir.string() + "'");
}

std::shared_ptr<ZimArchive> ArchiveManager::get_archive(std::string_view identifier) const {
    std::filesystem::path path = resolve_archive_path(identifier);
    std::string key = path.string();
    int64_t current_mtime = file_mtime_ns(path);

    {
        std::lock_guard<std::mutex> lock(impl_->archives_mu);
        auto it = impl_->cached_archives.find(key);
        if (it != impl_->cached_archives.end() && it->second.first >= current_mtime) {
            return it->second.second;
        }
    }

    auto archive = ZimArchive::open(path);
    {
        std::lock_guard<std::mutex> lock(impl_->archives_mu);
        impl_->cached_archives[key] = {current_mtime, archive};
    }
    return archive;
}

size_t ArchiveManager::build_tantivy_for_archive(std::string_view identifier, bool force) {
    std::filesystem::path path = resolve_archive_path(identifier);
    std::string filename = path.filename().string();
    std::filesystem::path tantivy_dir = tantivy_path_for(filename);
    auto archive = get_archive(identifier);

    std::error_code ec;
    if (!force && std::filesystem::exists(tantivy_dir / "meta.json", ec)) {
        return 0;
    }
    if (force && std::filesystem::exists(tantivy_dir, ec)) {
        std::filesystem::remove_all(tantivy_dir, ec);
    }

    IndexBuilder builder;
    size_t total_chunks = builder.build_bm25_stage(*archive, tantivy_dir);

    {
        std::lock_guard<std::mutex> lock(impl_->engines_mu);
        impl_->cached_engines.erase(path.string());
    }
    return total_chunks;
}

size_t ArchiveManager::populate_tantivy_semantic_for_archive(std::string_view identifier,
                                                             bool force,
                                                             const SemanticOptions& opts) {
    std::filesystem::path path = resolve_archive_path(identifier);
    std::string filename = path.filename().string();
    std::filesystem::path tantivy_dir = tantivy_path_for(filename);
    auto archive = get_archive(identifier);

    std::error_code ec;
    if (!force && std::filesystem::exists(tantivy_dir / "vectors.meta.json", ec)) {
        return 0;
    }
    if (force) {
        std::filesystem::remove(tantivy_dir / "vectors.bin", ec);
        std::filesystem::remove(tantivy_dir / "vectors_refs.bin", ec);
        std::filesystem::remove(tantivy_dir / "vectors.meta.json", ec);
    }

    auto embedder = get_or_init_embedder();

    IndexBuilder builder;
    builder.with_semantic_lead_only(opts.lead_only);
    if (opts.max_chunks) builder.with_max_semantic_chunks(opts.max_chunks);
    if (opts.batch_size) builder.with_batch_size(*opts.batch_size);

    size_t count = builder.populate_semantic_stage(*archive, tantivy_dir, *embedder);
    {
        std::lock_guard<std::mutex> lock(impl_->engines_mu);
        impl_->cached_engines.erase(path.string());
    }
    return count;
}

bool ArchiveManager::semantic_in_scope(std::string_view identifier, const SemanticScope& scope) const {
    switch (scope.kind) {
        case SemanticScopeKind::None:
            return false;
        case SemanticScopeKind::All:
            return true;
        case SemanticScopeKind::Only:
            for (const auto& sel : scope.selectors) {
                if (same_archive_token(identifier, sel)) return true;
            }
            return false;
    }
    return false;
}

size_t ArchiveManager::build_index(std::string_view identifier,
                                   bool semantic,
                                   const SemanticOptions& opts) {
    if (semantic && !SEMANTIC_SUPPORTED) {
        bool has_emb = false;
        {
            std::lock_guard<std::mutex> lock(impl_->embedder_mu);
            has_emb = (impl_->embedder != nullptr);
        }
        if (!has_emb) {
            return populate_tantivy_semantic_for_archive(identifier, false, opts);  // surfaces error
        }
    }

    size_t chunks = build_tantivy_for_archive(identifier, false);
    if (semantic) {
        populate_tantivy_semantic_for_archive(identifier, false, opts);
    }
    return chunks;
}

size_t ArchiveManager::ensure_all_indexed(const SemanticScope& scope, const SemanticOptions& opts) {
    auto archives = list_archives();
    size_t count = 0;

    // Phase 1: BM25 across all unindexed archives
    std::cerr << "[ArchiveManager] Checking indexes for " << archives.size() << " archives...\n";
    for (const auto& arch : archives) {
        if (!arch.is_indexed) {
            std::cerr << "[ArchiveManager] [Tantivy] Full-text indexing '" << arch.filename
                      << "' (" << arch.title << ")...\n";
            auto t0 = std::chrono::steady_clock::now();
            size_t chunks = build_tantivy_for_archive(arch.filename, false);
            double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::cerr << "[ArchiveManager] [Tantivy] Indexed '" << arch.filename << "': "
                      << chunks << " chunks in " << secs << "s\n";
            ++count;
        }
    }

    if (!scope.is_enabled()) {
        std::cerr << "[ArchiveManager] [Phase 2/2] Skipped semantic vectors: dense vectors are opt-in (SemanticScope::None).\n";
        return count;
    }

    std::cerr << "[ArchiveManager] [Phase 2/2] Populating semantic vector embeddings for in-scope archives...\n";
    for (const auto& arch : archives) {
        if (!semantic_in_scope(arch.filename, scope)) continue;
        std::filesystem::path tantivy_path = tantivy_path_for(arch.filename);
        std::error_code ec;
        if (std::filesystem::exists(tantivy_path / "meta.json", ec) &&
            !std::filesystem::exists(tantivy_path / "vectors.meta.json", ec)) {
            std::cerr << "[ArchiveManager] [Vectors] Generating embeddings for '"
                      << arch.filename << "' (Tantivy)...\n";
            auto t0 = std::chrono::steady_clock::now();
            populate_tantivy_semantic_for_archive(arch.filename, false, opts);
            double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::cerr << "[ArchiveManager] [Vectors] Completed '" << arch.filename
                      << "' in " << secs << "s\n";
        }
    }

    return count;
}

std::shared_ptr<SearchEngine> ArchiveManager::get_search_engine(std::string_view identifier,
                                                               bool auto_index_if_missing) const {
    std::filesystem::path path = resolve_archive_path(identifier);
    std::string key = path.string();
    std::string filename = path.filename().string();
    std::filesystem::path tantivy_path = tantivy_path_for(filename);
    std::filesystem::path meta_path = tantivy_path / "meta.json";

    std::error_code ec;
    bool is_indexed = std::filesystem::exists(meta_path, ec);
    int64_t current_mtime = is_indexed ? file_mtime_ns(meta_path) : 0;

    if (is_indexed) {
        std::lock_guard<std::mutex> lock(impl_->engines_mu);
        auto it = impl_->cached_engines.find(key);
        if (it != impl_->cached_engines.end() && it->second.first >= current_mtime) {
            return it->second.second;
        }
    }

    if (!is_indexed) {
        if (auto_index_if_missing) {
            std::cerr << "[ArchiveManager] Index missing for '" << filename
                      << "'. Building disk-backed Tantivy full-text index...\n";
            build_tantivy_for_archive(identifier, false);
            is_indexed = std::filesystem::exists(meta_path, ec);
            current_mtime = is_indexed ? file_mtime_ns(meta_path) : 0;
        } else {
            throw ZimSearchError(ErrorKind::Other,
                                 "Archive '" + filename +
                                     "' is not indexed. Run `zim-search index` or pass auto_index.");
        }
    }

    auto tantivy = Bm25Index::open(tantivy_path);
    std::shared_ptr<Embedder> embedder_opt;
    if (tantivy->has_vectors()) {
        try {
            embedder_opt = get_or_init_embedder();
        } catch (...) {
            embedder_opt = nullptr;
        }
    }

    auto engine = std::make_shared<SearchEngine>(std::move(tantivy), std::move(embedder_opt), nullptr);
    {
        std::lock_guard<std::mutex> lock(impl_->engines_mu);
        impl_->cached_engines[key] = {current_mtime, engine};
    }
    return engine;
}

PaginatedSearchResults ArchiveManager::search(std::optional<std::string_view> identifier,
                                              std::string_view query,
                                              std::optional<SearchMode> mode,
                                              size_t offset,
                                              size_t limit,
                                              bool auto_index) const {
    auto t_total = std::chrono::steady_clock::now();
    const size_t fetch_limit = offset + limit;
    std::vector<MultiSearchResult> aggregated;

    const char* mode_label = "Auto (BM25 default)";
    if (mode) {
        switch (*mode) {
            case SearchMode::BM25: mode_label = "BM25 (lexical)"; break;
            case SearchMode::Semantic: mode_label = "Semantic (vector)"; break;
            case SearchMode::Hybrid: mode_label = "Hybrid (BM25 + vector)"; break;
        }
    }

    if (identifier) {
        std::string target(*identifier);
        std::cerr << "[Search] Query: \"" << query << "\" | Target: '" << target
                  << "' | Mode: " << mode_label << "\n";
        auto t_q = std::chrono::steady_clock::now();
        auto engine = get_search_engine(target, auto_index);
        auto results = engine->search(query, mode, fetch_limit);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_q).count();
        std::cerr << "[Search] Index query on '" << target << "' finished in " << ms
                  << "ms (" << results.size() << " candidate hit(s))\n";

        std::string fallback_title = replace_separators_with_spaces(trim_end_zim(target));
        for (auto& r : results) {
            aggregated.push_back(MultiSearchResult{target, fallback_title, std::move(r)});
        }
    } else {
        auto archives = list_archives();
        std::vector<ManagedArchiveInfo> indexed_archives;
        for (auto& a : archives) {
            if (a.is_indexed) indexed_archives.push_back(std::move(a));
        }
        std::sort(indexed_archives.begin(), indexed_archives.end(),
                  [](const ManagedArchiveInfo& a, const ManagedArchiveInfo& b) {
                      return a.size_bytes > b.size_bytes;
                  });

        unsigned threads = 0;
        if (const char* env_t = std::getenv("RAYON_NUM_THREADS")) {
            try {
                long v = std::stol(env_t);
                if (v > 0) threads = static_cast<unsigned>(v);
            } catch (...) {
            }
        }
        if (threads == 0) {
            unsigned cpus = std::thread::hardware_concurrency();
            if (cpus == 0) cpus = 4;
            threads = std::min(cpus, 8u);
        }

        size_t indexed_count = indexed_archives.size();
        std::cerr << "[Search] Query: \"" << query << "\" | Target: All Archives ("
                  << indexed_count << " indexed) | Mode: " << mode_label
                  << " | Threads: " << threads << "\n";

        auto t_q = std::chrono::steady_clock::now();
        std::vector<std::vector<MultiSearchResult>> results_nested(indexed_count);

        std::atomic<size_t> next_idx{0};
        size_t worker_count = std::min<size_t>(
            threads == 0 ? 1 : static_cast<size_t>(threads),
            std::max<size_t>(1, indexed_count));

        auto worker_fn = [&]() {
            while (true) {
                size_t idx = next_idx.fetch_add(1);
                if (idx >= indexed_count) break;
                const auto& arch = indexed_archives[idx];
                try {
                    auto engine = impl_->get_search_engine_for_indexed_archive(arch);
                    auto hits = engine->search(query, mode, fetch_limit);
                    if (!hits.empty()) {
                        std::vector<MultiSearchResult> sub;
                        sub.reserve(hits.size());
                        for (auto& r : hits) {
                            sub.push_back(MultiSearchResult{arch.filename, arch.title, std::move(r)});
                        }
                        results_nested[idx] = std::move(sub);
                    }
                } catch (...) {
                }
            }
        };

        if (indexed_count > 0) {
            std::vector<std::thread> pool;
            pool.reserve(worker_count);
            for (size_t t = 0; t < worker_count; ++t) {
                pool.emplace_back(worker_fn);
            }
            for (auto& th : pool) th.join();
        }

        size_t matching_archives = 0;
        for (size_t i = 0; i < indexed_count; ++i) {
            if (!results_nested[i].empty()) {
                ++matching_archives;
                for (auto& item : results_nested[i]) {
                    aggregated.push_back(std::move(item));
                }
            }
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_q).count();
        std::cerr << "[Search] Queried " << indexed_count << " archive(s) in " << ms
                  << "ms: found " << aggregated.size() << " candidate hit(s) across "
                  << matching_archives << " matching archive(s)\n";
    }

    std::sort(aggregated.begin(), aggregated.end(),
              [](const MultiSearchResult& a, const MultiSearchResult& b) {
                  if (a.result.score != b.result.score) return a.result.score > b.result.score;
                  return a.result.chunk_id < b.result.chunk_id;
              });

    const size_t total_matches = aggregated.size();
    std::vector<MultiSearchResult> page_results;
    for (size_t i = offset; i < aggregated.size() && page_results.size() < limit; ++i) {
        MultiSearchResult item = std::move(aggregated[i]);
        item.result.rank = offset + page_results.size() + 1;
        page_results.push_back(std::move(item));
    }

    // Hydrate metadata and snippets for the winning page results
    if (!page_results.empty()) {
        auto t_hydrate = std::chrono::steady_clock::now();
        std::unordered_set<std::string> touched;
        for (auto& item : page_results) {
            try {
                auto arch = get_archive(item.archive);
                touched.insert(item.archive);
                if (identifier.has_value()) {
                    auto meta_title = arch->metadata().title;
                    if (!meta_title.empty()) {
                        item.archive_title = std::move(meta_title);
                    }
                }
                if (starts_with_str(item.result.title, "Doc #") || item.result.article_url.empty()) {
                    try {
                        auto [u, t] = arch->get_entry_meta_by_index(item.result.doc_id);
                        item.result.article_url = std::move(u);
                        item.result.title = std::move(t);
                    } catch (...) {
                    }
                }
                if (item.result.snippet == item.result.title ||
                    item.result.snippet.empty() ||
                    starts_with_str(item.result.snippet, "Doc #")) {
                    bool hydrated = false;
                    try {
                        auto [mime, bytes] = arch->read_entry_bytes_by_index(item.result.doc_id);
                        bool is_html = mime.rfind("text/html", 0) == 0 ||
                                       mime.rfind("application/xhtml", 0) == 0;
                        std::string cleaned = is_html ? clean_html(bytes) : bytes;
                        item.result.snippet = extract_snippet(cleaned, query, 240);
                        item.result.full_text = std::move(cleaned);
                        hydrated = true;
                    } catch (...) {
                    }
                    if (!hydrated && !item.result.article_url.empty()) {
                        try {
                            if (auto res = arch->read_by_url(item.result.article_url)) {
                                bool is_html = res->first.rfind("text/html", 0) == 0 ||
                                               res->first.rfind("application/xhtml", 0) == 0;
                                std::string cleaned = is_html ? clean_html(res->second) : res->second;
                                item.result.snippet = extract_snippet(cleaned, query, 240);
                                item.result.full_text = std::move(cleaned);
                            }
                        } catch (...) {
                        }
                    }
                }
            } catch (...) {
            }
        }
        double hms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_hydrate).count();
        double tms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_total).count();
        std::cerr << "[Search] Hydrated snippets for top " << page_results.size()
                  << " result(s) from " << touched.size() << " archive(s) in " << hms
                  << "ms (total: " << tms << "ms)\n";
    } else {
        double tms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_total).count();
        std::cerr << "[Search] No matches found (total: " << tms << "ms)\n";
    }

    PaginatedSearchResults out;
    out.total_matches = total_matches;
    out.offset = offset;
    out.limit = limit;
    out.has_more = (offset + limit) < total_matches;
    out.results = std::move(page_results);
    return out;
}

PaginatedArticleContent ArchiveManager::read_article_paginated(std::string_view identifier,
                                                               std::string_view url,
                                                               bool raw,
                                                               size_t offset_chars,
                                                               size_t limit_chars) const {
    auto archive = get_archive(identifier);
    auto res = archive->read_by_url(url);
    if (!res) {
        throw ZimSearchError(ErrorKind::ArticleNotFound,
                             "Article '" + std::string(url) + "' not found in archive");
    }
    const std::string& mime = res->first;
    const std::string& data = res->second;

    std::string full_text;
    if (raw || !starts_with_str(mime, "text/html")) {
        full_text = data;
    } else {
        full_text = clean_html(data);
    }

    const size_t total_chars = utf8_char_count(full_text);
    size_t returned_chars = 0;
    std::string content = utf8_slice_chars(full_text, offset_chars, limit_chars, returned_chars);
    bool has_more = (offset_chars + returned_chars) < total_chars;

    std::string title;
    try {
        auto entries = archive->list_entries(url, 1);
        if (!entries.empty() && !entries[0].title.empty()) {
            title = entries[0].title;
        }
    } catch (...) {
    }
    if (title.empty()) {
        bool found = false;
        try {
            auto entries = archive->list_entries(url, 1);
            if (!entries.empty()) {
                title = entries[0].title;
                found = true;
            }
        } catch (...) {
        }
        if (!found) title = std::string(url);
    }

    PaginatedArticleContent out;
    out.archive = std::string(identifier);
    out.url = std::string(url);
    out.title = std::move(title);
    out.total_chars = total_chars;
    out.offset_chars = offset_chars;
    out.returned_chars = returned_chars;
    out.has_more = has_more;
    out.content = std::move(content);
    return out;
}

PaginatedArticleList ArchiveManager::list_articles_paginated(std::string_view identifier,
                                                             std::optional<std::string_view> filter,
                                                             size_t offset,
                                                             size_t limit) const {
    auto archive = get_archive(identifier);
    size_t max_fetch = std::max(offset + limit, static_cast<size_t>(500));
    auto all_entries = archive->list_entries(filter, max_fetch);
    size_t total_entries = all_entries.size();

    std::vector<EntrySummary> page_entries;
    for (size_t i = offset; i < all_entries.size() && page_entries.size() < limit; ++i) {
        page_entries.push_back(std::move(all_entries[i]));
    }
    bool has_more = (offset + limit) < total_entries;

    PaginatedArticleList out;
    out.archive = std::string(identifier);
    out.total_entries = total_entries;
    out.offset = offset;
    out.limit = limit;
    out.has_more = has_more;
    out.entries = std::move(page_entries);
    return out;
}

}  // namespace zim_search
