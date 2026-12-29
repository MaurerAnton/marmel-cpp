// SPDX-License-Identifier: AGPL-3.0-only
// Shared stream channel, StreamSink, TurnStreamHandler (token & thinking budgets,
// repetition detection, thinking demux, pre-emptive steering pause/resume), and
// ChatRequest assembly for Manager and specialist turns.
// Rust origin: src/llm/stream.rs.

#include "marmel/llm/stream.hpp"

#include <algorithm>
#include <utility>

#include "marmel/debug_log.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/text_util.hpp"
#include "marmel/ui/events.hpp"

namespace marmel::llm {

namespace {

std::optional<std::string> normalized_reasoning_effort(const std::optional<std::string>& raw) {
    if (!raw.has_value()) return std::nullopt;
    std::string_view trimmed = text_util::trim(*raw);
    if (trimmed.empty()) return std::nullopt;
    return std::string(trimmed);
}

std::string format_bus_agent_tag(std::string_view agent_name,
                                 std::optional<std::string_view> task_id) {
    if (task_id.has_value() && !text_util::trim(*task_id).empty()) {
        return std::string(agent_name) + "-" + std::string(text_util::trim(*task_id));
    }
    return std::string(agent_name);
}

bool is_empty_production(const types::Message& m) {
    if (m.role != types::MsgRole::Assistant) return false;
    bool no_content = !m.content.has_value() || m.content->empty();
    return no_content && m.tool_calls.empty();
}

types::ChatRequest build_continuation_request(const types::ChatRequest& original_req,
                                              const std::vector<types::Message>& base_messages,
                                              std::string_view accumulated_content,
                                              std::string_view accumulated_thinking) {
    types::ChatRequest req = original_req;
    std::vector<types::Message> msgs = base_messages;
    if (!accumulated_content.empty() || !accumulated_thinking.empty()) {
        std::optional<std::string> c =
            accumulated_content.empty() ? std::nullopt
                                        : std::optional<std::string>(std::string(accumulated_content));
        std::optional<std::string> r =
            accumulated_thinking.empty() ? std::nullopt
                                         : std::optional<std::string>(std::string(accumulated_thinking));
        msgs.push_back(types::Message::assistant(std::move(c), std::move(r), {}));
    }
    req.messages = std::move(msgs);
    return req;
}

types::ChatRequest build_fallback_continuation_request(
    const types::ChatRequest& original_req,
    const std::vector<types::Message>& base_messages,
    std::string_view accumulated_content) {
    types::ChatRequest req = original_req;
    std::vector<types::Message> msgs = base_messages;
    msgs.push_back(types::Message::assistant(std::string(accumulated_content), std::nullopt, {}));
    msgs.push_back(types::Message::user(
        "(System continuation notice: continue generating your response directly from where you "
        "were interrupted. Do not repeat anything.)"));
    req.messages = std::move(msgs);
    return req;
}

struct ResumableStreamOutput {
    StreamedReply reply;
    bool budget_exceeded = false;
    bool thinking_budget_exceeded = false;
    bool rep_triggered = false;
    bool was_aborted_by_steer = false;
};

struct ResumableStreamResult {
    std::optional<ResumableStreamOutput> ok;
    std::optional<ChatError> err;
    bool is_ok() const noexcept { return ok.has_value(); }
};

ResumableStreamResult chat_stream_resumable(const ChatClient& client,
                                            const types::ChatRequest& req,
                                            StreamSink& sink,
                                            std::size_t max_tokens,
                                            std::size_t max_thinking_tokens,
                                            harness::monitor::RepetitionDetector& rep_detector,
                                            bool preserve_thinking,
                                            const async::CancelToken* cancel) {
    TurnStreamHandler handler(max_tokens, max_thinking_tokens, &rep_detector, cancel, preserve_thinking);

    types::ChatRequest current_req = req;
    const std::vector<types::Message> base_messages = req.messages;
    std::vector<types::ToolCall> all_tool_calls;
    bool was_aborted_by_steer = false;

    ReplyOutcome outcome = ReplyOutcome::Truncated;
    TerminalCause cause = TerminalCause::StreamEnd;
    std::optional<std::string> finish_reason;
    std::size_t deltas = 0;
    std::size_t bytes = 0;
    std::size_t dropped_tool_calls = 0;

    while (true) {
        ChatResult reply_res = client.chat_stream(
            current_req,
            [&](std::string_view delta) -> bool { return handler.on_chunk_with_sink(delta, sink); },
            cancel);

        StreamedReply reply;
        if (reply_res.is_ok()) {
            reply = std::move(*reply_res.reply);
        } else {
            ChatError err = std::move(*reply_res.error);
            // Mid-stream interruption carries a partial reply that we surface without retry.
            if (err.kind == ChatErrorKind::Interrupted && err.partial_reply.has_value()) {
                reply = std::move(*err.partial_reply);
            } else if (current_req.messages.size() > base_messages.size()) {
                types::ChatRequest fallback_req = build_fallback_continuation_request(
                    current_req, base_messages, handler.demux.content());
                ChatResult fb_res = client.chat_stream(
                    fallback_req,
                    [&](std::string_view delta) -> bool {
                        return handler.on_chunk_with_sink(delta, sink);
                    },
                    cancel);
                if (fb_res.is_ok()) {
                    reply = std::move(*fb_res.reply);
                } else if (fb_res.error && fb_res.error->kind == ChatErrorKind::Interrupted &&
                           fb_res.error->partial_reply.has_value()) {
                    reply = std::move(*fb_res.error->partial_reply);
                } else {
                    return {std::nullopt, std::move(err)};
                }
            } else {
                return {std::nullopt, std::move(err)};
            }
        }

        outcome = reply.outcome;
        cause = reply.cause;
        if (reply.finish_reason.has_value()) {
            finish_reason = reply.finish_reason;
        }
        deltas += reply.deltas;
        bytes += reply.bytes;
        dropped_tool_calls += reply.dropped_tool_calls;

        // Filtered replies are terminal: never continued, never resumed.
        if (outcome == ReplyOutcome::Filtered) {
            async::log_warn("llm::stream",
                            "LLM reply filtered (finish_reason=" + finish_reason.value_or("<none>") +
                                ") — terminal, no usable answer: not continued, not resumed");
            break;
        }

        for (auto& tc : reply.tool_calls) {
            all_tool_calls.push_back(std::move(tc));
        }

        if (auto user_input = handler.take_pause_request(); user_input.has_value()) {
            debug_log::log_stream_pause(current_req.model, *user_input, handler.tokens_count);
            PauseAction action = sink.on_pause(*user_input);
            if (action == PauseAction::Resume) {
                debug_log::log_stream_resume(current_req.model, handler.demux.content().size());
                current_req = build_continuation_request(current_req, base_messages,
                                                         handler.demux.content(),
                                                         handler.demux.thinking());
                continue;
            }
            debug_log::log_stream_abort(current_req.model,
                                        "aborted by steer arbitrator during pause");
            was_aborted_by_steer = true;
            break;
        }
        break;
    }

    handler.finish_with_sink(sink);

    if (was_aborted_by_steer) {
        outcome = ReplyOutcome::Cancelled;
        cause = TerminalCause::CallerAbort;
    }

    ResumableStreamOutput out;
    out.reply.content = handler.demux.content();
    out.reply.reasoning = handler.demux.thinking();
    out.reply.tool_calls = std::move(all_tool_calls);
    out.reply.outcome = outcome;
    out.reply.cause = cause;
    out.reply.finish_reason = finish_reason;
    out.reply.deltas = deltas;
    out.reply.bytes = bytes;
    out.reply.dropped_tool_calls = dropped_tool_calls;
    out.budget_exceeded = handler.budget_exceeded;
    out.thinking_budget_exceeded = handler.thinking_budget_exceeded;
    out.rep_triggered = handler.rep_triggered;
    out.was_aborted_by_steer = was_aborted_by_steer;
    return {std::move(out), std::nullopt};
}

} // namespace

std::string VecSink::content() const {
    std::string out;
    for (const auto& ev : events) {
        if (ev.kind == StreamEventKind::Content) {
            out.append(ev.text);
        }
    }
    return out;
}

std::string VecSink::thinking() const {
    std::string out;
    for (const auto& ev : events) {
        if (ev.kind == StreamEventKind::Thinking) {
            out.append(ev.text);
        }
    }
    return out;
}

StreamConfig StreamConfig::from_config(const config::Config& cfg) {
    config::MonitoringConfig default_mon;
    const config::MonitoringConfig& mon = cfg.monitoring.has_value() ? *cfg.monitoring : default_mon;
    StreamConfig out;
    out.model = cfg.model;
    out.temperature = cfg.temperature;
    out.top_p = cfg.top_p;
    out.frequency_penalty = cfg.frequency_penalty;
    out.presence_penalty = cfg.presence_penalty;
    out.preserve_thinking = cfg.preserve_thinking;
    out.recovery = false;
    out.mcp_servers = cfg.effective_orchestration_mcp_servers();
    out.repetition_threshold = mon.repetition_threshold;
    out.min_pattern_len = mon.min_pattern_len;
    out.max_stream_tokens = mon.max_stream_tokens;
    out.max_thinking_tokens = mon.max_thinking_tokens;
    out.reasoning_effort = cfg.reasoning_effort;
    return out;
}

TurnStreamHandler::TurnStreamHandler(std::size_t max_toks,
                                     std::size_t max_think_toks,
                                     harness::monitor::RepetitionDetector* rep_det,
                                     const async::CancelToken* cancel_tok,
                                     bool preserve_thinking)
    : max_tokens(std::max<std::size_t>(max_toks, 256)),
      max_thinking_tokens(std::max<std::size_t>(max_think_toks, 256)),
      demux(ThinkingDemuxer::with_preserve(preserve_thinking)),
      rep_detector(rep_det),
      cancellation_token(cancel_tok) {}

TurnStreamHandler TurnStreamHandler::for_sink(std::size_t max_toks,
                                              harness::monitor::RepetitionDetector* rep_det,
                                              bool preserve_thinking) {
    return TurnStreamHandler(max_toks, std::numeric_limits<std::size_t>::max(), rep_det, nullptr,
                             preserve_thinking);
}

TurnStreamHandler TurnStreamHandler::for_sink_with_thinking_budget(
    std::size_t max_toks,
    std::size_t max_think_toks,
    harness::monitor::RepetitionDetector* rep_det,
    bool preserve_thinking) {
    return TurnStreamHandler(max_toks, max_think_toks, rep_det, nullptr, preserve_thinking);
}

std::optional<std::string> TurnStreamHandler::take_pause_request() {
    auto out = std::move(pause_requested);
    pause_requested.reset();
    return out;
}

bool TurnStreamHandler::on_chunk_with_sink(std::string_view delta, StreamSink& sink) {
    if (!delta.empty()) {
        ++tokens_count;
        if (tokens_count > max_tokens) {
            budget_exceeded = true;
        }
    }

    (void)demux.push_delta(delta, [&](DeltaKind kind, std::string_view text) {
        if (kind == DeltaKind::Content) {
            if (rep_detector) {
                rep_detector->push(text);
                if (rep_detector->is_repeating()) {
                    rep_triggered = true;
                }
            }
            sink.emit(StreamEvent::content(std::string(text)));
        } else {
            if (!text.empty()) {
                const std::size_t tok_est = (text.size() <= 4) ? 1 : ((text.size() + 3) / 4);
                thinking_tokens_count += tok_est;
                if (thinking_tokens_count > max_thinking_tokens) {
                    thinking_budget_exceeded = true;
                }
            }
            sink.emit(StreamEvent::thinking(std::string(text)));
        }
    });

    StreamControl ctrl = sink.poll_control();
    if (ctrl.kind == StreamControlKind::Abort) {
        return false;
    }
    if (ctrl.kind == StreamControlKind::Pause) {
        pause_requested = std::move(ctrl.user_input);
        return false;
    }

    const bool cancelled = (cancellation_token && cancellation_token->is_cancelled());
    return !cancelled && !rep_triggered && !budget_exceeded && !thinking_budget_exceeded &&
           !orchestrator::is_globally_cancelled();
}

bool TurnStreamHandler::on_chunk_to_bus(std::string_view delta,
                                        std::string_view agent_name,
                                        std::optional<std::string_view> task_id) {
    if (!delta.empty()) {
        ++tokens_count;
        if (tokens_count > max_tokens) {
            budget_exceeded = true;
        }
    }

    const std::string tag = format_bus_agent_tag(agent_name, task_id);
    (void)demux.push_delta(delta, [&](DeltaKind kind, std::string_view text) {
        if (kind == DeltaKind::Content) {
            if (rep_detector) {
                rep_detector->push(text);
                if (rep_detector->is_repeating()) {
                    rep_triggered = true;
                }
            }
            orchestrator::emit_event(ui::Event::subagent_message(tag, std::string(text)));
        } else {
            if (!text.empty()) {
                const std::size_t tok_est = (text.size() <= 4) ? 1 : ((text.size() + 3) / 4);
                thinking_tokens_count += tok_est;
                if (thinking_tokens_count > max_thinking_tokens) {
                    thinking_budget_exceeded = true;
                }
            }
            orchestrator::emit_event(ui::Event::subagent_thinking(tag, std::string(text)));
        }
    });

    const bool cancelled = (cancellation_token && cancellation_token->is_cancelled());
    return !cancelled && !rep_triggered && !budget_exceeded && !thinking_budget_exceeded &&
           !orchestrator::is_globally_cancelled();
}

void TurnStreamHandler::finish_with_sink(StreamSink& sink) {
    demux.finish_delta([&](DeltaKind kind, std::string_view text) {
        if (kind == DeltaKind::Content) {
            sink.emit(StreamEvent::content(std::string(text)));
        } else {
            sink.emit(StreamEvent::thinking(std::string(text)));
        }
    });
}

void TurnStreamHandler::finish_to_bus(std::string_view agent_name,
                                      std::optional<std::string_view> task_id) {
    const std::string tag = format_bus_agent_tag(agent_name, task_id);
    demux.finish_delta([&](DeltaKind kind, std::string_view text) {
        if (kind == DeltaKind::Content) {
            orchestrator::emit_event(ui::Event::subagent_message(tag, std::string(text)));
        } else {
            orchestrator::emit_event(ui::Event::subagent_thinking(tag, std::string(text)));
        }
    });
}

types::ChatRequest build_request(const std::vector<types::Message>& messages,
                                 const StreamConfig& cfg,
                                 const std::optional<std::vector<types::ToolDef>>& tools) {
    std::vector<types::ToolDef> effective_tools;
    if (tools.has_value()) {
        effective_tools = *tools;
    } else {
        effective_tools = types::ToolDef::manager_tools();
        for (const auto& t : harness::allowed_mcp_tools(cfg.mcp_servers)) {
            std::optional<std::string_view> desc;
            if (t.description.has_value()) {
                desc = std::string_view(*t.description);
            }
            effective_tools.push_back(
                types::ToolDef::from_mcp(t.qualified_name(), desc, t.input_schema));
        }
    }

    types::ChatRequest req;
    req.model = cfg.model;
    req.messages = messages;
    req.temperature = cfg.temperature;
    req.top_p = cfg.top_p;
    req.frequency_penalty = cfg.frequency_penalty;
    req.presence_penalty = cfg.presence_penalty;
    req.stream = true;
    req.enable_thinking = std::nullopt;
    req.reasoning_effort = normalized_reasoning_effort(cfg.reasoning_effort);
    req.tools = std::move(effective_tools);

    if (cfg.recovery) {
        return apply_recovery(req, RecoveryAdjustment{});
    }
    return req;
}

ChatResult chat_client_turn(const ChatClient& client,
                            const std::vector<types::Message>& messages,
                            const StreamConfig& cfg,
                            StreamSink& sink,
                            const std::optional<std::vector<types::ToolDef>>& tools,
                            const async::CancelToken* cancel) {
    std::vector<types::Message> transcript = messages;
    const NudgePolicy nudge;
    std::uint32_t empty_attempts = 0;
    bool recovery = cfg.recovery;

    while (true) {
        StreamConfig turn_cfg = cfg;
        turn_cfg.recovery = recovery;
        recovery = false;

        types::ChatRequest req = build_request(transcript, turn_cfg, tools);

        const std::size_t max_tokens = std::max<std::size_t>(cfg.max_stream_tokens, 256);
        const std::size_t max_thinking_tokens = std::max<std::size_t>(cfg.max_thinking_tokens, 256);
        harness::monitor::RepetitionDetector rep_detector(cfg.repetition_threshold,
                                                          cfg.min_pattern_len);

        auto res = chat_stream_resumable(client, req, sink, max_tokens, max_thinking_tokens,
                                         rep_detector, cfg.preserve_thinking, cancel);
        if (!res.is_ok()) {
            return {std::nullopt, std::move(*res.err)};
        }

        ResumableStreamOutput out = std::move(*res.ok);

        // XML tool-call rescue when no structured tool calls were emitted.
        if (out.reply.tool_calls.empty() && !out.reply.content.empty()) {
            auto monitor = harness::monitor::HarnessMonitor::with_new_stats();
            auto rescued = monitor.rescue_xml(out.reply.content);
            if (!rescued.empty()) {
                out.reply.tool_calls = std::move(rescued);
            }
        }

        // Immediate return on steer abort, global cancellation, or sink abort.
        if (out.was_aborted_by_steer || orchestrator::is_globally_cancelled() ||
            (cancel && cancel->is_cancelled()) ||
            sink.poll_control().kind == StreamControlKind::Abort) {
            return {std::move(out.reply), std::nullopt};
        }

        // Provider content_filter is terminal: zero nudges, zero retries.
        if (out.reply.outcome == ReplyOutcome::Filtered) {
            async::log_warn("llm::stream",
                            "LLM reply filtered (finish_reason=" +
                                out.reply.finish_reason.value_or("<none>") +
                                ") — terminal, no usable answer: not nudged, not continued");
            ChatError err;
            err.kind = ChatErrorKind::Filtered;
            err.finish_reason = out.reply.finish_reason.value_or("");
            err.partial_reply = std::move(out.reply);
            return {std::nullopt, std::move(err)};
        }

        const bool has_tools = !out.reply.tool_calls.empty();

        types::Message assistant = types::Message::assistant(
            out.reply.content.empty() ? std::nullopt : std::optional<std::string>(out.reply.content),
            out.reply.reasoning.empty() ? std::nullopt : std::optional<std::string>(out.reply.reasoning),
            out.reply.tool_calls);

        if (out.thinking_budget_exceeded && !has_tools && empty_attempts < nudge.max_attempts()) {
            ++empty_attempts;
            async::log_warn("llm::stream",
                            "Stream terminated due to reasoning token budget (" +
                                std::to_string(max_thinking_tokens) +
                                ") — injecting reasoning recovery nudge (" +
                                std::to_string(empty_attempts) + "/" +
                                std::to_string(nudge.max_attempts()) + ")");
            sink.emit(StreamEvent::status("reasoning budget reached (" +
                                          std::to_string(max_thinking_tokens) + " tokens) — nudge " +
                                          std::to_string(empty_attempts) + "/" +
                                          std::to_string(nudge.max_attempts())));
            std::string trimmed_c(text_util::trim(out.reply.content));
            std::string content_msg =
                trimmed_c.empty()
                    ? ("[Reasoning budget reached: exceeded " +
                       std::to_string(max_thinking_tokens) + " token limit]")
                    : out.reply.content;
            transcript.push_back(types::Message::assistant(
                std::move(content_msg), assistant.reasoning_content, {}));
            transcript.push_back(types::Message::user(
                "SYSTEM NOTICE: Maximum reasoning budget of " +
                std::to_string(max_thinking_tokens) +
                " tokens reached for this turn. Stop internal reasoning immediately. Proceed "
                "directly to provide your output deliverables or execute required tools."));
            recovery = true;
            continue;
        }

        if (out.budget_exceeded && !has_tools && empty_attempts < nudge.max_attempts()) {
            ++empty_attempts;
            async::log_warn("llm::stream",
                            "Stream terminated due to output token budget (" +
                                std::to_string(max_tokens) +
                                ") — injecting budget recovery nudge (" +
                                std::to_string(empty_attempts) + "/" +
                                std::to_string(nudge.max_attempts()) + ")");
            sink.emit(StreamEvent::status("output budget reached (" + std::to_string(max_tokens) +
                                          " tokens) — nudge " + std::to_string(empty_attempts) +
                                          "/" + std::to_string(nudge.max_attempts())));
            transcript.push_back(types::Message::assistant(
                "[Generation truncated: exceeded " + std::to_string(max_tokens) +
                    " token single-turn limit]",
                std::nullopt, {}));
            transcript.push_back(types::Message::user(
                "SYSTEM NOTICE: Your response exceeded the single-turn output budget limit (" +
                std::to_string(max_tokens) +
                " tokens) and was truncated. Please be concise and execute your necessary tools "
                "(such as `delegate_task` or `create_plan`) now."));
            recovery = true;
            continue;
        }

        if (out.rep_triggered && !has_tools && empty_attempts < nudge.max_attempts()) {
            ++empty_attempts;
            async::log_warn("llm::stream",
                            "Stream terminated due to repetitive loop — injecting repetition nudge (" +
                                std::to_string(empty_attempts) + "/" +
                                std::to_string(nudge.max_attempts()) + ")");
            sink.emit(StreamEvent::status("repetition loop recovered — nudge " +
                                          std::to_string(empty_attempts) + "/" +
                                          std::to_string(nudge.max_attempts())));
            transcript.push_back(types::Message::assistant(
                "[Generation interrupted due to repetitive loop]", std::nullopt, {}));
            transcript.push_back(types::Message::user(
                "SYSTEM NOTICE: Repetitive generation loop detected. Terminate conversational "
                "debate immediately and call your required tools (such as `delegate_task` or "
                "`create_plan`) now."));
            recovery = true;
            continue;
        }

        if (is_interrupted(out.reply.outcome)) {
            sink.emit(StreamEvent::status(
                std::string("LLM reply ") + std::string(reply_outcome_as_str(out.reply.outcome)) +
                " after " + std::to_string(out.reply.deltas) +
                " deltas — partial output, not a completed answer"));
        } else if (is_empty_production(assistant) && nudge.should_nudge(empty_attempts)) {
            ++empty_attempts;
            sink.emit(StreamEvent::status("empty production — nudge " +
                                          std::to_string(empty_attempts) + "/" +
                                          std::to_string(nudge.max_attempts())));
            transcript.push_back(std::move(assistant));
            transcript = nudge.nudge(std::move(transcript));
            continue;
        }

        return {std::move(out.reply), std::nullopt};
    }
}

} // namespace marmel::llm
