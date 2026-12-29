// SPDX-License-Identifier: AGPL-3.0-only
// Manager-level turn loop state machine: configurable turn hard cap, 600s idle
// watchdog, autonomous continuation, autonudge, and content_filter stop.
// Rust origin: src/manager/loop.rs + live loop contract in src/ui/session.rs.

#include "marmel/manager/loop.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/monitor.hpp"
#include "marmel/harness/plan.hpp"
#include "marmel/json.hpp"
#include "marmel/manager/context.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::manager {

bool is_read_tool(std::string_view name) noexcept {
    return name == tool_names::TOOL_READ_FILE ||
           name == tool_names::TOOL_GREP_SEARCH ||
           name == tool_names::TOOL_GLOB;
}

std::string_view deadline_label(DeadlineKind kind) noexcept {
    switch (kind) {
        case DeadlineKind::Stalled: return "turn watchdog";
        case DeadlineKind::HardCap: return "turn hard cap";
    }
    return "turn watchdog";
}

std::string describe_deadline(DeadlineKind kind,
                              std::chrono::milliseconds idle_limit,
                              std::chrono::milliseconds hard_limit) {
    if (kind == DeadlineKind::HardCap) {
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(hard_limit).count();
        return "turn hard cap reached (" + std::to_string(secs) +
               "s): terminating turn and cancelling in-flight work";
    }
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(idle_limit).count();
    return "turn watchdog triggered: no observable progress for " + std::to_string(secs) +
           "s; cancelling stalled turn";
}

TurnWatchdog::TurnWatchdog(std::chrono::milliseconds idle_limit,
                           std::chrono::milliseconds hard_limit)
    : started_(std::chrono::steady_clock::now()),
      last_progress_(started_),
      idle_limit_(idle_limit),
      hard_limit_(hard_limit) {}

void TurnWatchdog::rearm() {
    started_ = std::chrono::steady_clock::now();
    last_progress_ = started_;
}

void TurnWatchdog::touch() {
    const auto now = std::chrono::steady_clock::now();
    if (now > last_progress_) {
        last_progress_ = now;
    }
}

std::optional<DeadlineKind> TurnWatchdog::expired() const {
    const auto now = std::chrono::steady_clock::now();
    const auto el = (now > started_)
                        ? std::chrono::duration_cast<std::chrono::milliseconds>(now - started_)
                        : std::chrono::milliseconds(0);
    if (el >= hard_limit_) {
        return DeadlineKind::HardCap;
    }
    const auto idle =
        (now > last_progress_)
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress_)
            : std::chrono::milliseconds(0);
    if (idle >= idle_limit_) {
        return DeadlineKind::Stalled;
    }
    return std::nullopt;
}

std::chrono::milliseconds TurnWatchdog::elapsed() const {
    const auto now = std::chrono::steady_clock::now();
    return (now > started_)
               ? std::chrono::duration_cast<std::chrono::milliseconds>(now - started_)
               : std::chrono::milliseconds(0);
}

std::chrono::milliseconds TurnWatchdog::time_to_idle_limit() const {
    const auto now = std::chrono::steady_clock::now();
    const auto idle =
        (now > last_progress_)
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress_)
            : std::chrono::milliseconds(0);
    const auto rem_idle = (idle < idle_limit_) ? (idle_limit_ - idle) : std::chrono::milliseconds(0);
    const auto rem_hard = time_to_hard_limit();
    return rem_idle < rem_hard ? rem_idle : rem_hard;
}

std::chrono::milliseconds TurnWatchdog::time_to_hard_limit() const {
    const auto el = elapsed();
    return (el < hard_limit_) ? (hard_limit_ - el) : std::chrono::milliseconds(0);
}

FailureVerdict FailureBudget::record_failure(std::string_view key) {
    auto it = counts_.find(key);
    std::uint32_t next = 1;
    if (it == counts_.end()) {
        counts_.emplace(std::string(key), 1U);
    } else {
        it->second += 1U;
        next = it->second;
    }
    if (next < threshold_) {
        return FailureVerdict::Retry;
    }
    if (next == threshold_) {
        return FailureVerdict::Escalate;
    }
    return FailureVerdict::Refuse;
}

bool FailureBudget::retry_allowed(std::string_view key) const {
    return count(key) < threshold_;
}

std::uint32_t FailureBudget::count(std::string_view key) const {
    auto it = counts_.find(key);
    return it == counts_.end() ? 0U : it->second;
}

void FailureBudget::reset(std::string_view key) {
    auto it = counts_.find(key);
    if (it != counts_.end()) {
        counts_.erase(it);
    }
}

