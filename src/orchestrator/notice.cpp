// SPDX-License-Identifier: AGPL-3.0-only
// Steer notice correlation, bounded worker inboxes with TTL expiry, explicit
// notice-id reply routing, and arbitrator-mediated reply evaluation.
// Rust origin: src/orchestrator/notice.rs.

#include "marmel/orchestrator/notice.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/llm/thinking.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::orchestrator::notice {

namespace {

constexpr std::size_t LIFECYCLE_LOG_ID_SAMPLE = 5;
constexpr std::uint64_t WARN_VERBOSITY = 5;
constexpr std::uint64_t WARN_EVERY = 10;
constexpr char WORKER_KEY_DISAMBIGUATOR = '#';
constexpr char WORKER_KEY_SEGMENT = '-';

struct Inbox {
    std::vector<SteerNotice> notices;
    std::uint64_t last_touched_ms = 0;
};

struct StoredReply {
    SteerNoticeReply reply;
    std::uint64_t seq = 0;
};

struct NoticeStorage {
    std::mutex mu;
    std::map<std::string, SteerNotice> pending_notices;
    std::map<std::string, Inbox> worker_inboxes;
    std::map<std::string, StoredReply> replied_notices;
};

NoticeStorage& storage() {
    static NoticeStorage st;
    return st;
}

std::atomic<std::uint64_t>& next_notice_id_counter() {
    static std::atomic<std::uint64_t> counter{1};
    return counter;
}

std::atomic<std::int64_t>& clock_offset_ms() {
    static std::atomic<std::int64_t> offset{0};
    return offset;
}

std::atomic<std::uint64_t>& replied_seq_counter() {
    static std::atomic<std::uint64_t> seq{0};
    return seq;
}

std::atomic<std::uint64_t>& expired_notice_total() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& capacity_evicted_total() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& reclaimed_inbox_total() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& expiry_warn_seq() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& overflow_warn_seq() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& eviction_warn_seq() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::atomic<std::uint64_t>& reply_warn_seq() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

std::string trim_lower(std::string_view s) {
    return text_util::to_ascii_lower(text_util::trim(s));
}

void warn_lifecycle(std::atomic<std::uint64_t>& counter, const std::string& message) {
    const std::uint64_t occurrence = counter.fetch_add(1, std::memory_order_relaxed);
    if (occurrence < WARN_VERBOSITY || occurrence % WARN_EVERY == 0) {
        async::log_warn("marmel::notice", message);
    }
}

std::string id_sample(const std::vector<std::string>& ids) {
    std::string out;
    const std::size_t count = std::min(ids.size(), LIFECYCLE_LOG_ID_SAMPLE);
    for (std::size_t i = 0; i < count; ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += ids[i];
    }
    if (ids.size() > LIFECYCLE_LOG_ID_SAMPLE) {
        out += " (+" + std::to_string(ids.size() - LIFECYCLE_LOG_ID_SAMPLE) + " more)";
    }
    return out;
}

std::uint64_t saturating_sub_ms(std::uint64_t a, std::uint64_t b) noexcept {
    return a > b ? (a - b) : 0;
}

struct NoticePruneReport {
    std::size_t expired_dropped = 0;
    std::vector<std::string> expired_ids;
    std::size_t reclaimed_inboxes = 0;
    std::size_t evicted_inbox_keys = 0;
    std::size_t notices_dropped_by_key_eviction = 0;
};

void prune_notice_storage_locked(NoticeStorage& st) {
    const std::uint64_t now_ms = notice_now_ms();
    std::vector<std::string> expired_ids;

    // 1. Expired queued notices and idle empty inbox reclamation.
    for (auto it = st.worker_inboxes.begin(); it != st.worker_inboxes.end();) {
        auto& inbox = it->second;
        std::vector<std::string> expired_here;
        auto new_end = std::remove_if(inbox.notices.begin(), inbox.notices.end(),
                                      [&](const SteerNotice& n) {
                                          const bool alive = saturating_sub_ms(now_ms, n.created_at_ms) <
                                                             NOTICE_TTL_MS;
                                          if (!alive) {
                                              expired_here.push_back(n.notice_id);
                                          }
                                          return !alive;
                                      });
        inbox.notices.erase(new_end, inbox.notices.end());
        const bool had_expired = !expired_here.empty();
        expired_ids.insert(expired_ids.end(), expired_here.begin(), expired_here.end());

        const bool now_empty = inbox.notices.empty();
        const bool idle = saturating_sub_ms(now_ms, inbox.last_touched_ms) >= INBOX_IDLE_TTL_MS;
        if (now_empty && (had_expired || idle)) {
            reclaimed_inbox_total().fetch_add(1, std::memory_order_relaxed);
            it = st.worker_inboxes.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Expired pending notices.
    for (auto it = st.pending_notices.begin(); it != st.pending_notices.end();) {
        if (saturating_sub_ms(now_ms, it->second.created_at_ms) >= NOTICE_TTL_MS) {
            expired_ids.push_back(it->first);
            it = st.pending_notices.erase(it);
        } else {
            ++it;
        }
    }

    std::sort(expired_ids.begin(), expired_ids.end());
    expired_ids.erase(std::unique(expired_ids.begin(), expired_ids.end()), expired_ids.end());
    if (!expired_ids.empty()) {
        expired_notice_total().fetch_add(expired_ids.size(), std::memory_order_relaxed);
        warn_lifecycle(
            expiry_warn_seq(),
            "steering notices expired after " + std::to_string(NOTICE_TTL_MS) +
                " ms without being acted on: " + id_sample(expired_ids) + " (" +
                std::to_string(expired_ids.size()) +
                " notice(s) dropped from pending + worker inboxes)");
    }

    // 3. Hard bound on distinct inbox keys (oldest touched evicted first).
    if (st.worker_inboxes.size() > MAX_INBOX_KEYS) {
        std::vector<std::pair<std::string, std::uint64_t>> entries;
        entries.reserve(st.worker_inboxes.size());
        for (const auto& [k, inbox] : st.worker_inboxes) {
            entries.emplace_back(k, inbox.last_touched_ms);
        }
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) {
                return a.second < b.second;
            }
            return a.first < b.first;
        });
        const std::size_t over = entries.size() - MAX_INBOX_KEYS;
        std::vector<std::string> evicted_ids;
        std::size_t evicted_keys = 0;
        for (std::size_t i = 0; i < over; ++i) {
            auto it = st.worker_inboxes.find(entries[i].first);
            if (it != st.worker_inboxes.end()) {
                ++evicted_keys;
                for (const auto& n : it->second.notices) {
                    st.pending_notices.erase(n.notice_id);
                    evicted_ids.push_back(n.notice_id);
                }
                st.worker_inboxes.erase(it);
            }
        }
        if (!evicted_ids.empty()) {
            capacity_evicted_total().fetch_add(evicted_ids.size(), std::memory_order_relaxed);
            warn_lifecycle(
                eviction_warn_seq(),
                "worker-inbox table over its bound of " + std::to_string(MAX_INBOX_KEYS) +
                    " targets: evicted " + std::to_string(evicted_keys) +
                    " stale target(s), dropping " + std::to_string(evicted_ids.size()) +
                    " undelivered notice(s): " + id_sample(evicted_ids));
        }
    }
}

