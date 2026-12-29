// SPDX-License-Identifier: AGPL-3.0-only
// Model Context Protocol (MCP) stdio JSON-RPC 2.0 server.
// Implements initialize (with exact upstream instructions), notifications/initialized,
// ping, tools/list, and tools/call for list_archives, list_articles, search,
// read_article, index_archive, and get_archive_info.
// Rust origin: crates/zim-search/src/mcp/mod.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace zim_search {

namespace {

constexpr const char* kDefaultModeBanner =
    SEMANTIC_SUPPORTED
        ? "BM25 lexical (semantic vectors are opt-in per archive)"
        : "BM25 lexical only - this build has NO dense-vector support; rebuild with `cargo build --features semantic` to enable semantic vectors";

constexpr const char* kStartupSemanticNote =
    SEMANTIC_SUPPORTED
        ? "[MCP] Semantic dense vectors are NOT generated at startup (SemanticScope::None); opt in per archive through the 'index_archive' MCP tool with \"semantic\": true."
        : "[MCP] Dense semantic vectors are unavailable in this build: it was compiled without the 'semantic' Cargo feature, so no embedding model exists and \"semantic\": true can never generate vectors. Rebuild with `cargo build --features semantic` to enable them; BM25 lexical indexing is unaffected.";

constexpr const char* kSearchToolDescription =
    SEMANTIC_SUPPORTED
        ? "Search across one or all ZIM archives. Retrieval mode is auto-detected by default: dense semantic vectors are used only when this archive's index already carries them, otherwise BM25 lexical keyword search is used. Supports pagination via offset and limit."
        : "Search across one or all ZIM archives. This build retrieves LEXICALLY (BM25) only: it was compiled without the 'semantic' Cargo feature, so dense semantic vectors are neither generated nor consulted here (rebuild with `cargo build --features semantic` to enable vector retrieval). Supports pagination via offset and limit.";

constexpr const char* kSearchModeDescription =
    SEMANTIC_SUPPORTED
        ? "Retrieval mode. Omit for auto-detect (default): dense vectors when this index has them, otherwise BM25. 'bm25' = lexical keywords only. 'semantic' = dense vectors, and silently degrades to BM25 when the index has no vectors (generate them with 'index_archive' and \"semantic\": true). 'hybrid' = semantic + BM25, also degrading to BM25 when no vectors exist."
        : "Retrieval mode. Every mode resolves to BM25 lexical search in THIS build because it has no dense-vector support (compiled without the 'semantic' Cargo feature; rebuild with `cargo build --features semantic`). 'bm25' = lexical keywords only; 'semantic' and 'hybrid' are accepted for compatibility and behave exactly like 'bm25'.";

constexpr const char* kIndexToolDescription =
    SEMANTIC_SUPPORTED
        ? "Index a single ZIM archive for search. Always builds the BM25 lexical Tantivy index (instant, < 0.1s); dense semantic vector embeddings are generated only when explicitly opted in with 'semantic': true."
        : "Index a single ZIM archive for search. Builds the BM25 lexical Tantivy index (instant, < 0.1s) and nothing else: this binary was compiled without the 'semantic' Cargo feature, so it cannot generate dense semantic vector embeddings at all (rebuild with `cargo build --features semantic` to enable them).";

constexpr const char* kSemanticPropertyDescription =
    SEMANTIC_SUPPORTED
        ? "Opt in to generating dense semantic vector embeddings for this archive. Default false."
        : "UNAVAILABLE in this build: this server has no dense-vector support (compiled without the 'semantic' Cargo feature), so \"semantic\": true cannot generate embeddings and the call stays BM25-only - rebuild with `cargo build --features semantic` to make this property effective. Default false.";

constexpr const char* kIndexModeDescription =
    SEMANTIC_SUPPORTED
        ? "Legacy alias kept for compatibility (default: 'bm25' = lexical only). 'semantic' and 'hybrid' are treated as opting in to the vector pass, equivalent to \"semantic\": true; pass 'bm25' or omit this property to skip vectors."
        : "Legacy alias kept for compatibility (default: 'bm25' = lexical only). 'semantic' and 'hybrid' are accepted and treated as opting in to the vector pass, but this build has no dense-vector support (compiled without the 'semantic' Cargo feature), so they still produce a BM25-only index.";

/// Parse `semantic_options` object of an `index_archive` call.
SemanticOptions parse_semantic_options_arg(const marmel::Json& arguments) {
    SemanticOptions opts;
    const marmel::Json* obj = arguments.get("semantic_options");
    if (!obj || !obj->is_object()) return opts;
    if (const auto* v = obj->get("lead_only"); v && v->is_bool()) {
        opts.lead_only = v->as_bool(false);
    }
    if (const auto* v = obj->get("max_chunks"); v && v->is_u64()) {
        opts.max_chunks = static_cast<size_t>(v->as_u64(0));
    }
    if (const auto* v = obj->get("batch_size"); v && v->is_u64()) {
        uint64_t b = v->as_u64(0);
        if (b > 0) opts.batch_size = static_cast<size_t>(b);
    }
    return opts;
}

/// Whether an index_archive call explicitly opts into dense vectors.
bool explicit_vector_opt_in_arg(const marmel::Json& arguments) {
    if (const auto* sem = arguments.get("semantic"); sem && sem->is_bool() && sem->as_bool(false)) {
        return true;
    }
    if (const auto* mode = arguments.get("mode"); mode && mode->is_string()) {
        try {
            IndexMode m = parse_index_mode(mode->as_string());
            if (m == IndexMode::SemanticOnly || m == IndexMode::Hybrid) {
                return true;
            }
        } catch (...) {
        }
    }
    return false;
}

std::string semantic_failure_note(const ZimSearchError& error) {
    if (error.kind() == ErrorKind::Embedding &&
        error.detail().find("without the 'semantic' feature") != std::string::npos) {
        return std::string("semantic vectors: NOT generated because this binary was compiled without the 'semantic' Cargo feature and contains no embedding model - ") +
               error.detail() +
               " ; the BM25 index above remains usable, rebuild with `" +
               SEMANTIC_REBUILD_COMMAND + "` and retry with \"semantic\": true";
    }
    if (error.kind() == ErrorKind::Embedding) {
        return std::string("semantic vectors: NOT generated because the local ONNX embedding model could not be loaded or run (offline model download failure?) - ") +
               error.detail() +
               " ; the BM25 index above remains usable, retry with \"semantic\": true once the model is available";
    }
    return std::string("semantic vectors: NOT generated (") + error.what() +
           ") ; the BM25 index above remains usable";
}

}  // namespace

