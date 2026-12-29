// SPDX-License-Identifier: AGPL-3.0-only
// CLI entrypoint for zim-search (info, list, read, index, search, serve, mcp).
// Rust origin: crates/zim-search/src/main.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kAppName = "zim-search";
constexpr const char* kAppVersion = "0.1.0";
constexpr const char* kDefaultZimDir = "/mnt/extradisk/kiwix";
constexpr const char* kDefaultIndexDir = "/mnt/extradisk/kiwixidx";

fs::path expand_tilde(std::string_view p) {
    if (!p.empty() && p[0] == '~') {
        if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
            fs::path suffix(p.substr(1));
            if (!suffix.empty() && suffix.string()[0] == '/') {
                suffix = suffix.relative_path();
            }
            return fs::path(home) / suffix;
        }
    }
    return fs::path(p);
}

std::pair<fs::path, fs::path> resolve_paths(std::string_view specified_path,
                                            std::optional<fs::path> specified_index_dir) {
    fs::path expanded = expand_tilde(specified_path);
    fs::path zim_dir;
    if (specified_path == ".") {
        bool has_local_zim = false;
        std::error_code ec;
        if (fs::is_directory(".", ec)) {
            for (const auto& e : fs::directory_iterator(".", ec)) {
                if (ec) break;
                if (e.path().extension() == ".zim") {
                    has_local_zim = true;
                    break;
                }
            }
        }
        if (!has_local_zim && fs::exists(kDefaultZimDir, ec)) {
            zim_dir = fs::path(kDefaultZimDir);
        } else {
            zim_dir = expanded;
        }
    } else {
        zim_dir = expanded;
    }

    fs::path index_dir;
    if (specified_index_dir) {
        index_dir = expand_tilde(specified_index_dir->string());
    } else if (const char* env_idx = std::getenv("MARMEL_INDEX_DIR");
               env_idx && env_idx[0] != '\0') {
        index_dir = expand_tilde(env_idx);
    } else {
        index_dir = fs::path(kDefaultIndexDir);
    }
    return {zim_dir, index_dir};
}

fs::path default_index_path(const fs::path& zim_path, const std::optional<fs::path>& index_dir) {
    std::string stem = zim_path.stem().string();
    if (stem.empty()) stem = "index";
    if (index_dir) {
        return *index_dir / (stem + ".tantivy");
    }
    std::error_code ec;
    if (fs::is_directory(kDefaultIndexDir, ec)) {
        return fs::path(kDefaultIndexDir) / (stem + ".tantivy");
    }
    fs::path parent = zim_path.has_parent_path() ? zim_path.parent_path() : fs::path(".");
    return parent / (stem + ".tantivy");
}

std::string describe_semantic_scope(const zim_search::SemanticScope& scope) {
    switch (scope.kind) {
        case zim_search::SemanticScopeKind::None:
            return "off (BM25 only)";
        case zim_search::SemanticScopeKind::All:
            return "all archives";
        case zim_search::SemanticScopeKind::Only: {
            std::string out = std::to_string(scope.selectors.size()) + " selected archive(s): ";
            for (size_t i = 0; i < scope.selectors.size(); ++i) {
                if (i > 0) out += ", ";
                out += scope.selectors[i];
            }
            return out;
        }
    }
    return "off (BM25 only)";
}

zim_search::SemanticScope resolve_semantic_scope(std::optional<std::string> mode,
                                                 bool semantic,
                                                 const std::vector<std::string>& semantic_archives) {
    std::optional<zim_search::IndexMode> parsed_mode;
    if (mode && !mode->empty()) {
        // parse_index_mode throws std::invalid_argument with "Invalid index mode..."
        parsed_mode = zim_search::parse_index_mode(*mode);
    }

    if (!semantic_archives.empty()) {
        return zim_search::SemanticScope::only(semantic_archives);
    }
    if (semantic) {
        return zim_search::SemanticScope::all();
    }
    if (!parsed_mode || *parsed_mode == zim_search::IndexMode::BM25Only) {
        return zim_search::SemanticScope::none();
    }
    return zim_search::SemanticScope::all();
}

bool semantic_scope_covers_file(const zim_search::SemanticScope& scope,
                                std::string_view filename,
                                std::string_view stem) {
    auto strip_zim = [](std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
            s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.remove_suffix(1);
        if (s.size() >= 4 && s.substr(s.size() - 4) == ".zim") {
            s.remove_suffix(4);
        }
        return s;
    };

    switch (scope.kind) {
        case zim_search::SemanticScopeKind::None:
            return false;
        case zim_search::SemanticScopeKind::All:
            return true;
        case zim_search::SemanticScopeKind::Only: {
            std::string_view fn = strip_zim(filename);
            std::string_view st = strip_zim(stem);
            for (const auto& raw_sel : scope.selectors) {
                std::string_view sel = strip_zim(raw_sel);
                if (!sel.empty() && (fn == sel || st == sel)) {
                    return true;
                }
            }
            return false;
        }
    }
    return false;
}

bool index_mode_has_vectors(const std::optional<std::string>& index_mode) {
    if (!index_mode) return false;
    std::string lower = *index_mode;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower == "hybrid" || lower == "semantic";
}

