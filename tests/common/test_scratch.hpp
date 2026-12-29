// SPDX-License-Identifier: AGPL-3.0-only
// Process-unique temporary scratch directories for hermetic tests.
// Rust origin: src/test_scratch.rs.
#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

#ifndef _WIN32
#include <unistd.h>
#else
#include <process.h>
#endif

namespace marmel::test {

class TempDir {
public:
    explicit TempDir(std::string_view prefix = "marmel_test") {
        static std::atomic<std::uint64_t> counter{0};
        auto seq = counter.fetch_add(1, std::memory_order_relaxed);
#ifndef _WIN32
        auto pid = static_cast<std::uint64_t>(::getpid());
#else
        auto pid = static_cast<std::uint64_t>(::_getpid());
#endif
        auto now = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::string name = std::string(prefix) + "_" + std::to_string(pid) + "_" +
                           std::to_string(seq) + "_" + std::to_string(now);
        path_ = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_directories(path_);
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace marmel::test