std::string_view strip_terminal_prefix(std::string_view s) noexcept {
    if (s.size() >= tool_names::TERMINAL_PREFIX.size() &&
        s.substr(0, tool_names::TERMINAL_PREFIX.size()) == tool_names::TERMINAL_PREFIX) {
        return s.substr(tool_names::TERMINAL_PREFIX.size());
    }
    return s;
}

notice::WorkerRoutingIdentity worker_routing_identity_impl(std::string_view worker_key) {
    const std::string effective_key = trim_lower(worker_key);
    std::string natural_key = effective_key;
    const auto hash_pos = effective_key.find(WORKER_KEY_DISAMBIGUATOR);
    if (hash_pos != std::string::npos) {
        natural_key = effective_key.substr(0, hash_pos);
    }

    // Split natural_key into (agent_name, task_id)
    std::string agent_name = natural_key;
    std::optional<std::string> task_id;

    // Find the earliest segment boundary where the remainder is a canonical task id
    // (or steer-task-/task- prefix).
    bool found_task = false;
    for (std::size_t idx = 1; idx < natural_key.size(); ++idx) {
        if (natural_key[idx] != WORKER_KEY_SEGMENT) {
            continue;
        }
        const std::string_view tail = std::string_view(natural_key).substr(idx + 1);
        if (tail.empty()) {
            continue;
        }
        if (plan_parse::is_task_id_token(tail) ||
            tail.rfind("steer-task-", 0) == 0 ||
            tail.rfind("task-", 0) == 0) {
            agent_name = natural_key.substr(0, idx);
            task_id = std::string(tail);
            found_task = true;
            break;
        }
    }

    if (!found_task) {
        const auto last_dash = natural_key.rfind(WORKER_KEY_SEGMENT);
        if (last_dash != std::string::npos && last_dash > 0) {
            const std::string_view tail = std::string_view(natural_key).substr(last_dash + 1);
            bool is_synthetic_worker_id = false;
            if (!tail.empty() && tail[0] == 'w' && tail.size() > 1) {
                bool all_digits = true;
                for (std::size_t i = 1; i < tail.size(); ++i) {
                    if (tail[i] < '0' || tail[i] > '9') {
                        all_digits = false;
                        break;
                    }
                }
                is_synthetic_worker_id = all_digits;
            }
            if (is_synthetic_worker_id) {
                agent_name = natural_key.substr(0, last_dash);
            }
        }
    }

    return WorkerRoutingIdentity{
        effective_key,
        std::move(natural_key),
        std::move(agent_name),
        std::move(task_id),
    };
}

