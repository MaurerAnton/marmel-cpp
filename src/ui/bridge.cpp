// SPDX-License-Identifier: AGPL-3.0-only
// Bridge between LLM streaming turns, interactive renderer, and steer arbitration.
// Rust origin: src/ui/bridge/{mod,action,arbiter,drain,sink,steer}.rs.
#include "marmel/ui/bridge.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/common.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/delegate.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/preemption.hpp"
#include "marmel/orchestrator/steer.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/ui/events.hpp"
#include "marmel/ui/helpers.hpp"
#include "marmel/ui/renderer.hpp"
#include "marmel/ui/transcript.hpp"

namespace marmel::ui::bridge {
namespace {

constexpr std::string_view SLEEP_NOTICE_STARTED_PREFIX = "Steering arbitrator sleeping for ";
constexpr std::string_view SLEEP_NOTICE_WOKE_PREFIX = "Steering arbitrator woke up after ";
constexpr std::string_view ARBITER_SLEEP_DELTA_STARTED = "\n[Steering Arbitrator sleeping for ";
constexpr std::string_view ARBITER_SLEEP_DELTA_WOKE =
    "[Steering Arbitrator woke up after ";
constexpr std::string_view ARBITER_SLEEP_DELTA_CANCELLED =
    "[Steering Arbitrator sleep cancelled]\n";

std::string normalize_decision_str(const std::optional<std::string>& raw) {
    if (!raw.has_value()) return {};
    std::string key;
    key.reserve(raw->size());
    for (char c : *raw) {
        if (c == ' ' || c == '_' || c == '-') continue;
        if (c >= 'A' && c <= 'Z') {
            key.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            key.push_back(c);
        }
    }
    if (key == "responddirectly" || key == "respond") return "RespondDirectly";
    if (key == "forwardtoworker" || key == "forwardnotice" || key == "forward") {
        return "ForwardToWorker";
    }
    if (key == "delegatetask" || key == "delegate") return "DelegateTask";
    if (key == "abortimmediately" || key == "abort") return "AbortImmediately";
    if (key == "approveplan" || key == "approve") return "ApprovePlan";
    if (key == "rejectplan" || key == "reject") return "RejectPlan";
    if (key == "queueandcontinue" || key == "queue") return "QueueAndContinue";
    if (key == "sleep") return "Sleep";
    return {};
}

bool is_broadcast_token(std::string_view token) {
    std::string lower = text_util::to_ascii_lower(token);
    return lower == "*" || lower == "worker";
}

std::string sleep_notice_status_started(std::uint64_t secs) {
    return std::string(SLEEP_NOTICE_STARTED_PREFIX) + std::to_string(secs) + "s...";
}
std::string sleep_notice_status_woke(std::uint64_t secs, std::string_view suffix) {
    return std::string(SLEEP_NOTICE_WOKE_PREFIX) + std::to_string(secs) + "s \xE2\x80\x94 " +
           std::string(suffix);
}
std::string sleep_notice_status_capped(std::size_t extensions,
                                       std::uint64_t slept_secs) {
    return "Steering arbitrator sleep budget exhausted after " +
           std::to_string(extensions) + " extension(s) / " + std::to_string(slept_secs) +
           "s \xE2\x80\x94 not extending the sleep (limit " +
           std::to_string(MAX_CHAINED_SLEEP_EXTENSIONS) + " extension(s), " +
           std::to_string(MAX_CHAINED_SLEEP_SECONDS) + "s)";
}
std::string sleep_notice_delta_started(std::uint64_t secs) {
    return std::string(ARBITER_SLEEP_DELTA_STARTED) + std::to_string(secs) + "s...]\n";
}
std::string sleep_notice_delta_woke(std::uint64_t secs) {
    return std::string(ARBITER_SLEEP_DELTA_WOKE) + std::to_string(secs) +
           "s \xE2\x80\x94 re-evaluating status...]\n\n";
}
std::string sleep_notice_delta_capped(std::size_t extensions, std::uint64_t slept_secs) {
    return "[Steering Arbitrator sleep budget exhausted after " + std::to_string(extensions) +
           " extension(s) / " + std::to_string(slept_secs) +
           "s \xE2\x80\x94 proceeding without further sleep]\n\n";
}

std::string sleep_stop_reason_text(SleepStop stop,
                                   std::size_t extensions,
                                   std::uint64_t total_secs) {
    switch (stop) {
        case SleepStop::MaxExtensions:
            return "chained sleep stopped after " + std::to_string(extensions) +
                   " sleep extension(s) \xE2\x80\x94 the documented limit is " +
                   std::to_string(MAX_CHAINED_SLEEP_EXTENSIONS) +
                   " per steering instruction";
        case SleepStop::MaxSeconds:
            return "chained sleep stopped at the HardCap deadline \xE2\x80\x94 " +
                   std::to_string(total_secs) + "s slept of a " +
                   std::to_string(MAX_CHAINED_SLEEP_SECONDS) + "s cumulative budget";
        case SleepStop::Cancel:
            return "chained sleep stopped at the Cancel deadline \xE2\x80\x94 " +
                   std::to_string(total_secs) + "s slept of a " +
                   std::to_string(MAX_CHAINED_SLEEP_SECONDS) + "s cumulative budget";
        case SleepStop::None:
            return {};
    }
    return {};
}

std::vector<std::pair<std::string, std::string>> posted_notices_pairs(
    const std::vector<ForwardOutcome>& outcomes) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& o : outcomes) {
        if (o.forwarded) {
            out.emplace_back(o.notice_id, o.target);
        }
    }
    return out;
}

std::vector<std::string> unroutable_tokens(const std::vector<ForwardOutcome>& outcomes) {
    std::vector<std::string> out;
    for (const auto& o : outcomes) {
        if (!o.forwarded) {
            out.push_back(o.target);
        }
    }
    return out;
}

std::string recorded_response_for_decision(
    const std::optional<orchestrator::SteerDecision>& decision,
    const std::optional<std::string>& synthesized,
    const std::vector<std::pair<std::string, std::string>>& forwarded,
    const std::vector<std::string>& unroutable) {
    auto with_prefix = [](const std::optional<std::string>& note, const std::string& text) {
        if (note.has_value()) {
            std::string_view trimmed = text_util::trim(*note);
            if (!trimmed.empty()) {
                return std::string(trimmed) + " \xE2\x80\x94 " + text;
            }
        }
        return text;
    };
    if (synthesized.has_value()) {
        return *synthesized;
    }
    if (!decision.has_value()) {
        return "No decision";
    }
    const auto& d = *decision;
    std::string norm = normalize_decision_str(d.decision);
    if (norm == "ForwardToWorker") {
        if (!forwarded.empty()) {
            std::string pending;
            for (std::size_t i = 0; i < forwarded.size(); ++i) {
                if (i > 0) pending += ", ";
                pending += "Forwarded notice " + forwarded[i].first + " to " + forwarded[i].second +
                           " (awaiting specialist reply)";
            }
            return with_prefix(d.response, pending);
        }
        if (!unroutable.empty()) {
            std::string detail = "notice not forwarded: ";
            for (std::size_t i = 0; i < unroutable.size(); ++i) {
                if (i > 0) detail += "; ";
                detail += "no active specialist is addressed by '" + unroutable[i] + "'";
            }
            detail += " (nothing is awaiting a specialist reply)";
            return with_prefix(d.response, detail);
        }
        return with_prefix(
            d.response,
            "ForwardToWorker decision carried no forwarded notice (nothing is awaiting a specialist reply)");
    }
    if (norm == "Sleep" && !d.response.has_value()) {
        return "Slept for " + std::to_string(clamped_sleep_secs(d.sleep_seconds)) + "s";
    }
    if (d.response.has_value()) {
        return *d.response;
    }
    return "Decision: " + d.decision;
}

std::string deliverable_verdict_line_from_deliverable(std::string_view task_id,
                                                      const agents::Deliverable& deliverable) {
    std::string_view task = text_util::trim(task_id);
    auto lead = [task](std::string_view marker_str) -> std::string {
        if (task.empty()) {
            return std::string(marker_str);
        }
        return markers::decorated(marker_str, task);
    };
    if ((deliverable.marker.kind == markers::MissionMarkerKind::Complete ||
         deliverable.marker.kind == markers::MissionMarkerKind::Failed) &&
        markers::has_revocation_marker(deliverable.content)) {
        return lead(markers::REVOCATION_TOKEN);
    }
    switch (deliverable.marker.kind) {
        case markers::MissionMarkerKind::Complete:
            return lead(markers::MARKER_COMPLETE);
        case markers::MissionMarkerKind::Failed:
            return std::string(markers::MARKER_FAILED) + ": " +
                   std::string(text_util::trim(deliverable.marker.reason));
        case markers::MissionMarkerKind::Replan:
            return lead(markers::MARKER_REPLAN) + ": " +
                   std::string(text_util::trim(deliverable.marker.reason));
    }
    return lead(markers::MARKER_COMPLETE);
}

