// SPDX-License-Identifier: AGPL-3.0-only
// Public C++20 API for zim-search: ZIM archive reader, HTML extractor,
// disk-backed Okapi BM25 inverted index, vector store, pluggable embedders,
// multi-archive search engine, MCP stdio server, and embedded HTTP web viewer.
// Rust origin: crates/zim-search/src/{lib,error,archive,extract,embed,index,search,manager,mcp,server}.rs & main.rs
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/json.hpp"

namespace zim_search {

// ============================================================================
// Error types
// ============================================================================

enum class ErrorKind {
    Zim,
    Io,
    Json,
    Embedding,
    ArticleNotFound,
    InvalidIndex,
    Search,
    Other,
};

class ZimSearchError : public std::runtime_error {
public:
    ZimSearchError(ErrorKind kind, const std::string& detail);

    ErrorKind kind() const noexcept { return kind_; }
    const std::string& detail() const noexcept { return detail_; }

private:
    ErrorKind kind_;
    std::string detail_;
};

// ============================================================================
// Archive (src/archive/mod.rs)
// ============================================================================

struct ArchiveMetadata {
    std::string title;
    std::string creator;
    std::string date;
    std::string description;
    std::string language;
    std::string tags;
    uint32_t total_entries = 0;
    bool has_illustration = false;

    marmel::Json to_json() const;
};

struct EntrySummary {
    uint32_t index = 0;
    char namespace_id = 'C';
    std::string url;
    std::string title;
    std::string mime_type;
    bool is_redirect = false;

    marmel::Json to_json() const;
};

struct ArticleDocument {
    uint32_t index = 0;
    std::string url;
    std::string title;
    std::string mime_type;
    std::string raw_content;
};

struct ClusterBlobTarget {
    uint32_t index = 0;
    std::string url;
    std::string title;
    std::string mime_type;
    uint32_t blob_idx = 0;
};

struct ClusterGroup {
    uint32_t cluster_idx = 0;
    std::vector<ClusterBlobTarget> targets;
};

class ZimArchive {
public:
    ~ZimArchive();
    ZimArchive(const ZimArchive&) = delete;
    ZimArchive& operator=(const ZimArchive&) = delete;

    static std::shared_ptr<ZimArchive> open(const std::filesystem::path& path);

    const std::filesystem::path& path() const noexcept;
    std::optional<std::string> get_metadata_string(std::string_view key) const;
    std::optional<std::string> get_illustration() const;
    ArchiveMetadata metadata() const;
    uint32_t total_entries() const noexcept;

    std::pair<std::string, std::string> get_entry_meta_by_index(uint32_t idx) const;
    std::pair<std::string, std::string> read_entry_bytes_by_index(uint32_t idx) const;
    std::optional<std::pair<std::string, std::string>> read_by_url(std::string_view url) const;
    std::optional<std::pair<std::string, std::string>> find_entry_meta_by_url(std::string_view url) const;
    std::optional<ArticleDocument> main_page() const;

    std::vector<ClusterGroup> collect_cluster_groups() const;
    size_t stream_indexable_batches(
        size_t batch_size,
        const std::function<void(std::vector<ArticleDocument>&)>& callback) const;
    std::vector<ArticleDocument> collect_indexable_articles() const;
    std::vector<EntrySummary> list_entries(std::optional<std::string_view> filter, size_t limit) const;