bool notice_addresses_worker(const SteerNotice& notice, std::string_view worker_key) {
    const auto replying = worker_routing_identity_impl(worker_key);
    if (replying.routes(notice.target_worker)) {
        return true;
    }
    return worker_routing_identity_impl(notice.target_worker).routes(worker_key);
}

void drop_queued_notice_copies_locked(NoticeStorage& st, const std::string& notice_id) {
    const std::uint64_t now_ms = notice_now_ms();
    for (auto& [k, inbox] : st.worker_inboxes) {
        (void)k;
        const std::size_t before = inbox.notices.size();
        inbox.notices.erase(
            std::remove_if(inbox.notices.begin(), inbox.notices.end(),
                           [&](const SteerNotice& n) { return n.notice_id == notice_id; }),
            inbox.notices.end());
        if (before != inbox.notices.size()) {
            inbox.last_touched_ms = now_ms;
        }
    }
}

constexpr const char* WORKER_REPLY_SYSTEM_PROMPT =
    "You are Marmel's Steer Arbitrator mediating between the user and active specialist workers.\n"
    "The user previously sent a steering inquiry or instruction to a specialist worker.\n"
    "The specialist worker has now replied back to YOU (the Arbitrator).\n"
    "\n"
    "Your role:\n"
    "Evaluate the worker's reply:\n"
    "1. If the worker's reply directly and satisfactorily addresses the user's inquiry, choose 'SynthesizeResponse'.\n"
    "   - In 'response', formulate a direct, factual, and concise answer to the user in the EXACT SAME LANGUAGE as the user's inquiry.\n"
    "   - Be clear, polite, and factual. Zero filler, no conversational meta-disclaimers.\n"
    "2. If the worker's reply is incomplete, ambiguous, contradictory, or raises a concern that requires clarification from the worker before answering the user, choose 'AskFollowUp'.\n"
    "   - In 'follow_up_prompt', specify the clear, targeted question for the worker in English.\n"
    "   - In 'user_status', provide a brief status notice in the user's language (e.g. 'Asking Coder a follow-up to clarify the details...').\n"
    "\n"
    "You MUST output ONLY a valid JSON object matching:\n"
    "{\n"
    "  \"decision\": \"SynthesizeResponse\" | \"AskFollowUp\",\n"
    "  \"response\": \"Direct answer to the user in their language (required if decision is SynthesizeResponse)\",\n"
    "  \"follow_up_prompt\": \"Follow-up question for the worker in English (required if decision is AskFollowUp)\",\n"
    "  \"user_status\": \"Brief status notice for the user (optional for AskFollowUp)\"\n"
    "}";

