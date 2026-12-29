// SPDX-License-Identifier: AGPL-3.0-only
// Embedded POSIX TCP HTTP/1.1 web viewer and JSON API server.
// Serves the single-page search UI, /api/archives, /api/search, /api/info,
// /illustration, and raw ZIM articles/assets under /raw/ and /wiki/.
// Rust origin: crates/zim-search/src/server/mod.rs
#include "zim_search/zim_search.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace zim_search {

namespace {

std::string ascii_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (plus_as_space && s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string http_status_reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 500: return "Internal Server Error";
        default: return "OK";
    }
}

void send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef MSG_NOSIGNAL
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd, data + sent, len - sent, 0);
#endif
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        sent += static_cast<size_t>(n);
    }
}

void send_http_response(int fd,
                        int status_code,
                        std::string_view content_type,
                        std::string_view body,
                        std::string_view cache_control = "no-cache") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status_code << " " << http_status_reason(status_code) << "\r\n";
    oss << "Content-Type: " << content_type << "\r\n";
    oss << "Content-Length: " << body.size() << "\r\n";
    oss << "Cache-Control: " << cache_control << "\r\n";
    oss << "Connection: close\r\n";
    oss << "\r\n";
    std::string header = oss.str();
    send_all(fd, header.data(), header.size());
    if (!body.empty()) {
        send_all(fd, body.data(), body.size());
    }
}

void send_json_error(int fd, int status_code, const std::string& message) {
    marmel::Json payload = marmel::Json::object({{"error", marmel::Json(message)}});
    send_http_response(fd, status_code, "application/json", payload.dump());
}