    struct Impl;
    explicit ZimArchive(std::unique_ptr<Impl> impl);

private:
    std::unique_ptr<Impl> impl_;
};

/// Helper writer producing valid ZIM v6 archives (used by tests and tooling).
struct ZimWriteEntry {
    char namespace_id = 'C';
    std::string url;
    std::string title;
    std::string mime_type = "text/html";
    std::string content;
    std::optional<std::string> redirect_url;
};

struct ZimWriteOptions {
    /// Compression codec: "none" (1), "zlib" (2), "lzma2"/"xz" (4), "zstd" (5).
    std::string compression = "none";
    std::optional<std::string> main_page;
    std::vector<std::pair<std::string, std::string>> metadata;
    std::optional<std::string> illustration_png;
};

class ZimWriter {
public:
    static void write(const std::filesystem::path& path,
                      const std::vector<ZimWriteEntry>& entries,
                      const ZimWriteOptions& options = {});
};

// ============================================================================
// Extractor (src/extract/mod.rs)
// ============================================================================

struct DocumentChunk {
    uint32_t id = 0;
    uint32_t doc_id = 0;
    std::string article_url;
    std::string title;
    uint32_t chunk_index = 0;
    std::string text;
};

std::string clean_html(std::string_view raw_html);
std::string decode_html_entities(std::string_view input);
std::string extract_html_title(std::string_view raw_html);
std::vector<std::string> extract_headings(std::string_view raw_html);
std::vector<std::string> extract_internal_links(std::string_view raw_html);
std::string extract_lead_paragraphs(std::string_view raw_html, size_t max_paragraphs = 3);

std::vector<DocumentChunk> chunk_text(
    uint32_t doc_id,
    std::string_view url,
    std::string_view title,
    std::string_view text,
    size_t target_words,
    size_t overlap_words,
    std::optional<size_t> max_chunks_per_doc,
    uint32_t& start_id);

std::string extract_snippet(std::string_view text, std::string_view query, size_t max_chars);

// ============================================================================
// Embedders (src/embed/mod.rs)
// ============================================================================

inline constexpr bool SEMANTIC_SUPPORTED = true;
inline constexpr const char* SEMANTIC_REBUILD_COMMAND = "cargo build --features semantic";
inline constexpr const char* SEMANTIC_FEATURE_UNAVAILABLE =
    "Semantic vector indexing is not available in this build: recompile with `cargo build --features semantic`.";

void normalize_vector(std::vector<float>& vec);
void normalize_vectors(std::vector<std::vector<float>>& vectors);

class Embedder {
public:
    virtual ~Embedder() = default;
    virtual size_t dimension() const = 0;
    virtual const std::string& model_name() const = 0;
    virtual std::vector<std::vector<float>> embed_batch(
        const std::vector<std::string_view>& texts) const = 0;
    virtual std::vector<float> embed_query(std::string_view query) const;
};

class MockEmbedder : public Embedder {
public:
    explicit MockEmbedder(size_t dim = 64);
    size_t dimension() const override;
    const std::string& model_name() const override;
    std::vector<std::vector<float>> embed_batch(
        const std::vector<std::string_view>& texts) const override;

private:
    size_t dim_;
    std::string name_;
};

class HttpEmbedder : public Embedder {
public:
    HttpEmbedder(std::string endpoint_url, std::string model = "default", size_t dimension = 384);
    size_t dimension() const override;
    const std::string& model_name() const override;
    std::vector<std::vector<float>> embed_batch(
        const std::vector<std::string_view>& texts) const override;

private:
    std::string endpoint_url_;
    std::string model_;
    size_t dim_;
};

std::shared_ptr<Embedder> default_embedder();
std::shared_ptr<Embedder> make_http_embedder(const std::string& endpoint_url,
                                             const std::string& model = "default",
                                             size_t dimension = 384);

// ============================================================================
// Index & Vector Store (src/index/*)
// ============================================================================

enum class IndexMode {
    BM25Only,
    SemanticOnly,
    Hybrid,
};

IndexMode parse_index_mode(std::string_view s);
std::string index_mode_to_string(IndexMode mode);

struct VectorChunkRef {
    uint32_t chunk_id = 0;
    uint32_t doc_id = 0;
};

struct VectorHit {
    uint32_t chunk_id = 0;
    uint32_t doc_id = 0;
    float score = 0.0f;
};

struct DiskVectorMeta {
    std::string model;
    size_t dim = 0;
    size_t count = 0;
    bool lead_only = false;
};

/// In-memory contiguous vector index (mirrors Rust VectorIndex).
class VectorIndex {
public:
    VectorIndex() = default;
    static VectorIndex from_flat(std::vector<float> data, size_t dim, std::vector<uint32_t> chunk_ids = {});
    static VectorIndex from_vectors(std::vector<std::vector<float>> vectors, size_t dim);