std::optional<std::string> non_empty_str_field(const Json& obj, const std::string& key) {
    const Json* val = obj.get(key);
    if (!val || !val->is_string()) {
        return std::nullopt;
    }
    std::string_view trimmed = text_util::trim(val->as_string());
    if (trimmed.empty()) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

std::optional<WorkerReplyEvaluation> try_parse_strict_evaluation(std::string_view text) {
    auto parsed = Json::try_parse(text);
    if (!parsed.has_value() || !parsed->is_object()) {
        return std::nullopt;
    }
    std::optional<std::string> decision = non_empty_str_field(*parsed, "decision");
    if (!decision.has_value()) {
        return std::nullopt;
    }
    WorkerReplyEvaluation eval;
    eval.decision = std::move(*decision);
    eval.response = non_empty_str_field(*parsed, "response");
    eval.follow_up_prompt = non_empty_str_field(*parsed, "follow_up_prompt");
    eval.user_status = non_empty_str_field(*parsed, "user_status");
    return eval;
}

std::optional<WorkerReplyEvaluation> parse_worker_reply_evaluation(std::string_view raw_trimmed) {
    if (raw_trimmed.empty()) {
        return std::nullopt;
    }

    // 1. Fenced markdown candidate
    std::optional<std::string_view> fenced_candidate;
    if (raw_trimmed.rfind("```json", 0) == 0) {
        std::string_view rest = raw_trimmed.substr(7);
        while (rest.size() >= 3 && rest.substr(rest.size() - 3) == "```") {
            rest = text_util::trim(rest.substr(0, rest.size() - 3));
            break;
        }
        fenced_candidate = rest;
    } else if (raw_trimmed.rfind("```", 0) == 0) {
        std::string_view rest = text_util::trim(raw_trimmed.substr(3));
        if (rest.size() >= 3 && rest.substr(rest.size() - 3) == "```") {
            rest = text_util::trim(rest.substr(0, rest.size() - 3));
        }
        fenced_candidate = rest;
    }
    if (fenced_candidate.has_value()) {
        if (auto strict = try_parse_strict_evaluation(*fenced_candidate)) {
            return strict;
        }
    }

    // 2. Substring extraction from leading prose with stray '{'
    const auto end_pos = raw_trimmed.rfind('}');
    if (end_pos != std::string_view::npos) {
        const std::string_view head = raw_trimmed.substr(0, end_pos + 1);
        // First pass: strict evaluation parse at each '{'
        std::size_t pos = 0;
        while ((pos = head.find('{', pos)) != std::string_view::npos) {
            if (auto strict = try_parse_strict_evaluation(head.substr(pos))) {
                return strict;
            }
            ++pos;
        }
        // Second pass: relaxed object parse
        pos = 0;
        while ((pos = head.find('{', pos)) != std::string_view::npos) {
            auto parsed = Json::try_parse(head.substr(pos));
            if (parsed.has_value() && parsed->is_object()) {
                auto response = non_empty_str_field(*parsed, "response");
                auto follow_up = non_empty_str_field(*parsed, "follow_up_prompt");
                auto user_status = non_empty_str_field(*parsed, "user_status");
                auto decision = non_empty_str_field(*parsed, "decision");
                if (!decision.has_value()) {
                    if (follow_up.has_value() && !response.has_value()) {
                        decision = "AskFollowUp";
                    } else {
                        decision = "SynthesizeResponse";
                    }
                }
                if (response.has_value() || follow_up.has_value()) {
                    return WorkerReplyEvaluation{
                        std::move(*decision),
                        std::move(response),
                        std::move(follow_up),
                        std::move(user_status),
                    };
                }
            }
            ++pos;
        }
    }

    // 3. Direct parse fallback
    return try_parse_strict_evaluation(raw_trimmed);
}

std::string_view rejection_code(NoticeReplyRejectionKind kind) noexcept {
    switch (kind) {
        case NoticeReplyRejectionKind::MissingNoticeId: return "missing-notice-id";
        case NoticeReplyRejectionKind::UnknownNoticeId: return "unknown-notice-id";
        case NoticeReplyRejectionKind::AlreadyReplied: return "already-replied";
        case NoticeReplyRejectionKind::WorkerMismatch: return "worker-mismatch";
    }
    return "unknown-notice-id";
}

} // namespace

// ---------------------------------------------------------------------------
// JSON serialization
// ---------------------------------------------------------------------------

Json SteerNotice::to_json() const {
    Json obj = Json::object({});
    obj["notice_id"] = notice_id;
    obj["user_inquiry"] = user_inquiry;
    obj["target_worker"] = target_worker;
    obj["created_at_ms"] = created_at_ms;
    return obj;
}

std::optional<SteerNotice> SteerNotice::from_json(const Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto nid = non_empty_str_field(j, "notice_id");
    auto inq = non_empty_str_field(j, "user_inquiry");
    auto tgt = non_empty_str_field(j, "target_worker");
    const Json* created = j.get("created_at_ms");
    if (!nid || !inq || !tgt || !created || !created->is_u64()) {
        return std::nullopt;
    }
    SteerNotice out;
    out.notice_id = std::move(*nid);
    out.user_inquiry = std::move(*inq);
    out.target_worker = std::move(*tgt);
    out.created_at_ms = created->as_u64();
    return out;
}