void queue_steer_to(std::vector<std::string>* steer_queue,
                    Renderer* renderer,
                    const SteerTrace& trace,
                    const std::string& queued_text) {
    if (steer_queue) {
        steer_queue->push_back(queued_text);
    }
    if (renderer) {
        renderer->note_steer(trace);
    }
}

std::string format_steering_history_snapshot(
    const std::shared_ptr<SharedSteeringHistory>& hist) {
    if (!hist) return "None";
    auto entries = hist->snapshot();
    if (entries.empty()) return "None";
    std::string out;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) out += "\n";
        out += "User: " + entries[i].first + "\nArbitrator: " + entries[i].second;
    }
    return out;
}

bool cancel_addressed_workers(std::optional<std::string_view> agent,
                              std::optional<std::string_view> task) {
    auto keys = addressed_worker_keys(agent, task);
    for (const auto& key : keys) {
        orchestrator::cancel_worker(key);
    }
    return !keys.empty();
}

agents::Deliverable run_delegated_subtask_sync(
    const std::shared_ptr<orchestrator::OrchestratorManager>& orch,
    agents::Agent agent,
    std::string_view task_id,
    std::string_view prompt,
    const std::shared_ptr<harness::HarnessStats>& /*stats*/) {
    agents::DelegationRequest req;
    req.agent_name = agent;
    req.prompt = std::string(prompt);
    req.task_id = std::string(task_id);
    orchestrator::DelegationResult res;
    if (orch) {
        res = orch->delegate(req);
    } else {
        auto spec = agents::make_specialist(agent);
        if (!spec) {
            res.error = orchestrator::DelegationError{
                orchestrator::DelegationErrorKind::UnknownRole,
                "no specialist available"};
        } else {
            auto role_prompt = agents::agent_system_prompt(agent);
            auto ctx = agents::IsolatedContext::from_request(role_prompt, req);
            async::CancelToken cancel = orchestrator::global_cancellation_token();
            res.deliverable = spec->run(ctx, cancel);
        }
    }
    if (res.deliverable.has_value()) {
        return *res.deliverable;
    }
    std::string reason = res.error.has_value() ? res.error->message : std::string("unknown error");
    return agents::Deliverable{
        markers::MissionMarker::make_failed(reason),
        "Execution failed: " + reason,
        std::string(task_id)};
}

struct SleepChainState {
    SleepBudget budget;
    SleepStop stop = SleepStop::None;
};

std::optional<std::uint64_t> allow_sleep_at(const SleepBudget& budget,
                                            std::uint64_t requested_secs,
                                            SleepStop& stop_out) {
    if (budget.extensions >= MAX_CHAINED_SLEEP_EXTENSIONS) {
        stop_out = SleepStop::MaxExtensions;
        return std::nullopt;
    }
    std::uint64_t remaining =
        MAX_CHAINED_SLEEP_SECONDS > budget.total_secs
            ? (MAX_CHAINED_SLEEP_SECONDS - budget.total_secs)
            : 0;
    if (remaining < tool_args::SLEEP_MIN_SECS) {
        stop_out = SleepStop::MaxSeconds;
        return std::nullopt;
    }
    std::uint64_t clamped = std::min(requested_secs, remaining);
    if (clamped < tool_args::SLEEP_MIN_SECS) clamped = tool_args::SLEEP_MIN_SECS;
    return clamped;
}

std::optional<std::uint64_t> host_sleep_secs_for(const SleepChainState& chain,
                                                 std::uint64_t requested_secs) {
    if (chain.stop != SleepStop::None || chain.budget.extensions >= MAX_CHAINED_SLEEP_EXTENSIONS) {
        return std::nullopt;
    }
    std::uint64_t remaining =
        MAX_CHAINED_SLEEP_SECONDS > chain.budget.total_secs
            ? (MAX_CHAINED_SLEEP_SECONDS - chain.budget.total_secs)
            : 0;
    if (remaining < tool_args::SLEEP_MIN_SECS) return std::nullopt;
    std::uint64_t clamped = std::min(requested_secs, remaining);
    if (clamped < tool_args::SLEEP_MIN_SECS) clamped = tool_args::SLEEP_MIN_SECS;
    return clamped;
}

std::string durable_reason_for(const SleepChainState& chain) {
    std::string out =
        "steering arbitrator finished sleeping without acting on the instruction (" +
        std::to_string(chain.budget.extensions) + " sleep extension(s), " +
        std::to_string(chain.budget.total_secs) + "s slept)";
    if (chain.stop != SleepStop::None) {
        out += " \xE2\x80\x94 " +
               sleep_stop_reason_text(chain.stop, chain.budget.extensions,
                                      chain.budget.total_secs);
    }
    return out;
}

std::string durable_steer_status_for(std::string_view reason) {
    return "Steering instruction carried to the next seam \xE2\x80\x94 " + std::string(reason);
}

/// Run one complete steering arbitration synchronously, emitting progress directly to
/// `renderer` (when non-null) or to `channel` (when non-null).
struct ArbitrationRunResult {
    std::optional<orchestrator::SteerDecision> decision;
    bool sleep_cancelled = false;
    SleepChainState sleep;
};

