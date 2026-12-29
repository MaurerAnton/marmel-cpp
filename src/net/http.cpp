// SPDX-License-Identifier: AGPL-3.0-only
// Shared libcurl HTTP/HTTPS streaming transport and OpenSSL TLS trust-store
// availability probe.
// Rust origin: src/net/http.rs + trust-store probe in src/llm/client.rs.

#include "marmel/net/http.hpp"

#include <curl/curl.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>

#include "marmel/text_util.hpp"

namespace marmel::net {

namespace {

bool env_var_set_nonempty(const char* name, std::string& out) {
    if (const char* v = std::getenv(name); v && *v != '\0') {
        out = v;
        return true;
    }
    return false;
}

bool dir_has_cert_files(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec) || entry.is_symlink(ec)) {
            return true;
        }
    }
    return false;
}

struct StreamState {
    HttpResponseHead head;
    bool headers_delivered = false;
    bool callback_aborted = false;
    bool header_phase_done = false;
    std::function<bool(const HttpResponseHead&)>* on_headers = nullptr;
    std::function<bool(std::string_view)>* on_chunk = nullptr;
    std::function<bool()>* on_tick = nullptr;
    const async::CancelToken* cancel = nullptr;
    std::chrono::steady_clock::time_point last_tick = std::chrono::steady_clock::now();
};

std::size_t header_callback(char* buffer, std::size_t size, std::size_t nitems, void* userdata) {
    auto* st = static_cast<StreamState*>(userdata);
    std::size_t total = size * nitems;
    std::string_view line(buffer, total);

    // Trim trailing CRLF
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }

    if (line.empty()) {
        // End of one HTTP header block; skip 1xx interim responses (e.g. 100 Continue).
        if (st->head.status_code >= 200 && !st->headers_delivered) {
            st->headers_delivered = true;
            st->header_phase_done = true;
            if (st->on_headers && *st->on_headers) {
                if (!(*st->on_headers)(st->head)) {
                    st->callback_aborted = true;
                    return 0;
                }
            }
        }
        return total;
    }

    if (line.size() >= 5 && line.compare(0, 5, "HTTP/") == 0) {
        // New status line (could follow redirect or 100 Continue)
        st->head.headers.clear();
        st->head.status_code = 0;
        std::size_t sp = line.find(' ');
        if (sp != std::string_view::npos) {
            std::string_view rest = text_util::trim_start(line.substr(sp + 1));
            long code = 0;
            for (char c : rest) {
                if (c >= '0' && c <= '9') {
                    code = code * 10 + (c - '0');
                } else {
                    break;
                }
            }
            st->head.status_code = code;
        }
        return total;
    }

    if (std::size_t colon = line.find(':'); colon != std::string_view::npos) {
        std::string key = text_util::to_ascii_lower(text_util::trim(line.substr(0, colon)));
        std::string val(text_util::trim(line.substr(colon + 1)));
        st->head.headers[std::move(key)] = std::move(val);
    }
    return total;
}

std::size_t write_callback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* st = static_cast<StreamState*>(userdata);
    std::size_t total = size * nmemb;

    if (!st->headers_delivered) {
        st->headers_delivered = true;
        if (st->on_headers && *st->on_headers) {
            if (!(*st->on_headers)(st->head)) {
                st->callback_aborted = true;
                return 0;
            }
        }
    }

    if (st->cancel && st->cancel->is_cancelled()) {
        st->callback_aborted = true;
        return 0;
    }

    if (st->on_chunk && *st->on_chunk && total > 0) {
        if (!(*st->on_chunk)(std::string_view(ptr, total))) {
            st->callback_aborted = true;
            return 0;
        }
    }
    return total;
}

int xferinfo_callback(void* clientp,
                      curl_off_t /*dltotal*/,
                      curl_off_t /*dlnow*/,
                      curl_off_t /*ultotal*/,
                      curl_off_t /*ulnow*/) {
    auto* st = static_cast<StreamState*>(clientp);
    if (st->cancel && st->cancel->is_cancelled()) {
        st->callback_aborted = true;
        return 1;
    }
    if (st->on_tick && *st->on_tick) {
        auto now = std::chrono::steady_clock::now();
        if (now - st->last_tick >= std::chrono::milliseconds(40)) {
            st->last_tick = now;
            if (!(*st->on_tick)()) {
                st->callback_aborted = true;
                return 1;
            }
        }
    }
    return 0;
}

} // namespace

void init_curl_global() {
    static std::once_flag flag;
    std::call_once(flag, [] { (void)curl_global_init(CURL_GLOBAL_DEFAULT); });
}