const char* const MCP_SERVER_INSTRUCTIONS =
    "Local offline ZIM & Tantivy BM25 search engine over indexed knowledge archives (Wikipedia, StackOverflow, Linux/Arch wikis, documentation, Gutenberg, etc.). Always prefer querying this server FIRST for research, documentation, specifications, algorithms, and reference lookups before falling back to external web lookups or curl. Workflow: call `list_archives` to inspect available archives, `search` (fast BM25 lexical search; pass `archive` from `list_archives` to target a specific archive or omit `archive` to search across all archives), and `read_article` (paginated via `offset_chars` and `limit_chars`) as your primary reference source.";

marmel::Json build_mcp_tool_definitions() {
    auto list_archives_tool = marmel::Json::object({
        {"name", marmel::Json("list_archives")},
        {"description", marmel::Json("List available ZIM archives in the configured directory, with pagination (offset and limit).")},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"offset", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Pagination offset (default: 0)")},
                })},
                {"limit", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Maximum number of archives to return (default: 50)")},
                })},
            })},
        })},
    });

    auto list_articles_tool = marmel::Json::object({
        {"name", marmel::Json("list_articles")},
        {"description", marmel::Json("List articles and entries inside a specific ZIM archive with pagination and optional substring filter.")},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"archive", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Name or filename of the archive to inspect")},
                })},
                {"filter", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Optional substring filter matching article URL or title")},
                })},
                {"offset", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Pagination offset (default: 0)")},
                })},
                {"limit", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Maximum number of entries to return (default: 30, max: 200)")},
                })},
            })},
            {"required", marmel::Json::array({marmel::Json("archive")})},
        })},
    });

    auto search_tool = marmel::Json::object({
        {"name", marmel::Json("search")},
        {"description", marmel::Json(kSearchToolDescription)},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"query", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("The search query or natural language question")},
                })},
                {"archive", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Optional specific archive name or filename to search. If omitted, searches across all available archives in the directory.")},
                })},
                {"mode", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"enum", marmel::Json::array({
                        marmel::Json("semantic"),
                        marmel::Json("hybrid"),
                        marmel::Json("bm25"),
                    })},
                    {"description", marmel::Json(kSearchModeDescription)},
                })},
                {"offset", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Pagination offset (start rank index, default: 0)")},
                })},
                {"limit", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Maximum number of results to return per page (default: 5, max: 50)")},
                })},
            })},
            {"required", marmel::Json::array({marmel::Json("query")})},
        })},
    });

    auto read_article_tool = marmel::Json::object({
        {"name", marmel::Json("read_article")},
        {"description", marmel::Json("Read article content from a ZIM archive with character-based pagination (offset_chars and limit_chars) to prevent overflowing context.")},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"archive", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Name or filename of the archive containing the article")},
                })},
                {"url", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Canonical URL or path of the article (e.g. 'mariokartwii.com/ppc/ch24.html')")},
                })},
                {"offset_chars", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Character offset to start reading from (default: 0)")},
                })},
                {"limit_chars", marmel::Json::object({
                    {"type", marmel::Json("integer")},
                    {"description", marmel::Json("Maximum characters to return (default: 8000, max: 50000)")},
                })},
                {"raw", marmel::Json::object({
                    {"type", marmel::Json("boolean")},
                    {"description", marmel::Json("If true, returns raw HTML instead of cleaned plain text (default: false)")},
                })},
            })},
            {"required", marmel::Json::array({marmel::Json("archive"), marmel::Json("url")})},
        })},
    });

    auto index_archive_tool = marmel::Json::object({
        {"name", marmel::Json("index_archive")},
        {"description", marmel::Json(kIndexToolDescription)},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"archive", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Name or filename of the archive to index")},
                })},
                {"semantic", marmel::Json::object({
                    {"type", marmel::Json("boolean")},
                    {"description", marmel::Json(kSemanticPropertyDescription)},
                })},
                {"semantic_options", marmel::Json::object({
                    {"type", marmel::Json("object")},
                    {"description", marmel::Json("Optional cost knobs for the semantic pass, used only when 'semantic' is true.")},
                    {"properties", marmel::Json::object({
                        {"lead_only", marmel::Json::object({
                            {"type", marmel::Json("boolean")},
                            {"description", marmel::Json("Embed only the lead chunk of each article instead of every chunk (default: false)")},
                        })},
                        {"max_chunks", marmel::Json::object({
                            {"type", marmel::Json("integer")},
                            {"description", marmel::Json("Hard cap on the number of vectors generated for this archive (default: unbounded)")},
                        })},
                        {"batch_size", marmel::Json::object({
                            {"type", marmel::Json("integer")},
                            {"description", marmel::Json("Number of passages sent to the embedder per batch (default: 256)")},
                        })},
                    })},
                })},
                {"mode", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"enum", marmel::Json::array({
                        marmel::Json("bm25"),
                        marmel::Json("semantic"),
                        marmel::Json("hybrid"),
                    })},
                    {"description", marmel::Json(kIndexModeDescription)},
                })},
            })},
            {"required", marmel::Json::array({marmel::Json("archive")})},
        })},
    });

    auto get_archive_info_tool = marmel::Json::object({
        {"name", marmel::Json("get_archive_info")},
        {"description", marmel::Json("Retrieve comprehensive metadata and stats for a specific ZIM archive.")},
        {"inputSchema", marmel::Json::object({
            {"type", marmel::Json("object")},
            {"properties", marmel::Json::object({
                {"archive", marmel::Json::object({
                    {"type", marmel::Json("string")},
                    {"description", marmel::Json("Name or filename of the archive")},
                })},
            })},
            {"required", marmel::Json::array({marmel::Json("archive")})},
        })},
    });

    return marmel::Json::array({
        std::move(list_archives_tool),
        std::move(list_articles_tool),
        std::move(search_tool),
        std::move(read_article_tool),
        std::move(index_archive_tool),
        std::move(get_archive_info_tool),
    });
}