    size_t dim() const noexcept { return dim_; }
    size_t count() const noexcept { return count_; }
    const std::vector<uint32_t>& chunk_ids() const noexcept { return chunk_ids_; }
    const std::vector<float>& data() const noexcept { return data_; }

    std::optional<std::vector<float>> get_vector(size_t idx) const;
    std::vector<std::pair<uint32_t, float>> search(const std::vector<float>& query_vec, size_t limit) const;

private:
    size_t dim_ = 0;
    size_t count_ = 0;
    std::vector<uint32_t> chunk_ids_;
    std::vector<float> data_;
};

/// Disk-backed memory-mapped f32 vector store inside an index directory.
/// Files: vectors.meta.json, vectors.bin, vectors_refs.bin
class DiskVectorIndex {
public:
    ~DiskVectorIndex();
    DiskVectorIndex(const DiskVectorIndex&) = delete;
    DiskVectorIndex& operator=(const DiskVectorIndex&) = delete;

    static std::optional<std::shared_ptr<DiskVectorIndex>> open(const std::filesystem::path& dir);
    static void write_meta_file(const std::filesystem::path& dir, const DiskVectorMeta& meta);

    const DiskVectorMeta& meta() const noexcept;
    std::vector<VectorHit> search(const std::vector<float>& query_vec, size_t limit) const;

    struct Impl;
    explicit DiskVectorIndex(std::unique_ptr<Impl> impl);

private:
    std::unique_ptr<Impl> impl_;
};

struct Bm25Hit {
    uint32_t chunk_id = 0;
    uint32_t doc_id = 0;
    std::string url;
    std::string title;
    uint32_t chunk_index = 0;
    float score = 0.0f;
    std::string body_preview;
};

/// Disk-backed Okapi BM25 inverted index with delta+varint compressed posting lists
/// (delta-doc + term freq + delta positions), Unicode-aware tokenization, light stemming,
/// boolean/phrase/fielded (title:/body:/url:) query support, and BM25F title boosting.
/// Directory layout: meta.json, terms.bin, postings.bin, docs.bin
class Bm25Index {
public:
    ~Bm25Index();
    Bm25Index(const Bm25Index&) = delete;
    Bm25Index& operator=(const Bm25Index&) = delete;

    static std::shared_ptr<Bm25Index> open(const std::filesystem::path& dir);

    bool has_vectors() const noexcept;
    std::shared_ptr<DiskVectorIndex> vector_index() const noexcept;
    void attach_archive(std::shared_ptr<ZimArchive> archive);
    std::shared_ptr<ZimArchive> archive() const noexcept;

    size_t doc_count() const noexcept;
    size_t chunk_count() const noexcept;

    std::vector<Bm25Hit> search(std::string_view query, size_t limit) const;
    std::vector<Bm25Hit> search_field(std::string_view query,
                                      bool in_title,
                                      bool in_body,
                                      bool in_url,
                                      size_t limit) const;

    std::vector<VectorHit> vector_search(const std::vector<float>& query_vec, size_t limit) const;

    /// Look up raw stored document metadata by chunk_id (for semantic hits without archive).
    std::optional<Bm25Hit> lookup_chunk(uint32_t chunk_id) const;

    struct Impl;
    explicit Bm25Index(std::unique_ptr<Impl> impl);

private:
    std::unique_ptr<Impl> impl_;
};

/// Streaming/buffered indexer writing a disk-backed Bm25Index atomically into a directory.
class Bm25Builder {
public:
    explicit Bm25Builder(const std::filesystem::path& output_dir);
    ~Bm25Builder();

    Bm25Builder(const Bm25Builder&) = delete;
    Bm25Builder& operator=(const Bm25Builder&) = delete;

    void add_document(uint32_t chunk_id,
                      uint32_t doc_id,
                      std::string_view url,
                      std::string_view title,
                      uint32_t chunk_index,
                      std::string_view body);

    size_t commit();