Json SteerNoticeReply::to_json() const {
    Json obj = Json::object({});
    obj["notice_id"] = notice_id;
    obj["worker_tag"] = worker_tag;
    obj["reply_message"] = reply_message;
    obj["replied_at_ms"] = replied_at_ms;
    return obj;
}

std::optional<SteerNoticeReply> SteerNoticeReply::from_json(const Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    auto nid = non_empty_str_field(j, "notice_id");
    auto wt = non_empty_str_field(j, "worker_tag");
    const Json* msg = j.get("reply_message");
    const Json* rep = j.get("replied_at_ms");
    if (!nid || !wt || !msg || !msg->is_string() || !rep || !rep->is_u64()) {
        return std::nullopt;
    }
    SteerNoticeReply out;
    out.notice_id = std::move(*nid);
    out.worker_tag = std::move(*wt);
    out.reply_message = msg->as_string();
    out.replied_at_ms = rep->as_u64();
    return out;
}

// ---------------------------------------------------------------------------
// WorkerRoutingIdentity
// ---------------------------------------------------------------------------

bool WorkerRoutingIdentity::routes(std::string_view address) const {
    const std::string target = trim_lower(task_id::normalize_task_id_ref(address));
    if (target.empty()) {
        return false;
    }
    if (target == "*" || target == "worker") {
        return true;
    }
    if (target == effective_key || target == natural_key) {
        return true;
    }
    if (target == agent_name ||
        (agent_name.size() > target.size() && agent_name.rfind(target, 0) == 0 &&
         agent_name[target.size()] == WORKER_KEY_SEGMENT)) {
        return true;
    }
    if (task_id.has_value() && plan_parse::task_id_eq(*task_id, target)) {
        return true;
    }
    return false;
}

WorkerRoutingIdentity worker_routing_identity(std::string_view worker_tag) {
    return worker_routing_identity_impl(worker_tag);
}

// ---------------------------------------------------------------------------
// ID generation & lifecycle clock
// ---------------------------------------------------------------------------

std::uint64_t seed_notice_id_floor(std::uint64_t floor) {
    const std::uint64_t target = floor > 1 ? floor : 1;
    auto& counter = next_notice_id_counter();
    std::uint64_t prev = counter.load(std::memory_order_seq_cst);
    while (prev < target &&
           !counter.compare_exchange_weak(prev, target, std::memory_order_seq_cst)) {
    }
    return prev;
}

std::uint64_t notice_id_floor() {
    return next_notice_id_counter().load(std::memory_order_seq_cst);
}

std::string next_notice_id() {
    const std::uint64_t id =
        next_notice_id_counter().fetch_add(1, std::memory_order_seq_cst);
    return "notice-" + std::to_string(id);
}

std::uint64_t notice_now_ms() {
    const std::uint64_t wall_ms = async::epoch_now_ms();
    const std::int64_t offset = clock_offset_ms().load(std::memory_order_relaxed);
    const std::int64_t adjusted = static_cast<std::int64_t>(wall_ms) + offset;
    return adjusted > 0 ? static_cast<std::uint64_t>(adjusted) : 0;
}

std::uint64_t notice_age_ms(const SteerNotice& notice) {
    return saturating_sub_ms(notice_now_ms(), notice.created_at_ms);
}

bool is_notice_expired(const SteerNotice& notice) {
    return notice_age_ms(notice) >= NOTICE_TTL_MS;
}

void advance_notice_clock_ms(std::int64_t delta_ms) {
    clock_offset_ms().fetch_add(delta_ms, std::memory_order_seq_cst);
}

void reset_notice_clock_for_test() {
    clock_offset_ms().store(0, std::memory_order_seq_cst);
}

void clear_all_notices_for_test() {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    st.pending_notices.clear();
    st.worker_inboxes.clear();
    st.replied_notices.clear();
    clock_offset_ms().store(0, std::memory_order_seq_cst);
    expired_notice_total().store(0, std::memory_order_relaxed);
    capacity_evicted_total().store(0, std::memory_order_relaxed);
    reclaimed_inbox_total().store(0, std::memory_order_relaxed);
    expiry_warn_seq().store(0, std::memory_order_relaxed);
    overflow_warn_seq().store(0, std::memory_order_relaxed);
    eviction_warn_seq().store(0, std::memory_order_relaxed);
    reply_warn_seq().store(0, std::memory_order_relaxed);
}