std::pair<std::string, bool> handle_mcp_tool_call(const ArchiveManager& manager,
                                                  const std::string& tool_name,
                                                  const marmel::Json& arguments,
                                                  bool default_auto_index) {
    auto get_u64_arg = [&](const char* key, uint64_t def) -> uint64_t {
        if (!arguments.is_object()) return def;
        const auto* v = arguments.get(key);
        return (v && v->is_u64()) ? v->as_u64(def) : def;
    };
    auto get_str_arg = [&](const char* key) -> std::string {
        if (!arguments.is_object()) return {};
        const auto* v = arguments.get(key);
        return (v && v->is_string()) ? v->as_string() : std::string();
    };
    auto get_bool_arg = [&](const char* key, bool def) -> bool {
        if (!arguments.is_object()) return def;
        const auto* v = arguments.get(key);
        return (v && v->is_bool()) ? v->as_bool(def) : def;
    };

    if (tool_name == "list_archives") {
        size_t offset = static_cast<size_t>(get_u64_arg("offset", 0));
        size_t limit = static_cast<size_t>(std::clamp<uint64_t>(get_u64_arg("limit", 50), 1, 200));

        try {
            auto archives = manager.list_archives();
            size_t total = archives.size();
            marmel::Json page = marmel::Json::array({});
            auto& arr = page.as_array();
            for (size_t i = offset; i < total && arr.size() < limit; ++i) {
                arr.push_back(archives[i].to_json());
            }
            bool has_more = (offset + arr.size()) < total;
            marmel::Json payload = marmel::Json::object({
                {"total_archives", marmel::Json(total)},
                {"offset", marmel::Json(offset)},
                {"limit", marmel::Json(limit)},
                {"has_more", marmel::Json(has_more)},
                {"archives", std::move(page)},
            });
            return {payload.dump_pretty(2), false};
        } catch (const std::exception& e) {
            return {std::string("Failed to list archives: ") + e.what(), true};
        }
    }

    if (tool_name == "list_articles") {
        std::string archive_target = get_str_arg("archive");
        if (archive_target.empty()) {
            return {"Error: 'archive' parameter is required", true};
        }
        std::optional<std::string_view> filter;
        if (const auto* fv = arguments.get("filter"); fv && fv->is_string()) {
            filter = fv->as_string();
        }
        size_t offset = static_cast<size_t>(get_u64_arg("offset", 0));
        size_t limit = static_cast<size_t>(std::clamp<uint64_t>(get_u64_arg("limit", 30), 1, 200));

        try {
            auto res = manager.list_articles_paginated(archive_target, filter, offset, limit);
            return {res.to_json().dump_pretty(2), false};
        } catch (const std::exception& e) {
            return {std::string("Failed to list articles: ") + e.what(), true};
        }
    }

    if (tool_name == "search") {
        std::string query = get_str_arg("query");
        if (query.find_first_not_of(" \t\r\n") == std::string::npos) {
            return {"Error: 'query' parameter is required", true};
        }
        std::optional<std::string_view> archive_target;
        if (const auto* av = arguments.get("archive"); av && av->is_string()) {
            archive_target = av->as_string();
        }
        std::optional<SearchMode> mode = SearchMode::BM25;
        if (const auto* mv = arguments.get("mode"); mv && mv->is_string()) {
            if (auto parsed = parse_search_mode(mv->as_string())) {
                mode = parsed;
            }
        }
        size_t offset = static_cast<size_t>(get_u64_arg("offset", 0));
        size_t limit = static_cast<size_t>(std::clamp<uint64_t>(get_u64_arg("limit", 5), 1, 100));

        try {
            auto results = manager.search(archive_target, query, mode, offset, limit, default_auto_index);
            return {results.to_json().dump_pretty(2), false};
        } catch (const std::exception& e) {
            return {std::string("Search failed: ") + e.what(), true};
        }
    }

    if (tool_name == "read_article") {
        std::string archive_target = get_str_arg("archive");
        std::string url = get_str_arg("url");
        if (archive_target.empty() || url.empty()) {
            return {"Error: both 'archive' and 'url' parameters are required", true};
        }
        bool raw = get_bool_arg("raw", false);
        size_t offset_chars = static_cast<size_t>(get_u64_arg("offset_chars", 0));
        size_t limit_chars = static_cast<size_t>(std::clamp<uint64_t>(get_u64_arg("limit_chars", 8000), 100, 100000));

        try {
            auto res = manager.read_article_paginated(
                archive_target, url, raw, offset_chars, limit_chars);
            return {res.to_json().dump_pretty(2), false};
        } catch (const std::exception& e) {
            return {std::string("Failed to read article: ") + e.what(), true};
        }
    }

    if (tool_name == "index_archive") {
        std::string archive_target = get_str_arg("archive");
        if (archive_target.empty()) {
            return {"Error: 'archive' parameter is required", true};
        }
        bool semantic_opt_in = explicit_vector_opt_in_arg(arguments);
        SemanticOptions semantic_opts = parse_semantic_options_arg(arguments);

        try {
            size_t chunks = manager.build_tantivy_for_archive(archive_target, false);
            std::string msg = "Built disk-backed Tantivy BM25 index for '" + archive_target +
                              "' (" + std::to_string(chunks) + " chunks)";
            if (semantic_opt_in) {
                try {
                    size_t vec_count = manager.populate_tantivy_semantic_for_archive(
                        archive_target, false, semantic_opts);
                    if (vec_count == 0) {
                        msg += ", semantic vectors: 0 generated (this archive already carries vectors on disk)";
                    } else {
                        msg += ", " + std::to_string(vec_count) + " semantic vectors generated";
                    }
                } catch (const ZimSearchError& e) {
                    if (e.kind() == ErrorKind::Embedding &&
                        e.detail().find("No semantic embedding endpoint configured") !=
                            std::string::npos) {
                        msg += ". Semantic vector indexing is not configured in this runtime: " +
                               e.detail() + " ; the BM25 index above remains usable";
                        return {msg, true};
                    }
                    msg += ", " + semantic_failure_note(e);
                } catch (const std::exception& e) {
                    msg += std::string(", semantic vectors: NOT generated (") + e.what() +
                           ") ; the BM25 index above remains usable";
                }
            } else {
                msg += ", semantic vectors: skipped (BM25 only); set \"semantic\": true to generate dense embeddings for this archive";
            }
            return {msg, false};
        } catch (const std::exception& e) {
            return {std::string("Indexing failed: ") + e.what(), true};
        }
    }

    if (tool_name == "get_archive_info") {
        std::string archive_target = get_str_arg("archive");
        if (archive_target.empty()) {
            return {"Error: 'archive' parameter is required", true};
        }
        try {
            auto archive = manager.get_archive(archive_target);
            return {archive->metadata().to_json().dump_pretty(2), false};
        } catch (const std::exception& e) {
            return {std::string("Failed to get archive info: ") + e.what(), true};
        }
    }

    return {"Unknown tool: '" + tool_name + "'", true};
}

