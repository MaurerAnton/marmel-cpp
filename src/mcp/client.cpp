// SPDX-License-Identifier: AGPL-3.0-only
// MCP Name Policy, POSIX Stdio JSON-RPC transport, on-demand ServerSlot cache
// with idle reaper, and McpManager with eager and asynchronous boot.
// Rust origin: src/mcp/mod.rs + src/mcp/client.rs.

#include "marmel/mcp/client.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <future>

#include "marmel/async_util.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::mcp {

namespace {

bool is_ascii_alnum(char32_t cp) noexcept {
    return (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z') || (cp >= U'0' && cp <= U'9');
}

std::vector<std::string_view> all_builtin_tool_names() {
    std::vector<std::string_view> out;
    out.reserve(tool_names::CANONICAL_TOOL_NAMES.size() + tool_names::TOOL_ALIAS_TABLE.size() + 2);
    for (auto name : tool_names::CANONICAL_TOOL_NAMES) out.push_back(name);
    out.push_back(tool_names::TOOL_LIST_DIRECTORY);
    out.push_back(tool_names::TERMINAL_LIST_DIRECTORY);
    for (const auto& [alias, _] : tool_names::TOOL_ALIAS_TABLE) out.push_back(alias);
    return out;
}

std::optional<std::string_view> builtin_shadow_target(std::string_view qualified_name,
                                                      std::string_view server_name) {
    auto builtins = all_builtin_tool_names();
    for (auto b : builtins) {
        if (b == qualified_name) return b;
    }
    std::string prefix = composed_name(server_name, "");
    for (auto b : builtins) {
        if (b.size() >= prefix.size() && b.compare(0, prefix.size(), prefix) == 0) {
            return b;
        }
    }
    return std::nullopt;
}

bool write_all_fd(int fd, std::string_view data, std::string* err_out) {
    std::size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (err_out) *err_out = "write returned 0 bytes";
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

void set_cloexec(int fd) {
    if (fd >= 0) {
        int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void set_nonblock(int fd) {
    if (fd >= 0) {
        int flags = ::fcntl(fd, F_GETFL);
        if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

struct ConnectClientOutcome {
    std::shared_ptr<McpClient> client;
    std::optional<std::string> instructions;
    std::string error;
};

ConnectClientOutcome connect_client(std::string_view name,
                                    const McpServerConfig& cfg,
                                    std::shared_ptr<std::atomic<bool>> cancel_flag = nullptr) {
    ConnectClientOutcome out;
    if (cfg.command.has_value() && !cfg.command->empty()) {
        std::string err;
        auto conn = StdioMcpConnection::spawn(name, cfg, &err, std::move(cancel_flag));
        if (!conn) {
            async::log_warn("mcp", "Failed to start MCP server '" + std::string(name) + "': " + err);
            out.error = "failed to start MCP server '" + std::string(name) + "': " + err;
            return out;
        }
        out.instructions = conn->instructions();
        out.client = McpClient::from_stdio(std::move(conn));
        return out;
    }
    if (cfg.url.has_value() && !cfg.url->empty()) {
        std::string err;
        auto conn = HttpSseConnection::connect(name, cfg, &err, std::move(cancel_flag));
        if (!conn) {
            async::log_warn("mcp", "Failed to connect to MCP server '" + std::string(name) + "': " + err);
            out.error = "failed to connect to MCP server '" + std::string(name) + "': " + err;
            return out;
        }
        out.instructions = conn->instructions();
        out.client = McpClient::from_http(std::move(conn));
        return out;
    }
    out.error = "MCP server '" + std::string(name) + "' has neither command nor url configured";
    return out;
}

} // namespace

// ── Name Policy ────────────────────────────────────────────────────────────

std::string ServerNameError::message() const {
    switch (kind) {
        case ServerNameErrorKind::Empty:
            return "MCP server name must not be empty";
        case ServerNameErrorKind::TooLong:
            return "MCP server name length " + std::to_string(length) +
                   " exceeds limit " + std::to_string(limit);
        case ServerNameErrorKind::ContainsSeparator:
            return "MCP server name must not contain '__'";
        case ServerNameErrorKind::IllegalCharacter:
            return "MCP server name contains illegal character (codepoint " +
                   std::to_string(static_cast<std::uint32_t>(character)) + ")";
    }
    return "invalid MCP server name";
}

std::string McpToolNameError::message() const {
    switch (kind) {
        case McpToolNameErrorKind::Empty:
            return "MCP tool name must not be empty";
        case McpToolNameErrorKind::TooLong:
            return "MCP tool name length " + std::to_string(length) +
                   " exceeds limit " + std::to_string(limit);
        case McpToolNameErrorKind::ContainsSeparator:
            return "MCP tool name must not contain '__'";
        case McpToolNameErrorKind::IllegalCharacter:
            return "MCP tool name contains illegal character (codepoint " +
                   std::to_string(static_cast<std::uint32_t>(character)) + ")";
    }
    return "invalid MCP tool name";
}

std::string McpNameError::message() const {
    switch (kind) {
        case McpNameErrorKind::Server:
            return server_err.message();
        case McpNameErrorKind::Tool:
            return tool_err.message();
        case McpNameErrorKind::BuiltInCollision:
            return "composed MCP tool name '" + qualified + "' would shadow built-in tool '" +
                   builtin + "' (built-in tools always resolve first)";
    }
    return "invalid MCP name";
}

std::optional<ServerNameError> validate_server_name(std::string_view name) {
    if (name.empty()) {
        return ServerNameError{ServerNameErrorKind::Empty, MAX_SERVER_NAME_LEN, 0, 0};
    }
    std::size_t length = text_util::utf8_char_count(name);
    if (length > MAX_SERVER_NAME_LEN) {
        return ServerNameError{ServerNameErrorKind::TooLong, MAX_SERVER_NAME_LEN, length, 0};
    }
    if (name.find(NAME_SEPARATOR) != std::string_view::npos) {
        return ServerNameError{ServerNameErrorKind::ContainsSeparator, MAX_SERVER_NAME_LEN, length, 0};
    }
    std::size_t pos = 0;
    while (pos < name.size()) {
        char32_t cp = text_util::next_utf8_codepoint(name, pos);
        if (!(is_ascii_alnum(cp) || cp == U'-' || cp == U'_')) {
            return ServerNameError{ServerNameErrorKind::IllegalCharacter, MAX_SERVER_NAME_LEN, length, cp};
        }
    }
    return std::nullopt;
}

std::optional<McpToolNameError> validate_mcp_tool_name(std::string_view name) {
    if (name.empty()) {
        return McpToolNameError{McpToolNameErrorKind::Empty, MAX_MCP_TOOL_NAME_LEN, 0, 0};
    }
    std::size_t length = text_util::utf8_char_count(name);
    if (length > MAX_MCP_TOOL_NAME_LEN) {
        return McpToolNameError{McpToolNameErrorKind::TooLong, MAX_MCP_TOOL_NAME_LEN, length, 0};
    }
    if (name.find(NAME_SEPARATOR) != std::string_view::npos) {
        return McpToolNameError{McpToolNameErrorKind::ContainsSeparator, MAX_MCP_TOOL_NAME_LEN, length, 0};
    }
    std::size_t pos = 0;
    while (pos < name.size()) {
        char32_t cp = text_util::next_utf8_codepoint(name, pos);
        if (!(is_ascii_alnum(cp) || cp == U'-' || cp == U'_' || cp == U'.')) {
            return McpToolNameError{McpToolNameErrorKind::IllegalCharacter, MAX_MCP_TOOL_NAME_LEN, length, cp};
        }
    }
    return std::nullopt;
}

std::string composed_name(std::string_view server_name, std::string_view raw_tool_name) {
    std::string out;
    out.reserve(server_name.size() + NAME_SEPARATOR.size() + raw_tool_name.size());
    out.append(server_name);
    out.append(NAME_SEPARATOR);
    out.append(raw_tool_name);
    return out;
}

std::optional<std::pair<std::string_view, std::string_view>> split_composed_name(std::string_view name) {
    std::size_t sep = name.find(NAME_SEPARATOR);
    if (sep == std::string_view::npos) return std::nullopt;
    std::string_view server = name.substr(0, sep);
    std::string_view tool = name.substr(sep + NAME_SEPARATOR.size());
    if (validate_server_name(server).has_value() || validate_mcp_tool_name(tool).has_value()) {
        return std::nullopt;
    }
    return std::make_pair(server, tool);
}

std::optional<McpNameError> validate_composed_registration(std::string_view server_name,
                                                           std::string_view raw_tool_name) {
    if (auto se = validate_server_name(server_name)) {
        McpNameError e;
        e.kind = McpNameErrorKind::Server;
        e.server_err = *se;
        return e;
    }
    if (auto te = validate_mcp_tool_name(raw_tool_name)) {
        McpNameError e;
        e.kind = McpNameErrorKind::Tool;
        e.tool_err = *te;
        return e;
    }
    std::string qualified = composed_name(server_name, raw_tool_name);
    if (auto builtin = builtin_shadow_target(qualified, server_name)) {
        McpNameError e;
        e.kind = McpNameErrorKind::BuiltInCollision;
        e.qualified = std::move(qualified);
        e.builtin = std::string(*builtin);
        return e;
    }
    return std::nullopt;
}

// ── Stdio MCP Connection ───────────────────────────────────────────────────

StdioMcpConnection::StdioMcpConnection(std::string server_name,
                                       std::chrono::milliseconds request_timeout,
                                       std::shared_ptr<std::atomic<bool>> cancel_flag)
    : server_name_(std::move(server_name)),
      request_timeout_(request_timeout),
      cancel_flag_(std::move(cancel_flag)) {}

StdioMcpConnection::~StdioMcpConnection() {
    shutdown();
}

std::unique_ptr<StdioMcpConnection> StdioMcpConnection::spawn(
    std::string_view server_name,
    const McpServerConfig& cfg,
    std::string* err_out,
    std::shared_ptr<std::atomic<bool>> cancel_flag) {
    return spawn_with(server_name, cfg, cfg.request_timeout(), err_out, std::move(cancel_flag));
}

std::unique_ptr<StdioMcpConnection> StdioMcpConnection::spawn_with(
    std::string_view server_name,
    const McpServerConfig& cfg,
    std::chrono::milliseconds request_timeout,
    std::string* err_out,
    std::shared_ptr<std::atomic<bool>> cancel_flag) {
    if (!cfg.command.has_value() || cfg.command->empty()) {
        if (err_out) {
            *err_out = "missing `command` for stdio MCP server '" + std::string(server_name) + "'";
        }
        return nullptr;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};

    auto close_pipes = [&] {
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
            if (fd >= 0) ::close(fd);
        }
    };

    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        if (err_out) *err_out = std::string("pipe() failed: ") + std::strerror(errno);
        close_pipes();
        return nullptr;
    }

    std::vector<std::string> argv_storage;
    argv_storage.push_back(*cfg.command);
    for (const auto& a : cfg.args) argv_storage.push_back(a);
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        if (err_out) *err_out = std::string("fork() failed: ") + std::strerror(errno);
        close_pipes();
        return nullptr;
    }

    if (pid == 0) {
        // Child process: isolate process group, wire stdio pipes, apply env, exec.
        (void)::setpgid(0, 0);
        (void)::dup2(in_pipe[0], STDIN_FILENO);
        (void)::dup2(out_pipe[1], STDOUT_FILENO);
        (void)::dup2(err_pipe[1], STDERR_FILENO);

        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);

        for (const auto& [k, v] : cfg.env) {
            (void)::setenv(k.c_str(), v.c_str(), 1);
        }
        ::execvp(argv_ptrs[0], argv_ptrs.data());
        _exit(127);
    }

    // Parent process
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    set_cloexec(in_pipe[1]);
    set_cloexec(out_pipe[0]);
    set_cloexec(err_pipe[0]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    std::unique_ptr<StdioMcpConnection> conn(
        new StdioMcpConnection(std::string(server_name), request_timeout, std::move(cancel_flag)));
    conn->child_pid_ = static_cast<int>(pid);
    conn->stdin_fd_ = in_pipe[1];
    conn->stdout_fd_ = out_pipe[0];
    conn->stderr_fd_ = err_pipe[0];
    conn->reaped_ = false;

    std::string sname = conn->server_name_;
    int sfd = conn->stderr_fd_;
    conn->stderr_thread_ = std::thread([conn_ptr = conn.get(), sname, sfd] {
        std::string accum;
        char buf[1024];
        while (!conn_ptr->stop_stderr_.load(std::memory_order_acquire)) {
            struct pollfd pfd{};
            pfd.fd = sfd;
            pfd.events = POLLIN;
            int prc = ::poll(&pfd, 1, 50);
            if (prc <= 0) continue;
            ssize_t n = ::read(sfd, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                break;
            }
            accum.append(buf, static_cast<std::size_t>(n));
            std::size_t nl = 0;
            while ((nl = accum.find('\n')) != std::string::npos) {
                std::string line = accum.substr(0, nl);
                accum.erase(0, nl + 1);
                async::log_debug("mcp", "[" + sname + "] " + line);
            }
        }
    });

    auto init_res = protocol_initialize(*conn, err_out);
    if (!init_res) {
        conn->shutdown();
        return nullptr;
    }
    conn->instructions_ = std::move(*init_res);
    return conn;
}

std::optional<Json> StdioMcpConnection::send_request(const JsonRpcRequest& request,
                                                     std::string* err_out) {
    if (stdin_fd_ < 0 || stdout_fd_ < 0) {
        if (err_out) *err_out = "MCP server '" + server_name_ + "' stdio transport is closed";
        return std::nullopt;
    }

    debug_log::log_mcp_request(server_name_, request.method, request.params);
    auto start_time = std::chrono::steady_clock::now();

    std::string wire = request.body();
    wire.push_back('\n');
    std::string werr;
    if (!write_all_fd(stdin_fd_, wire, &werr)) {
        std::string msg = "writing request to MCP server '" + server_name_ + "' failed: " + werr;
        if (err_out) *err_out = msg;
        return std::nullopt;
    }

    auto read_one_line = [&](std::string& line_out, bool& eof_out, bool& timed_out_out,
                             bool& cancelled_out) -> bool {
        eof_out = false;
        timed_out_out = false;
        cancelled_out = false;
        auto deadline = std::chrono::steady_clock::now() + request_timeout_;
        while (true) {
            if (cancel_flag_ && cancel_flag_->load(std::memory_order_acquire)) {
                cancelled_out = true;
                return false;
            }
            if (std::size_t nl = stdout_buf_.find('\n'); nl != std::string::npos) {
                line_out = stdout_buf_.substr(0, nl);
                stdout_buf_.erase(0, nl + 1);
                return true;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out_out = true;
                return false;
            }
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            int wait_ms = static_cast<int>(std::min<long long>(rem_ms, 50));
            if (wait_ms < 1) wait_ms = 1;
            struct pollfd pfd{};
            pfd.fd = stdout_fd_;
            pfd.events = POLLIN;
            int prc = ::poll(&pfd, 1, wait_ms);
            if (prc < 0) {
                if (errno == EINTR) continue;
                eof_out = true;
                return false;
            }
            if (prc == 0) continue;
            char buf[4096];
            ssize_t n = ::read(stdout_fd_, buf, sizeof(buf));
            if (n > 0) {
                stdout_buf_.append(buf, static_cast<std::size_t>(n));
            } else if (n == 0) {
                if (!stdout_buf_.empty()) {
                    line_out = std::move(stdout_buf_);
                    stdout_buf_.clear();
                    return true;
                }
                eof_out = true;
                return false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                eof_out = true;
                return false;
            }
        }
    };

    while (true) {
        std::string line;
        bool eof = false;
        bool timed_out = false;
        bool cancelled = false;
        if (!read_one_line(line, eof, timed_out, cancelled)) {
            auto elapsed_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time)
                    .count());
            std::string msg;
            if (cancelled) {
                msg = "MCP server '" + server_name_ + "' request cancelled during shutdown";
            } else if (timed_out) {
                msg = "timeout waiting for MCP server '" + server_name_ + "' response (" +
                      std::to_string(request_timeout_.count() / 1000) + "s)";
            } else {
                msg = "MCP server '" + server_name_ + "' closed stdout stream";
            }
            debug_log::log_mcp_response(server_name_, request.method, elapsed_ms, msg, true);
            if (err_out) *err_out = msg;
            return std::nullopt;
        }
        std::string_view trimmed = text_util::trim(line);
        if (trimmed.empty()) continue;

        if (auto reply = decode_reply(trimmed, request.id)) {
            McpError rpc_err;
            auto res = reply->into_mcp_result(server_name_, &rpc_err);
            auto elapsed_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time)
                    .count());
            if (res) {
                debug_log::log_mcp_response(server_name_, request.method, elapsed_ms, res->dump(), false);
                return res;
            }
            std::string msg = rpc_err.format();
            debug_log::log_mcp_response(server_name_, request.method, elapsed_ms, msg, true);
            if (err_out) *err_out = msg;
            return std::nullopt;
        }
    }
}