TrustStoreProbeResult probe_tls_trust_store() {
    std::string ssl_cert_file;
    std::string ssl_cert_dir;
    std::string curl_ca_bundle;
    bool has_file_env = env_var_set_nonempty("SSL_CERT_FILE", ssl_cert_file);
    bool has_dir_env = env_var_set_nonempty("SSL_CERT_DIR", ssl_cert_dir);
    bool has_curl_env = env_var_set_nonempty("CURL_CA_BUNDLE", curl_ca_bundle);

    auto make_missing = [](std::string_view detail) -> TrustStoreProbeResult {
        return TrustStoreProbeResult{
            false,
            "no TLS trust store: could not build marmel's HTTP client (" + std::string(detail) +
                "); install your distribution's ca-certificates package, or point SSL_CERT_FILE "
                "(optionally SSL_CERT_DIR) at an existing PEM CA bundle such as "
                "/etc/ssl/certs/ca-certificates.crt — with no CA bundle loaded no backend is "
                "reachable at all, https or http",
        };
    };

    std::error_code ec;
    // If operator explicitly overrode SSL_CERT_FILE / SSL_CERT_DIR / CURL_CA_BUNDLE,
    // verify at least one pointed location actually exists.
    if (has_file_env || has_dir_env || has_curl_env) {
        bool ok_any = false;
        if (has_file_env && std::filesystem::is_regular_file(ssl_cert_file, ec)) ok_any = true;
        if (has_curl_env && std::filesystem::is_regular_file(curl_ca_bundle, ec)) ok_any = true;
        if (has_dir_env && dir_has_cert_files(ssl_cert_dir)) ok_any = true;
        if (!ok_any) {
            return make_missing("configured SSL_CERT_FILE/SSL_CERT_DIR/CURL_CA_BUNDLE not found or empty");
        }
        return TrustStoreProbeResult{true, {}};
    }

#ifdef __APPLE__
    // macOS SecureTransport / Keychain provides system root CAs even without /etc/ssl files.
    return TrustStoreProbeResult{true, {}};
#else
    static constexpr const char* kSystemBundles[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/etc/pki/tls/cacert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
        "/etc/ssl/cert.pem",
    };
    for (const char* path : kSystemBundles) {
        if (std::filesystem::is_regular_file(path, ec)) {
            return TrustStoreProbeResult{true, {}};
        }
    }
    if (dir_has_cert_files("/etc/ssl/certs")) {
        return TrustStoreProbeResult{true, {}};
    }

    // Final OpenSSL default-paths probe
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    bool ok = false;
    if (ctx) {
        if (SSL_CTX_set_default_verify_paths(ctx) == 1) {
            const char* def_file = X509_get_default_cert_file();
            const char* def_dir = X509_get_default_cert_dir();
            if ((def_file && std::filesystem::is_regular_file(def_file, ec)) ||
                (def_dir && dir_has_cert_files(def_dir))) {
                ok = true;
            }
        }
        SSL_CTX_free(ctx);
    }
    if (!ok) {
        return make_missing("No CA certificates were loaded from the system");
    }
    return TrustStoreProbeResult{true, {}};
#endif
}

HttpResult http_post_stream(const std::string& url,
                            const std::vector<std::string>& headers,
                            const std::string& body,
                            const HttpClientOptions& opts,
                            std::function<bool(const HttpResponseHead&)> on_headers,
                            std::function<bool(std::string_view)> on_chunk,
                            std::function<bool()> on_tick,
                            const async::CancelToken* cancel) {
    init_curl_global();
    HttpResult result;

    if (cancel && cancel->is_cancelled()) {
        result.aborted = true;
        return result;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        result.transport_error = "curl_easy_init() failed";
        return result;
    }

    struct curl_slist* hdr_list = nullptr;
    for (const auto& h : headers) {
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }
    // Disable libcurl "Expect: 100-continue" delay on POST requests
    hdr_list = curl_slist_append(hdr_list, "Expect:");

    StreamState state;
    state.on_headers = &on_headers;
    state.on_chunk = &on_chunk;
    state.on_tick = &on_tick;
    state.cancel = cancel;

    char err_buf[CURL_ERROR_SIZE];
    err_buf[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, err_buf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &xferinfo_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);

    if (opts.connect_timeout.has_value()) {
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(opts.connect_timeout->count()));
    }
    if (opts.total_timeout.has_value()) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                         static_cast<long>(opts.total_timeout->count()));
    }

    CURLcode rc = curl_easy_perform(curl);

    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    result.status_code = (status > 0) ? status : state.head.status_code;
    result.headers = std::move(state.head.headers);

    if (state.callback_aborted) {
        result.aborted = true;
    } else if (rc == CURLE_OPERATION_TIMEDOUT) {
        result.timed_out = true;
        result.transport_error = err_buf[0] ? err_buf : curl_easy_strerror(rc);
    } else if (rc != CURLE_OK) {
        result.transport_error = err_buf[0] ? err_buf : curl_easy_strerror(rc);
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
    return result;
}

HttpResult http_post(const std::string& url,
                     const std::vector<std::string>& headers,
                     const std::string& body,
                     const HttpClientOptions& opts,
                     const async::CancelToken* cancel) {
    std::string accumulated;
    HttpResult res = http_post_stream(
        url, headers, body, opts,
        nullptr,
        [&](std::string_view chunk) {
            accumulated.append(chunk);
            return true;
        },
        nullptr,
        cancel);
    res.body = std::move(accumulated);
    return res;
}

} // namespace marmel::net