    struct State;

private:
    std::filesystem::path output_dir_;
    std::unique_ptr<State> state_;
};

struct IndexBuilderConfig {
    IndexMode mode = IndexMode::Hybrid;
    size_t target_chunk_words = 240;
    size_t overlap_words = 35;
    size_t batch_size = 256;
    std::optional<size_t> max_chunks_per_article;
    bool semantic_lead_only = false;
    std::optional<size_t> max_semantic_chunks;
    bool show_progress = true;
};

class IndexBuilder {
public:
    IndexBuilder() = default;
    explicit IndexBuilder(IndexBuilderConfig config);

    IndexBuilder& with_mode(IndexMode mode);
    IndexBuilder& with_chunk_size(size_t target_words, size_t overlap_words);
    IndexBuilder& with_batch_size(size_t batch_size);
    IndexBuilder& with_max_chunks_per_article(std::optional<size_t> max_chunks);
    IndexBuilder& with_semantic_lead_only(bool lead_only);
    IndexBuilder& with_max_semantic_chunks(std::optional<size_t> max_chunks);
    IndexBuilder& with_progress(bool show_progress);

    size_t build_bm25_stage(const ZimArchive& archive,
                            const std::filesystem::path& output_dir) const;

    size_t populate_semantic_stage(const ZimArchive& archive,
                                   const std::filesystem::path& output_dir,
                                   const Embedder& embedder) const;

private:
    IndexBuilderConfig config_;
};

// ============================================================================
// Search Engine (src/search/mod.rs)
// ============================================================================

enum class SearchMode {
    BM25,
    Semantic,
    Hybrid,
};

std::optional<SearchMode> parse_search_mode(std::string_view s);
std::string search_mode_to_string(SearchMode mode);

struct SearchResult {
    size_t rank = 0;
    uint32_t chunk_id = 0;
    uint32_t doc_id = 0;
    std::string article_url;
    std::string title;
    float score = 0.0f;
    std::string snippet;
    std::string full_text;

    marmel::Json to_json() const;
};

class SearchEngine {
public:
    SearchEngine(std::shared_ptr<Bm25Index> tantivy,
                 std::shared_ptr<Embedder> embedder,
                 std::shared_ptr<ZimArchive> archive = nullptr);

    SearchEngine with_archive(std::shared_ptr<ZimArchive> archive) const;

    bool has_vectors() const noexcept;
    bool vectors_usable() const noexcept;
    SearchMode default_mode() const noexcept;

    std::vector<SearchResult> search(std::string_view query,
                                     std::optional<SearchMode> mode,
                                     size_t limit) const;

    std::vector<SearchResult> search_bm25(std::string_view query, size_t limit) const;
    std::vector<SearchResult> search_semantic(std::string_view query, size_t limit) const;
    std::vector<SearchResult> search_hybrid(std::string_view query,
                                            size_t limit,
                                            float weight = 0.75f) const;

private:
    std::shared_ptr<Bm25Index> tantivy_;
    std::shared_ptr<Embedder> embedder_;
    std::shared_ptr<ZimArchive> archive_;
};

// ============================================================================
// Archive Manager (src/manager/mod.rs)
// ============================================================================

enum class SemanticScopeKind {
    None,
    All,
    Only,
};

struct SemanticScope {
    SemanticScopeKind kind = SemanticScopeKind::None;
    std::vector<std::string> selectors;

    static SemanticScope none() { return SemanticScope{}; }
    static SemanticScope all() { return SemanticScope{SemanticScopeKind::All, {}}; }
    static SemanticScope only(std::vector<std::string> sels) {
        return SemanticScope{SemanticScopeKind::Only, std::move(sels)};
    }

    bool is_enabled() const noexcept { return kind != SemanticScopeKind::None; }
};

struct SemanticOptions {
    bool lead_only = false;
    std::optional<size_t> max_chunks;
    std::optional<size_t> batch_size;
};

struct ManagedArchiveInfo {
    std::string name;
    std::string filename;
    std::filesystem::path zim_path;
    std::filesystem::path index_path;
    std::string title;
    uint64_t size_bytes = 0;
    uint32_t total_entries = 0;
    bool is_indexed = false;
    std::optional<std::string> index_mode;
    std::optional<size_t> chunk_count;

    marmel::Json to_json() const;
};

struct MultiSearchResult {
    std::string archive;
    std::string archive_title;
    SearchResult result;