ArbitrationRunResult run_steering_arbitration(
    const std::shared_ptr<llm::ChatClient>& client,
    const std::shared_ptr<harness::HarnessStats>& stats,
    const std::shared_ptr<SharedSteeringHistory>& steering_history,
    std::string_view user_msg,
    std::string_view main_goal,
    Renderer* renderer,
    const std::shared_ptr<SteerArbChannel>& channel) {
    ArbitrationRunResult result;
    std::size_t round = 0;

    while (round < MAX_ARBITRATION_ROUNDS) {
        ++round;
        if (renderer) {
            renderer->on_event(Event::status("Stream paused \xE2\x80\x94 evaluating steering instruction..."));
            (void)renderer->flush();
        }

        manager::Plan default_plan;
        std::string plan_content;
        if (auto content_opt = default_plan.read(); content_opt.has_value()) {
            plan_content = *content_opt;
        }
        std::string plan_progress_str = format_plan_progress_summary(plan_content);
        std::string active_subtasks_str = format_active_subtasks({});
        if (text_util::trim(active_subtasks_str).empty()) {
            active_subtasks_str = "None";
        }
        bool has_active = orchestrator::has_active_workers();
        std::string orch_status =
            has_active ? "Active (subagents executing)" : "Active (planning/turn)";
        std::string history_str = format_steering_history_snapshot(steering_history);
        std::string effective_msg = (round == 1) ? std::string(user_msg) : wake_up_notice(user_msg);

        orchestrator::SteerContext sctx;
        sctx.main_goal = !text_util::trim(main_goal).empty()
                             ? std::string(text_util::trim(main_goal))
                             : std::string("Execute the user's request safely and completely.");
        sctx.orchestrator_status = orch_status;
        sctx.pending_approval = "None";
        sctx.plan_progress = plan_progress_str;
        sctx.plan_content = plan_content;
        sctx.available_agents = "";
        sctx.steering_history = history_str;
        sctx.user_message = effective_msg;
        sctx.active_subtasks = active_subtasks_str;

        auto on_chunk = [&](std::string_view delta) {
            if (renderer) {
                renderer->on_event(Event::steer_response(std::string(delta)));
                (void)renderer->flush();
            } else if (channel) {
                SteerArbEvent ev;
                ev.kind = SteerArbEventKind::SteerResponse;
                ev.text = std::string(delta);
                channel->push(std::move(ev));
            }
        };

        // Conditionally preempt conflicting specialist streams only when the arbitrator's
        // backend+model pool lacks spare session capacity (upstream arbiter.rs:619-649).
        orchestrator::preemption::PreemptionGuard preempt_guard;
        orchestrator::SteerOutcome out;
        if (client) {
            preempt_guard = orchestrator::preemption::preempt_conflicting_stream_on_backend(
                client->backend_url(), client->model(), effective_msg);
            out = orchestrator::steer::arbitrate_steer_context_stream(
                *client, sctx, has_active, on_chunk, stats, nullptr);
        }
        std::optional<orchestrator::SteerDecision> cur_decision = out.decision;
        if (!cur_decision.has_value() && out.kind == orchestrator::SteerOutcomeKind::SteerImmediately) {
            cur_decision = orchestrator::SteerDecision{};
            cur_decision->decision = "RespondDirectly";
        }

        std::string norm = cur_decision.has_value() ? normalize_decision_str(cur_decision->decision)
                                                    : std::string();
        if (norm == "AbortImmediately" || norm == "RejectPlan") {
            preempt_guard.abort_all();
            orchestrator::cancel_all();
        } else if (cur_decision.has_value()) {
            for (const auto& st : cur_decision->subtasks) {
                auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
                if (action.has_value() && *action == orchestrator::SteerSubtaskAction::Cancel) {
                    preempt_guard.abort_matching(
                        st.agent_name.has_value()
                            ? std::optional<std::string_view>(*st.agent_name)
                            : std::nullopt,
                        st.tool_call_id);
                    (void)cancel_addressed_workers(
                        st.agent_name.has_value()
                            ? std::optional<std::string_view>(*st.agent_name)
                            : std::nullopt,
                        std::optional<std::string_view>(st.tool_call_id));
                }
            }
        }
        preempt_guard.resume_all();

        result.decision = cur_decision;

        if (result.decision.has_value() &&
            normalize_decision_str(result.decision->decision) == "Sleep") {
            std::uint64_t requested = clamped_sleep_secs(result.decision->sleep_seconds);
            SleepStop stop = SleepStop::None;
            auto allowed = allow_sleep_at(result.sleep.budget, requested, stop);
            if (!allowed.has_value()) {
                result.sleep.stop = stop;
                async::log_warn("marmel::ui::bridge",
                                sleep_stop_reason_text(stop, result.sleep.budget.extensions,
                                                       result.sleep.budget.total_secs));
                if (renderer) {
                    renderer->on_event(Event::status(
                        sleep_notice_status_capped(result.sleep.budget.extensions,
                                                   result.sleep.budget.total_secs)));
                    (void)renderer->flush();
                } else if (channel) {
                    SteerArbEvent ev;
                    ev.kind = SteerArbEventKind::SteerResponse;
                    ev.text = sleep_notice_delta_capped(result.sleep.budget.extensions,
                                                        result.sleep.budget.total_secs);
                    channel->push(std::move(ev));
                }
                break;
            }
            std::uint64_t sleep_secs = *allowed;
            if (renderer) {
                renderer->on_event(Event::status(sleep_notice_status_started(sleep_secs)));
                (void)renderer->flush();
            } else if (channel) {
                SteerArbEvent ev;
                ev.kind = SteerArbEventKind::SteerResponse;
                ev.text = sleep_notice_delta_started(sleep_secs);
                channel->push(std::move(ev));
            }
            if (steering_history) {
                std::string note = result.decision->response.value_or("Slept");
                steering_history->push(std::string(user_msg),
                                       note + " (slept for " + std::to_string(sleep_secs) + "s)");
            }
            auto cancel_tok = orchestrator::global_cancellation_token();
            bool was_cancelled = cancel_tok.wait_for(std::chrono::seconds(sleep_secs));
            result.sleep.budget.record(sleep_secs);
            if (was_cancelled) {
                result.sleep_cancelled = true;
                if (renderer) {
                    renderer->on_event(Event::status("Steering arbitrator sleep cancelled"));
                    (void)renderer->flush();
                } else if (channel) {
                    SteerArbEvent ev;
                    ev.kind = SteerArbEventKind::SteerResponse;
                    ev.text = std::string(ARBITER_SLEEP_DELTA_CANCELLED);
                    channel->push(std::move(ev));
                }
                return result;
            }
            if (renderer) {
                renderer->on_event(
                    Event::status(sleep_notice_status_woke(sleep_secs, "re-evaluating status...")));
                (void)renderer->flush();
            } else if (channel) {
                SteerArbEvent ev;
                ev.kind = SteerArbEventKind::SteerResponse;
                ev.text = sleep_notice_delta_woke(sleep_secs);
                channel->push(std::move(ev));
            }
            continue;
        }
        break;
    }
    return result;
}

} // namespace

// ---------------------------------------------------------------------------
// SharedSteeringHistory & SteerArbChannel
// ---------------------------------------------------------------------------

void SharedSteeringHistory::push(std::string question, std::string response) {
    std::lock_guard<std::mutex> lock(mu);
    entries.emplace_back(std::move(question), std::move(response));
}

std::vector<std::pair<std::string, std::string>> SharedSteeringHistory::snapshot() const {
    std::lock_guard<std::mutex> lock(mu);
    return entries;
}

void SharedSteeringHistory::clear() {
    std::lock_guard<std::mutex> lock(mu);
    entries.clear();
}

void SteerArbChannel::push(SteerArbEvent ev) {
    std::lock_guard<std::mutex> lock(mu);
    if (closed) return;
    events.push(std::move(ev));
}

std::vector<SteerArbEvent> SteerArbChannel::drain() {
    std::lock_guard<std::mutex> lock(mu);
    std::vector<SteerArbEvent> out;
    out.reserve(events.size());
    while (!events.empty()) {
        out.push_back(std::move(events.front()));
        events.pop();
    }
    return out;
}

// ---------------------------------------------------------------------------
// Action routing helpers (ui/bridge/action.rs)
// ---------------------------------------------------------------------------

orchestrator::SteerSubtaskAction route_subtask(
    const orchestrator::SteerSubtaskDecision& subtask) {
    auto norm = orchestrator::steer::normalize_steer_subtask_action(subtask.action);
    if (norm.has_value()) {
        return *norm;
    }
    async::log_debug("marmel::ui::bridge",
                     "unrecognized steer subtask action '" + subtask.action + "'");
    return orchestrator::SteerSubtaskAction::ForwardNotice;
}

std::vector<std::string> addressed_worker_keys(std::optional<std::string_view> agent,
                                               std::optional<std::string_view> task) {
    std::string clean_agent =
        text_util::to_ascii_lower(task_id::normalize_task_id_ref(agent.value_or("")));
    std::string clean_task =
        text_util::to_ascii_lower(task_id::normalize_task_id_ref(task.value_or("")));
    if (clean_agent.empty() && clean_task.empty()) {
        return {};
    }
    std::vector<std::string> keys;
    for (const auto& entry : orchestrator::list_active_workers()) {
        auto identity = orchestrator::notice::worker_routing_identity(entry.key);
        std::string authoritative_agent =
            text_util::to_ascii_lower(text_util::trim(entry.info.agent_name));
        if (!authoritative_agent.empty()) {
            identity.agent_name = authoritative_agent;
        }
        if (entry.info.task_id.has_value()) {
            std::string auth_task = text_util::to_ascii_lower(
                task_id::normalize_task_id_ref(*entry.info.task_id));
            if (!auth_task.empty()) {
                identity.task_id = std::move(auth_task);
            }
        }
        bool agent_matches = clean_agent.empty() || identity.routes(clean_agent);
        bool task_matches = clean_task.empty() || identity.routes(clean_task);
        if (agent_matches && task_matches) {
            keys.push_back(entry.key);
        }
    }
    return keys;
}

NoticeTargeting notice_targets(const orchestrator::SteerSubtaskDecision& subtask) {
    std::string_view agent = text_util::trim(subtask.agent_name.value_or(""));
    std::string_view task = text_util::trim(subtask.tool_call_id);
    auto both = addressed_worker_keys(agent, task);
    if (!both.empty()) {
        return {NoticeTargetingKind::SpecificWorkers, std::move(both), {}};
    }
    if (!agent.empty()) {
        auto by_agent = addressed_worker_keys(agent, std::nullopt);
        if (!by_agent.empty()) {
            return {NoticeTargetingKind::SpecificWorkers, std::move(by_agent), {}};
        }
    }
    for (std::string_view token : {task, agent}) {
        if (!token.empty() && is_broadcast_token(token)) {
            return {NoticeTargetingKind::AllActive, {std::string(token)}, std::string(token)};
        }
    }
    std::string token_str = !agent.empty() ? std::string(agent) : std::string(task);
    if (token_str.empty()) {
        token_str = "the arbitrator named no worker";
    }
    return {NoticeTargetingKind::Unroutable, {}, token_str};
}

