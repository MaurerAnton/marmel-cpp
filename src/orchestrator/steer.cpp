// SPDX-License-Identifier: AGPL-3.0-only
// Steer Arbitrator, incremental JSON "response" extractor, subtask action
// normalization, steering history correlation helpers, and execution plan summary.
// Rust origin: src/orchestrator/steer.rs + steer_extractor.rs + plan_summary.rs.

#include "marmel/orchestrator/steer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/llm/thinking.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/prompts.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/types.hpp"

namespace marmel::orchestrator::steer {

namespace {

inline constexpr std::array<std::string_view, 3> PENDING_ENTRY_MARKERS = {
    "awaiting specialist reply",
    "ForwardToWorker",
    "follow-up",
};

std::string fold_action_key(std::string_view raw) {
    std::string_view trimmed = text_util::trim(raw);
    std::string out;
    out.reserve(trimmed.size());
    for (char c : trimmed) {
        if (c == '_' || c == '-' || c == ' ') {
            continue;
        }
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool is_identifier_char(char c) noexcept {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '-' || c == '_' || c == '.';
}

void append_utf8_codepoint(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | ((cp >> 6) & 0x1FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | ((cp >> 12) & 0x0FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | ((cp >> 18) & 0x07U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

std::optional<SteerDecision> parse_decision_from_json(const Json& j) {
    if (!j.is_object()) {
        return std::nullopt;
    }
    const Json* dec_j = j.get("decision");
    if (!dec_j || !dec_j->as_str_opt().has_value()) {
        return std::nullopt;
    }
    SteerDecision d;
    d.decision = std::string(*dec_j->as_str_opt());

    if (const Json* r = j.get("response"); r && r->as_str_opt().has_value()) {
        d.response = std::string(*r->as_str_opt());
    }
    if (const Json* t = j.get("tier"); t && t->as_str_opt().has_value()) {
        d.tier = std::string(*t->as_str_opt());
    }
    if (const Json* m = j.get("model"); m && m->as_str_opt().has_value()) {
        d.model = std::string(*m->as_str_opt());
    }
    if (const Json* subs = j.get("subtasks"); subs && subs->is_array()) {
        for (const auto& item : subs->as_array()) {
            d.subtasks.push_back(SteerSubtaskDecision::from_json(item));
        }
    }
    if (const Json* ss = j.get("sleep_seconds"); ss && ss->as_u64_opt().has_value()) {
        d.sleep_seconds = *ss->as_u64_opt();
    }
    if (const Json* sw = j.get("share_with_orchestrator"); sw && sw->is_bool()) {
        d.share_with_orchestrator = sw->as_bool();
    }
    if (const Json* note = j.get("orchestrator_note"); note && note->as_str_opt().has_value()) {
        d.orchestrator_note = std::string(*note->as_str_opt());
    }

    if (text_util::eq_ignore_ascii_case(d.decision, "Sleep") && !d.sleep_seconds.has_value()) {
        d.sleep_seconds = tool_args::SLEEP_DEFAULT_SECS;
    }
    return d;
}

std::string render_plan_step(const plan_parse::TaskLine& task) {
    std::string step;
    if (task.task_id.has_value() && !task.task_id->empty()) {
        step.push_back('[');
        step.append(*task.task_id);
        step.push_back(']');
    }
    std::string_view body = text_util::trim(task.description_body);
    if (!body.empty()) {
        if (!step.empty()) {
            step.push_back(' ');
        }
        step.append(body);
    }
    if (task.role_hint.has_value() && !task.role_hint->empty()) {
        if (!step.empty()) {
            step.push_back(' ');
        }
        step.push_back('(');
        step.append(*task.role_hint);
        step.push_back(')');
    }
    return step;
}

std::string format_duration_human_local(std::uint64_t secs) {
    if (secs < 60) {
        return std::to_string(secs) + "s";
    }
    const std::uint64_t mins = secs / 60;
    const std::uint64_t rem_s = secs % 60;
    if (mins < 60) {
        return std::to_string(mins) + "m " + std::to_string(rem_s) + "s";
    }
    const std::uint64_t hrs = mins / 60;
    const std::uint64_t rem_m = mins % 60;
    return std::to_string(hrs) + "h " + std::to_string(rem_m) + "m";
}

} // namespace

std::optional<SteerSubtaskAction> normalize_steer_subtask_action(std::string_view raw) {
    const std::string key = fold_action_key(raw);
    if (key == "cancel" || key == "canceltask" || key == "cancelsubtask" ||
        key == "cancelworker" || key == "cancelstream" || key == "abort" ||
        key == "aborttask" || key == "abortimmediately" || key == "abortstream" ||
        key == "stop" || key == "stoptask" || key == "terminate" ||
        key == "terminatetask") {
        return SteerSubtaskAction::Cancel;
    }
    if (key == "forwardnotice" || key == "forward" || key == "forwardtoworker" ||
        key == "forwardmessage" || key == "sendnotice" || key == "postnotice" ||
        key == "notice" || key == "notifyworker" || key == "replytoarbitrator" ||
        key == "answerarbitrator") {
        return SteerSubtaskAction::ForwardNotice;
    }
    if (key == "delegatetask" || key == "delegate" || key == "delegatenewtask" ||
        key == "newtask" || key == "newsubtask" || key == "createtask" ||
        key == "starttask" || key == "spawntask") {
        return SteerSubtaskAction::DelegateTask;
    }
    if (tool_names::is_sleep_tool_grammar_spelling(key)) {
        return SteerSubtaskAction::Sleep;
    }
    async::log_warn("steer",
                    "Rejecting unrecognized steer subtask action '" + std::string(raw) +
                        "' (expected one of: ForwardNotice, Cancel, DelegateTask, Sleep)");
    return std::nullopt;
}

std::string_view steer_subtask_action_str(SteerSubtaskAction action) noexcept {
    switch (action) {
        case SteerSubtaskAction::ForwardNotice: return "ForwardNotice";
        case SteerSubtaskAction::Cancel:        return "Cancel";
        case SteerSubtaskAction::DelegateTask:  return "DelegateTask";
        case SteerSubtaskAction::Sleep:         return "Sleep";
    }
    return "Unknown";
}

Json SteerSubtaskDecision::to_json() const {
    Json obj = Json::object();
    obj.set("tool_call_id", Json(tool_call_id));
    obj.set("action", Json(action));
    if (message.has_value()) obj.set("message", Json(*message));
    if (agent_name.has_value()) obj.set("agent_name", Json(*agent_name));
    if (prompt.has_value()) obj.set("prompt", Json(*prompt));
    if (sleep_seconds.has_value()) {
        obj.set("sleep_seconds", Json(static_cast<std::int64_t>(*sleep_seconds)));
    }
    if (share_with_orchestrator.has_value()) {
        obj.set("share_with_orchestrator", Json(*share_with_orchestrator));
    }
    return obj;
}

SteerSubtaskDecision SteerSubtaskDecision::from_json(const Json& j) {
    SteerSubtaskDecision d;
    if (!j.is_object()) {
        return d;
    }
    if (const Json* id = j.get("tool_call_id"); id && id->as_str_opt().has_value()) {
        d.tool_call_id = std::string(*id->as_str_opt());
    }
    if (const Json* act = j.get("action"); act && act->as_str_opt().has_value()) {
        d.action = std::string(*act->as_str_opt());
    }
    if (const Json* msg = j.get("message"); msg && msg->as_str_opt().has_value()) {
        d.message = std::string(*msg->as_str_opt());
    }
    if (const Json* ag = j.get("agent_name"); ag && ag->as_str_opt().has_value()) {
        d.agent_name = std::string(*ag->as_str_opt());
    }
    if (const Json* pr = j.get("prompt"); pr && pr->as_str_opt().has_value()) {
        d.prompt = std::string(*pr->as_str_opt());
    }
    if (const Json* ss = j.get("sleep_seconds"); ss && ss->as_u64_opt().has_value()) {
        d.sleep_seconds = *ss->as_u64_opt();
    }
    if (const Json* sw = j.get("share_with_orchestrator"); sw && sw->is_bool()) {
        d.share_with_orchestrator = sw->as_bool();
    }
    return d;
}

Json SteerDecision::to_json() const {
    Json obj = Json::object();
    obj.set("decision", Json(decision));
    if (response.has_value()) obj.set("response", Json(*response));
    else obj.set("response", Json::null());
    if (tier.has_value()) obj.set("tier", Json(*tier));
    if (model.has_value()) obj.set("model", Json(*model));
    Json subs = Json::array();
    for (const auto& s : subtasks) {
        subs.push(s.to_json());
    }
    obj.set("subtasks", std::move(subs));
    if (sleep_seconds.has_value()) {
        obj.set("sleep_seconds", Json(static_cast<std::int64_t>(*sleep_seconds)));
    }
    if (share_with_orchestrator.has_value()) {
        obj.set("share_with_orchestrator", Json(*share_with_orchestrator));
    }
    if (orchestrator_note.has_value()) {
        obj.set("orchestrator_note", Json(*orchestrator_note));
    }
    return obj;
}

std::optional<SteerDecision> SteerDecision::parse(std::string_view raw_in) {
    std::string raw(text_util::trim(raw_in));
    if (raw.empty()) {
        return std::nullopt;
    }

    auto demuxed = llm::thinking::demux_stream(raw);
    if (!text_util::trim(demuxed.content).empty()) {
        raw = std::string(text_util::trim(demuxed.content));
    } else if (!text_util::trim(demuxed.thinking).empty()) {
        raw = std::string(text_util::trim(demuxed.thinking));
    }

    std::string_view candidate = raw;
    if (candidate.starts_with("```json")) {
        candidate.remove_prefix(7);
        if (auto end_fence = candidate.rfind("```"); end_fence != std::string_view::npos) {
            candidate = candidate.substr(0, end_fence);
        }
        candidate = text_util::trim(candidate);
    } else if (candidate.starts_with("```")) {
        candidate.remove_prefix(3);
        if (auto end_fence = candidate.rfind("```"); end_fence != std::string_view::npos) {
            candidate = candidate.substr(0, end_fence);
        }
        candidate = text_util::trim(candidate);
    } else {
        auto start = candidate.find('{');
        auto end = candidate.rfind('}');
        if (start != std::string_view::npos && end != std::string_view::npos && end >= start) {
            candidate = candidate.substr(start, end - start + 1);
        }
    }

    if (auto j = Json::try_parse(candidate); j.has_value()) {
        if (auto parsed = parse_decision_from_json(*j); parsed.has_value()) {
            return parsed;
        }
    }

    // Fallback scan over every '{' up to the last '}' in raw.
    if (auto end = raw.rfind('}'); end != std::string::npos) {
        for (std::size_t pos = raw.find('{'); pos != std::string::npos && pos <= end;
             pos = raw.find('{', pos + 1)) {
            std::string_view slice(raw.data() + pos, end - pos + 1);
            if (auto j = Json::try_parse(slice); j.has_value()) {
                if (auto parsed = parse_decision_from_json(*j); parsed.has_value()) {
                    return parsed;
                }
            }
        }
    }

    return std::nullopt;
}

std::string StreamingResponseExtractor::feed(std::string_view chunk) {
    if (done_ || chunk.empty()) {
        return {};
    }

    std::string output;

    auto process_byte = [&](char ch) -> bool {
        // When scan_pos_ == 1 inside in_value_, buf_ accumulates the 4 hex digits of \uXXXX.
        if (scan_pos_ == 1) {
            buf_.push_back(ch);
            if (buf_.size() == 4) {
                std::uint32_t cp = 0;
                bool valid_hex = true;
                for (char hc : buf_) {
                    cp <<= 4;
                    if (hc >= '0' && hc <= '9') cp |= static_cast<std::uint32_t>(hc - '0');
                    else if (hc >= 'a' && hc <= 'f') cp |= static_cast<std::uint32_t>(hc - 'a' + 10);
                    else if (hc >= 'A' && hc <= 'F') cp |= static_cast<std::uint32_t>(hc - 'A' + 10);
                    else {
                        valid_hex = false;
                        break;
                    }
                }
                if (valid_hex) {
                    append_utf8_codepoint(output, cp);
                }
                buf_.clear();
                scan_pos_ = 0;
            }
            return false;
        }

        if (escape_) {
            escape_ = false;
            switch (ch) {
                case 'n':  output.push_back('\n'); break;
                case 'r':  output.push_back('\r'); break;
                case 't':  output.push_back('\t'); break;
                case '\\': output.push_back('\\'); break;
                case '"':  output.push_back('"'); break;
                case '/':  output.push_back('/'); break;
                case 'u':
                    buf_.clear();
                    scan_pos_ = 1;
                    break;
                default:
                    output.push_back('\\');
                    output.push_back(ch);
                    break;
            }
            return false;
        }

        if (ch == '\\') {
            escape_ = true;
            return false;
        }
        if (ch == '"') {
            done_ = true;
            in_value_ = false;
            return true;
        }
        output.push_back(ch);
        return false;
    };

    if (!in_value_) {
        buf_.append(chunk.data(), chunk.size());
        constexpr std::string_view KEY = "\"response\"";
        std::size_t key_pos = buf_.find(KEY);
        if (key_pos == std::string::npos) {
            return {};
        }
        std::size_t colon_pos = buf_.find(':', key_pos + KEY.size());
        if (colon_pos == std::string::npos) {
            return {};
        }
        std::size_t after_colon = colon_pos + 1;
        while (after_colon < buf_.size() &&
               std::isspace(static_cast<unsigned char>(buf_[after_colon])) != 0) {
            ++after_colon;
        }
        if (after_colon >= buf_.size()) {
            return {};
        }
        if (buf_[after_colon] == '"') {
            in_value_ = true;
            scan_pos_ = 0;
            std::string tail = buf_.substr(after_colon + 1);
            buf_.clear();
            for (char ch : tail) {
                if (process_byte(ch)) {
                    break;
                }
            }
            return output;
        }
        std::string_view rest = std::string_view(buf_).substr(after_colon);
        if (rest.starts_with("null") || (!rest.empty() && rest[0] != 'n')) {
            done_ = true;
            buf_.clear();
            return {};
        }
        return {};
    }

    for (char ch : chunk) {
        if (process_byte(ch)) {
            break;
        }
    }
    return output;
}

void StreamingResponseExtractor::reset() {
    buf_.clear();
    in_value_ = false;
    escape_ = false;
    done_ = false;
    scan_pos_ = 0;
}

SteerDecision sleep_steer_decision(std::string_view arguments_json) {
    Json args = Json::try_parse(arguments_json).value_or(Json::object());
    const std::uint64_t secs = tool_args::sleep_duration_secs(args);
    std::string reason;
    if (const Json* r = args.get("reason"); r && r->as_str_opt().has_value()) {
        reason = std::string(*r->as_str_opt());
    }
    SteerDecision d;
    d.decision = "Sleep";
    d.sleep_seconds = secs;
    if (reason.empty()) {
        d.response = "Sleeping for " + std::to_string(secs) + " seconds...";
    } else {
        d.response = "Sleeping for " + std::to_string(secs) + " seconds (" + reason + ")...";
    }
    return d;
}

bool entry_names_notice_id(std::string_view text, std::string_view notice_id) {
    std::string_view nid = text_util::trim(notice_id);
    if (nid.empty()) {
        return false;
    }
    std::size_t pos = 0;
    while ((pos = text.find(nid, pos)) != std::string_view::npos) {
        const bool before_ok = (pos == 0) || !is_identifier_char(text[pos - 1]);
        const std::size_t after = pos + nid.size();
        const bool after_ok = (after >= text.size()) || !is_identifier_char(text[after]);
        if (before_ok && after_ok) {
            return true;
        }
        pos += 1;
    }
    return false;
}

bool steering_entry_is_pending(std::string_view text) {
    if (text.starts_with("Decision:")) {
        return true;
    }
    for (std::string_view marker : PENDING_ENTRY_MARKERS) {
        if (text.find(marker) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool same_steering_inquiry(std::string_view a, std::string_view b) {
    std::string_view ta = text_util::trim(a);
    std::string_view tb = text_util::trim(b);
    return !ta.empty() && !tb.empty() && text_util::eq_ignore_ascii_case(ta, tb);
}

SteerOutcome arbitrate_steer_context_stream(
    const llm::ChatClient& client,
    const SteerContext& ctx,
    bool has_active_subtasks,
    const std::function<void(std::string_view)>& on_response_chunk,
    const std::shared_ptr<harness::HarnessStats>& stats,
    const async::CancelToken* cancel) {
    static constexpr std::string_view DEFAULT_AGENTS =
        "- coder: Implementation, writing/editing files, creating documents, refactoring, running builds and tests.\n"
        "- debugger: Bug forensics, fixing failing tests, diagnosing crash traces, investigating tool errors.\n"
        "- researcher: Codebase inspection, searching documentation, factual research.\n"
        "- generalist: High-level planning, synthesis, multi-domain evaluation.";

    const std::string_view available_agents =
        ctx.available_agents.empty() ? DEFAULT_AGENTS : std::string_view(ctx.available_agents);
    const std::string env_block = prompts::format_environment_block();

    auto or_default = [](const std::string& v, std::string_view def) -> std::string_view {
        return v.empty() ? def : std::string_view(v);
    };

    std::string user_prompt;
    user_prompt.reserve(2048);
    user_prompt += "Available Specialist Agents:\n";
    user_prompt += available_agents;
    user_prompt += "\n\n";
    user_prompt += env_block;
    user_prompt += "\n\nMain Session Goal: \"";
    user_prompt += ctx.main_goal;
    user_prompt += "\"\n\nActive Execution Plan (Full Text):\n";
    user_prompt += or_default(ctx.plan_content, "None");
    user_prompt += "\n\nExecution Plan Progress Breakdown:\n";
    user_prompt += or_default(ctx.plan_progress, "None");
    user_prompt += "\n\nOrchestrator Status: ";
    user_prompt += or_default(ctx.orchestrator_status, "Active");
    user_prompt += "\n\nPending Approval Request:\n";
    user_prompt += or_default(ctx.pending_approval, "None");
    user_prompt += "\n\nActive Subtasks:\n";
    user_prompt += or_default(ctx.active_subtasks, "None");
    user_prompt += "\n\nSteering Conversation History:\n";
    user_prompt += or_default(ctx.steering_history, "None");
    user_prompt += "\n\nNew User Instruction: \"";
    user_prompt += ctx.user_message;
    user_prompt += "\"\n\nPlease output your decision JSON.";

    types::ChatRequest req;
    req.model = client.model();
    req.messages = {
        types::Message::system(prompts::steer_arbitrator_prompt()),
        types::Message::user(std::move(user_prompt)),
    };
    req.temperature = 0.0f;
    req.top_p = 0.9f;
    req.stream = true;
    req.enable_thinking = false;

    llm::thinking::ThinkingDemuxer demux;
    StreamingResponseExtractor extractor;
    bool did_stream_response = false;
    std::string raw_stream_accum;

    llm::ChatResult chat_res;
    {
        pool::CallContext call_ctx;
        call_ctx.call_class = pool::CallClass::SteerArbitrator;
        pool::ScopedCallContext scope_ctx(std::move(call_ctx));

        chat_res = client.chat_stream(
            req,
            [&](std::string_view chunk) -> bool {
                raw_stream_accum.append(chunk.data(), chunk.size());
                demux.push_delta(chunk, [&](llm::thinking::DeltaKind kind, std::string_view piece) {
                    if (kind == llm::thinking::DeltaKind::Content) {
                        std::string delta = extractor.feed(piece);
                        if (!delta.empty()) {
                            did_stream_response = true;
                            if (on_response_chunk) {
                                on_response_chunk(delta);
                            }
                        }
                    }
                });
                return true;
            },
            cancel);
    }

    if (!chat_res.is_ok()) {
        std::string err_str = chat_res.error.has_value() ? chat_res.error->format() : "unknown error";
        async::log_warn("steer",
                        "Steer arbitrator call failed (" + err_str +
                            ") — falling back according to active subtasks");
        return SteerOutcome{
            has_active_subtasks ? SteerOutcomeKind::QueueInstruction
                                : SteerOutcomeKind::SteerImmediately,
            std::nullopt,
        };
    }

    demux.finish_delta([&](llm::thinking::DeltaKind kind, std::string_view piece) {
        if (kind == llm::thinking::DeltaKind::Content) {
            std::string delta = extractor.feed(piece);
            if (!delta.empty()) {
                did_stream_response = true;
                if (on_response_chunk) {
                    on_response_chunk(delta);
                }
            }
        }
    });

    const auto& reply = *chat_res.reply;
    std::string raw(text_util::trim(reply.content));
    if (raw.empty() && !reply.raw.empty()) {
        raw = std::string(text_util::trim(reply.raw));
    }
    if (raw.empty() && !raw_stream_accum.empty()) {
        raw = std::string(text_util::trim(raw_stream_accum));
    }

    std::optional<SteerDecision> parsed = SteerDecision::parse(raw);
    if (!parsed.has_value()) {
        // Check if the model emitted a sleep tool call instead of JSON.
        for (const auto& tc : reply.tool_calls) {
            if (tool_names::is_sleep_tool_name(tc.function.name)) {
                parsed = sleep_steer_decision(tc.function.arguments);
                break;
            }
        }
    }

    if (!parsed.has_value()) {
        async::log_warn("steer",
                        "Steer arbitrator decision did not parse — falling back to direct answer: " +
                            text_util::truncate_with_ellipsis(raw, 400));
        emit_status("Steer arbitrator returned an unreadable decision — the instruction was NOT "
                    "forwarded to any specialist (see logs)");
        if (did_stream_response || !raw.empty()) {
            SteerDecision fallback;
            fallback.decision = "RespondDirectly";
            fallback.response = raw.empty() ? raw_stream_accum : raw;
            parsed = std::move(fallback);
        }
    }

    if (parsed.has_value()) {
        if (stats) {
            stats->record_steer_arbitration();
        }
        if (!did_stream_response && parsed->response.has_value() && on_response_chunk) {
            on_response_chunk(*parsed->response);
        }
        return SteerOutcome{SteerOutcomeKind::Decided, std::move(parsed)};
    }

    return SteerOutcome{
        has_active_subtasks ? SteerOutcomeKind::QueueInstruction
                            : SteerOutcomeKind::SteerImmediately,
        std::nullopt,
    };
}

SteerOutcome arbitrate_steer(const llm::ChatClient& client,
                             const SteerContext& ctx,
                             bool has_active_subtasks,
                             const std::shared_ptr<harness::HarnessStats>& stats,
                             const async::CancelToken* cancel) {
    return arbitrate_steer_context_stream(
        client, ctx, has_active_subtasks, nullptr, stats, cancel);
}

std::string summarize_plan(const manager::Plan& plan) {
    auto content = plan.read();
    if (!content.has_value()) {
        return "No active execution plan on disk.";
    }
    return summarize_plan_markdown(*content);
}

std::string summarize_plan_markdown(std::string_view markdown) {
    std::string_view trimmed = text_util::trim(markdown);
    if (trimmed.empty() || trimmed == "None") {
        return "No active execution plan on disk.";
    }

    const auto tasks = plan_parse::parse_tasks(markdown);
    const auto active_workers = list_active_workers();

    std::vector<std::string> completed;
    std::vector<std::string> in_progress;
    std::vector<std::string> pending;

    const auto now = std::chrono::steady_clock::now();
    for (const auto& task : tasks) {
        std::string step = render_plan_step(task);
        if (task.checkbox == plan_parse::CheckboxState::Checked) {
            completed.push_back(std::move(step));
            continue;
        }
        std::optional<std::pair<std::string, std::string>> active_match;
        if (task.task_id.has_value() && !task.task_id->empty()) {
            for (const auto& w : active_workers) {
                if (w.info.task_id.has_value() &&
                    plan_parse::task_id_eq(*w.info.task_id, *task.task_id)) {
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                        now > w.info.started_at ? (now - w.info.started_at)
                                                : std::chrono::steady_clock::duration::zero());
                    active_match = std::make_pair(
                        w.info.agent_name,
                        format_duration_human_local(static_cast<std::uint64_t>(elapsed.count())));
                    break;
                }
            }
        }
        if (active_match.has_value()) {
            in_progress.push_back(step + " (Assigned to: " + active_match->first +
                                  ", Running: " + active_match->second + ")");
        } else {
            pending.push_back(std::move(step));
        }
    }

    const std::size_t total = completed.size() + in_progress.size() + pending.size();
    if (total == 0) {
        return "Execution plan contains no checklist items ([ ] or [x]).";
    }

    const auto pct = static_cast<std::uint64_t>(
        std::llround(static_cast<double>(completed.size()) / static_cast<double>(total) * 100.0));

    std::string out;
    if (auto elapsed_opt = manager::get_plan_elapsed_secs(); elapsed_opt.has_value()) {
        out += "Plan Running For: " + format_duration_human_local(*elapsed_opt) + " (" +
               std::to_string(*elapsed_opt) + " total seconds)\n";
    }
    out += "Overall Progress: " + std::to_string(completed.size()) + "/" +
           std::to_string(total) + " tasks completed (" + std::to_string(pct) + "%)\n\n";

    auto append_section = [&](std::string_view title, const std::vector<std::string>& items) {
        if (items.empty()) {
            return;
        }
        out += "### " + std::string(title) + " (" + std::to_string(items.size()) + "/" +
               std::to_string(total) + "):\n";
        for (const auto& item : items) {
            out += "- " + item + "\n";
        }
        out.push_back('\n');
    };

    append_section("Completed Steps", completed);
    append_section("Currently In Progress", in_progress);
    append_section("Pending Steps", pending);

    return std::string(text_util::trim(out));
}

} // namespace marmel::orchestrator::steer