bool StdioMcpConnection::send_notification(const JsonRpcNotification& notification,
                                           std::string* err_out) {
    if (stdin_fd_ < 0) {
        if (err_out) *err_out = "MCP server '" + server_name_ + "' stdio transport is closed";
        return false;
    }
    std::string wire = notification.body();
    wire.push_back('\n');
    return write_all_fd(stdin_fd_, wire, err_out);
}

std::optional<std::vector<McpTool>> StdioMcpConnection::list_tools(std::string* err_out) {
    return protocol_list_tools(*this, err_out);
}

std::optional<std::string> StdioMcpConnection::call_tool(std::string_view name,
                                                         const Json& arguments,
                                                         std::string* err_out) {
    return protocol_call_tool(*this, name, arguments, err_out);
}

void StdioMcpConnection::shutdown() {
    stop_stderr_.store(true, std::memory_order_release);

    if (stdin_fd_ >= 0) {
        ::close(stdin_fd_);
        stdin_fd_ = -1;
    }
    if (stdout_fd_ >= 0) {
        ::close(stdout_fd_);
        stdout_fd_ = -1;
    }

    if (child_pid_ > 0 && !reaped_) {
        pid_t pid = static_cast<pid_t>(child_pid_);
        // Kill process group and child with SIGKILL then bounded waitpid reap
        (void)::kill(-pid, SIGKILL);
        (void)::kill(pid, SIGKILL);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        int status = 0;
        while (true) {
            pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno == ECHILD)) {
                reaped_ = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    if (stderr_thread_.joinable()) {
        stderr_thread_.join();
    }
    if (stderr_fd_ >= 0) {
        ::close(stderr_fd_);
        stderr_fd_ = -1;
    }
}

bool StdioMcpConnection::is_alive() {
    if (child_pid_ <= 0 || reaped_) return false;
    int status = 0;
    pid_t r = ::waitpid(static_cast<pid_t>(child_pid_), &status, WNOHANG);
    if (r == 0) return true;
    reaped_ = true;
    return false;
}

// ── Unified McpClient ──────────────────────────────────────────────────────

std::shared_ptr<McpClient> McpClient::from_stdio(std::unique_ptr<StdioMcpConnection> conn) {
    auto c = std::make_shared<McpClient>();
    c->kind_ = Kind::Stdio;
    c->stdio_ = std::move(conn);
    return c;
}

std::shared_ptr<McpClient> McpClient::from_http(std::unique_ptr<HttpSseConnection> conn) {
    auto c = std::make_shared<McpClient>();
    c->kind_ = Kind::HttpSse;
    c->http_ = std::move(conn);
    return c;
}

std::shared_ptr<McpClient> McpClient::from_mock(std::shared_ptr<MockMcpConnection> mock) {
    auto c = std::make_shared<McpClient>();
    c->kind_ = Kind::Mock;
    c->mock_ = std::move(mock);
    return c;
}

std::optional<std::vector<McpTool>> McpClient::list_tools(std::string* err_out) {
    std::lock_guard<std::mutex> lock(mu_);
    switch (kind_) {
        case Kind::Stdio:
            return stdio_ ? stdio_->list_tools(err_out) : std::nullopt;
        case Kind::HttpSse:
            return http_ ? http_->list_tools(err_out) : std::nullopt;
        case Kind::Mock: {
            if (!mock_) return std::vector<McpTool>{};
            std::lock_guard<std::mutex> ml(mock_->mu);
            return mock_->mock_tools;
        }
    }
    return std::nullopt;
}

std::optional<std::string> McpClient::call_tool(std::string_view name,
                                                const Json& arguments,
                                                std::string* err_out) {
    std::lock_guard<std::mutex> lock(mu_);
    switch (kind_) {
        case Kind::Stdio:
            return stdio_ ? stdio_->call_tool(name, arguments, err_out) : std::nullopt;
        case Kind::HttpSse:
            return http_ ? http_->call_tool(name, arguments, err_out) : std::nullopt;
        case Kind::Mock: {
            if (!mock_) return std::string("mock-result");
            std::lock_guard<std::mutex> ml(mock_->mu);
            mock_->called_names.emplace_back(name);
            return mock_->reply_text;
        }
    }
    return std::nullopt;
}

void McpClient::shutdown() {
    std::lock_guard<std::mutex> lock(mu_);
    if (stdio_) stdio_->shutdown();
    if (http_) http_->shutdown();
}

bool McpClient::is_dead() {
    std::lock_guard<std::mutex> lock(mu_);
    if (kind_ == Kind::Stdio && stdio_) {
        return !stdio_->is_alive();
    }
    return false;
}

// ── ServerSlot ─────────────────────────────────────────────────────────────

ServerSlot::ServerSlot(std::string name, McpServerConfig config, std::shared_ptr<McpClient> client)
    : name_(std::move(name)),
      config_(std::move(config)),
      client_(std::move(client)),
      last_used_(std::chrono::steady_clock::now()) {}

std::optional<std::chrono::milliseconds> ServerSlot::effective_idle_timeout() const noexcept {
    if (config_.idle_timeout_secs.has_value()) {
        if (*config_.idle_timeout_secs == 0) return std::nullopt;
        return std::chrono::milliseconds(*config_.idle_timeout_secs * 1000ULL);
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(DEFAULT_MCP_IDLE_TIMEOUT);
}

std::chrono::milliseconds ServerSlot::effective_request_timeout() const noexcept {
    return config_.request_timeout();
}

bool ServerSlot::is_connected() {
    std::lock_guard<std::mutex> lock(mu_);
    return client_ != nullptr;
}

void ServerSlot::disconnect() {
    std::shared_ptr<McpClient> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        old = std::move(client_);
    }
    if (old) old->shutdown();
}

void ServerSlot::touch() {
    std::lock_guard<std::mutex> lock(mu_);
    last_used_ = std::chrono::steady_clock::now();
}

bool ServerSlot::reap_if_idle() {
    auto timeout = effective_idle_timeout();
    if (!timeout) return false;

    std::shared_ptr<McpClient> old;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!client_) return false;
        bool dead = client_->is_dead();
        auto idle = std::chrono::steady_clock::now() - last_used_;
        if (dead || idle >= *timeout) {
            async::log_info("mcp",
                            "MCP server '" + name_ + "' disconnecting (" +
                                (dead ? "child process exited" : "idle timeout") + ")");
            old = std::move(client_);
        }
    }
    if (old) {
        old->shutdown();
        return true;
    }
    return false;
}

