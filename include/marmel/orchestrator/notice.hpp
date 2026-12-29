// SPDX-License-Identifier: AGPL-3.0-only
// Steer notice correlation, bounded worker inboxes with TTL expiry, explicit
// notice-id reply routing, and arbitrator-mediated reply evaluation.
// Rust origin: src/orchestrator/notice.rs.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/harness/common.hpp"
#include "marmel/json.hpp"
#include "marmel/llm/client.hpp"

namespace marmel::orchestrator::notice {

inline constexpr std::uint64_t NOTICE_TTL_MS = 60ULL * 60ULL * 1000ULL;
inline constexpr std::uint64_t INBOX_IDLE_TTL_MS = NOTICE_TTL_MS;
inline constexpr std::size_t INBOX_CAPACITY = 64;
inline constexpr std::size_t MAX_INBOX_KEYS = 256;
inline constexpr std::size_t REPLIED_NOTICES_CAP = 64;

struct SteerNotice {
    std::string notice_id;
    std::string user_inquiry;
    std::string target_worker;
    std::uint64_t created_at_ms = 0;

    Json to_json() const;
    static std::optional<SteerNotice> from_json(const Json& j);
    bool operator==(const SteerNotice& o) const = default;
};

struct SteerNoticeReply {
    std::string notice_id;
    std::string worker_tag;
    std::string reply_message;
    std::uint64_t replied_at_ms = 0;

    Json to_json() const;
    static std::optional<SteerNoticeReply> from_json(const Json& j);
    bool operator==(const SteerNoticeReply& o) const = default;
};

struct WorkerReplyEvaluation {
    std::string decision; // "SynthesizeResponse" | "AskFollowUp"
    std::optional<std::string> response;
    std::optional<std::string> follow_up_prompt;
    std::optional<std::string> user_status;

    bool operator==(const WorkerReplyEvaluation& o) const = default;
};

struct WorkerRoutingIdentity {
    std::string effective_key;
    std::string natural_key;
    std::string agent_name;
    std::optional<std::string> task_id;

    bool routes(std::string_view address) const;
};

WorkerRoutingIdentity worker_routing_identity(std::string_view worker_tag);

enum class NoticeReplyRejectionKind {
    MissingNoticeId,
    UnknownNoticeId,
    AlreadyReplied,
    WorkerMismatch,
};

struct NoticeReplyRejection {
    NoticeReplyRejectionKind kind = NoticeReplyRejectionKind::UnknownNoticeId;
    std::string code;
    std::string message;
    bool operator==(const NoticeReplyRejection& o) const = default;
};

struct NoticeLifecycleStats {
    std::uint64_t expired_notices = 0;
    std::uint64_t capacity_evicted = 0;
    std::uint64_t reclaimed_inboxes = 0;
};

std::uint64_t seed_notice_id_floor(std::uint64_t floor);
std::uint64_t notice_id_floor();
std::string next_notice_id();

std::uint64_t notice_now_ms();
std::uint64_t notice_age_ms(const SteerNotice& notice);
bool is_notice_expired(const SteerNotice& notice);
void advance_notice_clock_ms(std::int64_t delta_ms);
void reset_notice_clock_for_test();
void clear_all_notices_for_test();

NoticeLifecycleStats notice_lifecycle_stats();

/// Post a notice to a target worker inbox; returns evicted notice IDs (if overflowed).
std::vector<std::string> post_notice_to_worker_tracked(SteerNotice notice);
void post_notice_to_worker(SteerNotice notice);

/// Drain all non-expired notices addressed to `worker_tag`.
std::vector<SteerNotice> drain_notices_for_worker(std::string_view worker_tag);

/// Format drained notices for injection into a specialist prompt (includes `ID: <notice-id>`).
std::string format_notices_for_worker(const std::vector<SteerNotice>& notices);

/// Reclaim empty worker notice inboxes matching `worker_key` on worker completion/retirement.
void reclaim_worker_inbox(std::string_view worker_key);

/// Validate and record a worker's reply via `reply_to_arbitrator`.
struct RecordReplyOutcome {
    std::optional<SteerNoticeReply> reply;
    std::optional<NoticeReplyRejection> rejection;
    bool is_ok() const noexcept { return reply.has_value(); }
};

RecordReplyOutcome record_worker_reply_for_notice(std::string_view notice_id,
                                                  std::string_view worker_tag,
                                                  std::string_view reply_message);
std::optional<SteerNoticeReply> get_worker_reply(std::string_view notice_id);
std::optional<SteerNotice> get_pending_notice(std::string_view notice_id);
std::vector<SteerNotice> all_pending_notices();

/// Arbitrator-mediated evaluation of a worker's reply (calls LLM via NoticeEval reserve slot).
WorkerReplyEvaluation evaluate_worker_reply(const llm::ChatClient& client,
                                            const SteerNotice& notice,
                                            const SteerNoticeReply& reply,
                                            const std::shared_ptr<harness::HarnessStats>& stats = nullptr);

} // namespace marmel::orchestrator::notice