void print_main_help() {
    std::cout << "ZIM archive reader with vector and BM25 search\n\n"
              << "Usage: zim-search <COMMAND> [OPTIONS]\n\n"
              << "Commands:\n"
              << "  info    Inspect metadata and statistics of a ZIM archive or directory of archives\n"
              << "  list    List directory entries and articles in an archive or directory of archives\n"
              << "  read    Read and display an article from an archive\n"
              << "  index   Index a ZIM file or an entire directory of ZIM archives\n"
              << "  search  Query indexed ZIM archives\n"
              << "  serve   Launch interactive web interface and article viewer for the entire library\n"
              << "  mcp     Run as a Model Context Protocol (MCP) server over standard I/O (stdio) for LLMs\n"
              << "  help    Print this message or the help of the given subcommand(s)\n\n"
              << "Options:\n"
              << "  -h, --help     Print help\n"
              << "  -V, --version  Print version\n";
}

void print_index_help() {
    std::cout << "Index a ZIM file or an entire directory of ZIM archives\n\n"
              << "Usage: zim-search index [OPTIONS] [PATH]\n\n"
              << "Arguments:\n"
              << "  [PATH]  Path to a specific .zim file or directory of .zim archives (default: current directory or /mnt/extradisk/kiwix)\n\n"
              << "Options:\n"
              << "  -o, --output <OUTPUT>                       Output index file path (only used when indexing a single file)\n"
              << "      --index-dir <INDEX_DIR>                 Directory to store index files [aliases: --index, --indices-dir]\n"
              << "      --kiwix-dir <KIWIX_DIR>                 Explicit kiwix / zim directory override [aliases: --zim-dir]\n"
              << "  -f, --force                                 Force re-indexing even if an index already exists\n"
              << "  -m, --mode <MODE>                           Indexing mode: 'semantic', 'hybrid', or 'bm25'. Omitting --mode behaves like 'bm25': no dense vectors are generated unless --semantic or --semantic-archive is passed\n"
              << "      --semantic                              Opt in: generate dense semantic vector embeddings for every archive in scope (off by default)\n"
              << "      --semantic-archive <SEMANTIC_ARCHIVE>   Opt in and limit dense semantic vectors to the named archive: archive name, file stem, or .zim filename (repeatable) [aliases: --semantic-source]\n"
              << "      --chunk-words <CHUNK_WORDS>             Target words per chunk passage [default: 240]\n"
              << "      --overlap-words <OVERLAP_WORDS>         Overlap words between chunks [default: 35]\n"
              << "      --max-chunks-per-article <N>            Maximum chunks to extract per article/book [aliases: --max-chunks]\n"
              << "      --semantic-lead-only                    Only generate semantic dense vector embeddings for the lead passage of each article (chunk_index == 0)\n"
              << "      --max-semantic-chunks <N>               Maximum total semantic vector embeddings to generate\n"
              << "      --batch-size <BATCH_SIZE>               Batch size for neural embeddings [default: 256]\n"
              << "      --engine <ENGINE>                       Indexing engine backend: 'tantivy' or 'unified' [default: tantivy]\n"
              << "      --mock-embedder                         Use fast mock embedder (offline testing) instead of ONNX model\n"
              << "  -h, --help                                  Print help\n";
}

void print_simple_help(std::string_view cmd) {
    if (cmd == "info") {
        std::cout << "Usage: zim-search info [OPTIONS] [PATH]\n";
    } else if (cmd == "list") {
        std::cout << "Usage: zim-search list [OPTIONS] [PATH]\n\nOptions:\n  -f, --filter <FILTER>  Substring filter for URLs or titles\n  -l, --limit <LIMIT>    Maximum entries to display [default: 30]\n  --index-dir <DIR>      Directory where indexes are located\n  --kiwix-dir <DIR>      Explicit kiwix / zim directory override\n";
    } else if (cmd == "read") {
        std::cout << "Usage: zim-search read [OPTIONS] <URL>\n\nOptions:\n  -a, --archive <ARCHIVE>  Specific archive name if library contains multiple archives\n  -p, --path <PATH>        Path to .zim file or directory\n  -r, --raw                Output raw HTML / bytes instead of cleaned plain text\n";
    } else if (cmd == "search") {
        std::cout << "Usage: zim-search search [OPTIONS] <QUERY>\n\nOptions:\n  -p, --path <PATH>         Path to .zim file or directory\n  -i, --index <INDEX>       Prebuilt index file or index directory\n  --index-dir <DIR>         Directory where indexes are located\n  -a, --archive <ARCHIVE>   Specific archive name to search\n  -m, --mode <MODE>         Search mode override: 'semantic', 'hybrid', or 'bm25'\n  -t, --top <TOP>           Number of top results to return [default: 5]\n  --offset <OFFSET>         Pagination offset [default: 0]\n  --auto-index              Automatically build index if missing [default: true]\n";
    } else if (cmd == "serve") {
        std::cout << "Usage: zim-search serve [OPTIONS] [PATH]\n\nOptions:\n  --index-dir <DIR>    Directory where indexes are located\n  --kiwix-dir <DIR>    Explicit kiwix / zim directory override\n  --host <HOST>        Host address to bind [default: 127.0.0.1]\n  -p, --port <PORT>    Port to listen on [default: 8080]\n  --auto-index         Automatically build index if missing [default: true]\n";
    } else if (cmd == "mcp") {
        std::cout << "Usage: zim-search mcp [OPTIONS]\n\nOptions:\n  --zim-dir <ZIM_DIR>      Directory containing .zim archive files [default: .]\n  --index-dir <INDEX_DIR>  Directory storing per-archive index folders\n  --auto-index             Automatically build BM25 lexical indexes on startup [default: false]\n";
    } else {
        print_main_help();
    }
}