std::map<std::string, std::string> parse_query_params(std::string_view query_str) {
    std::map<std::string, std::string> params;
    size_t pos = 0;
    while (pos <= query_str.size()) {
        size_t amp = query_str.find('&', pos);
        std::string_view part = (amp == std::string_view::npos)
                                    ? query_str.substr(pos)
                                    : query_str.substr(pos, amp - pos);
        if (!part.empty()) {
            size_t eq = part.find('=');
            if (eq != std::string_view::npos) {
                std::string k(part.substr(0, eq));
                std::string v = url_decode(part.substr(eq + 1), false);
                params[k] = std::move(v);
            }
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return params;
}

bool index_mode_has_vectors(const std::optional<std::string>& index_mode) {
    if (!index_mode) return false;
    std::string lower = ascii_lower(*index_mode);
    return lower == "hybrid" || lower == "semantic";
}

}  // namespace

bool library_supports_semantic(const ArchiveManager& manager) {
    if (!manager.semantic_supported()) {
        return false;
    }
    try {
        for (const auto& arch : manager.list_archives()) {
            if (index_mode_has_vectors(arch.index_mode)) {
                return true;
            }
        }
    } catch (...) {
    }
    return false;
}

std::string build_web_ui_html(bool semantic_available) {
    semantic_available = semantic_available && SEMANTIC_SUPPORTED;
    const char* hybrid_checked = semantic_available ? " checked" : "";
    const char* bm25_checked = semantic_available ? "" : " checked";

    std::string mode_hint;
    if (!SEMANTIC_SUPPORTED) {
        mode_hint = std::string("Semantic / hybrid vector search is unavailable in this build: it needs a binary compiled with the 'semantic' feature (`") +
                    SEMANTIC_REBUILD_COMMAND +
                    "`). It also needs an index built with the semantic opt-in flag — BM25 is preselected.";
    } else if (semantic_available) {
        mode_hint = "Semantic / hybrid need an index built with the semantic opt-in flag — at least one indexed archive here has dense vectors.";
    } else {
        mode_hint = "Semantic / hybrid need an index built with the semantic opt-in flag — these indexes are lexical-only, so BM25 is preselected.";
    }

    static constexpr const char* kTemplateHead = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ZIM Library Search</title>
<style>
  :root {
    --bg: #0f172a;
    --card: #1e293b;
    --border: #334155;
    --text: #f8fafc;
    --muted: #94a3b8;
    --primary: #38bdf8;
    --primary-hover: #0284c7;
    --accent: #818cf8;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body {
    font-family: system-ui, -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, sans-serif;
    background-color: var(--bg);
    color: var(--text);
    padding: 2rem 1rem;
    line-height: 1.5;
  }
  .container { max-width: 960px; margin: 0 auto; }
  header { text-align: center; margin-bottom: 2rem; }
  h1 { font-size: 2.2rem; font-weight: 700; color: var(--primary); margin-bottom: 0.5rem; }
  .subtitle { color: var(--muted); font-size: 1rem; }
  .search-box {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 1.5rem;
    margin-bottom: 2rem;
    box-shadow: 0 4px 20px rgba(0,0,0,0.3);
  }
  .input-group { display: flex; gap: 0.5rem; margin-bottom: 1rem; }
  input[type="text"] {
    flex: 1;
    background: #0b1120;
    border: 1px solid var(--border);
    color: var(--text);
    padding: 0.75rem 1rem;
    border-radius: 8px;
    font-size: 1.1rem;
    outline: none;
    transition: border-color 0.2s;
  }
  input[type="text"]:focus { border-color: var(--primary); }
  button {
    background: var(--primary);
    color: #0b1120;
    border: none;
    padding: 0.75rem 1.5rem;
    border-radius: 8px;
    font-weight: 600;
    font-size: 1rem;
    cursor: pointer;
    transition: background 0.2s;
  }
  button:hover { background: var(--primary-hover); }
  .controls { display: flex; justify-content: space-between; align-items: center; flex-wrap: wrap; gap: 1rem; color: var(--muted); font-size: 0.9rem; }
  .radio-group { display: flex; gap: 1rem; }
  .radio-group label { display: flex; align-items: center; gap: 0.3rem; cursor: pointer; }
  select {
    background: #0b1120;
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 6px;
    padding: 6px 10px;
    outline: none;
  }
  .result-card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 1.25rem;
    margin-bottom: 1rem;
    transition: transform 0.15s, border-color 0.15s;
  }
  .result-card:hover { border-color: var(--primary); transform: translateY(-2px); }
  .result-title { font-size: 1.25rem; font-weight: 600; margin-bottom: 0.25rem; }
  .result-title a { color: var(--primary); text-decoration: none; }
  .result-title a:hover { text-decoration: underline; }
  .result-meta { font-size: 0.85rem; color: var(--muted); margin-bottom: 0.75rem; display: flex; gap: 0.75rem; align-items: center; }
  .result-snippet { font-size: 0.95rem; color: #cbd5e1; }
  .badge {
    display: inline-block;
    padding: 0.15rem 0.5rem;
    border-radius: 4px;
    background: #334155;
    color: #38bdf8;
    font-size: 0.8rem;
    font-family: monospace;
  }
  .archive-badge {
    background: #1e1b4b;
    color: #818cf8;
    border: 1px solid #3730a3;
  }
  #status { text-align: center; color: var(--muted); margin-top: 1.5rem; }
  .pagination-bar { display: flex; justify-content: center; gap: 1rem; margin-top: 1.5rem; }
</style>
</head>
<body>
<div class="container">
  <header>
    <h1>ZIM Library</h1>
    <div class="subtitle">Search &amp; Article Viewer</div>
  </header>
  <div class="search-box">
    <div class="input-group">
      <input type="text" id="query" placeholder="Search across all archives or ask a question..." autofocus>
      <button onclick="performSearch(0)">Search</button>
    </div>
    <div class="controls">
      <div>
        <label for="archive-select">Archive: </label>
        <select id="archive-select" onfocus="loadArchives()">
          <option value="">All Archives</option>
        </select>
      </div>
      <div class="radio-group">
        <label><input type="radio" name="mode" value="semantic"> Semantic</label>
        <label><input type="radio" name="mode" value="hybrid")HTML";

    static constexpr const char* kTemplateMid = R"HTML(> Hybrid</label>
        <label><input type="radio" name="mode" value="bm25")HTML";

    static constexpr const char* kTemplateMid2 = R"HTML(> BM25</label>
      </div>
      <div>
        <label for="limit">Limit: </label>
        <select id="limit">
          <option value="5">5</option>
          <option value="10" selected>10</option>
          <option value="20">20</option>
          <option value="50">50</option>
        </select>
      </div>
    </div>
    <div class="subtitle">)HTML";

    static constexpr const char* kTemplateTail = R"HTML(</div>
  </div>
  <div id="results"></div>
  <div id="status"></div>
  <div id="pagination" class="pagination-bar"></div>
</div>
<script>
let currentOffset = 0;
let currentQuery = '';

document.addEventListener('DOMContentLoaded', loadArchives);

document.getElementById('query').addEventListener('keydown', e => {
  if (e.key === 'Enter') performSearch(0);
});

