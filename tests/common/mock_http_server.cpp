// SPDX-License-Identifier: AGPL-3.0-only
// Embedded multithreaded POSIX TCP HTTP/1.1 & SSE mock server for hermetic
// integration tests (C++20 equivalent of Rust wiremock).

#include "common/mock_http_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include "marmel/json.hpp"

namespace marmel::test {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

const char* status_phrase(int code) noexcept {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 408: return "Request Timeout";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Status";
    }
}

bool send_all(int fd, std::string_view data) {
    std::size_t off = 0;
    while (off < data.size()) {
#ifdef MSG_NOSIGNAL
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool read_http_request(int fd, HttpRequest& req) {
    std::string raw;
    char buf[4096];
    std::size_t header_end = std::string::npos;

    while (header_end == std::string::npos) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, 5000);
        if (prc <= 0) return false;
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        raw.append(buf, static_cast<std::size_t>(n));
        header_end = raw.find("\r\n\r\n");
        if (raw.size() > 2 * 1024 * 1024) return false;
    }

    std::string header_part = raw.substr(0, header_end);
    std::string body_part = raw.substr(header_end + 4);

    std::istringstream iss(header_part);
    std::string req_line;
    if (!std::getline(iss, req_line)) return false;
    if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
    {
        std::istringstream rls(req_line);
        std::string version;
        rls >> req.method >> req.path >> version;
    }

    std::string line;
    std::size_t content_length = 0;
    bool chunked = false;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = to_lower_ascii(trim_ascii(std::string_view(line).substr(0, colon)));
        std::string v = trim_ascii(std::string_view(line).substr(colon + 1));
        req.headers[k] = v;
        if (k == "content-length") {
            content_length = static_cast<std::size_t>(std::strtoull(v.c_str(), nullptr, 10));
        } else if (k == "transfer-encoding" && to_lower_ascii(v).find("chunked") != std::string::npos) {
            chunked = true;
        }
    }

    if (chunked) {
        while (body_part.find("0\r\n\r\n") == std::string::npos) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 5000) <= 0) break;
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body_part.append(buf, static_cast<std::size_t>(n));
        }
        // Decode chunked transfer encoding
        std::string decoded;
        std::size_t pos = 0;
        while (pos < body_part.size()) {
            std::size_t crlf = body_part.find("\r\n", pos);
            if (crlf == std::string::npos) break;
            std::size_t sz = static_cast<std::size_t>(
                std::strtoull(body_part.substr(pos, crlf - pos).c_str(), nullptr, 16));
            pos = crlf + 2;
            if (sz == 0) break;
            if (pos + sz > body_part.size()) {
                decoded.append(body_part.substr(pos));
                break;
            }
            decoded.append(body_part.substr(pos, sz));
            pos += sz + 2;
        }
        req.body = std::move(decoded);
    } else {
        while (body_part.size() < content_length) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 5000) <= 0) break;
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body_part.append(buf, static_cast<std::size_t>(n));
        }
        if (body_part.size() > content_length) {
            body_part.resize(content_length);
        }
        req.body = std::move(body_part);
    }
    return true;
}

} // namespace

MockHttpServer::MockHttpServer(Handler handler) : handler_(std::move(handler)) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        throw std::runtime_error("MockHttpServer: socket() failed");
    }
    int opt = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("MockHttpServer: bind() failed");
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("MockHttpServer: getsockname() failed");
    }
    port_ = ntohs(addr.sin_port);
    if (::listen(listen_fd_, 64) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("MockHttpServer: listen() failed");
    }

    running_.store(true, std::memory_order_release);
    accept_thread_ = std::thread(&MockHttpServer::accept_loop, this);
}

MockHttpServer::~MockHttpServer() {
    stop();
}

void MockHttpServer::set_handler(Handler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    handler_ = std::move(handler);
}

void MockHttpServer::enqueue_response(HttpResponse resp) {
    std::lock_guard<std::mutex> lock(mu_);
    queued_.push_back(std::move(resp));
}

std::vector<HttpRequest> MockHttpServer::recorded_requests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return recorded_;
}

std::size_t MockHttpServer::request_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return recorded_.size();
}

void MockHttpServer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        to_join.swap(workers_);
    }
    for (auto& t : to_join) {
        if (t.joinable()) t.join();
    }
}

void MockHttpServer::accept_loop() {
    while (running_.load(std::memory_order_acquire)) {
        int lfd = listen_fd_;
        if (lfd < 0) break;
        struct pollfd pfd{};
        pfd.fd = lfd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, 50);
        if (prc <= 0) continue;
        sockaddr_in cli{};
        socklen_t clen = sizeof(cli);
        int cfd = ::accept(lfd, reinterpret_cast<sockaddr*>(&cli), &clen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        std::lock_guard<std::mutex> lock(mu_);
        workers_.emplace_back(&MockHttpServer::handle_client, this, cfd);
    }
}