std::shared_ptr<McpClient> ServerSlot::get_or_connect(std::string* err_out) {
    std::lock_guard<std::mutex> lock(mu_);
    if (client_) {
        bool dead = client_->is_dead();
        bool expired = false;
        if (auto timeout = effective_idle_timeout()) {
            expired = (std::chrono::steady_clock::now() - last_used_) >= *timeout;
        }
        if (dead || expired) {
            client_->shutdown();
            client_.reset();
        }
    }
    if (!client_) {
        async::log_info("mcp", "Connecting to MCP server '" + name_ + "' on-demand");
        auto outcome = connect_client(name_, config_);
        if (!outcome.client) {
            if (err_out) *err_out = outcome.error;
            return nullptr;
        }
        client_ = std::move(outcome.client);
    }
    last_used_ = std::chrono::steady_clock::now();
    return client_;
}

// ── McpManager ─────────────────────────────────────────────────────────────

McpManager::McpManager() {
    status_.complete = true;
}

McpManager::~McpManager() {
    shutdown();
}

void McpManager::start_reaper() {
    if (reaper_thread_.joinable()) return;
    stop_reaper_.store(false, std::memory_order_release);
    reaper_thread_ = std::thread([this] {
        std::unique_lock<std::mutex> lock(reaper_mu_);
        while (!stop_reaper_.load(std::memory_order_acquire)) {
            reaper_cv_.wait_for(lock, std::chrono::seconds(30), [this] {
                return stop_reaper_.load(std::memory_order_acquire);
            });
            if (stop_reaper_.load(std::memory_order_acquire)) break;
            lock.unlock();
            (void)reap_idle_connections();
            lock.lock();
        }
    });
}