async function loadArchives() {
  try {
    const res = await fetch('/api/archives');
    const archives = await res.json();
    const select = document.getElementById('archive-select');
    const currentVal = select.value;
    select.innerHTML = '<option value="">All Archives</option>';
    for (const a of archives) {
      const opt = document.createElement('option');
      opt.value = a.name;
      const status = a.is_indexed ? `indexed, ${a.chunk_count || a.total_entries} chunks` : 'not indexed';
      opt.textContent = `${a.title || a.name} (${status})`;
      select.appendChild(opt);
    }
    if (currentVal) select.value = currentVal;
  } catch (err) {
    console.error('Failed to load archives:', err);
  }
}

async function performSearch(offset = 0) {
  const q = document.getElementById('query').value.trim();
  if (!q) return;
  currentQuery = q;
  currentOffset = offset;

  const archive = document.getElementById('archive-select').value;
  const mode = document.querySelector('input[name="mode"]:checked').value;
  const limit = parseInt(document.getElementById('limit').value, 10);
  const statusDiv = document.getElementById('status');
  const resultsDiv = document.getElementById('results');
  const paginationDiv = document.getElementById('pagination');

  statusDiv.innerText = 'Searching...';
  if (offset === 0) resultsDiv.innerHTML = '';
  paginationDiv.innerHTML = '';

  const t0 = performance.now();
  try {
    let url = `/api/search?q=${encodeURIComponent(q)}&mode=${mode}&offset=${offset}&limit=${limit}`;
    if (archive) url += `&archive=${encodeURIComponent(archive)}`;

    const res = await fetch(url);
    const data = await res.json();
    const elapsed = Math.round(performance.now() - t0);

    if (data.error) {
      statusDiv.innerHTML = `<span style="color:#f87171">Error: ${data.error}</span>`;
      return;
    }

    const items = data.results || [];
    if (items.length === 0 && offset === 0) {
      statusDiv.innerText = `No results found in ${elapsed}ms.`;
      return;
    }

    statusDiv.innerText = `Showing results ${offset + 1}–${offset + items.length} of ${data.total_matches} matches (${elapsed}ms, ${mode.toUpperCase()} mode)`;

    resultsDiv.innerHTML = items.map(item => {
      const res = item.result || item;
      const archiveParam = encodeURIComponent(item.archive || '');
      const urlParam = encodeURIComponent(res.article_url || '');
      const articleLink = `/wiki/${archiveParam}/${urlParam}`;
      const scoreStr = typeof res.score === 'number' ? res.score.toFixed(4) : (res.score || '');

      return `
        <div class="result-card">
          <div class="result-title">
            <a href="${articleLink}" target="_blank">${res.title || res.article_url || 'Untitled'}</a>
          </div>
          <div class="result-meta">
            <span class="badge archive-badge">${item.archive_title || item.archive || ''}</span>
            <span class="badge">Score: ${scoreStr}</span>
            <span>${res.article_url || ''}</span>
          </div>
          <div class="result-snippet">${res.snippet || ''}</div>
        </div>
      `;
    }).join('');

    let paginationHtml = '';
    if (offset > 0) {
      paginationHtml += `<button onclick="performSearch(${Math.max(0, offset - limit)})">&larr; Previous</button>`;
    }
    if (data.has_more) {
      paginationHtml += `<button onclick="performSearch(${offset + limit})">Next &rarr;</button>`;
    }
    paginationDiv.innerHTML = paginationHtml;

  } catch (err) {
    statusDiv.innerHTML = `<span style="color:#f87171">Request failed: ${err}</span>`;
  }
}
</script>
</body>
</html>)HTML";

    std::string html;
    html.reserve(8192);
    html.append(kTemplateHead);
    html.append(hybrid_checked);
    html.append(kTemplateMid);
    html.append(bm25_checked);
    html.append(kTemplateMid2);
    html.append(mode_hint);
    html.append(kTemplateTail);
    return html;
}