void MockHttpServer::handle_client(int client_fd) {
    HttpRequest req;
    if (!read_http_request(client_fd, req)) {
        ::close(client_fd);
        return;
    }

    HttpResponse resp;
    Handler h;
    bool from_queue = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        recorded_.push_back(req);
        if (queue_cursor_ < queued_.size()) {
            resp = queued_[queue_cursor_++];
            from_queue = true;
        } else {
            h = handler_;
        }
    }
    if (!from_queue) {
        if (h) {
            resp = h(req);
        } else {
            resp.status = 404;
            resp.body = R"({"error":"no mock handler configured"})";
        }
    }

    if (resp.initial_delay.count() > 0) {
        std::this_thread::sleep_for(resp.initial_delay);
    }

    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << resp.status << " " << status_phrase(resp.status) << "\r\n";
    hdr << "Content-Type: " << resp.content_type << "\r\n";
    for (const auto& [k, v] : resp.headers) {
        hdr << k << ": " << v << "\r\n";
    }
    hdr << "Connection: close\r\n";

    if (!resp.stream_chunks.empty()) {
        if (resp.drop_connection_abruptly) {
            // Advertise a larger Content-Length so curl detects truncated body on abrupt close
            std::size_t sent_len = 0;
            for (const auto& c : resp.stream_chunks) sent_len += c.size();
            hdr << "Content-Length: " << (sent_len + 1024) << "\r\n\r\n";
            (void)send_all(client_fd, hdr.str());
            for (const auto& chunk : resp.stream_chunks) {
                if (resp.chunk_delay.count() > 0) {
                    std::this_thread::sleep_for(resp.chunk_delay);
                }
                if (!send_all(client_fd, chunk)) break;
            }
            struct linger lg{1, 0};
            (void)::setsockopt(client_fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            ::close(client_fd);
            return;
        }
        hdr << "Transfer-Encoding: chunked\r\n\r\n";
        (void)send_all(client_fd, hdr.str());
        for (const auto& chunk : resp.stream_chunks) {
            if (resp.chunk_delay.count() > 0) {
                std::this_thread::sleep_for(resp.chunk_delay);
            }
            if (chunk.empty()) continue;
            std::ostringstream ch;
            ch << std::hex << chunk.size() << "\r\n" << chunk << "\r\n";
            if (!send_all(client_fd, ch.str())) break;
        }
        (void)send_all(client_fd, "0\r\n\r\n");
    } else {
        hdr << "Content-Length: " << resp.body.size() << "\r\n\r\n";
        std::string full = hdr.str() + resp.body;
        (void)send_all(client_fd, full);
    }
    ::close(client_fd);
}

std::string make_sse_chat_response(const std::string& content,
                                   const std::string& reasoning,
                                   const std::string& finish_reason) {
    std::string out;
    if (!reasoning.empty()) {
        Json chunk = Json::object({
            {"id", "chatcmpl-mock"},
            {"object", "chat.completion.chunk"},
            {"choices", Json::array({Json::object({
                            {"index", 0},
                            {"delta", Json::object({{"reasoning_content", reasoning}})},
                            {"finish_reason", nullptr},
                        })})},
        });
        out.append("data: " + chunk.dump() + "\n\n");
    }
    if (!content.empty()) {
        Json chunk = Json::object({
            {"id", "chatcmpl-mock"},
            {"object", "chat.completion.chunk"},
            {"choices", Json::array({Json::object({
                            {"index", 0},
                            {"delta", Json::object({{"content", content}})},
                            {"finish_reason", nullptr},
                        })})},
        });
        out.append("data: " + chunk.dump() + "\n\n");
    }
    Json done_chunk = Json::object({
        {"id", "chatcmpl-mock"},
        {"object", "chat.completion.chunk"},
        {"choices", Json::array({Json::object({
                        {"index", 0},
                        {"delta", Json::object()},
                        {"finish_reason", finish_reason},
                    })})},
    });
    out.append("data: " + done_chunk.dump() + "\n\n");
    out.append("data: [DONE]\n\n");
    return out;
}

std::string make_sse_tool_call_response(const std::string& call_id,
                                        const std::string& tool_name,
                                        const std::string& arguments_json,
                                        const std::string& content) {
    std::string out;
    if (!content.empty()) {
        Json chunk = Json::object({
            {"id", "chatcmpl-mock"},
            {"object", "chat.completion.chunk"},
            {"choices", Json::array({Json::object({
                            {"index", 0},
                            {"delta", Json::object({{"content", content}})},
                            {"finish_reason", nullptr},
                        })})},
        });
        out.append("data: " + chunk.dump() + "\n\n");
    }
    Json tc_chunk = Json::object({
        {"id", "chatcmpl-mock"},
        {"object", "chat.completion.chunk"},
        {"choices", Json::array({Json::object({
                        {"index", 0},
                        {"delta", Json::object({
                                      {"tool_calls", Json::array({Json::object({
                                                         {"index", 0},
                                                         {"id", call_id},
                                                         {"type", "function"},
                                                         {"function", Json::object({
                                                                          {"name", tool_name},
                                                                          {"arguments", arguments_json},
                                                                      })},
                                                     })})},
                                  })},
                        {"finish_reason", nullptr},
                    })})},
    });
    out.append("data: " + tc_chunk.dump() + "\n\n");
    Json fin_chunk = Json::object({
        {"id", "chatcmpl-mock"},
        {"object", "chat.completion.chunk"},
        {"choices", Json::array({Json::object({
                        {"index", 0},
                        {"delta", Json::object()},
                        {"finish_reason", "tool_calls"},
                    })})},
    });
    out.append("data: " + fin_chunk.dump() + "\n\n");
    out.append("data: [DONE]\n\n");
    return out;
}

} // namespace marmel::test