NoticeLifecycleStats notice_lifecycle_stats() {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    NoticeLifecycleStats out;
    out.expired_notices = expired_notice_total().load(std::memory_order_relaxed);
    out.capacity_evicted = capacity_evicted_total().load(std::memory_order_relaxed);
    out.reclaimed_inboxes = reclaimed_inbox_total().load(std::memory_order_relaxed);
    return out;
}

// ---------------------------------------------------------------------------
// Inbox posting, draining, formatting, reclaim
// ---------------------------------------------------------------------------

std::vector<std::string> post_notice_to_worker_tracked(SteerNotice notice) {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    prune_notice_storage_locked(st);

    const std::uint64_t now_ms = notice_now_ms();
    if (notice.notice_id.empty()) {
        notice.notice_id = next_notice_id();
    }
    if (notice.created_at_ms == 0) {
        notice.created_at_ms = now_ms;
    }
    const std::string clean_target = trim_lower(notice.target_worker);
    notice.target_worker = clean_target;

    st.pending_notices[notice.notice_id] = notice;

    auto& inbox = st.worker_inboxes[clean_target];
    inbox.last_touched_ms = now_ms;
    inbox.notices.push_back(notice);

    std::vector<std::string> evicted_ids;
    while (inbox.notices.size() > INBOX_CAPACITY) {
        SteerNotice oldest = std::move(inbox.notices.front());
        inbox.notices.erase(inbox.notices.begin());
        st.pending_notices.erase(oldest.notice_id);
        evicted_ids.push_back(std::move(oldest.notice_id));
    }

    if (!evicted_ids.empty()) {
        capacity_evicted_total().fetch_add(evicted_ids.size(), std::memory_order_relaxed);
        warn_lifecycle(
            overflow_warn_seq(),
            "inbox for '" + clean_target + "' exceeded its capacity of " +
                std::to_string(INBOX_CAPACITY) + ": dropped the " +
                std::to_string(evicted_ids.size()) +
                " oldest undelivered notice(s) (" + id_sample(evicted_ids) +
                ") — newest steering instructions win, and the dropped ids are no longer "
                "pending, so a reply to them is rejected explicitly");
    }

    return evicted_ids;
}

void post_notice_to_worker(SteerNotice notice) {
    (void)post_notice_to_worker_tracked(std::move(notice));
}

std::vector<SteerNotice> drain_notices_for_worker(std::string_view worker_tag) {
    auto& st = storage();
    std::vector<SteerNotice> delivered;
    const WorkerRoutingIdentity identity = worker_routing_identity_impl(worker_tag);

    {
        std::lock_guard<std::mutex> lock(st.mu);
        prune_notice_storage_locked(st);

        std::vector<std::string> matched_keys;
        for (const auto& [k, inbox] : st.worker_inboxes) {
            (void)inbox;
            if (identity.routes(k)) {
                matched_keys.push_back(k);
            }
        }

        for (const auto& key : matched_keys) {
            auto it = st.worker_inboxes.find(key);
            if (it != st.worker_inboxes.end()) {
                if (it->second.notices.empty()) {
                    reclaimed_inbox_total().fetch_add(1, std::memory_order_relaxed);
                } else {
                    for (auto& n : it->second.notices) {
                        delivered.push_back(std::move(n));
                    }
                }
                st.worker_inboxes.erase(it);
            }
        }
    }

    std::stable_sort(delivered.begin(), delivered.end(),
                     [](const SteerNotice& a, const SteerNotice& b) {
                         return a.created_at_ms < b.created_at_ms;
                     });
    return delivered;
}

std::string format_notices_for_worker(const std::vector<SteerNotice>& notices) {
    if (notices.empty()) {
        return {};
    }
    std::string out;
    for (std::size_t i = 0; i < notices.size(); ++i) {
        if (i > 0) {
            out += "\n\n";
        }
        const auto& n = notices[i];
        out += "[Steering Notice from Arbitrator — ID: " + n.notice_id + "]:\n\"" +
               n.user_inquiry + "\"\n\n";
        out += "To reply to the Arbitrator regarding this notice, invoke the `" +
               std::string(tool_names::TOOL_REPLY_TO_ARBITRATOR) + "` tool with `notice_id: \"" +
               n.notice_id + "\"` and your `message`.\n";
        out += "Reply to this notice id only — a reply naming another id, or no id, is rejected.\n";
        out += "IMPORTANT: Replying resolves this notice (single-shot per notice). Do NOT send "
               "an interim acknowledgment; reply ONLY when you have completed your work and "
               "have your final answer or findings ready.";
    }
    return out;
}