std::vector<McpManager::PerServerBootRes> McpManager::run_server_boots(
    const std::map<std::string, McpServerConfig>& servers,
    std::shared_ptr<std::atomic<bool>> cancel_flag) {
    std::vector<std::future<PerServerBootRes>> futs;
    futs.reserve(servers.size());
    for (const auto& [name, cfg] : servers) {
        futs.push_back(std::async(std::launch::async, [name, cfg, cancel_flag]() -> PerServerBootRes {
            PerServerBootRes r;
            r.name = name;
            try {
                if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                    r.error = "MCP boot cancelled during shutdown";
                    return r;
                }
                if ((!cfg.command || cfg.command->empty()) && (!cfg.url || cfg.url->empty())) {
                    r.skipped = true;
                    return r;
                }
                auto conn = connect_client(name, cfg, cancel_flag);
                if (!conn.client) {
                    r.error = conn.error;
                    return r;
                }
                if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                    conn.client->shutdown();
                    r.error = "MCP boot cancelled during shutdown";
                    return r;
                }
                if (auto tools = conn.client->list_tools()) {
                    r.tools = std::move(*tools);
                }
                r.instructions = std::move(conn.instructions);
                r.slot = std::make_shared<ServerSlot>(name, cfg, std::move(conn.client));
            } catch (const std::exception& ex) {
                r.error = "MCP server '" + name + "' boot threw exception: " + ex.what();
            } catch (...) {
                r.error = "MCP server '" + name + "' boot threw unknown exception";
            }
            return r;
        }));
    }

    std::vector<PerServerBootRes> results;
    results.reserve(futs.size());
    for (auto& fut : futs) {
        PerServerBootRes r;
        try {
            r = fut.get();
        } catch (const std::exception& ex) {
            r.error = std::string("MCP boot task exception: ") + ex.what();
        } catch (...) {
            r.error = "MCP boot task unknown exception";
        }
        results.push_back(std::move(r));
    }
    return results;
}