    marmel::Json to_json() const;
};

struct PaginatedSearchResults {
    size_t total_matches = 0;
    size_t offset = 0;
    size_t limit = 0;
    bool has_more = false;
    std::vector<MultiSearchResult> results;

    marmel::Json to_json() const;
};

struct PaginatedArticleContent {
    std::string archive;
    std::string url;
    std::string title;
    size_t total_chars = 0;
    size_t offset_chars = 0;
    size_t returned_chars = 0;
    bool has_more = false;
    std::string content;

    marmel::Json to_json() const;
};

struct PaginatedArticleList {
    std::string archive;
    size_t total_entries = 0;
    size_t offset = 0;
    size_t limit = 0;
    bool has_more = false;
    std::vector<EntrySummary> entries;

    marmel::Json to_json() const;
};

class ArchiveManager {
public:
    ArchiveManager(std::filesystem::path zim_dir, std::filesystem::path index_dir);

    const std::filesystem::path& zim_dir() const noexcept;
    const std::filesystem::path& index_dir() const noexcept;

    void set_embedder(std::shared_ptr<Embedder> embedder);
    bool semantic_supported() const noexcept;
    std::shared_ptr<Embedder> get_or_init_embedder() const;

    std::filesystem::path index_path_for(std::string_view filename_or_stem) const;
    std::filesystem::path tantivy_path_for(std::string_view filename_or_stem) const;

    std::vector<ManagedArchiveInfo> list_archives() const;

    size_t build_tantivy_for_archive(std::string_view identifier, bool force) const;
    size_t populate_tantivy_semantic_for_archive(std::string_view identifier,
                                                 bool force,
                                                 const SemanticOptions& opts) const;
    bool semantic_in_scope(std::string_view identifier, const SemanticScope& scope) const;
    size_t build_index(std::string_view identifier, bool semantic, const SemanticOptions& opts);
    size_t ensure_all_indexed(const SemanticScope& scope, const SemanticOptions& opts);

    std::filesystem::path resolve_archive_path(std::string_view identifier) const;
    std::shared_ptr<ZimArchive> get_archive(std::string_view identifier) const;
    std::shared_ptr<SearchEngine> get_search_engine(std::string_view identifier,
                                                    bool auto_index_if_missing) const;

    PaginatedSearchResults search(std::optional<std::string_view> identifier,
                                  std::string_view query,
                                  std::optional<SearchMode> mode,
                                  size_t offset,
                                  size_t limit,
                                  bool auto_index) const;

    PaginatedArticleContent read_article_paginated(std::string_view identifier,
                                                   std::string_view url,
                                                   bool raw,
                                                   size_t offset_chars,
                                                   size_t limit_chars) const;

    PaginatedArticleList list_articles_paginated(std::string_view identifier,
                                                 std::optional<std::string_view> filter,
                                                 size_t offset,
                                                 size_t limit) const;

    struct Impl;
    explicit ArchiveManager(std::unique_ptr<Impl> impl);
    ~ArchiveManager();
    ArchiveManager(ArchiveManager&&) noexcept;
    ArchiveManager& operator=(ArchiveManager&&) noexcept;
    ArchiveManager(const ArchiveManager&) = delete;
    ArchiveManager& operator=(const ArchiveManager&) = delete;

private:
    std::unique_ptr<Impl> impl_;
};

// ============================================================================
// MCP Server (src/mcp/mod.rs)
// ============================================================================

extern const char* const MCP_SERVER_INSTRUCTIONS;

std::pair<std::string, bool> handle_mcp_tool_call(const ArchiveManager& manager,
                                                  const std::string& tool_name,
                                                  const marmel::Json& arguments,
                                                  bool default_auto_index);

marmel::Json build_mcp_tool_definitions();
void run_mcp_server(ArchiveManager manager, bool auto_index);

// ============================================================================
// HTTP Web Server (src/server/mod.rs)
// ============================================================================

bool library_supports_semantic(const ArchiveManager& manager);
std::string build_web_ui_html(bool semantic_available);
void run_server(std::shared_ptr<ArchiveManager> manager,
                std::string_view host,
                uint16_t port,
                bool auto_index);

}  // namespace zim_search
