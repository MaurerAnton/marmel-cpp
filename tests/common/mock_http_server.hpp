// SPDX-License-Identifier: AGPL-3.0-only
// Embedded multithreaded POSIX TCP HTTP/1.1 & SSE mock server for hermetic
// integration tests (C++ equivalent of Rust wiremock).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace marmel::test {

struct HttpRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers; // lowercased keys
    std::string body;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "application/json";
    std::map<std::string, std::string> headers;
    std::string body;
    /// Optional chunked/SSE chunks sent with optional delay between them.
    std::vector<std::string> stream_chunks;
    std::chrono::milliseconds chunk_delay{0};
    /// Optional delay before sending headers (simulates prefill/slow backend).
    std::chrono::milliseconds initial_delay{0};
    /// If true, abort connection mid-body after sending `stream_chunks` (simulates drop).
    bool drop_connection_abruptly = false;
};

class MockHttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit MockHttpServer(Handler handler = nullptr);
    ~MockHttpServer();

    MockHttpServer(const MockHttpServer&) = delete;
    MockHttpServer& operator=(const MockHttpServer&) = delete;

    void set_handler(Handler handler);
    /// Queue a sequence of responses returned one per request (FIFO).
    void enqueue_response(HttpResponse resp);

    std::uint16_t port() const noexcept { return port_; }
    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::string v1_url() const { return base_url() + "/v1"; }

    std::vector<HttpRequest> recorded_requests() const;
    std::size_t request_count() const;
    void stop();

private:
    void accept_loop();
    void handle_client(int client_fd);

    int listen_fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;

    mutable std::mutex mu_;
    Handler handler_;
    std::vector<HttpResponse> queued_;
    std::size_t queue_cursor_ = 0;
    std::vector<HttpRequest> recorded_;
    std::vector<std::thread> workers_;
};

/// Build an OpenAI-compatible SSE stream body from content / reasoning / tool_calls.
std::string make_sse_chat_response(const std::string& content,
                                   const std::string& reasoning = "",
                                   const std::string& finish_reason = "stop");

std::string make_sse_tool_call_response(const std::string& call_id,
                                        const std::string& tool_name,
                                        const std::string& arguments_json,
                                        const std::string& content = "");

} // namespace marmel::test