void McpManager::apply_boot_results(std::vector<PerServerBootRes> results,
                                    const std::shared_ptr<std::atomic<bool>>& cancel_flag) {
    for (auto& r : results) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            if (r.slot) r.slot->disconnect();
            continue;
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (r.skipped) continue;
        if (!r.slot) {
            ++status_.servers_failed;
            status_.errors.push_back(std::move(r.error));
            continue;
        }
        ++status_.servers_ready;
        for (const auto& t : r.tools) {
            tools_[t.qualified_name()] = t;
        }
        if (r.instructions.has_value() && !r.instructions->empty()) {
            instructions_[r.name] = *r.instructions;
        }
        slots_[r.name] = std::move(r.slot);
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        status_.complete = true;
    }
    boot_wait_cv_.notify_all();
}

void McpManager::boot_servers_impl(const std::map<std::string, McpServerConfig>& servers,
                                   std::shared_ptr<std::atomic<bool>> cancel_flag) {
    auto results = run_server_boots(servers, cancel_flag);
    apply_boot_results(std::move(results), cancel_flag);
}

void McpManager::boot_servers_async_entry(std::weak_ptr<McpManager> weak_mgr,
                                          std::shared_ptr<BootControl> ctrl,
                                          std::map<std::string, McpServerConfig> servers) {
    struct DoneGuard {
        std::shared_ptr<BootControl> ctrl;
        ~DoneGuard() {
            if (ctrl) {
                {
                    std::lock_guard<std::mutex> lock(ctrl->mu);
                    ctrl->done = true;
                }
                ctrl->cv.notify_all();
            }
        }
    } guard{ctrl};

    const auto cancel_flag = ctrl ? ctrl->cancelled : nullptr;
    auto results = run_server_boots(servers, cancel_flag);
    if (auto mgr = weak_mgr.lock()) {
        mgr->apply_boot_results(std::move(results), cancel_flag);
    } else {
        for (auto& r : results) {
            if (r.slot) r.slot->disconnect();
        }
    }
}