namespace marmel::orchestrator::notice {

void reclaim_worker_inbox(std::string_view worker_key) {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    const WorkerRoutingIdentity identity = worker_routing_identity_impl(worker_key);
    std::vector<std::string> keys;
    for (const auto& [k, inbox] : st.worker_inboxes) {
        if (inbox.notices.empty() && identity.routes(k)) {
            keys.push_back(k);
        }
    }
    for (const auto& key : keys) {
        auto it = st.worker_inboxes.find(key);
        if (it != st.worker_inboxes.end() && it->second.notices.empty()) {
            st.worker_inboxes.erase(it);
            reclaimed_inbox_total().fetch_add(1, std::memory_order_relaxed);
        }
    }
}

} // namespace marmel::orchestrator::notice

// ---------------------------------------------------------------------------
// Reply recording & queries
// ---------------------------------------------------------------------------

RecordReplyOutcome record_worker_reply_for_notice(std::string_view notice_id,
                                                  std::string_view worker_tag,
                                                  std::string_view reply_message) {
    const std::string clean_worker(text_util::trim(worker_tag));
    const std::string clean_notice(text_util::trim(notice_id));

    auto reject = [&](NoticeReplyRejectionKind kind, std::string msg) -> RecordReplyOutcome {
        async::log_warn(
            "marmel::notice",
            "specialist reply from worker '" + clean_worker + "' rejected (" +
                std::string(rejection_code(kind)) + "): " + msg);
        NoticeReplyRejection rej;
        rej.kind = kind;
        rej.code = std::string(rejection_code(kind));
        rej.message = std::move(msg);
        RecordReplyOutcome out;
        out.rejection = std::move(rej);
        return out;
    };

    if (clean_notice.empty()) {
        return reject(
            NoticeReplyRejectionKind::MissingNoticeId,
            "a reply must carry an explicit `notice_id` naming the steering notice it answers "
            "(the id shown in the delivered notice); no notice is guessed");
    }

    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);

    auto pending_it = st.pending_notices.find(clean_notice);
    if (pending_it == st.pending_notices.end()) {
        if (st.replied_notices.count(clean_notice) > 0) {
            return reject(
                NoticeReplyRejectionKind::AlreadyReplied,
                "notice '" + clean_notice + "' was already resolved by an earlier reply (second "
                "reply from worker '" + clean_worker + "' ignored)");
        }
        return reject(
            NoticeReplyRejectionKind::UnknownNoticeId,
            "notice '" + clean_notice + "' is not pending for worker '" + clean_worker +
                "' (unknown, expired, or dropped before this reply) — no notice was guessed "
                "instead");
    }

    SteerNotice notice = pending_it->second;
    if (!notice_addresses_worker(notice, clean_worker)) {
        return reject(
            NoticeReplyRejectionKind::WorkerMismatch,
            "notice '" + clean_notice + "' is pending but addressed to '" +
                notice.target_worker + "', not to the replying worker '" + clean_worker + "'");
    }

    st.pending_notices.erase(pending_it);
    drop_queued_notice_copies_locked(st, notice.notice_id);

    const std::uint64_t now_ms = notice_now_ms();
    const std::uint64_t seq = replied_seq_counter().fetch_add(1, std::memory_order_seq_cst);

    SteerNoticeReply reply;
    reply.notice_id = notice.notice_id;
    reply.worker_tag = clean_worker;
    reply.reply_message = std::string(reply_message);
    reply.replied_at_ms = now_ms;

    st.replied_notices[notice.notice_id] = StoredReply{reply, seq};

    if (st.replied_notices.size() > REPLIED_NOTICES_CAP) {
        std::vector<std::pair<std::string, std::uint64_t>> oldest;
        oldest.reserve(st.replied_notices.size());
        for (const auto& [id, sr] : st.replied_notices) {
            oldest.emplace_back(id, sr.seq);
        }
        std::sort(oldest.begin(), oldest.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) {
                return a.second < b.second;
            }
            return a.first < b.first;
        });
        const std::size_t over = oldest.size() - REPLIED_NOTICES_CAP;
        for (std::size_t i = 0; i < over; ++i) {
            st.replied_notices.erase(oldest[i].first);
        }
        warn_lifecycle(
            reply_warn_seq(),
            "reply store exceeded its bound of " + std::to_string(REPLIED_NOTICES_CAP) +
                ": dropped the " + std::to_string(over) +
                " oldest recorded specialist reply/replies");
    }

    RecordReplyOutcome out;
    out.reply = std::move(reply);
    return out;
}