namespace {

void handle_api_archives(int fd, const ArchiveManager& manager) {
    try {
        auto archives = manager.list_archives();
        marmel::Json arr = marmel::Json::array({});
        auto& raw = arr.as_array();
        raw.reserve(archives.size());
        for (const auto& a : archives) raw.push_back(a.to_json());
        send_http_response(fd, 200, "application/json", arr.dump());
    } catch (const std::exception& e) {
        send_json_error(fd, 500, e.what());
    }
}

void handle_api_search(int fd,
                       std::string_view query_str,
                       const ArchiveManager& manager,
                       bool auto_index) {
    auto params = parse_query_params(query_str);
    std::string q;
    std::optional<std::string> archive_target;
    std::string mode_str;
    size_t offset = 0;
    size_t limit = 10;

    if (auto it = params.find("q"); it != params.end()) q = it->second;
    if (auto it = params.find("archive"); it != params.end()) {
        std::string trimmed = it->second;
        if (trimmed.find_first_not_of(" \t\r\n") != std::string::npos) {
            archive_target = std::move(trimmed);
        }
    }
    if (auto it = params.find("mode"); it != params.end()) mode_str = it->second;
    if (auto it = params.find("offset"); it != params.end()) {
        try {
            offset = std::stoull(it->second);
        } catch (...) {
        }
    }
    if (auto it = params.find("limit"); it != params.end()) {
        try {
            limit = std::clamp<size_t>(std::stoull(it->second), 1, 100);
        } catch (...) {
        }
    }

    if (q.find_first_not_of(" \t\r\n") == std::string::npos) {
        send_http_response(fd, 200, "application/json",
                           R"({"total_matches":0,"results":[],"has_more":false})");
        return;
    }

    std::optional<SearchMode> mode = parse_search_mode(mode_str);
    std::optional<std::string_view> arch_view;
    if (archive_target) arch_view = *archive_target;

    try {
        auto results = manager.search(arch_view, q, mode, offset, limit, auto_index);
        send_http_response(fd, 200, "application/json", results.to_json().dump());
    } catch (const std::exception& e) {
        send_json_error(fd, 500, e.what());
    }
}

void handle_api_info(int fd, const ArchiveManager& manager) {
    std::vector<ManagedArchiveInfo> archives;
    try {
        archives = manager.list_archives();
    } catch (...) {
    }
    size_t total_archives = archives.size();
    size_t total_indexed = 0;
    uint64_t total_entries = 0;
    marmel::Json arr = marmel::Json::array({});
    auto& raw = arr.as_array();
    raw.reserve(archives.size());
    for (const auto& a : archives) {
        if (a.is_indexed) ++total_indexed;
        total_entries += a.total_entries;
        raw.push_back(a.to_json());
    }
    marmel::Json payload = marmel::Json::object({
        {"zim_dir", marmel::Json(manager.zim_dir().string())},
        {"index_dir", marmel::Json(manager.index_dir().string())},
        {"total_archives", marmel::Json(total_archives)},
        {"total_indexed", marmel::Json(total_indexed)},
        {"total_entries", marmel::Json(total_entries)},
        {"archives", std::move(arr)},
    });
    send_http_response(fd, 200, "application/json", payload.dump());
}

void handle_illustration(int fd, std::string_view query_str, const ArchiveManager& manager) {
    auto params = parse_query_params(query_str);
    std::shared_ptr<ZimArchive> target;
    if (auto it = params.find("archive"); it != params.end() && !it->second.empty()) {
        try {
            target = manager.get_archive(it->second);
        } catch (...) {
        }
    } else {
        try {
            auto list = manager.list_archives();
            if (!list.empty()) {
                target = manager.get_archive(list.front().name);
            }
        } catch (...) {
        }
    }

    if (target) {
        if (auto img = target->get_illustration()) {
            send_http_response(fd, 200, "image/png", *img, "public, max-age=3600");
            return;
        }
    }
    send_http_response(fd, 404, "text/plain", "");
}

void handle_article_or_asset(int fd, std::string_view path, const ArchiveManager& manager) {
    bool is_raw = path.rfind("/raw/", 0) == 0;
    const char* prefix = is_raw ? "/raw/" : "/wiki/";
    std::string_view remainder = path.substr(std::strlen(prefix));

    std::string archive_name;
    std::string_view article_url = remainder;
    size_t slash = remainder.find('/');
    if (slash != std::string_view::npos) {
        std::string first(remainder.substr(0, slash));
        try {
            (void)manager.resolve_archive_path(first);
            archive_name = first;
            article_url = remainder.substr(slash + 1);
        } catch (...) {
            archive_name.clear();
            article_url = remainder;
        }
    }

    std::shared_ptr<ZimArchive> archive;
    try {
        if (!archive_name.empty()) {
            archive = manager.get_archive(archive_name);
        } else {
            auto list = manager.list_archives();
            if (!list.empty()) {
                archive = manager.get_archive(list.front().name);
            }
        }
    } catch (...) {
    }

    if (!archive) {
        send_http_response(fd, 404, "text/plain", "Archive not found");
        return;
    }

    std::string decoded_url = url_decode(article_url, false);
    try {
        auto res = archive->read_by_url(decoded_url);
        if (res) {
            std::string mime = res->first;
            std::string content_type = (mime.rfind("text/", 0) == 0)
                                           ? (mime + "; charset=utf-8")
                                           : mime;
            send_http_response(fd, 200, content_type, res->second, "public, max-age=300");
            return;
        }
    } catch (...) {
    }
    send_http_response(fd, 404, "text/plain", "Article or resource not found");
}

void handle_connection(int client_fd,
                       const std::shared_ptr<ArchiveManager>& manager,
                       bool auto_index) {
    struct timeval tv{};
    tv.tv_sec = 15;
    tv.tv_usec = 0;
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string request;
    char buf[4096];
    while (request.size() < 65536) {
        ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        request.append(buf, static_cast<size_t>(n));
        if (request.find("\r\n\r\n") != std::string::npos) break;
    }

    if (request.empty()) {
        ::close(client_fd);
        return;
    }

    size_t line_end = request.find("\r\n");
    std::string_view req_line(request.data(), line_end == std::string::npos ? request.size() : line_end);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        send_http_response(client_fd, 400, "text/plain", "Bad Request");
        ::close(client_fd);
        return;
    }