std::shared_ptr<McpManager> McpManager::boot(const std::map<std::string, McpServerConfig>& servers) {
    auto mgr = std::make_shared<McpManager>();
    {
        std::lock_guard<std::mutex> lock(mgr->mu_);
        mgr->status_.complete = false;
        mgr->status_.servers_total = servers.size();
    }
    mgr->boot_servers_impl(servers, mgr->boot_ctrl_->cancelled);
    {
        std::lock_guard<std::mutex> lock(mgr->boot_ctrl_->mu);
        mgr->boot_ctrl_->done = true;
    }
    mgr->start_reaper();
    return mgr;
}

std::shared_ptr<McpManager> McpManager::boot_async(
    const std::map<std::string, McpServerConfig>& servers) {
    auto mgr = std::make_shared<McpManager>();
    {
        std::lock_guard<std::mutex> lock(mgr->mu_);
        mgr->status_.complete = false;
        mgr->status_.servers_total = servers.size();
    }
    std::weak_ptr<McpManager> weak_mgr = mgr;
    auto ctrl = mgr->boot_ctrl_;
    mgr->boot_thread_ = std::thread(
        &McpManager::boot_servers_async_entry, std::move(weak_mgr), std::move(ctrl), servers);
    mgr->start_reaper();
    return mgr;
}