std::string deliverable_verdict_line(std::string_view agent,
                                     std::optional<std::string_view> task_id,
                                     std::string_view summary) {
    (void)agent;
    std::string_view task = text_util::trim(task_id.value_or(""));
    auto lead = [task](std::string_view marker_str) -> std::string {
        if (task.empty()) return std::string(marker_str);
        return markers::decorated(marker_str, task);
    };
    if (markers::has_revocation_marker(summary) &&
        !markers::has_replan_marker(summary)) {
        return lead(markers::REVOCATION_TOKEN);
    }
    if (markers::has_replan_marker(summary)) {
        auto reason = markers::failure_reason(summary);
        return lead(markers::MARKER_REPLAN) + ": " +
               std::string(text_util::trim(reason.value_or(summary)));
    }
    if (markers::has_failure_marker(summary)) {
        auto reason = markers::failure_reason(summary);
        return std::string(markers::MARKER_FAILED) + ": " +
               std::string(text_util::trim(reason.value_or(summary)));
    }
    if (markers::has_complete_marker(summary) || markers::starts_with_complete(summary)) {
        return lead(markers::MARKER_COMPLETE);
    }
    auto resolved = markers::MissionMarker::resolve(std::nullopt, summary);
    if (resolved.has_value()) {
        if (resolved->kind == markers::MissionMarkerKind::Complete) {
            return lead(markers::MARKER_COMPLETE);
        }
        if (resolved->kind == markers::MissionMarkerKind::Replan) {
            return lead(markers::MARKER_REPLAN) + ": " +
                   std::string(text_util::trim(resolved->reason));
        }
        if (resolved->kind == markers::MissionMarkerKind::Failed) {
            return std::string(markers::MARKER_FAILED) + ": " +
                   std::string(text_util::trim(resolved->reason));
        }
    }
    return lead(markers::MARKER_COMPLETE);
}

// ---------------------------------------------------------------------------
// Sleep budget & chaining (ui/bridge/arbiter.rs)
// ---------------------------------------------------------------------------

std::uint64_t clamped_sleep_secs(std::optional<std::uint64_t> requested) noexcept {
    std::uint64_t req = requested.value_or(tool_args::SLEEP_DEFAULT_SECS);
    if (req < tool_args::SLEEP_MIN_SECS) req = tool_args::SLEEP_MIN_SECS;
    if (req > MAX_SINGLE_SLEEP_SECONDS) req = MAX_SINGLE_SLEEP_SECONDS;
    return req;
}

bool SleepBudget::can_extend(std::uint64_t next_secs) const noexcept {
    if (extensions >= MAX_CHAINED_SLEEP_EXTENSIONS) return false;
    std::uint64_t remaining = MAX_CHAINED_SLEEP_SECONDS > total_secs
                                  ? (MAX_CHAINED_SLEEP_SECONDS - total_secs)
                                  : 0;
    if (remaining < tool_args::SLEEP_MIN_SECS) return false;
    std::uint64_t clamped = std::min(next_secs, remaining);
    if (clamped < tool_args::SLEEP_MIN_SECS) clamped = tool_args::SLEEP_MIN_SECS;
    return clamped <= remaining;
}

void SleepBudget::record(std::uint64_t secs) noexcept {
    ++extensions;
    if (UINT64_MAX - total_secs < secs) {
        total_secs = UINT64_MAX;
    } else {
        total_secs += secs;
    }
}

std::string SleepChain::durable_reason() const {
    std::string out =
        "steering arbitrator finished sleeping without acting on the instruction (" +
        std::to_string(budget.extensions) + " sleep extension(s), " +
        std::to_string(budget.total_secs) + "s slept)";
    if (budget.stop != SleepStop::None) {
        out += " \xE2\x80\x94 " +
               sleep_stop_reason_text(budget.stop, budget.extensions, budget.total_secs);
    } else if (!notes.empty()) {
        out += " \xE2\x80\x94 " + notes.front();
    }
    return out;
}

std::vector<ForwardOutcome> post_forward_notices(
    const std::vector<orchestrator::SteerSubtaskDecision>& subtasks,
    std::string_view user_inquiry) {
    std::vector<ForwardOutcome> outcomes;
    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& st : subtasks) {
        auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
        if (!action.has_value() || *action != orchestrator::SteerSubtaskAction::ForwardNotice) {
            continue;
        }
        std::string inquiry = st.message.value_or(std::string(user_inquiry));
        NoticeTargeting targeting = notice_targets(st);
        if (targeting.kind == NoticeTargetingKind::Unroutable) {
            async::log_warn(
                "marmel::ui::bridge",
                "Steer arbitrator addressed a ForwardNotice at a token no active worker drains: " +
                    targeting.token);
            ForwardOutcome out;
            out.forwarded = false;
            out.target = std::move(targeting.token);
            outcomes.push_back(std::move(out));
            continue;
        }
        for (const auto& target : targeting.keys) {
            if (!seen.emplace(target, inquiry).second) {
                continue;
            }
            orchestrator::notice::SteerNotice notice;
            notice.notice_id = orchestrator::notice::next_notice_id();
            notice.user_inquiry = inquiry;
            notice.target_worker = target;
            notice.created_at_ms = orchestrator::notice::notice_now_ms();
            auto evicted = orchestrator::notice::post_notice_to_worker_tracked(notice);
            ForwardOutcome out;
            out.forwarded = true;
            out.target = target;
            out.notice_id = notice.notice_id;
            out.evicted_ids = std::move(evicted);
            outcomes.push_back(std::move(out));
        }
    }
    return outcomes;
}

std::string forwarded_status(const std::vector<std::pair<std::string, std::string>>& forwarded,
                             bool resuming) {
    std::string ids;
    for (std::size_t i = 0; i < forwarded.size(); ++i) {
        if (i > 0) ids += ", ";
        ids += forwarded[i].first + " \xE2\x86\x92 " + forwarded[i].second;
    }
    return "Notice(s) " + ids + " forwarded \xE2\x80\x94 waiting for specialist reply" +
           (resuming ? " \xE2\x80\x94 resuming stream" : "") + "...";
}

std::string unroutable_target_text(std::string_view token) {
    return "notice NOT forwarded: no active specialist is addressed by '" + std::string(token) +
           "' \xE2\x80\x94 the instruction was not filed into an inbox no worker drains";
}

std::string wake_up_notice(std::string_view user_msg) {
    return std::string(user_msg) +
           " (SYSTEM NOTICE: You already slept as requested and have now woken up to re-evaluate. "
           "Inspect the updated Active Subtasks and Plan Progress above and deliver your direct "
           "factual response or action now.)";
}

// ---------------------------------------------------------------------------
// RendererSink
// ---------------------------------------------------------------------------

RendererSink::RendererSink(Renderer* renderer,
                           const config::Config* cfg,
                           std::shared_ptr<llm::ChatClient> client,
                           std::shared_ptr<orchestrator::OrchestratorManager> orchestrator_mgr,
                           std::vector<SubagentDetail>* subagents,
                           std::vector<std::string>* steer_queue,
                           std::shared_ptr<SharedSteeringHistory> steering_history,
                           UiTranscript* transcript,
                           std::shared_ptr<harness::HarnessStats> stats)
    : renderer_(renderer),
      cfg_(cfg),
      client_(std::move(client)),
      orchestrator_(std::move(orchestrator_mgr)),
      subagents_(subagents),
      steer_queue_(steer_queue),
      steering_history_(std::move(steering_history)),
      transcript_(transcript),
      stats_(std::move(stats)),
      arb_channel_(std::make_shared<SteerArbChannel>()) {}

void RendererSink::emit(llm::StreamEvent event) {
    if (!renderer_) return;
    switch (event.kind) {
        case llm::StreamEventKind::Content:
            renderer_->reset_active_agent();
            renderer_->on_event(Event::message(std::move(event.text)));
            break;
        case llm::StreamEventKind::Thinking:
            renderer_->reset_active_agent();
            renderer_->on_event(Event::thinking(std::move(event.text)));
            break;
        case llm::StreamEventKind::Status:
            renderer_->on_event(Event::status(std::move(event.text)));
            break;
    }
    (void)renderer_->flush();
}

bool RendererSink::is_aborted() {
    return (renderer_ && renderer_->aborted()) || steer_abort_requested_;
}