std::optional<SteerNoticeReply> get_worker_reply(std::string_view notice_id) {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.replied_notices.find(std::string(text_util::trim(notice_id)));
    if (it == st.replied_notices.end()) {
        return std::nullopt;
    }
    return it->second.reply;
}

std::optional<SteerNotice> get_pending_notice(std::string_view notice_id) {
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.pending_notices.find(std::string(text_util::trim(notice_id)));
    if (it == st.pending_notices.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<SteerNotice> all_pending_notices() {
    std::vector<SteerNotice> out;
    auto& st = storage();
    std::lock_guard<std::mutex> lock(st.mu);
    out.reserve(st.pending_notices.size());
    for (const auto& [k, n] : st.pending_notices) {
        (void)k;
        out.push_back(n);
    }
    std::sort(out.begin(), out.end(), [](const SteerNotice& a, const SteerNotice& b) {
        if (a.created_at_ms != b.created_at_ms) {
            return a.created_at_ms < b.created_at_ms;
        }
        return a.notice_id < b.notice_id;
    });
    return out;
}

// ---------------------------------------------------------------------------
// Arbitrator-mediated reply evaluation
// ---------------------------------------------------------------------------

WorkerReplyEvaluation evaluate_worker_reply(const llm::ChatClient& client,
                                            const SteerNotice& notice,
                                            const SteerNoticeReply& reply,
                                            const std::shared_ptr<harness::HarnessStats>& stats) {
    const std::string user_prompt =
        "Original User Inquiry:\n\"" + notice.user_inquiry +
        "\"\n\nSpecialist Worker [" + reply.worker_tag +
        "] Reply to Arbitrator:\n\"" + reply.reply_message +
        "\"\n\nPlease output your evaluation JSON.";

    types::ChatRequest req;
    req.model = client.model();
    req.messages = {
        types::Message::system(WORKER_REPLY_SYSTEM_PROMPT),
        types::Message::user(user_prompt),
    };
    req.temperature = 0.0f;
    req.top_p = 0.9f;
    req.stream = true;
    req.enable_thinking = false;
    req.reasoning_effort = std::nullopt;
    req.tools = std::nullopt;

    std::string full_accum;
    pool::CallContext call_ctx;
    call_ctx.call_class = pool::CallClass::NoticeEval;
    call_ctx.agent = reply.worker_tag;
    if (auto prev_ctx = pool::current_call_context(); prev_ctx.has_value()) {
        call_ctx.task_id = prev_ctx->task_id;
    }
    pool::ScopedCallContext ctx_scope(std::move(call_ctx));

    auto result = client.chat_stream(
        req,
        [&](std::string_view chunk) {
            full_accum.append(chunk);
            return true;
        },
        nullptr);

    std::string raw;
    if (result.is_ok() && result.reply.has_value() &&
        !text_util::trim(result.reply->content).empty()) {
        raw = result.reply->content;
    } else {
        raw = full_accum;
    }

    const auto demuxed = llm::demux_stream(raw);
    std::string_view raw_trimmed_view =
        !text_util::trim(demuxed.content()).empty() ? text_util::trim(demuxed.content())
                                                    : text_util::trim(demuxed.thinking());
    const std::string raw_trimmed(raw_trimmed_view);

    if (auto parsed = parse_worker_reply_evaluation(raw_trimmed)) {
        if (stats) {
            stats->record_steer_arbitration();
        }
        return *parsed;
    }

    const bool looks_like_json =
        (!raw_trimmed.empty() && raw_trimmed[0] == '{') ||
        raw_trimmed.rfind("```", 0) == 0 ||
        raw_trimmed.find("\"decision\"") != std::string::npos;

    std::string fallback_resp;
    if (!raw_trimmed.empty() && !looks_like_json) {
        fallback_resp = raw_trimmed;
    } else {
        fallback_resp = "Specialist [" + reply.worker_tag + "] explains: " + reply.reply_message;
    }
    if (stats) {
        stats->record_steer_arbitration();
    }

    WorkerReplyEvaluation eval;
    eval.decision = "SynthesizeResponse";
    eval.response = std::move(fallback_resp);
    eval.follow_up_prompt = std::nullopt;
    eval.user_status = std::nullopt;
    return eval;
}

} // namespace marmel::orchestrator::notice