void McpManager::wait_until_boot_complete() const {
    std::unique_lock<std::mutex> lock(mu_);
    boot_wait_cv_.wait(lock, [this] { return status_.complete; });
}

McpBootStatus McpManager::boot_status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

void McpManager::register_mock_server(std::string server_name,
                                      std::shared_ptr<McpClient> client,
                                      std::vector<McpTool> tools,
                                      std::optional<std::string> instructions) {
    std::lock_guard<std::mutex> lock(mu_);
    McpServerConfig cfg;
    cfg.idle_timeout_secs = 0;
    auto slot = std::make_shared<ServerSlot>(server_name, cfg, std::move(client));
    slots_[server_name] = std::move(slot);
    for (auto& t : tools) {
        if (t.server_name.empty()) t.server_name = server_name;
        tools_[t.qualified_name()] = t;
    }
    if (instructions.has_value() && !instructions->empty()) {
        instructions_[server_name] = std::move(*instructions);
    }
    ++status_.servers_total;
    ++status_.servers_ready;
    status_.complete = true;
}

void McpManager::set_server_instructions(std::string server_name, std::string instructions) {
    std::lock_guard<std::mutex> lock(mu_);
    instructions_[std::move(server_name)] = std::move(instructions);
}

std::optional<std::string> McpManager::server_instructions(std::string_view server_name) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = instructions_.find(std::string(server_name));
    if (it == instructions_.end()) return std::nullopt;
    return it->second;
}