llm::StreamControl RendererSink::poll_control() {
    if (!renderer_) return llm::StreamControl::cont();
    (void)renderer_->flush();

    if (arb_channel_ && steer_queue_) {
        auto outcome = drain_steer_arbitration_events_with_transcript(
            *arb_channel_, *renderer_, *steer_queue_, transcript_);
        if (outcome.reset_requested) reset_requested_ = true;
        if (outcome.abort_turn) steer_abort_requested_ = true;
    }

    if (auto input_opt = renderer_->poll_input(); input_opt.has_value()) {
        const std::string& input = *input_opt;
        if (is_abort_for_renderer(*renderer_, input)) {
            debug_log::log_user_input("command", input);
            renderer_->request_user_exit();
            return llm::StreamControl::abort();
        } else if (is_reset_command(input)) {
            debug_log::log_user_input("command", input);
            reset_requested_ = true;
            renderer_->on_event(Event::status("Execution plan reset"));
            (void)renderer_->flush();
        } else if (!text_util::trim(input).empty()) {
            debug_log::log_user_input("midflight_steer", input);
            return llm::StreamControl::pause(input);
        }
    }

    if (renderer_->aborted() || steer_abort_requested_) {
        return llm::StreamControl::abort();
    }
    return llm::StreamControl::cont();
}