namespace {

// Keep transcript pair-valid at every tool-round boundary.
void ensure_pairing_boundary(ContextEngine& ctx) {
    auto repaired = repair_tool_call_pairs(ctx.messages());
    ctx.messages_mut() = std::move(repaired);
}

void emit_compaction_advisory(ContextEngine& ctx, llm::StreamSink& sink) {
    if (ctx.should_compact()) {
        const auto outcome = ctx.compact_now();
        if (outcome.kind == CompactionOutcomeKind::TargetUnreachable) {
            sink.emit(llm::StreamEvent::status(
                "Context compaction could not reach target: pinned prefix exceeds target"));
        }
    } else if (ctx.should_advise_rebirth()) {
        if (ctx.inject_rebirth_advisory_if_needed()) {
            sink.emit(llm::StreamEvent::status(
                "context advisory: rebirth recommended (>= 80% budget)"));
        }
    }
}

} // namespace

ManagerTurnResult run_manager_turn(const llm::ChatClient& client,
                                   ContextEngine& ctx,
                                   const llm::StreamConfig& stream_cfg,
                                   harness::monitor::HarnessMonitor& monitor,
                                   const Plan& plan,
                                   llm::StreamSink& sink,
                                   const async::CancelToken& cancel,
                                   const ManagerLoopOptions& opts) {
    ManagerTurnResult result;

    const auto idle_limit = std::chrono::milliseconds(opts.idle_watchdog_secs * 1000ULL);
    const auto hard_limit = std::chrono::milliseconds(opts.turn_hard_cap_secs * 1000ULL);
    TurnWatchdog watchdog(idle_limit, hard_limit);

    std::size_t autonudge_count = 0;

    while (result.iterations < opts.max_iterations) {
        if (cancel.is_cancelled() || sink.is_aborted()) {
            result.reason = TurnStopReason::Cancelled;
            result.detail = "turn cancelled";
            return result;
        }
        if (const auto exp = watchdog.expired(); exp.has_value()) {
            if (*exp == DeadlineKind::HardCap) {
                result.reason = TurnStopReason::HardCapExceeded;
                result.detail = "turn deadline: wall-clock bound exceeded";
            } else {
                result.reason = TurnStopReason::WatchdogTimeout;
                result.detail = "turn watchdog: no progress before idle limit";
            }
            ensure_pairing_boundary(ctx);
            return result;
        }

        ++result.iterations;
        ensure_pairing_boundary(ctx);

        std::optional<std::vector<types::ToolDef>> wire_tools;
        if (!ctx.tools().empty()) {
            wire_tools = ctx.tools();
        }

        const llm::ChatResult turn_result = llm::chat_client_turn(
            client, ctx.messages(), stream_cfg, sink, wire_tools, &cancel);

        if (cancel.is_cancelled() || sink.is_aborted()) {
            result.reason = TurnStopReason::Cancelled;
            result.detail = "turn cancelled during stream";
            return result;
        }
        if (const auto exp = watchdog.expired(); exp.has_value()) {
            if (*exp == DeadlineKind::HardCap) {
                result.reason = TurnStopReason::HardCapExceeded;
                result.detail = "turn deadline: wall-clock bound exceeded";
            } else {
                result.reason = TurnStopReason::WatchdogTimeout;
                result.detail = "turn watchdog: no progress before idle limit";
            }
            return result;
        }

        if (!turn_result.is_ok()) {
            const auto& err = turn_result.error.value();
            if (err.kind == llm::ChatErrorKind::Filtered || llm::is_content_filter_reason(err.finish_reason)) {
                result.reason = TurnStopReason::ContentFilter;
                result.detail = err.finish_reason.empty() ? err.format() : err.finish_reason;
                // Filtered reply is terminal and never mutates the context.
                return result;
            }
            if (err.kind == llm::ChatErrorKind::Interrupted) {
                result.reason = TurnStopReason::Cancelled;
                result.detail = err.detail;
                return result;
            }
            result.reason = TurnStopReason::Error;
            result.detail = err.format();
            return result;
        }

        const auto& reply = turn_result.reply.value();
        if (reply.outcome == llm::ReplyOutcome::Filtered) {
            result.reason = TurnStopReason::ContentFilter;
            result.detail = reply.finish_reason.value_or("content_filter");
            return result;
        }
        if (reply.outcome == llm::ReplyOutcome::Cancelled) {
            result.reason = TurnStopReason::Cancelled;
            result.detail = "stream cancelled";
            return result;
        }
        if (reply.outcome == llm::ReplyOutcome::Error) {
            result.reason = TurnStopReason::Error;
            result.detail = "stream error";
            return result;
        }

        watchdog.note_progress();

        // Reconstruct the assistant message preserving content nullopt vs ""
        // (content None when model produced neither content nor reasoning and
        // did emit tool calls; otherwise Some(reply.content)).
        std::optional<std::string> assistant_content;
        std::optional<std::string> assistant_reasoning;
        if (!reply.content.empty() || !reply.reasoning.empty() || reply.tool_calls.empty()) {
            assistant_content = reply.content;
        } else {
            assistant_content = std::nullopt;
        }
        if (!reply.reasoning.empty()) {
            assistant_reasoning = reply.reasoning;
        }

        std::vector<types::ToolCall> tool_calls = reply.tool_calls;
        ctx.push(types::Message::assistant(assistant_content, assistant_reasoning, tool_calls));

        // XML tool-call rescue when no native tool_calls were produced.
        if (tool_calls.empty() && assistant_content.has_value() && !assistant_content->empty()) {
            auto rescued = monitor.rescue_xml(*assistant_content);
            if (!rescued.empty()) {
                tool_calls = std::move(rescued);
                ctx.replace_last(types::Message::assistant(
                    assistant_content, assistant_reasoning, tool_calls));
            }
        }

        // Drain any pending steering messages injected externally.
        bool injected_steer = false;
        if (opts.poll_steer_injection) {
            while (auto steer = opts.poll_steer_injection()) {
                if (!steer->empty()) {
                    ctx.push(types::Message::user(std::move(*steer)));
                    injected_steer = true;
                }
            }
        }

        if (tool_calls.empty()) {
            ctx.set_consecutive_rebirths(0);
            emit_compaction_advisory(ctx, sink);

            if (injected_steer) {
                continue;
            }

            // Autonomous continuation via plan auto-nudge (capped at MAX_MANAGER_AUTONUDGES).
            const auto pending = plan.pending_tasks();
            if (!pending.empty() && autonudge_count < MAX_MANAGER_AUTONUDGES) {
                ++autonudge_count;
                std::string pending_str;
                for (std::size_t i = 0; i < pending.size(); ++i) {
                    if (i > 0) pending_str += ", ";
                    pending_str += pending[i];
                }
                sink.emit(llm::StreamEvent::status(
                    "Auto-nudge (" + std::to_string(autonudge_count) + "/" +
                    std::to_string(MAX_MANAGER_AUTONUDGES) + "): Plan incomplete (pending: " +
                    pending_str + ")"));
                ctx.push(types::Message::user(
                    "(SYSTEM NOTICE: The execution plan has pending tasks: [" + pending_str +
                    "]. If you need to revise the plan based on user instructions, call "
                    "`create_plan` to update it; otherwise, call `delegate_task` to continue "
                    "executing the pending tasks. Do not remain idle.)"));
                continue;
            }

            result.reason = TurnStopReason::Completed;
            result.final_text = reply.content;
            return result;
        }

        // Tool-call round.
        autonudge_count = 0;
        ctx.set_consecutive_rebirths(0);

        bool rebirth_applied = false;
        for (const auto& tc : tool_calls) {
            if (cancel.is_cancelled() || sink.is_aborted()) {
                ensure_pairing_boundary(ctx);
                result.reason = TurnStopReason::Cancelled;
                result.detail = "turn cancelled during tool dispatch";
                return result;
            }

            const std::string name = tc.function.name;
            const Json args_val = Json::try_parse(tc.function.arguments)
                                      .value_or(Json(tc.function.arguments));

            debug_log::log_tool_invocation("Manager", name, args_val);
            const std::string display = tool_args::preview_tool_call(name, args_val);
            sink.emit(llm::StreamEvent::status("[Tool Call] " + display));

            if (tc.is_malformed()) {
                const std::string err_msg =
                    "ERROR: Invalid or truncated arguments for tool '" + name +
                    "': output was cut off or contained unterminated JSON. Please reissue the "
                    "tool call with complete, valid JSON arguments.";
                sink.emit(llm::StreamEvent::status(err_msg));
                ctx.push(types::Message::tool(tc.id, err_msg));
                ++result.tool_calls_executed;
                if (opts.on_tool_result_commit) opts.on_tool_result_commit();
                watchdog.note_progress();
                continue;
            }

            if (name == tool_names::TOOL_REBIRTH) {
                harness::ToolResult r;
                if (ctx.consecutive_rebirths() > 0) {
                    r = harness::ToolResult::err(
                        "Rebirth checkpoint was already applied. You cannot invoke rebirth "
                        "consecutively. You must make progress on your tasks before invoking "
                        "rebirth again.");
                } else {
                    std::optional<std::string> summary;
                    if (const Json* sj = args_val.get("summary")) {
                        if (const auto s = sj->as_str_opt(); s.has_value()) {
                            summary = std::string(*s);
                        }
                    }
                    if (!summary.has_value()) {
                        r = harness::ToolResult::err(
                            "rebirth requires a `summary` string argument");
                    } else {
                        ctx.perform_rebirth(*summary);
                        r = harness::ToolResult::ok(
                            "Rebirth: compacted history and summarized progress.");
                    }
                }

                if (!r.is_error) {
                    sink.emit(llm::StreamEvent::status(r.content));
                    sink.emit(llm::StreamEvent::status("rebirth checkpoint applied"));
                    const auto current_pending = plan.pending_tasks();
                    std::string continuation;
                    if (!current_pending.empty()) {
                        std::string pending_str;
                        for (std::size_t i = 0; i < current_pending.size(); ++i) {
                            if (i > 0) pending_str += ", ";
                            pending_str += current_pending[i];
                        }
                        continuation =
                            "(SYSTEM: Rebirth checkpoint accepted. Conversation history has been "
                            "compacted. You have active pending tasks in your plan: [" +
                            pending_str +
                            "]. Do not call rebirth consecutively without making progress. "
                            "Proceed immediately with delegating or executing these pending "
                            "tasks.)";
                    } else {
                        continuation =
                            "(SYSTEM: Rebirth checkpoint accepted. Conversation history has been "
                            "compacted. Do not call rebirth consecutively without making "
                            "progress. Proceed immediately with delivering your final synthesis "
                            "to the user.)";
                    }
                    ctx.push(types::Message::user(std::move(continuation)));
                    ++result.tool_calls_executed;
                    if (opts.on_tool_result_commit) opts.on_tool_result_commit();
                    watchdog.note_progress();
                    rebirth_applied = true;
                    break;
                }

                const std::string err_out = "ERROR: " + r.content;
                sink.emit(llm::StreamEvent::status(err_out));
                ctx.push(types::Message::tool(tc.id, err_out));
                ++result.tool_calls_executed;
                if (opts.on_tool_result_commit) opts.on_tool_result_commit();
                watchdog.note_progress();
                continue;
            }

            const auto intervention = monitor.observe_tool(name, args_val);
            if (intervention == harness::monitor::Intervention::Block ||
                intervention == harness::monitor::Intervention::Cut) {
                const std::string err_msg = monitor.intervention_error(intervention).value_or(
                    "ERROR: Tool repetition detected for '" + name +
                    "'. Do not repeat identical calls.");
                const std::string full_err = err_msg.starts_with("ERROR:")
                                                 ? err_msg
                                                 : ("ERROR: " + err_msg);
                sink.emit(llm::StreamEvent::status(full_err));
                ctx.push(types::Message::tool(tc.id, full_err));
                ++result.tool_calls_executed;
                if (opts.on_tool_result_commit) opts.on_tool_result_commit();
                watchdog.note_progress();
                continue;
            }

            const harness::ToolInvocation inv{name, args_val};
            const auto outcome = harness::dispatch_manager(inv, &cancel);
            if (outcome.is_ok()) {
                const std::string& content = outcome.ok->content;
                sink.emit(llm::StreamEvent::status(content));
                ctx.push(types::Message::tool(tc.id, content));
                if (name == tool_names::TOOL_ARCHIVE_PLAN && !plan.exists()) {
                    sink.emit(llm::StreamEvent::status("plan archived"));
                }
            } else {
                const std::string err_msg =
                    "ERROR: " + (outcome.err.has_value() ? outcome.err->message() : "tool execution failed");
                sink.emit(llm::StreamEvent::status(err_msg));
                ctx.push(types::Message::tool(tc.id, err_msg));
            }

            ++result.tool_calls_executed;
            if (opts.on_tool_result_commit) opts.on_tool_result_commit();
            watchdog.note_progress();

            if (const auto exp = watchdog.expired(); exp.has_value()) {
                ensure_pairing_boundary(ctx);
                if (*exp == DeadlineKind::HardCap) {
                    result.reason = TurnStopReason::HardCapExceeded;
                    result.detail = "turn deadline: wall-clock bound exceeded";
                } else {
                    result.reason = TurnStopReason::WatchdogTimeout;
                    result.detail = "turn watchdog: no progress before idle limit";
                }
                return result;
            }
        }

        // Single repair boundary for the whole tool round (handles early break on
        // rebirth or cancel by synthesizing "(aborted)" for any skipped calls).
        ensure_pairing_boundary(ctx);

        if (rebirth_applied) {
            continue;
        }

        emit_compaction_advisory(ctx, sink);

        // Check whether the plan reached completion during this round.
        const auto plan_state = plan.work_state();
        if (plan_state.kind == PlanWorkStateKind::Complete) {
            result.reason = TurnStopReason::PlanComplete;
            result.final_text = reply.content;
            return result;
        }

        // Re-poll steering queue before next iteration.
        if (opts.poll_steer_injection) {
            while (auto steer = opts.poll_steer_injection()) {
                if (!steer->empty()) {
                    ctx.push(types::Message::user(std::move(*steer)));
                }
            }
        }
    }

    result.reason = TurnStopReason::Completed;
    result.detail = "max iterations reached";
    return result;
}

} // namespace marmel::manager