std::string truncate_with_ellipsis(const std::string& s, size_t max_len) {
    if (s.size() > max_len) {
        return s.substr(0, max_len - 3) + "...";
    }
    return s;
}

std::string pad_right(const std::string& s, size_t width) {
    if (s.size() >= width) return s + " ";
    return s + std::string(width - s.size(), ' ');
}

std::string repeat_char(char c, size_t count) {
    return std::string(count, c);
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }

    if (args.empty()) {
        print_main_help();
        return 0;
    }

    if (args[0] == "--help" || args[0] == "-h" || args[0] == "help") {
        if (args.size() >= 2 && args[0] == "help") {
            print_simple_help(args[1]);
        } else {
            print_main_help();
        }
        return 0;
    }

    if (args[0] == "--version" || args[0] == "-V") {
        std::cout << kAppName << " " << kAppVersion << "\n";
        return 0;
    }

    std::string cmd = args[0];
    if (cmd != "info" && cmd != "list" && cmd != "read" && cmd != "index" &&
        cmd != "search" && cmd != "serve" && cmd != "mcp") {
        std::cerr << "error: unrecognized subcommand '" << cmd << "'\n";
        return 2;
    }

    for (size_t k = 1; k < args.size(); ++k) {
        if (args[k] == "--help" || args[k] == "-h") {
            if (cmd == "index") {
                print_index_help();
            } else {
                print_simple_help(cmd);
            }
            return 0;
        }
    }

    try {
        if (cmd == "mcp") {
            std::string zim_dir_str = ".";
            std::optional<fs::path> index_dir;
            bool auto_index = false;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "--zim-dir" || a == "--kiwix-dir" || a == "--kiwix_dir") {
                    zim_dir_str = need_val(a.c_str());
                } else if (a.rfind("--zim-dir=", 0) == 0) {
                    zim_dir_str = a.substr(10);
                } else if (a.rfind("--kiwix-dir=", 0) == 0) {
                    zim_dir_str = a.substr(12);
                } else if (a == "--index-dir" || a == "--index" || a == "--indices-dir" ||
                           a == "--indices") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a.rfind("--index-dir=", 0) == 0) {
                    index_dir = fs::path(a.substr(12));
                } else if (a.rfind("--index=", 0) == 0) {
                    index_dir = fs::path(a.substr(8));
                } else if (a == "--auto-index") {
                    auto_index = true;
                } else {
                    throw std::runtime_error("Unknown argument for mcp: " + a);
                }
            }

            auto [actual_zim_dir, actual_index_dir] = resolve_paths(zim_dir_str, index_dir);
            zim_search::ArchiveManager manager(actual_zim_dir, actual_index_dir);
            zim_search::run_mcp_server(std::move(manager), auto_index);
            return 0;
        }

        if (cmd == "info") {
            std::string path_str = ".";
            std::optional<std::string> kiwix_dir;
            std::optional<fs::path> index_dir;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "--kiwix-dir" || a == "--zim-dir") {
                    kiwix_dir = need_val(a.c_str());
                } else if (a.rfind("--kiwix-dir=", 0) == 0) {
                    kiwix_dir = a.substr(12);
                } else if (a == "--index-dir" || a == "--index" || a == "--indices-dir") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a.rfind("--index-dir=", 0) == 0) {
                    index_dir = fs::path(a.substr(12));
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for info: " + a);
                } else {
                    path_str = a;
                }
            }
            std::string target = kiwix_dir ? *kiwix_dir : path_str;
            auto [actual_path, actual_index_dir] = resolve_paths(target, index_dir);

            if (fs::is_directory(actual_path)) {
                zim_search::ArchiveManager manager(actual_path, actual_index_dir);
                auto archives = manager.list_archives();
                uint64_t total_size = 0;
                uint64_t total_entries = 0;
                size_t indexed_count = 0;
                for (const auto& a : archives) {
                    total_size += a.size_bytes;
                    total_entries += a.total_entries;
                    if (a.is_indexed) ++indexed_count;
                }
                std::cout << "============================================================\n";
                std::cout << "  ZIM Library Overview\n";
                std::cout << "============================================================\n";
                std::cout << "  Directory:       " << actual_path.string() << "\n";
                std::cout << "  Index Directory: " << actual_index_dir.string() << "\n";
                std::cout << "  Total Archives:  " << archives.size() << "\n";
                std::cout << "  Indexed:         " << indexed_count << "/" << archives.size() << "\n";
                std::cout << "  Total Entries:   " << total_entries << "\n";
                std::cout << "  Total Disk Size: " << std::fixed << std::setprecision(2)
                          << (static_cast<double>(total_size) / 1048576.0) << " MB\n";
                std::cout << "------------------------------------------------------------\n";
                std::cout << pad_right("NAME", 20) << " " << pad_right("TITLE", 30) << " "
                          << pad_right("ENTRIES", 10) << " " << pad_right("INDEXED", 10)
                          << " FILE\n";
                std::cout << repeat_char('-', 95) << "\n";
                for (const auto& a : archives) {
                    std::string title_trunc = truncate_with_ellipsis(a.title, 28);
                    std::string indexed_str = a.is_indexed ? a.index_mode.value_or("Yes") : "No";
                    std::cout << pad_right(a.name, 20) << " " << pad_right(title_trunc, 30) << " "
                              << pad_right(std::to_string(a.total_entries), 10) << " "
                              << pad_right(indexed_str, 10) << " " << a.filename << "\n";
                }
                std::cout << "============================================================\n";
                return 0;
            }

            auto archive = zim_search::ZimArchive::open(actual_path);
            auto meta = archive->metadata();
            std::cout << "============================================================\n";
            std::cout << "  ZIM Archive Information\n";
            std::cout << "============================================================\n";
            std::cout << "  File:            " << actual_path.string() << "\n";
            std::cout << "  Title:           " << meta.title << "\n";
            std::cout << "  Date:            " << meta.date << "\n";
            std::cout << "  Language:        " << meta.language << "\n";
            std::cout << "  Creator:         " << meta.creator << "\n";
            std::cout << "  Description:     " << meta.description << "\n";
            std::cout << "  Tags:            " << meta.tags << "\n";
            std::cout << "  Total Entries:   " << meta.total_entries << "\n";
            std::cout << "  Illustration:    "
                      << (meta.has_illustration ? "Yes (48x48)" : "No") << "\n";
            std::cout << "============================================================\n";
            return 0;
        }

        if (cmd == "list") {
            std::string path_str = ".";
            std::optional<std::string> kiwix_dir;
            std::optional<fs::path> index_dir;
            std::optional<std::string> filter;
            size_t limit = 30;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "--kiwix-dir" || a == "--zim-dir") {
                    kiwix_dir = need_val(a.c_str());
                } else if (a == "--index-dir" || a == "--index" || a == "--indices-dir") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a == "-f" || a == "--filter") {
                    filter = need_val(a.c_str());
                } else if (a.rfind("--filter=", 0) == 0) {
                    filter = a.substr(9);
                } else if (a == "-l" || a == "--limit") {
                    limit = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a.rfind("--limit=", 0) == 0) {
                    limit = static_cast<size_t>(std::stoull(a.substr(8)));
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for list: " + a);
                } else {
                    path_str = a;
                }
            }

            std::string target = kiwix_dir ? *kiwix_dir : path_str;
            auto [actual_path, actual_index_dir] = resolve_paths(target, index_dir);

            if (fs::is_directory(actual_path)) {
                zim_search::ArchiveManager manager(actual_path, actual_index_dir);
                auto archives = manager.list_archives();
                std::cout << "Found " << archives.size() << " ZIM archives in directory '"
                          << actual_path.string() << "':\n";
                std::cout << pad_right("NAME", 25) << " " << pad_right("TITLE", 35) << " "
                          << pad_right("ENTRIES", 10) << " " << pad_right("INDEXED", 12)
                          << " FILE\n";
                std::cout << repeat_char('-', 105) << "\n";
                for (const auto& a : archives) {
                    std::string title_trunc = truncate_with_ellipsis(a.title, 33);
                    std::string indexed_str = a.is_indexed ? a.index_mode.value_or("Yes") : "No";
                    std::cout << pad_right(a.name, 25) << " " << pad_right(title_trunc, 35) << " "
                              << pad_right(std::to_string(a.total_entries), 10) << " "
                              << pad_right(indexed_str, 12) << " " << a.filename << "\n";
                }
                return 0;
            }

            auto archive = zim_search::ZimArchive::open(actual_path);
            std::optional<std::string_view> fview;
            if (filter) fview = *filter;
            auto entries = archive->list_entries(fview, limit);
            std::cout << "Found " << entries.size() << " entries in " << actual_path.string()
                      << " (showing up to " << limit << "):\n";
            std::cout << pad_right("INDEX", 6) << " " << pad_right("NS", 4) << " "
                      << pad_right("MIME", 30) << " " << pad_right("TITLE", 35) << " URL\n";
            std::cout << repeat_char('-', 105) << "\n";
            for (const auto& e : entries) {
                std::string title_trunc = truncate_with_ellipsis(e.title, 33);
                std::string mime_trunc = truncate_with_ellipsis(e.mime_type, 28);
                std::cout << pad_right(std::to_string(e.index), 6) << " "
                          << pad_right(std::string(1, e.namespace_id), 4) << " "
                          << pad_right(mime_trunc, 30) << " "
                          << pad_right(title_trunc, 35) << " " << e.url << "\n";
            }
            return 0;
        }

        if (cmd == "read") {
            std::string url;
            std::optional<std::string> archive_sel;
            std::string path_str = ".";
            bool raw = false;
            bool have_url = false;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "-a" || a == "--archive") {
                    archive_sel = need_val(a.c_str());
                } else if (a == "-p" || a == "--path" || a == "--kiwix-dir" || a == "--zim-dir") {
                    path_str = need_val(a.c_str());
                } else if (a == "-r" || a == "--raw") {
                    raw = true;
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for read: " + a);
                } else if (!have_url) {
                    url = a;
                    have_url = true;
                } else {
                    throw std::runtime_error("Unexpected positional argument: " + a);
                }
            }
            if (!have_url || url.empty()) {
                throw std::runtime_error("Missing required <URL> argument");
            }

            auto [actual_path, actual_index_dir] = resolve_paths(path_str, std::nullopt);
            std::shared_ptr<zim_search::ZimArchive> target_archive;
            if (fs::is_directory(actual_path)) {
                zim_search::ArchiveManager manager(actual_path, actual_index_dir);
                if (archive_sel) {
                    target_archive = manager.get_archive(*archive_sel);
                } else {
                    auto archives = manager.list_archives();
                    if (archives.empty()) {
                        throw std::runtime_error("No ZIM archives found in directory");
                    }
                    target_archive = manager.get_archive(archives.front().name);
                }
            } else {
                target_archive = zim_search::ZimArchive::open(actual_path);
            }

            auto res = target_archive->read_by_url(url);
            if (!res) {
                std::cerr << "Error: Entry '" << url << "' not found\n";
                return 1;
            }
            if (raw) {
                std::cout.write(res->second.data(), static_cast<std::streamsize>(res->second.size()));
                std::cout.flush();
            } else if (res->first.rfind("text/html", 0) == 0) {
                std::cout << zim_search::clean_html(res->second) << "\n";
            } else {
                std::cout << res->second << "\n";
            }
            return 0;
        }

        if (cmd == "index") {
            std::string path_str = ".";
            std::optional<std::string> kiwix_dir;
            std::optional<fs::path> output;
            std::optional<fs::path> index_dir;
            bool force = false;
            std::optional<std::string> mode;
            bool semantic = false;
            std::vector<std::string> semantic_archives;
            size_t chunk_words = 240;
            size_t overlap_words = 35;
            std::optional<size_t> max_chunks_per_article;
            bool semantic_lead_only = false;
            std::optional<size_t> max_semantic_chunks;
            size_t batch_size = 256;
            std::string engine = "tantivy";
            bool mock_embedder = false;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "--kiwix-dir" || a == "--zim-dir") {
                    kiwix_dir = need_val(a.c_str());
                } else if (a == "-o" || a == "--output") {
                    output = fs::path(need_val(a.c_str()));
                } else if (a == "--index-dir" || a == "--index" || a == "--indices-dir") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a == "-f" || a == "--force") {
                    force = true;
                } else if (a == "-m" || a == "--mode") {
                    mode = need_val(a.c_str());
                } else if (a.rfind("--mode=", 0) == 0) {
                    mode = a.substr(7);
                } else if (a == "--semantic") {
                    semantic = true;
                } else if (a == "--semantic-archive" || a == "--semantic-source") {
                    semantic_archives.push_back(need_val(a.c_str()));
                } else if (a.rfind("--semantic-archive=", 0) == 0) {
                    semantic_archives.push_back(a.substr(19));
                } else if (a.rfind("--semantic-source=", 0) == 0) {
                    semantic_archives.push_back(a.substr(18));
                } else if (a == "--chunk-words") {
                    chunk_words = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--overlap-words") {
                    overlap_words = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--max-chunks-per-article" || a == "--max-chunks") {
                    max_chunks_per_article = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--semantic-lead-only") {
                    semantic_lead_only = true;
                } else if (a == "--max-semantic-chunks") {
                    max_semantic_chunks = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--batch-size") {
                    batch_size = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--engine") {
                    engine = need_val(a.c_str());
                } else if (a == "--mock-embedder") {
                    mock_embedder = true;
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for index: " + a);
                } else {
                    path_str = a;
                }
            }
            (void)engine;

            std::string target = kiwix_dir ? *kiwix_dir : path_str;
            auto [actual_path, actual_index_dir] = resolve_paths(target, index_dir);

            zim_search::SemanticScope scope;
            try {
                scope = resolve_semantic_scope(mode, semantic, semantic_archives);
            } catch (const std::invalid_argument& e) {
                std::cerr << "Error: " << e.what() << "\n";
                return 1;
            }

            zim_search::SemanticOptions semantic_opts;
            semantic_opts.lead_only = semantic_lead_only;
            semantic_opts.max_chunks = max_semantic_chunks;
            semantic_opts.batch_size = batch_size;

            auto make_embedder = [&]() -> std::shared_ptr<zim_search::Embedder> {
                if (mock_embedder) {
                    return std::make_shared<zim_search::MockEmbedder>(384);
                }
                return zim_search::default_embedder();
            };

            if (fs::is_directory(actual_path)) {
                zim_search::ArchiveManager manager(actual_path, actual_index_dir);
                auto archives = manager.list_archives();

                std::cout << "Scanning directory: " << actual_path.string() << "\n";
                std::cout << "Index directory:   " << actual_index_dir.string() << "\n";
                std::cout << "Found " << archives.size() << " ZIM archives\n";

                std::cout << "\n=== Phase 1/2: Building disk-backed Tantivy full-text index for all archives ===\n";
                size_t count = 0;
                for (size_t i = 0; i < archives.size(); ++i) {
                    const auto& a = archives[i];
                    fs::path tantivy_path = manager.tantivy_path_for(a.filename);
                    std::error_code ec;
                    if (!force && fs::exists(tantivy_path / "meta.json", ec)) {
                        std::cout << "[" << (i + 1) << "/" << archives.size()
                                  << "] Tantivy index exists: " << a.name << "\n";
                        continue;
                    }
                    std::cout << "[" << (i + 1) << "/" << archives.size()
                              << "] Indexing full-text (Tantivy): " << a.name << " (" << a.title << ")\n";
                    auto t0 = std::chrono::steady_clock::now();
                    size_t chunks = manager.build_tantivy_for_archive(a.name, force);
                    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    std::cout << "[" << (i + 1) << "/" << archives.size() << "] Indexed " << a.name
                              << ": " << chunks << " chunks in " << std::fixed << std::setprecision(2)
                              << secs << "s\n";
                    ++count;
                }
                std::cout << "Phase 1/2 complete: " << count << " archives processed.\n";

                if (scope.is_enabled()) {
                    if (mock_embedder) {
                        manager.set_embedder(std::make_shared<zim_search::MockEmbedder>(384));
                    }
                    std::cout << "\n=== Phase 2/2: Generating semantic vector embeddings (opt-in) ===\n";
                    std::cout << "Semantic scope: " << describe_semantic_scope(scope) << "\n";
                    if (scope.kind == zim_search::SemanticScopeKind::Only) {
                        for (const auto& selector : scope.selectors) {
                            auto only_this = zim_search::SemanticScope::only({selector});
                            bool any_match = false;
                            for (const auto& a : archives) {
                                if (manager.semantic_in_scope(a.name, only_this)) {
                                    any_match = true;
                                    break;
                                }
                            }
                            if (!any_match) {
                                std::cerr << "[zim-search] Notice: --semantic-archive '" << selector
                                          << "' matched no archive in '" << actual_path.string() << "'\n";
                            }
                        }
                    }

                    size_t sem_generated = 0;
                    size_t sem_existing = 0;
                    size_t sem_in_scope = 0;
                    for (size_t i = 0; i < archives.size(); ++i) {
                        const auto& a = archives[i];
                        if (!manager.semantic_in_scope(a.name, scope)) continue;
                        ++sem_in_scope;

                        fs::path tantivy_path = manager.tantivy_path_for(a.filename);
                        std::error_code ec;
                        if (!force && fs::exists(tantivy_path / "vectors.meta.json", ec)) {
                            std::cout << "[" << (i + 1) << "/" << archives.size()
                                      << "] Vectors exist: " << a.name << "\n";
                            ++sem_existing;
                            continue;
                        }

                        std::cout << "\n[" << (i + 1) << "/" << archives.size()
                                  << "] Embedding: " << a.name << " (" << a.title << ")\n";
                        auto t0 = std::chrono::steady_clock::now();
                        manager.populate_tantivy_semantic_for_archive(a.name, force, semantic_opts);
                        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                        std::cout << "[" << (i + 1) << "/" << archives.size()
                                  << "] Vectors complete for " << a.name << ": "
                                  << std::fixed << std::setprecision(2) << secs << "s\n";
                        ++sem_generated;
                    }
                    std::cout << "Phase 2/2 complete: " << sem_generated
                              << " archive(s) received semantic vectors, " << sem_existing
                              << " already had them (" << sem_in_scope << " of " << archives.size()
                              << " archive(s) in scope: " << describe_semantic_scope(scope) << ").\n";
                } else {
                    std::cout << "\nSemantic vectors skipped: pass --semantic (or --semantic-archive <name>) to generate them.\n";
                }

                std::cout << "\nBatch indexing finished.\n";
                return 0;
            }

            // Single file indexing mode
            fs::path tantivy_dir =
                output ? *output : default_index_path(actual_path, actual_index_dir);
            std::error_code ec;
            bool has_bm25 = fs::exists(tantivy_dir / "meta.json", ec);
            bool has_vectors = fs::exists(tantivy_dir / "vectors.meta.json", ec);
            std::string file_name = actual_path.filename().string();
            std::string file_stem = actual_path.stem().string();
            bool vectors_for_this_file = semantic_scope_covers_file(scope, file_name, file_stem);

            if (!force && has_bm25 && (has_vectors || !vectors_for_this_file)) {
                std::cout << "Tantivy index already exists at: " << tantivy_dir.string() << "\n";
                std::cout << "Use --force to rebuild from scratch.\n";
                if (!has_vectors) {
                    std::cout << "Semantic vectors skipped: pass --semantic (or --semantic-archive <name>) to generate them.\n";
                }
                return 0;
            }

            if (force && fs::exists(tantivy_dir, ec)) {
                fs::remove_all(tantivy_dir, ec);
            }

            std::cout << "Opening ZIM archive: " << actual_path.string() << "\n";
            auto archive = zim_search::ZimArchive::open(actual_path);
            auto meta = archive->metadata();
            std::cout << "Archive title: " << meta.title << "\n";

            zim_search::IndexBuilder builder;
            builder.with_chunk_size(chunk_words, overlap_words)
                .with_semantic_lead_only(semantic_opts.lead_only)
                .with_max_chunks_per_article(max_chunks_per_article);
            if (semantic_opts.max_chunks) builder.with_max_semantic_chunks(semantic_opts.max_chunks);
            if (semantic_opts.batch_size) builder.with_batch_size(*semantic_opts.batch_size);

            if (!has_bm25 || force) {
                std::cout << "Building disk-backed Tantivy full-text index in: " << tantivy_dir.string() << "\n";
                auto t0 = std::chrono::steady_clock::now();
                size_t chunks_count = builder.build_bm25_stage(*archive, tantivy_dir);
                double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                std::cout << "\n[Tantivy] Disk-backed full-text indexing complete in "
                          << std::fixed << std::setprecision(2) << secs << "s ("
                          << chunks_count << " chunks indexed across entire archive).\n";
            } else {
                std::cout << "[Tantivy] Existing full-text BM25 index found in: " << tantivy_dir.string() << "\n";
            }

            if (vectors_for_this_file) {
                std::cout << "\n=== Phase 2/2: Generating semantic vector embeddings (disk-backed) ===\n";
                auto embedder = make_embedder();
                auto t1 = std::chrono::steady_clock::now();
                size_t vec_count = builder.populate_semantic_stage(*archive, tantivy_dir, *embedder);
                double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
                std::cout << "\n[Tantivy] Semantic vector embeddings complete in "
                          << std::fixed << std::setprecision(2) << secs << "s ("
                          << vec_count << " vectors saved).\n";
            } else if (scope.is_enabled()) {
                std::cout << "\n[Semantic] Vectors skipped for '" << file_name
                          << "': not selected by --semantic-archive (pass --semantic for every archive).\n";
            } else {
                std::cout << "\nSemantic vectors skipped: pass --semantic (or --semantic-archive <name>) to generate them.\n";
            }
            return 0;
        }

        if (cmd == "search") {
            std::string query;
            bool have_query = false;
            std::string path_str = ".";
            std::optional<std::string> kiwix_dir;
            std::optional<fs::path> index_arg;
            std::optional<fs::path> index_dir;
            std::optional<std::string> archive_sel;
            std::optional<std::string> mode_str;
            size_t top = 5;
            size_t offset = 0;
            bool auto_index = true;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "-p" || a == "--path") {
                    path_str = need_val(a.c_str());
                } else if (a == "--kiwix-dir" || a == "--zim-dir") {
                    kiwix_dir = need_val(a.c_str());
                } else if (a == "-i" || a == "--index") {
                    index_arg = fs::path(need_val(a.c_str()));
                } else if (a == "--index-dir" || a == "--indices-dir") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a == "-a" || a == "--archive") {
                    archive_sel = need_val(a.c_str());
                } else if (a == "-m" || a == "--mode") {
                    mode_str = need_val(a.c_str());
                } else if (a.rfind("--mode=", 0) == 0) {
                    mode_str = a.substr(7);
                } else if (a == "-t" || a == "--top") {
                    top = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--offset") {
                    offset = static_cast<size_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--auto-index") {
                    auto_index = true;
                } else if (a == "--no-auto-index") {
                    auto_index = false;
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for search: " + a);
                } else if (!have_query) {
                    query = a;
                    have_query = true;
                } else {
                    // Allow multi-word query as subsequent positional arguments
                    query += " ";
                    query += a;
                }
            }
            if (!have_query) {
                throw std::runtime_error("Missing required <QUERY> argument");
            }

            std::optional<zim_search::SearchMode> search_mode = zim_search::SearchMode::BM25;
            if (mode_str && !mode_str->empty()) {
                search_mode = zim_search::parse_search_mode(*mode_str);
            }

            std::string target = kiwix_dir ? *kiwix_dir : path_str;
            std::optional<fs::path> eff_index_dir = index_dir;
            if (!eff_index_dir && index_arg && fs::is_directory(*index_arg)) {
                eff_index_dir = *index_arg;
            }
            auto [actual_path, actual_index_dir] = resolve_paths(target, eff_index_dir);

            if (fs::is_directory(actual_path)) {
                zim_search::ArchiveManager manager(actual_path, actual_index_dir);
                auto effective_mode = search_mode;

                if (effective_mode && *effective_mode != zim_search::SearchMode::BM25) {
                    bool has_vectors = false;
                    if (archive_sel) {
                        fs::path tp = manager.tantivy_path_for(*archive_sel);
                        std::error_code ec;
                        has_vectors = fs::exists(tp / "vectors.meta.json", ec);
                    } else {
                        try {
                            for (const auto& a : manager.list_archives()) {
                                if (index_mode_has_vectors(a.index_mode)) {
                                    has_vectors = true;
                                    break;
                                }
                            }
                        } catch (...) {
                        }
                    }
                    if (!has_vectors) {
                        std::cerr << "[zim-search] No dense semantic vectors in scope: search falls back to BM25 (lexical) retrieval. "
                                     "Index with `zim-search index --semantic` (or `--semantic-archive <name>`) to generate vectors.\n";
                        effective_mode = zim_search::SearchMode::BM25;
                    }
                }

                std::optional<std::string_view> arch_view;
                if (archive_sel) arch_view = *archive_sel;
                auto t0 = std::chrono::steady_clock::now();
                auto paginated = manager.search(arch_view, query, effective_mode, offset, top, auto_index);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

                std::cout << "============================================================\n";
                std::cout << "  Query: '" << query << "' (scope: "
                          << (archive_sel ? *archive_sel : "All Archives") << ")\n";
                std::cout << "  Retrieved " << paginated.results.size() << " results (out of "
                          << paginated.total_matches << " matches) in "
                          << std::fixed << std::setprecision(2) << ms << "ms\n";
                std::cout << "============================================================\n";

                for (const auto& r : paginated.results) {
                    std::cout << "\n[" << r.result.rank << "] Score: "
                              << std::fixed << std::setprecision(4) << r.result.score
                              << " | " << r.result.title << " (" << r.archive_title << ")\n";
                    std::cout << "    URL: " << r.result.article_url << "\n";
                    std::cout << "    Snippet: " << r.result.snippet << "\n";
                }
                return 0;
            }

            // Single file search mode
            std::string stem = actual_path.stem().string();
            if (stem.empty()) stem = "archive";
            fs::path default_tantivy_dir = actual_index_dir / (stem + ".tantivy");
            fs::path index_path = index_arg ? *index_arg
                                            : default_index_path(actual_path, actual_index_dir);
            auto zim_archive = zim_search::ZimArchive::open(actual_path);

            std::error_code ec;
            fs::path tantivy_dir;
            if (fs::is_directory(index_path, ec) && fs::exists(index_path / "meta.json", ec)) {
                std::cout << "Opening disk-backed Tantivy index from: " << index_path.string() << "\n";
                tantivy_dir = index_path;
            } else if (fs::exists(default_tantivy_dir / "meta.json", ec)) {
                std::cout << "Opening disk-backed Tantivy index from: " << default_tantivy_dir.string() << "\n";
                tantivy_dir = default_tantivy_dir;
            } else if (auto_index) {
                std::cout << "Index not found. Building disk-backed Tantivy full-text index...\n";
                zim_search::IndexBuilder builder;
                builder.build_bm25_stage(*zim_archive, default_tantivy_dir);
                tantivy_dir = default_tantivy_dir;
            } else {
                std::cerr << "Index not found at: " << index_path.string() << " or "
                          << default_tantivy_dir.string() << "\nUse `zim-search index "
                          << actual_path.string() << "` to create it, or pass --auto-index.\n";
                return 1;
            }

            auto bm25 = zim_search::Bm25Index::open(tantivy_dir);
            std::shared_ptr<zim_search::Embedder> embedder;
            if (bm25->has_vectors()) {
                try {
                    embedder = zim_search::default_embedder();
                } catch (const zim_search::ZimSearchError&) {
                    embedder = nullptr;
                }
            }

            auto engine = std::make_shared<zim_search::SearchEngine>(bm25, embedder, zim_archive);
            auto t0 = std::chrono::steady_clock::now();
            auto results = engine->search(query, search_mode, offset + top);
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

            std::vector<zim_search::SearchResult> paged;
            for (size_t i = offset; i < results.size() && paged.size() < top; ++i) {
                paged.push_back(results[i]);
            }

            std::cout << "============================================================\n";
            std::cout << "  Query: '" << query << "'\n";
            std::cout << "  Retrieved " << paged.size() << " results in "
                      << std::fixed << std::setprecision(2) << ms << "ms\n";
            std::cout << "============================================================\n";

            if (paged.empty()) {
                std::cout << "No matching results found.\n";
            } else {
                for (const auto& r : paged) {
                    std::cout << "\n[" << r.rank << "] Score: "
                              << std::fixed << std::setprecision(4) << r.score << " | " << r.title << "\n";
                    std::cout << "    URL: " << r.article_url << "\n";
                    std::cout << "    Snippet: " << r.snippet << "\n";
                }
            }
            return 0;
        }

        if (cmd == "serve") {
            std::string path_str = ".";
            std::optional<std::string> kiwix_dir;
            std::optional<fs::path> index_dir;
            std::string host = "127.0.0.1";
            uint16_t port = 8080;
            bool auto_index = true;

            for (size_t i = 1; i < args.size(); ++i) {
                const std::string& a = args[i];
                auto need_val = [&](const char* flag) -> std::string {
                    if (i + 1 >= args.size()) {
                        throw std::runtime_error(std::string("Missing value for ") + flag);
                    }
                    return args[++i];
                };
                if (a == "--kiwix-dir" || a == "--zim-dir") {
                    kiwix_dir = need_val(a.c_str());
                } else if (a == "--index-dir" || a == "--index" || a == "--indices-dir") {
                    index_dir = fs::path(need_val(a.c_str()));
                } else if (a == "--host") {
                    host = need_val(a.c_str());
                } else if (a == "-p" || a == "--port") {
                    port = static_cast<uint16_t>(std::stoull(need_val(a.c_str())));
                } else if (a == "--auto-index") {
                    auto_index = true;
                } else if (a == "--no-auto-index") {
                    auto_index = false;
                } else if (!a.empty() && a[0] == '-') {
                    throw std::runtime_error("Unknown option for serve: " + a);
                } else {
                    path_str = a;
                }
            }

            std::string target = kiwix_dir ? *kiwix_dir : path_str;
            auto [actual_path, actual_index_dir] = resolve_paths(target, index_dir);

            fs::path zim_dir = actual_path;
            if (!fs::is_directory(actual_path)) {
                zim_dir = actual_path.has_parent_path() ? actual_path.parent_path() : fs::path(".");
            }

            auto manager = std::make_shared<zim_search::ArchiveManager>(zim_dir, actual_index_dir);
            zim_search::run_server(manager, host, port, auto_index);
            return 0;
        }

    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
