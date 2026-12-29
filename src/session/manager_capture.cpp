// SPDX-License-Identifier: AGPL-3.0-only
// The in-memory Manager capture holder: snapshots the live ContextEngine into
// durable ManagerSection vocabulary and installs restored transcripts wholesale.
// Rust origin: src/session/manager_capture.rs.

#include "marmel/session/session.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "marmel/manager/context.hpp"
#include "marmel/types.hpp"

namespace marmel::session {
namespace {

std::mutex& capture_mutex() {
    static std::mutex mu;
    return mu;
}

std::optional<ManagerSection>& last_capture_slot() {
    static std::optional<ManagerSection> slot;
    return slot;
}

std::atomic<std::uint64_t>& capture_counter() {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

} // namespace

ManagerSection capture_manager_section(const manager::ContextEngine& engine) {
    const auto& wire_messages = engine.messages();

    std::vector<MessageRecord> records;
    records.reserve(wire_messages.size());
    for (const auto& msg : wire_messages) {
        records.push_back(MessageRecord::from_wire(msg));
    }

    ManagerSection section;
    section.messages = std::move(records);
    section.pinned_prefix_end = static_cast<std::uint32_t>(engine.pinned_prefix_end());
    section.pin_witness = witness_of(section.messages).value_or(PinWitness{});
    section.max_context_tokens = engine.max_context_tokens();
    section.rebirth_advisory_emitted = engine.advisory_emitted();
    section.consecutive_rebirths = engine.consecutive_rebirths();
    section.dangling = DanglingToolCallState::observe(section.messages);
    return section;
}

void install_restored_messages(manager::ContextEngine& engine,
                               const std::vector<MessageRecord>& records) {
    std::vector<types::Message> wire_messages;
    wire_messages.reserve(records.size());
    for (const auto& rec : records) {
        wire_messages.push_back(rec.into_wire());
    }
    // Install wholesale: must NOT call set_system_prompt / set_goal and must NOT
    // alter advisory/rebirth latches (callers restore flags separately).
    engine.install_restored_messages(std::move(wire_messages));
}

void capture_into_session_state(const manager::ContextEngine& engine) {
    (void)record_capture(capture_manager_section(engine));
}

std::uint64_t record_capture(ManagerSection section) {
    {
        std::lock_guard<std::mutex> lock(capture_mutex());
        last_capture_slot() = std::move(section);
    }
    return capture_counter().fetch_add(1, std::memory_order_seq_cst) + 1;
}

std::optional<ManagerSection> last_capture() {
    std::lock_guard<std::mutex> lock(capture_mutex());
    return last_capture_slot();
}

std::optional<ManagerSection> take_capture() {
    std::lock_guard<std::mutex> lock(capture_mutex());
    std::optional<ManagerSection> out = std::move(last_capture_slot());
    last_capture_slot().reset();
    return out;
}

std::uint64_t capture_count() {
    return capture_counter().load(std::memory_order_seq_cst);
}

void clear_capture() {
    std::lock_guard<std::mutex> lock(capture_mutex());
    last_capture_slot().reset();
}

} // namespace marmel::session