bool McpManager::has_tool(std::string_view qualified_name) const {
    std::lock_guard<std::mutex> lock(mu_);
    return tools_.find(std::string(qualified_name)) != tools_.end();
}

std::vector<McpTool> McpManager::all_tools() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<McpTool> out;
    out.reserve(tools_.size());
    for (const auto& [_, t] : tools_) {
        out.push_back(t);
    }
    return out;
}

std::vector<McpTool> McpManager::tools_for_servers(
    const std::vector<std::string>& allowed_servers) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<McpTool> out;
    for (const auto& [_, t] : tools_) {
        if (std::find(allowed_servers.begin(), allowed_servers.end(), t.server_name) !=
            allowed_servers.end()) {
            out.push_back(t);
        }
    }
    return out;
}

std::optional<std::string> McpManager::call_tool(std::string_view qualified_name,
                                                 const Json& arguments,
                                                 std::string* err_out) {
    std::shared_ptr<ServerSlot> slot;
    std::string raw_name;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = tools_.find(std::string(qualified_name));
        if (it == tools_.end()) {
            if (err_out) *err_out = "unknown MCP tool '" + std::string(qualified_name) + "'";
            return std::nullopt;
        }
        raw_name = it->second.name;
        auto sit = slots_.find(it->second.server_name);
        if (sit == slots_.end()) {
            if (err_out) {
                *err_out = "MCP server '" + it->second.server_name + "' is not registered";
            }
            return std::nullopt;
        }
        slot = sit->second;
    }

    auto client = slot->get_or_connect(err_out);
    if (!client) return std::nullopt;
    auto res = client->call_tool(raw_name, arguments, err_out);
    slot->touch();
    return res;
}

std::size_t McpManager::reap_idle_connections() {
    std::vector<std::shared_ptr<ServerSlot>> snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        snap.reserve(slots_.size());
        for (const auto& [_, s] : slots_) snap.push_back(s);
    }
    std::size_t reaped = 0;
    for (auto& s : snap) {
        if (s->reap_if_idle()) ++reaped;
    }
    return reaped;
}

void McpManager::shutdown() {
    // 1. Stop and join the idle reaper first so shutdown never blocks on background reaping.
    stop_reaper_.store(true, std::memory_order_release);
    reaper_cv_.notify_all();
    if (reaper_thread_.joinable()) {
        reaper_thread_.join();
    }

    // 2. Cancel any in-flight MCP boot handshakes and wait within a bounded budget.
    if (boot_ctrl_) {
        boot_ctrl_->cancelled->store(true, std::memory_order_release);
        if (boot_thread_.joinable()) {
            if (boot_thread_.get_id() == std::this_thread::get_id()) {
                boot_thread_.detach();
            } else {
                std::unique_lock<std::mutex> lock(boot_ctrl_->mu);
                const bool finished = boot_ctrl_->cv.wait_for(
                    lock, std::chrono::milliseconds(500), [this] { return boot_ctrl_->done; });
                lock.unlock();
                if (finished) {
                    boot_thread_.join();
                } else {
                    // Pathological hung server exceeded shutdown budget: unblock any waiters
                    // and detach safely (thread only captures weak_ptr + shared BootControl).
                    {
                        std::lock_guard<std::mutex> mlock(mu_);
                        status_.complete = true;
                    }
                    boot_wait_cv_.notify_all();
                    boot_thread_.detach();
                }
            }
        }
    } else if (boot_thread_.joinable()) {
        if (boot_thread_.get_id() == std::this_thread::get_id()) {
            boot_thread_.detach();
        } else {
            boot_thread_.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        status_.complete = true;
    }
    boot_wait_cv_.notify_all();

    std::vector<std::shared_ptr<ServerSlot>> snap;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [_, s] : slots_) snap.push_back(s);
    }
    for (auto& s : snap) {
        s->disconnect();
    }
}

} // namespace marmel::mcp
