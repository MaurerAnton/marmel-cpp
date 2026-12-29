// SPDX-License-Identifier: AGPL-3.0-only
// Headless pipe-friendly raw renderer streaming labeled lines to stdout.
// Rust origin: src/ui/raw.rs.
#pragma once

#include <memory>
#include <optional>
#include <ostream>
#include <string>

#include "marmel/config.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/ui/renderer.hpp"

namespace marmel::ui::raw {

/// Restore terminal raw mode if stdout is a TTY (safe no-op otherwise).
bool restore();

/// Run a headless session with optional initial prompt.
bool run(const config::Config& cfg,
         std::optional<std::string> initial,
         std::shared_ptr<orchestrator::OrchestratorManager> manager,
         std::string* err_out = nullptr,
         bool* restore_refused_out = nullptr);

class RawRenderer final : public Renderer {
public:
    explicit RawRenderer(std::ostream* out = nullptr);

    bool init(std::string* err_out = nullptr) override;
    void on_event(const Event& event) override;
    bool flush(std::string* err_out = nullptr) override;

    InputState& input_state() override { return input_state_; }
    const InputState& input_state_shared() const override { return input_state_; }
    void request_user_exit() override;
    void shutdown() override;

    session::UiSection capture_ui() const override;
    void restore_panes(const session::UiSection& section) override;
    void announce_restore(const session::RepairReport& report) override;

    /// Inspect buffered output (useful in tests when using a stringstream sink).
    const std::string& buffer() const noexcept { return buffer_; }

private:
    void push_line(std::string_view label, std::string_view text);

    std::ostream* out_ = nullptr; // nullptr => std::cout
    std::string buffer_;
    InputState input_state_;
};

} // namespace marmel::ui::raw