llm::PauseAction RendererSink::on_pause(std::string_view user_input) {
    if (!renderer_) return llm::PauseAction::Resume;
    std::string user_msg(user_input);

    if (subagents_) {
        auto active_rows = std::count_if(subagents_->begin(), subagents_->end(),
                                         [](const SubagentDetail& s) { return s.is_active; });
        if (active_rows > 0 && !orchestrator::has_active_workers()) {
            async::log_debug("marmel::ui::bridge",
                             "Steer arbitration: pane rows are ahead of the registry");
        }
    }

    auto arb_result = run_steering_arbitration(client_, stats_, steering_history_, user_msg,
                                               main_goal_, renderer_, nullptr);
    const auto& decision = arb_result.decision;

    if (arb_result.sleep_cancelled) {
        bool terminal_sleep =
            decision.has_value() &&
            (normalize_decision_str(decision->decision) == "Sleep" ||
             std::any_of(decision->subtasks.begin(), decision->subtasks.end(),
                         [](const orchestrator::SteerSubtaskDecision& st) {
                             auto a = orchestrator::steer::normalize_steer_subtask_action(st.action);
                             return a.has_value() &&
                                    *a == orchestrator::SteerSubtaskAction::Sleep;
                         }));
        if (terminal_sleep) {
            std::string reason = durable_reason_for(arb_result.sleep);
            async::log_warn("marmel::ui::bridge",
                            "Steering instruction survived a cancelled arbitrator sleep: " +
                                reason);
            SteerTrace trace = SteerTrace::queued(
                user_msg, std::string(MANAGER_TARGET),
                "the arbitrator's sleep was cancelled before it acted \xE2\x80\x94 " + reason);
            queue_steer_to(steer_queue_, renderer_, trace, trace.text);
            renderer_->on_event(Event::status(durable_steer_status_for(reason)));
            (void)renderer_->flush();
        }
        return llm::PauseAction::Resume;
    }

    std::vector<orchestrator::SteerSubtaskDecision> subtasks;
    if (decision.has_value()) {
        subtasks = decision->subtasks;
    }
    auto outcomes = post_forward_notices(subtasks, user_msg);
    for (const auto& out : outcomes) {
        if (out.forwarded) {
            SteerTrace trace;
            trace.stage = SteerStage::Delivered;
            trace.text = user_msg;
            trace.target = out.target;
            trace.notice_id = out.notice_id;
            trace.reason =
                out.evicted_ids.empty()
                    ? "filed in the specialist's inbox; awaiting its reply"
                    : ("filed in the specialist's inbox; " +
                       std::to_string(out.evicted_ids.size()) +
                       " older notice(s) dropped by the inbox cap");
            renderer_->note_steer(trace);
            renderer_->on_event(Event::status("Notice " + out.notice_id + " forwarded to " +
                                              out.target + " \xE2\x80\x94 resuming stream..."));
            if (!out.evicted_ids.empty()) {
                std::string ids;
                for (std::size_t i = 0; i < out.evicted_ids.size(); ++i) {
                    if (i > 0) ids += ", ";
                    ids += out.evicted_ids[i];
                }
                std::string drop_text =
                    "steering notice inbox for '" + out.target + "' is capped at " +
                    std::to_string(orchestrator::notice::INBOX_CAPACITY) + ": dropped the " +
                    std::to_string(out.evicted_ids.size()) +
                    " oldest undelivered notice(s) (" + ids +
                    ") \xE2\x80\x94 the newest instruction was kept";
                async::log_warn("marmel::ui::bridge", drop_text);
                renderer_->on_event(Event::status("[Arbitrator] " + drop_text));
            }
        } else {
            SteerTrace trace;
            trace.stage = SteerStage::Revoked;
            trace.text = user_msg;
            trace.target = out.target;
            trace.notice_id = std::nullopt;
            trace.reason = unroutable_target_text(out.target);
            renderer_->note_steer(trace);
            renderer_->on_event(Event::status("[Arbitrator] " + trace.reason));
        }
    }

    auto forwarded_pairs = posted_notices_pairs(outcomes);
    auto unroutable_list = unroutable_tokens(outcomes);

    if (steering_history_) {
        std::string recorded = recorded_response_for_decision(decision, std::nullopt,
                                                              forwarded_pairs, unroutable_list);
        steering_history_->push(user_msg, std::move(recorded));
    }

    // Extract delegated subtask tasks
    struct DelegatedTask {
        agents::Agent agent = agents::Agent::Coder;
        std::string task_id;
        std::string prompt;
    };
    std::vector<DelegatedTask> tasks;
    if (decision.has_value()) {
        for (const auto& st : decision->subtasks) {
            auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
            if (action.has_value() && *action == orchestrator::SteerSubtaskAction::DelegateTask) {
                auto agent_opt = st.agent_name.has_value()
                                     ? agents::agent_from_str(*st.agent_name)
                                     : std::optional<agents::Agent>(agents::Agent::Generalist);
                agents::Agent ag = agent_opt.value_or(agents::Agent::Generalist);
                std::string tid = !st.tool_call_id.empty() ? st.tool_call_id : "steer-subtask";
                std::string prompt = st.prompt.value_or(st.message.value_or(user_msg));
                tasks.push_back({ag, std::move(tid), std::move(prompt)});
            }
        }
    }

    if (!tasks.empty()) {
        renderer_->on_event(
            Event::status("Executing delegated subtask(s) from steering..."));
        (void)renderer_->flush();

        struct DoneDeliverable {
            std::string task_id;
            agents::Agent agent;
            agents::Deliverable deliverable;
        };
        std::vector<DoneDeliverable> completed;
        for (const auto& t : tasks) {
            renderer_->on_event(Event::make_delegation(
                orchestrator::DelegationEvent::started(t.agent, t.task_id)));
            renderer_->on_event(Event::status(
                "Steering delegated subtask '" + t.task_id + "' to " +
                std::string(agents::agent_as_str(t.agent)) + "..."));
            (void)renderer_->flush();

            agents::Deliverable deliv =
                run_delegated_subtask_sync(orchestrator_, t.agent, t.task_id, t.prompt, stats_);

            renderer_->on_event(Event::make_delegation(
                orchestrator::DelegationEvent::completed(t.agent, t.task_id)));
            if (subagents_) {
                if (project_subagent_rows(*subagents_)) {
                    renderer_->set_subagents(*subagents_);
                    (void)renderer_->flush();
                }
            }
            renderer_->reset_active_agent();
            renderer_->on_event(
                Event::message("\n[Steering Subtask \xE2\x80\x94 " +
                               std::string(agents::agent_as_str(t.agent)) + " (" + t.task_id +
                               ")]\n" + deliverable_verdict_line_from_deliverable(t.task_id, deliv) +
                               "\n" + deliv.content + "\n"));
            renderer_->on_event(Event::status("Steering subtask '" + t.task_id +
                                              "' completed by " +
                                              std::string(agents::agent_as_str(t.agent))));
            (void)renderer_->flush();

            SteerTrace trace;
            trace.stage = SteerStage::Delivered;
            trace.text = user_msg;
            trace.target = std::string(agents::agent_as_str(t.agent));
            trace.notice_id = std::nullopt;
            trace.reason = "the arbitrator delegated it as subtask '" + t.task_id + "'";
            renderer_->note_steer(trace);

            completed.push_back({t.task_id, t.agent, std::move(deliv)});
        }
        renderer_->reset_active_agent();

        bool should_share = false;
        std::optional<std::string> explicit_note;
        if (decision.has_value()) {
            if (decision->share_with_orchestrator.value_or(false)) should_share = true;
            if (decision->orchestrator_note.has_value() &&
                !text_util::trim(*decision->orchestrator_note).empty()) {
                should_share = true;
                explicit_note = std::string(text_util::trim(*decision->orchestrator_note));
            }
            for (const auto& st : decision->subtasks) {
                if (st.share_with_orchestrator.value_or(false)) {
                    should_share = true;
                }
            }
        }
        if (should_share) {
            std::string payload;
            if (explicit_note.has_value()) {
                payload = "[Steer Arbitrator Context]: " + *explicit_note;
            } else if (!completed.empty()) {
                std::string delivs;
                for (std::size_t i = 0; i < completed.size(); ++i) {
                    if (i > 0) delivs += "\n\n";
                    delivs += "Specialist " + std::string(agents::agent_as_str(completed[i].agent)) +
                              " (" + completed[i].task_id + "):\n" + completed[i].deliverable.content;
                }
                payload = "[Steer Arbitrator Findings - '" + user_msg + "']:\n" + delivs;
            } else {
                payload = "[Steer Arbitrator Context]: Relevant user instruction: '" + user_msg + "'";
            }
            SteerTrace trace = SteerTrace::queued(
                user_msg, std::string(MANAGER_TARGET),
                "the arbitrator determined this steering information is relevant to orchestration");
            queue_steer_to(steer_queue_, renderer_, trace, payload);
        }
        return llm::PauseAction::Resume;
    }

    std::string norm = normalize_decision_str(
        decision.has_value() ? std::optional<std::string>(decision->decision) : std::nullopt);
    if (norm == "RespondDirectly") {
        renderer_->on_event(
            Event::status("Answered via direct steer response \xE2\x80\x94 resuming stream..."));
        if (decision.has_value() && decision->orchestrator_note.has_value()) {
            std::string_view note = text_util::trim(*decision->orchestrator_note);
            if (!note.empty()) {
                std::string payload = "[Steer Arbitrator Context]: " + std::string(note);
                SteerTrace trace = SteerTrace::queued(
                    user_msg, std::string(MANAGER_TARGET),
                    "the arbitrator shared relevant context with the orchestrator");
                queue_steer_to(steer_queue_, renderer_, trace, payload);
            }
        }
        (void)renderer_->flush();
        return llm::PauseAction::Resume;
    }
    if (norm == "Sleep") {
        std::uint64_t requested = clamped_sleep_secs(
            decision.has_value() ? decision->sleep_seconds : std::nullopt);
        requested_sleep_secs_ = requested;
        auto allowed = host_sleep_secs_for(arb_result.sleep, requested);
        if (allowed.has_value()) {
            std::uint64_t sleep_secs = *allowed;
            renderer_->on_event(Event::status(sleep_notice_status_started(sleep_secs)));
            (void)renderer_->flush();
            auto cancel = orchestrator::global_cancellation_token();
            bool cancelled = cancel.wait_for(std::chrono::seconds(sleep_secs));
            if (cancelled) {
                renderer_->on_event(Event::status("Steering arbitrator sleep cancelled"));
            } else {
                renderer_->on_event(Event::status(sleep_notice_status_woke(sleep_secs, "resuming stream...")));
            }
        } else {
            std::string reason = arb_result.sleep.stop != SleepStop::None
                                     ? sleep_stop_reason_text(arb_result.sleep.stop,
                                                              arb_result.sleep.budget.extensions,
                                                              arb_result.sleep.budget.total_secs)
                                     : ("chained sleep budget of " +
                                        std::to_string(MAX_CHAINED_SLEEP_SECONDS) +
                                        "s already spent");
            async::log_warn("marmel::ui::bridge",
                            "Steer host did not extend arbitrator sleep: " + reason);
            renderer_->on_event(Event::status(
                sleep_notice_status_capped(arb_result.sleep.budget.extensions,
                                           arb_result.sleep.budget.total_secs)));
        }
        std::string reason = durable_reason_for(arb_result.sleep);
        SteerTrace trace = SteerTrace::queued(
            user_msg, std::string(MANAGER_TARGET),
            "the arbitrator finished sleeping without acting on it \xE2\x80\x94 " + reason);
        queue_steer_to(steer_queue_, renderer_, trace, trace.text);
        renderer_->on_event(Event::status(durable_steer_status_for(reason)));
        (void)renderer_->flush();
        return llm::PauseAction::Resume;
    }
    if (norm == "AbortImmediately") {
        renderer_->request_abort();
        steer_abort_requested_ = true;
        SteerTrace trace = SteerTrace::queued(
            user_msg, std::string(MANAGER_TARGET),
            "the arbitrator asked for an immediate abort; the instruction is handed to the Manager");
        queue_steer_to(steer_queue_, renderer_, trace, trace.text);
        renderer_->on_event(Event::status("Steering requested immediate abort"));
        (void)renderer_->flush();
        return llm::PauseAction::Abort;
    }
    if (norm == "RejectPlan") {
        renderer_->request_abort();
        steer_abort_requested_ = true;
        SteerTrace trace = SteerTrace::queued(user_msg, std::string(MANAGER_TARGET),
                                              "the arbitrator rejected the plan");
        queue_steer_to(steer_queue_, renderer_, trace, "User rejected plan: " + user_msg);
        renderer_->on_event(Event::status("Plan rejected \xE2\x80\x94 aborting current turn"));
        (void)renderer_->flush();
        return llm::PauseAction::Abort;
    }
    if (norm == "ForwardToWorker") {
        if (forwarded_pairs.empty()) {
            SteerTrace trace = SteerTrace::queued(
                user_msg, std::string(MANAGER_TARGET),
                "no forwarding notice was posted for this instruction");
            queue_steer_to(steer_queue_, renderer_, trace, trace.text);
            renderer_->on_event(Event::status(
                "No forwarding notice was posted for this steering instruction \xE2\x80\x94 queued for the next turn instead"));
        } else {
            renderer_->on_event(Event::status(forwarded_status(forwarded_pairs, true)));
        }
        (void)renderer_->flush();
        return llm::PauseAction::Resume;
    }
    if (norm == "ApprovePlan") {
        SteerTrace trace = SteerTrace::queued(
            user_msg, std::string(MANAGER_TARGET),
            "the arbitrator approved the plan on the operator's behalf");
        queue_steer_to(steer_queue_, renderer_, trace, "User approved plan.");
        renderer_->on_event(Event::status("Plan approved \xE2\x80\x94 resuming stream..."));
        (void)renderer_->flush();
        return llm::PauseAction::Resume;
    }
    if (norm == "QueueAndContinue") {
        SteerTrace trace = SteerTrace::queued(
            user_msg, std::string(MANAGER_TARGET),
            "held while the running specialists continue");
        queue_steer_to(steer_queue_, renderer_, trace, trace.text);
        if (!decision.has_value() || !decision->response.has_value()) {
            renderer_->on_event(Event::steer_response(
                "Instruction queued for next turn while active tasks continue.\n"));
        }
        renderer_->on_event(
            Event::status("Instruction queued for next turn \xE2\x80\x94 resuming stream..."));
        (void)renderer_->flush();
        return llm::PauseAction::Resume;
    }

    bool has_response = decision.has_value() && decision->response.has_value();
    if (!has_response) {
        SteerTrace trace = SteerTrace::queued(
            user_msg, std::string(MANAGER_TARGET),
            "the arbitrator returned no action and no answer for it");
        queue_steer_to(steer_queue_, renderer_, trace, trace.text);
        renderer_->on_event(
            Event::status("Instruction queued for next turn \xE2\x80\x94 resuming stream..."));
    } else {
        renderer_->on_event(
            Event::status("Answered via direct steer response \xE2\x80\x94 resuming stream..."));
    }
    (void)renderer_->flush();
    return llm::PauseAction::Resume;
}