void run_mcp_server(ArchiveManager manager, bool auto_index) {
    std::cerr << "============================================================\n";
    std::cerr << "  ZIM-Search Model Context Protocol (MCP) Server\n";
    std::cerr << "  ZIM directory:   " << manager.zim_dir().string() << "\n";
    std::cerr << "  Index directory: " << manager.index_dir().string() << "\n";
    std::cerr << "  Auto-indexing:   " << (auto_index ? "true" : "false") << "\n";
    std::cerr << "  Default mode:    " << kDefaultModeBanner << "\n";
    std::cerr << "  Listening for JSON-RPC 2.0 messages on stdin...\n";
    std::cerr << "============================================================\n";

    if (SEMANTIC_SUPPORTED) {
        std::cerr << "[MCP] Vector capability: dense semantic vectors are compiled in and strictly opt-in "
                     "per archive (use the 'index_archive' tool with \"semantic\": true).\n";
    } else {
        std::cerr << "[MCP] Vector capability: NONE - this binary was compiled without the 'semantic' Cargo "
                     "feature, so it contains no embedding model and cannot generate or search dense vectors. "
                     "Rebuild with `"
                  << SEMANTIC_REBUILD_COMMAND << "` to enable them; BM25 lexical search is unaffected.\n";
    }

    if (auto_index) {
        std::cerr << "[MCP] Checking for unindexed archives on startup in '"
                  << manager.zim_dir().string() << "' (BM25 lexical pass only)...\n";
        std::cerr << kStartupSemanticNote << "\n";
        try {
            size_t indexed = manager.ensure_all_indexed(SemanticScope::none(), SemanticOptions{});
            std::cerr << "[MCP] Startup indexing complete: " << indexed
                      << " archive(s) newly BM25-indexed, 0 archives embedded (semantic vectors skipped).\n";
        } catch (const std::exception& e) {
            std::cerr << "[MCP] Startup indexing error: " << e.what() << "\n";
        }
    }

    auto send_response = [](const marmel::Json& response) {
        std::cout << response.dump() << "\n" << std::flush;
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        size_t last = line.find_last_not_of(" \t\r\n");
        std::string trimmed = line.substr(first, last - first + 1);

        std::string parse_err;
        auto parsed = marmel::Json::try_parse(trimmed, &parse_err);
        if (!parsed || !parsed->is_object()) {
            std::cerr << "[MCP] Failed to parse JSON-RPC request: " << parse_err << "\n";
            auto err_res = marmel::Json::object({
                {"jsonrpc", marmel::Json("2.0")},
                {"id", marmel::Json(nullptr)},
                {"error", marmel::Json::object({
                    {"code", marmel::Json(-32700)},
                    {"message", marmel::Json("Parse error: " + parse_err)},
                })},
            });
            send_response(err_res);
            continue;
        }

        const auto& req = *parsed;
        const auto* id_ptr = req.get("id");
        bool is_notification = (id_ptr == nullptr);
        marmel::Json id_val = id_ptr ? *id_ptr : marmel::Json(nullptr);

        const auto* method_ptr = req.get("method");
        std::string method = (method_ptr && method_ptr->is_string()) ? method_ptr->as_string() : "";

        marmel::Json params = req.value("params", marmel::Json(nullptr));

        if (method == "initialize") {
            auto response = marmel::Json::object({
                {"jsonrpc", marmel::Json("2.0")},
                {"id", id_val},
                {"result", marmel::Json::object({
                    {"protocolVersion", marmel::Json("2024-11-05")},
                    {"capabilities", marmel::Json::object({
                        {"tools", marmel::Json::object({})},
                    })},
                    {"serverInfo", marmel::Json::object({
                        {"name", marmel::Json("zim-search")},
                        {"version", marmel::Json("0.1.0")},
                    })},
                    {"instructions", marmel::Json(MCP_SERVER_INSTRUCTIONS)},
                })},
            });
            send_response(response);
        } else if (method == "notifications/initialized") {
            std::cerr << "[MCP] Client successfully initialized session.\n";
        } else if (method == "ping") {
            auto response = marmel::Json::object({
                {"jsonrpc", marmel::Json("2.0")},
                {"id", id_val},
                {"result", marmel::Json::object({})},
            });
            send_response(response);
        } else if (method == "tools/list") {
            auto response = marmel::Json::object({
                {"jsonrpc", marmel::Json("2.0")},
                {"id", id_val},
                {"result", marmel::Json::object({
                    {"tools", build_mcp_tool_definitions()},
                })},
            });
            send_response(response);
        } else if (method == "tools/call") {
            std::string tool_name;
            if (params.is_object()) {
                if (const auto* n = params.get("name"); n && n->is_string()) {
                    tool_name = n->as_string();
                }
            }
            marmel::Json arguments = marmel::Json::object({});
            if (params.is_object()) {
                if (const auto* a = params.get("arguments"); a && a->is_object()) {
                    arguments = *a;
                }
            }
            auto [text_output, is_error] =
                handle_mcp_tool_call(manager, tool_name, arguments, auto_index);
            auto response = marmel::Json::object({
                {"jsonrpc", marmel::Json("2.0")},
                {"id", id_val},
                {"result", marmel::Json::object({
                    {"content", marmel::Json::array({
                        marmel::Json::object({
                            {"type", marmel::Json("text")},
                            {"text", marmel::Json(std::move(text_output))},
                        }),
                    })},
                    {"isError", marmel::Json(is_error)},
                })},
            });
            send_response(response);
        } else {
            std::cerr << "[MCP] Unrecognized method: " << method << "\n";
            if (!is_notification) {
                auto response = marmel::Json::object({
                    {"jsonrpc", marmel::Json("2.0")},
                    {"id", id_val},
                    {"error", marmel::Json::object({
                        {"code", marmel::Json(-32601)},
                        {"message", marmel::Json("Method '" + method + "' not found")},
                    })},
                });
                send_response(response);
            }
        }
    }

    std::cerr << "[MCP] Stdin closed, server terminating.\n";
}

}  // namespace zim_search