    std::string_view method = req_line.substr(0, sp1);
    std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);

    // Only allow GET / HEAD for viewer assets
    if (method != "GET" && method != "HEAD") {
        send_http_response(client_fd, 405, "text/plain", "Method Not Allowed");
        ::close(client_fd);
        return;
    }

    std::string_view path = target;
    std::string_view query;
    size_t qpos = target.find('?');
    if (qpos != std::string_view::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }

    if (path == "/" || path == "/index.html") {
        std::string html = build_web_ui_html(library_supports_semantic(*manager));
        send_http_response(client_fd, 200, "text/html; charset=utf-8", html);
    } else if (path == "/api/search") {
        handle_api_search(client_fd, query, *manager, auto_index);
    } else if (path == "/api/archives") {
        handle_api_archives(client_fd, *manager);
    } else if (path == "/api/info") {
        handle_api_info(client_fd, *manager);
    } else if (path == "/illustration") {
        handle_illustration(client_fd, query, *manager);
    } else if (path.rfind("/raw/", 0) == 0 || path.rfind("/wiki/", 0) == 0) {
        handle_article_or_asset(client_fd, path, *manager);
    } else {
        send_http_response(client_fd, 404, "text/plain", "Not Found");
    }

    ::close(client_fd);
}

}  // namespace

void run_server(std::shared_ptr<ArchiveManager> manager,
                std::string_view host,
                uint16_t port,
                bool auto_index) {
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        throw ZimSearchError(ErrorKind::Io,
                             std::string("Failed to create socket: ") + std::strerror(errno));
    }

    int opt = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    std::string host_str(host);
    if (host_str == "localhost") host_str = "127.0.0.1";

    if (::inet_pton(AF_INET, host_str.c_str(), &addr.sin_addr) != 1) {
        ::close(listen_fd);
        throw ZimSearchError(ErrorKind::Other, "Invalid bind address: " + std::string(host));
    }

    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::string err = std::strerror(errno);
        ::close(listen_fd);
        throw ZimSearchError(ErrorKind::Other,
                             "Failed to bind server to " + std::string(host) + ":" +
                                 std::to_string(port) + ": " + err);
    }

    if (::listen(listen_fd, 64) != 0) {
        std::string err = std::strerror(errno);
        ::close(listen_fd);
        throw ZimSearchError(ErrorKind::Other, "Failed to listen on server socket: " + err);
    }

    std::string bind_addr = std::string(host) + ":" + std::to_string(port);
    std::cout << "============================================================\n";
    std::cout << "  ZIM Library Web Server\n";
    std::cout << "  Listening at:    http://" << bind_addr << "\n";
    std::cout << "  ZIM directory:   " << manager->zim_dir().string() << "\n";
    std::cout << "  Index directory: " << manager->index_dir().string() << "\n";
    try {
        auto archives = manager->list_archives();
        std::cout << "  Archives found:  " << archives.size() << "\n";
        for (const auto& a : archives) {
            std::cout << "    - " << a.name << " (" << a.title << ", "
                      << (a.is_indexed ? "indexed" : "not indexed") << ")\n";
        }
    } catch (...) {
    }
    std::cout << "============================================================\n" << std::flush;

    while (true) {
        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(handle_connection, client_fd, manager, auto_index).detach();
    }

    ::close(listen_fd);
}

}  // namespace zim_search