void RendererSink::flush_background_arbitrations() {
    for (auto& t : arb_threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    arb_threads_.clear();
    if (arb_channel_ && renderer_ && steer_queue_) {
        auto outcome = drain_steer_arbitration_events_with_transcript(
            *arb_channel_, *renderer_, *steer_queue_, transcript_);
        if (outcome.reset_requested) reset_requested_ = true;
        if (outcome.abort_turn) steer_abort_requested_ = true;
    }
}

// ---------------------------------------------------------------------------
// Spawned steer arbitration thread
// ---------------------------------------------------------------------------

std::thread spawn_steer_arbitration(
    std::string user_msg,
    const config::Config& /*cfg*/,
    std::shared_ptr<llm::ChatClient> client,
    std::shared_ptr<orchestrator::OrchestratorManager> orchestrator_mgr,
    std::shared_ptr<SharedSteeringHistory> steering_history,
    std::shared_ptr<SteerArbChannel> channel,
    std::shared_ptr<harness::HarnessStats> stats,
    std::string main_goal) {
    return std::thread([user_msg = std::move(user_msg),
                        client = std::move(client),
                        orchestrator_mgr = std::move(orchestrator_mgr),
                        steering_history = std::move(steering_history),
                        channel = std::move(channel),
                        stats = std::move(stats),
                        main_goal = std::move(main_goal)]() {
        if (!channel) return;
        {
            SteerArbEvent ev;
            ev.kind = SteerArbEventKind::Status;
            ev.text = "Arbitrating user steering instruction...";
            channel->push(std::move(ev));
        }

        auto arb_result = run_steering_arbitration(client, stats, steering_history, user_msg,
                                                   main_goal, nullptr, channel);
        const auto& decision = arb_result.decision;

        auto is_terminal_sleep = [&]() {
            if (!decision.has_value()) return false;
            if (normalize_decision_str(decision->decision) == "Sleep") return true;
            return std::any_of(decision->subtasks.begin(), decision->subtasks.end(),
                               [](const orchestrator::SteerSubtaskDecision& st) {
                                   auto a = orchestrator::steer::normalize_steer_subtask_action(
                                       st.action);
                                   return a.has_value() &&
                                          *a == orchestrator::SteerSubtaskAction::Sleep;
                               });
        };

        if (is_terminal_sleep()) {
            std::string reason = durable_reason_for(arb_result.sleep);
            async::log_warn("marmel::ui::bridge",
                            "Steering instruction survived a terminal arbitrator sleep: " +
                                reason);
            SteerArbEvent ev;
            ev.kind = SteerArbEventKind::QueueSteer;
            ev.text = reason;
            ev.trace = SteerTrace::queued(
                user_msg, std::string(MANAGER_TARGET),
                "arbitration ended sleeping without acting on it \xE2\x80\x94 " + reason);
            channel->push(std::move(ev));
        }

        std::vector<std::pair<std::string, std::string>> forwarded_pairs;
        std::optional<std::string> synthesized_answer;
        if (decision.has_value()) {
            auto outcomes = post_forward_notices(decision->subtasks, user_msg);
            for (const auto& out : outcomes) {
                if (out.forwarded) {
                    forwarded_pairs.emplace_back(out.notice_id, out.target);
                    SteerArbEvent delta_ev;
                    delta_ev.kind = SteerArbEventKind::SteerResponse;
                    delta_ev.text = "\n[Arbitrator]: Forwarded notice " + out.notice_id + " to " +
                                    out.target +
                                    " \xE2\x80\x94 awaiting specialist reply.\n";
                    channel->push(std::move(delta_ev));

                    SteerTrace trace;
                    trace.stage = SteerStage::Delivered;
                    trace.text = user_msg;
                    trace.target = out.target;
                    trace.notice_id = out.notice_id;
                    trace.reason = "filed in the specialist's inbox; awaiting its reply";
                    SteerArbEvent trace_ev;
                    trace_ev.kind = SteerArbEventKind::SteerTraceNote;
                    trace_ev.trace = trace;
                    channel->push(std::move(trace_ev));
                } else {
                    std::string text = unroutable_target_text(out.target);
                    SteerArbEvent delta_ev;
                    delta_ev.kind = SteerArbEventKind::SteerResponse;
                    delta_ev.text = "\n[Arbitrator]: " + text + "\n";
                    channel->push(std::move(delta_ev));

                    SteerTrace trace;
                    trace.stage = SteerStage::Revoked;
                    trace.text = user_msg;
                    trace.target = out.target;
                    trace.notice_id = std::nullopt;
                    trace.reason = text;
                    SteerArbEvent trace_ev;
                    trace_ev.kind = SteerArbEventKind::SteerTraceNote;
                    trace_ev.trace = trace;
                    channel->push(std::move(trace_ev));
                }
            }

            std::vector<std::tuple<agents::Agent, std::string, agents::Deliverable>> deliverables;
            for (const auto& st : decision->subtasks) {
                auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
                if (!action.has_value() ||
                    *action != orchestrator::SteerSubtaskAction::DelegateTask) {
                    continue;
                }
                auto agent_opt = st.agent_name.has_value()
                                     ? agents::agent_from_str(*st.agent_name)
                                     : std::optional<agents::Agent>(agents::Agent::Generalist);
                agents::Agent ag = agent_opt.value_or(agents::Agent::Generalist);
                std::string tid = !st.tool_call_id.empty() ? st.tool_call_id : "steer-subtask";
                std::string prompt = st.prompt.value_or(st.message.value_or(user_msg));

                {
                    SteerArbEvent ev;
                    ev.kind = SteerArbEventKind::SubtaskDelegation;
                    ev.text = "Steering delegated subtask '" + tid + "' to " +
                              std::string(agents::agent_as_str(ag)) + "...";
                    channel->push(std::move(ev));
                }
                agents::Deliverable deliv =
                    run_delegated_subtask_sync(orchestrator_mgr, ag, tid, prompt, stats);
                deliverables.emplace_back(ag, tid, std::move(deliv));
            }

            std::vector<std::string> unroutable = unroutable_tokens(outcomes);
            std::string recorded = recorded_response_for_decision(
                decision, synthesized_answer, forwarded_pairs, unroutable);
            if (steering_history) {
                steering_history->push(user_msg, std::move(recorded));
            }
        } else {
            std::string recorded = recorded_response_for_decision(
                std::nullopt, synthesized_answer, {}, {});
            if (steering_history) {
                steering_history->push(user_msg, std::move(recorded));
            }
        }

        SteerArbEvent fin;
        fin.kind = SteerArbEventKind::Finished;
        fin.text = user_msg;
        fin.decision = decision;
        fin.forwarded = std::move(forwarded_pairs);
        if (decision.has_value()) {
            std::string norm = normalize_decision_str(decision->decision);
            fin.abort_turn = (norm == "AbortImmediately" || norm == "RejectPlan");
            if (fin.abort_turn) {
                SteerArbEvent abort_ev;
                abort_ev.kind = SteerArbEventKind::AbortRequested;
                channel->push(std::move(abort_ev));
            }
        }
        channel->push(std::move(fin));
    });
}

// ---------------------------------------------------------------------------
// Drain steer arbitration events
// ---------------------------------------------------------------------------

DrainSteerOutcome drain_steer_arbitration_events_with_transcript(
    SteerArbChannel& channel,
    Renderer& renderer,
    std::vector<std::string>& steer_queue,
    UiTranscript* transcript) {
    DrainSteerOutcome outcome;
    auto events = channel.drain();
    if (events.empty()) {
        return outcome;
    }

    for (const auto& ev : events) {
        switch (ev.kind) {
            case SteerArbEventKind::Status:
                renderer.on_event(Event::status(ev.text));
                break;
            case SteerArbEventKind::SteerResponse:
                renderer.on_event(Event::steer_response(ev.text));
                break;
            case SteerArbEventKind::SubtaskDelegation:
                renderer.on_event(Event::status(ev.text));
                break;
            case SteerArbEventKind::QueueSteer:
                if (ev.trace.has_value()) {
                    queue_steer_to(&steer_queue, &renderer, *ev.trace, ev.trace->text);
                } else if (!ev.text.empty()) {
                    steer_queue.push_back(ev.text);
                }
                if (!ev.text.empty()) {
                    renderer.on_event(Event::status(durable_steer_status_for(ev.text)));
                }
                break;
            case SteerArbEventKind::SteerTraceNote:
                if (ev.trace.has_value()) {
                    renderer.note_steer(*ev.trace);
                }
                break;
            case SteerArbEventKind::ResetRequested:
                outcome.reset_requested = true;
                break;
            case SteerArbEventKind::AbortRequested:
                renderer.request_abort();
                outcome.abort_turn = true;
                break;
            case SteerArbEventKind::Finished: {
                const auto& decision = ev.decision;
                const std::string& user_msg = ev.text;

                if (decision.has_value()) {
                    for (const auto& st : decision->subtasks) {
                        auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
                        if (!action.has_value() ||
                            *action != orchestrator::SteerSubtaskAction::Cancel) {
                            continue;
                        }
                        auto addressed = addressed_worker_keys(
                            st.agent_name.has_value()
                                ? std::optional<std::string_view>(*st.agent_name)
                                : std::nullopt,
                            std::optional<std::string_view>(st.tool_call_id));
                        std::vector<std::string> named;
                        if (addressed.empty()) {
                            named.push_back(!st.agent_name.has_value() || st.agent_name->empty()
                                                ? st.tool_call_id
                                                : *st.agent_name);
                        } else {
                            named = addressed;
                        }
                        bool cancelled = cancel_addressed_workers(
                            st.agent_name.has_value()
                                ? std::optional<std::string_view>(*st.agent_name)
                                : std::nullopt,
                            std::optional<std::string_view>(st.tool_call_id));
                        if (cancelled) {
                            for (const auto& key : named) {
                                renderer.on_event(Event::status(
                                    "[Arbitrator] Cancelled specialist subagent '" + key + "'"));
                            }
                        }
                    }
                }

                if (decision.has_value() && decision->response.has_value() && transcript) {
                    transcript->append(UiRecord::steer_response(*decision->response));
                }

                bool has_delegations = false;
                if (decision.has_value()) {
                    std::string norm = normalize_decision_str(decision->decision);
                    if (norm == "DelegateTask") has_delegations = true;
                    for (const auto& st : decision->subtasks) {
                        auto action = orchestrator::steer::normalize_steer_subtask_action(st.action);
                        if (action.has_value() &&
                            *action == orchestrator::SteerSubtaskAction::DelegateTask) {
                            has_delegations = true;
                        }
                    }
                }

                if (has_delegations) {
                    std::vector<std::string> reached;
                    if (decision.has_value()) {
                        for (const auto& st : decision->subtasks) {
                            auto action =
                                orchestrator::steer::normalize_steer_subtask_action(st.action);
                            if (action.has_value() &&
                                *action == orchestrator::SteerSubtaskAction::DelegateTask) {
                                std::string name =
                                    text_util::to_ascii_lower(st.agent_name.value_or(""));
                                if (!name.empty() &&
                                    std::find(reached.begin(), reached.end(), name) ==
                                        reached.end()) {
                                    reached.push_back(std::move(name));
                                }
                            }
                        }
                    }
                    std::string target_str;
                    for (std::size_t i = 0; i < reached.size(); ++i) {
                        if (i > 0) target_str += ", ";
                        target_str += reached[i];
                    }
                    if (target_str.empty()) target_str = std::string(MANAGER_TARGET);
                    SteerTrace delivered;
                    delivered.stage = SteerStage::Delivered;
                    delivered.text = user_msg;
                    delivered.target = target_str;
                    delivered.notice_id = std::nullopt;
                    delivered.reason = "the arbitrator answered it with delegated subtask(s)";
                    renderer.note_steer(delivered);
                    renderer.on_event(Event::status("Steering subtask delegation finished"));

                    bool should_share = false;
                    std::optional<std::string> explicit_note;
                    if (decision.has_value()) {
                        if (decision->share_with_orchestrator.value_or(false)) {
                            should_share = true;
                        }
                        if (decision->orchestrator_note.has_value() &&
                            !text_util::trim(*decision->orchestrator_note).empty()) {
                            should_share = true;
                            explicit_note = std::string(text_util::trim(*decision->orchestrator_note));
                        }
                        for (const auto& st : decision->subtasks) {
                            if (st.share_with_orchestrator.value_or(false)) {
                                should_share = true;
                            }
                        }
                    }
                    if (should_share) {
                        std::string payload;
                        if (explicit_note.has_value()) {
                            payload = "[Steer Arbitrator Context]: " + *explicit_note;
                        } else {
                            payload = "[Steer Arbitrator Context]: Relevant user instruction: '" +
                                      user_msg + "'";
                        }
                        SteerTrace trace = SteerTrace::queued(
                            user_msg, std::string(MANAGER_TARGET),
                            "the arbitrator determined this steering information is relevant to orchestration");
                        queue_steer_to(&steer_queue, &renderer, trace, payload);
                    }
                } else {
                    std::string norm = normalize_decision_str(
                        decision.has_value()
                            ? std::optional<std::string>(decision->decision)
                            : std::nullopt);
                    if (norm == "RespondDirectly") {
                        renderer.on_event(
                            Event::status("Answered via direct steer response"));
                        if (decision.has_value() && decision->orchestrator_note.has_value()) {
                            std::string_view note =
                                text_util::trim(*decision->orchestrator_note);
                            if (!note.empty()) {
                                std::string payload =
                                    "[Steer Arbitrator Context]: " + std::string(note);
                                SteerTrace trace = SteerTrace::queued(
                                    user_msg, std::string(MANAGER_TARGET),
                                    "the arbitrator shared relevant context with the orchestrator");
                                queue_steer_to(&steer_queue, &renderer, trace, payload);
                            }
                        }
                    } else if (norm == "Sleep") {
                        renderer.on_event(Event::status(
                            "Steering arbitrator sleep completed"));
                    } else if (norm == "AbortImmediately") {
                        orchestrator::cancel_all();
                        renderer.request_abort();
                        outcome.abort_turn = true;
                        SteerTrace trace = SteerTrace::queued(
                            user_msg, std::string(MANAGER_TARGET),
                            "the arbitrator aborted the run; the instruction is handed to the Manager");
                        queue_steer_to(&steer_queue, &renderer, trace, trace.text);
                    } else if (norm == "ForwardToWorker") {
                        if (!ev.forwarded.empty()) {
                            renderer.on_event(Event::status(forwarded_status(ev.forwarded, false)));
                        } else if (ev.trace.has_value() && ev.trace->stage == SteerStage::Delivered) {
                            renderer.on_event(Event::status(
                                forwarded_status({{ev.trace->notice_id.value_or(""),
                                                   ev.trace->target}},
                                                 false)));
                        } else {
                            SteerTrace trace = SteerTrace::queued(
                                user_msg, std::string(MANAGER_TARGET),
                                "no forwarding notice was posted for this instruction");
                            queue_steer_to(&steer_queue, &renderer, trace, trace.text);
                            renderer.on_event(Event::status(
                                "No forwarding notice was posted for this steering instruction \xE2\x80\x94 queued for the next turn instead"));
                        }
                    } else if (norm == "ApprovePlan") {
                        SteerTrace trace = SteerTrace::queued(
                            user_msg, std::string(MANAGER_TARGET),
                            "the arbitrator approved the plan on the operator's behalf");
                        queue_steer_to(&steer_queue, &renderer, trace, "User approved plan.");
                    } else if (norm == "RejectPlan") {
                        orchestrator::cancel_all();
                        renderer.request_abort();
                        outcome.abort_turn = true;
                        SteerTrace trace = SteerTrace::queued(
                            user_msg, std::string(MANAGER_TARGET),
                            "the arbitrator rejected the plan");
                        queue_steer_to(&steer_queue, &renderer, trace,
                                       "User rejected plan: " + user_msg);
                    } else if (norm == "QueueAndContinue") {
                        SteerTrace trace = SteerTrace::queued(
                            user_msg, std::string(MANAGER_TARGET),
                            "held while the running specialists continue");
                        queue_steer_to(&steer_queue, &renderer, trace, trace.text);
                        if (!decision.has_value() || !decision->response.has_value()) {
                            renderer.on_event(Event::steer_response(
                                "Instruction queued for next turn while active tasks continue.\n"));
                            if (transcript) {
                                transcript->append(UiRecord::steer_response(
                                    "Instruction queued for next turn while active tasks continue.\n"));
                            }
                        }
                        renderer.on_event(
                            Event::status("Instruction queued for next turn"));
                    } else {
                        bool has_response =
                            decision.has_value() && decision->response.has_value();
                        if (!has_response) {
                            SteerTrace trace = SteerTrace::queued(
                                user_msg, std::string(MANAGER_TARGET),
                                "the arbitrator returned no action and no answer for it");
                            queue_steer_to(&steer_queue, &renderer, trace, trace.text);
                            renderer.on_event(
                                Event::status("Instruction queued for next turn"));
                        } else {
                            renderer.on_event(
                                Event::status("Answered via direct steer response"));
                        }
                    }
                }

                if (ev.abort_turn) {
                    renderer.request_abort();
                    outcome.abort_turn = true;
                }
                break;
            }
        }
    }
    (void)renderer.flush();
    return outcome;
}

} // namespace marmel::ui::bridge
