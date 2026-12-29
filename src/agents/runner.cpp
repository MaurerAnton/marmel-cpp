// SPDX-License-Identifier: AGPL-3.0-only
// Specialist live runner, shared fix-loop turn driver, deliverable assembly,
// role-gated verdict & tool filtering, validation revision loop, worker journal
// mirroring, and multi-backend lease resolution.
// Rust origin: src/agents/runner/{mod,assembly,execution,fix_loop,formatting}.rs.

#include "marmel/agents/runner.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/prompt_builder.hpp"
#include "marmel/agents/validation.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/harness/workspace.hpp"
#include "marmel/llm/thinking.hpp"
#include "marmel/manager/phase.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/notice.hpp"
#include "marmel/orchestrator/preemption.hpp"
#include "marmel/orchestrator/registry.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/prompts.hpp"
#include "marmel/session/session.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_args.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::agents::runner {

namespace {

constexpr std::size_t MAX_VERDICT_REMINDERS = 3;
constexpr std::size_t MAX_CONSECUTIVE_VERDICT_ROLE_REJECTIONS = 3;
constexpr std::string_view TOOL_ERROR_PREFIX = "ERROR: ";
constexpr std::string_view NO_EXPLICIT_APPROVAL_REASON =
    "No explicit verdict recorded: the verdict file does not record an explicit approval, "
    "so the deliverable is treated as not approved.";

std::optional<std::string> normalized_effort(const std::optional<std::string>& raw) {
    if (!raw.has_value()) return std::nullopt;
    std::string_view t = text_util::trim(*raw);
    if (t.empty()) return std::nullopt;
    return std::string(t);
}

bool may_record_verdict(const harness::ToolCaller& caller) {
    if (!caller.agent().has_value() || *caller.agent() != Agent::Validator) {
        return false;
    }
    auto reg = orchestrator::SpecialistRegistry::canonical();
    auto ent = reg.resolve(Agent::Validator);
    return ent && ent->allows(tool_names::TOOL_LEAVE_VERDICT);
}

std::string verdict_role_rejection(const harness::ToolCaller& caller, std::string_view tool) {
    auto forbidden = harness::ToolError::forbidden(std::string(tool), caller.role_name());
    return "VERDICT REJECTED — " + forbidden.message() + ". Only the " +
           std::string(agent_as_str(Agent::Validator)) + " role may record a validation verdict: " +
           caller.role_name() +
           " cannot approve or reject its own deliverable. No verdict was recorded and no verdict "
           "file was touched — the deliverable must still pass the automated validator.";
}

std::vector<types::ToolDef> advertised_tools_for_caller(const std::vector<types::ToolDef>& tools,
                                                        const harness::ToolCaller& caller) {
    const bool may_record = may_record_verdict(caller);
    std::vector<types::ToolDef> out;
    out.reserve(tools.size());
    for (const auto& t : tools) {
        const std::string& name = t.function.name;
        if (caller.kind != harness::ToolCallerKind::Manager &&
            (name == tool_names::TOOL_PAUSE_SUBAGENT ||
             name == tool_names::TOOL_RESUME_SUBAGENT)) {
            continue;
        }
        if (!may_record && validation::is_leave_verdict_tool(name)) {
            continue;
        }
        out.push_back(t);
    }
    return out;
}

std::size_t inject_worker_notices(manager::ContextEngine& ctx, std::string_view worker_key) {
    if (worker_key.empty()) return 0;
    auto notices = orchestrator::notice::drain_notices_for_worker(worker_key);
    if (notices.empty()) return 0;
    std::string formatted = orchestrator::notice::format_notices_for_worker(notices);
    if (!formatted.empty()) {
        session::mirror_append_here(ctx, types::Message::user(std::move(formatted)));
    }
    return notices.size();
}

void update_revision(std::string& final_content, std::string_view revised) {
    if (revised.empty()) return;
    if (final_content.empty()) {
        final_content.assign(revised);
    } else if (final_content.find(revised) == std::string::npos) {
        final_content.append("\n\n");
        final_content.append(revised);
    }
}

bool validation_configured_for_role(Agent agent, bool enable_validator) noexcept {
    return enable_validator && agent != Agent::Validator && agent != Agent::Planner;
}

std::optional<std::string> read_skip_record(const std::filesystem::path& prompts_dir,
                                            std::string_view task_id) {
    auto validated = task_id::validate_task_id(task_id);
    if (!validated.is_ok()) return std::nullopt;
    std::filesystem::path skip_path = prompts_dir / (std::string(*validated.ok) + "-validation-skip.md");
    std::ifstream ifs(skip_path);
    if (!ifs) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string txt(text_util::trim(oss.str()));
    if (txt.empty()) return std::string("plan designated task as no-validate");
    return txt;
}

std::string rebirth_notice_text() {
    return "(SYSTEM: Rebirth checkpoint accepted. Conversation history has been compacted. Do not "
           "call rebirth consecutively without making progress. Proceed immediately using your "
           "required tools to perform the task and conclude with '" +
           std::string(markers::MARKER_COMPLETE) + "').";
}

std::string make_verdict_payload_json(bool approved, std::string_view text) {
    return Json::object({
               {"approved", approved},
               {"text", std::string(text)},
           })
        .dump();
}

void handle_rebirth_for_engine(manager::ContextEngine& ctx,
                               const Json& args,
                               const types::ToolCall& tc,
                               std::string& result_out,
                               bool& ok_out) {
    if (ctx.consecutive_rebirths() > 0) {
        result_out =
            "Rebirth checkpoint was already applied. You cannot invoke rebirth consecutively. You "
            "must make progress on your tasks before invoking rebirth again.";
        ok_out = false;
        session::mirror_append_here(ctx, types::Message::tool(tc.id, result_out));
        return;
    }
    const Json* sum = args.get("summary");
    if (!sum || !sum->is_string()) {
        result_out = "ERROR: rebirth requires a `summary` string argument";
        ok_out = false;
        session::mirror_append_here(ctx, types::Message::tool(tc.id, result_out));
        return;
    }
    ctx.perform_rebirth(sum->as_string());
    session::mirror_collapse_here(ctx);
    session::mirror_append_here(ctx, types::Message::user(rebirth_notice_text()));
    result_out = "Rebirth: compacted history and summarized progress.";
    ok_out = true;
}

} // namespace

std::string assemble_final_deliverable(std::string_view raw_text,
                                       std::optional<std::string_view> task_id,
                                       bool validated_ok,
                                       std::optional<std::string_view> rejection_reason) {
    const bool has_complete = markers::has_complete_marker(raw_text);
    const bool has_replan = markers::has_replan_marker(raw_text);

    if (validated_ok) {
        if (has_replan) {
            return std::string(raw_text);
        }
        if (text_util::trim(raw_text).empty()) {
            return "Specialist terminated without deliverable.\n\n" +
                   markers::failed_trailer("incomplete");
        }
        std::string res(raw_text);
        if (task_id.has_value() && !text_util::trim(*task_id).empty()) {
            std::string tok = markers::decorated(markers::MARKER_COMPLETE, *task_id);
            if (res.find(tok) == std::string::npos) {
                res.append("\n\n");
                res.append(tok);
            }
        } else if (!has_complete) {
            res.append("\n\n");
            res.append(markers::MARKER_COMPLETE);
        }
        return res;
    }

    std::string rejected;
    if (rejection_reason.has_value() && !rejection_reason->empty()) {
        rejected.append("VALIDATOR REJECTION: ");
        rejected.append(*rejection_reason);
        rejected.append("\n---------------\n");
    }
    rejected.append(markers::revoke_completion(raw_text));
    if (!markers::has_failure_marker(rejected) && !markers::has_replan_marker(rejected)) {
        if (rejection_reason.has_value() && !rejection_reason->empty()) {
            rejected.append("\n\n");
            rejected.append(markers::failed_trailer("Validator rejected deliverable"));
        } else {
            rejected.append("\n\n");
            rejected.append(markers::failed_trailer("Task incomplete or terminated prematurely"));
        }
    }
    return rejected;
}

std::pair<std::string, orchestrator::pool::WorkerLease> resolve_specialist_backend_with_lease(
    Agent agent,
    const config::Config& cfg,
    std::string& model_out,
    std::string& auth_token_out) {
    const config::SpecialistConfig* sc = nullptr;
    if (auto it = cfg.orchestration.specialists.find(std::string(agent_as_str(agent)));
        it != cfg.orchestration.specialists.end()) {
        sc = &it->second;
    }

    std::vector<std::string> candidates =
        sc ? sc->effective_backend_urls(cfg) : cfg.effective_backend_urls();
    if (candidates.empty()) {
        candidates.push_back(cfg.backend_url);
    }

    model_out = (sc && sc->model.has_value() && !sc->model->empty()) ? *sc->model : cfg.model;
    auth_token_out =
        (sc && sc->auth_token.has_value() && !sc->auth_token->empty()) ? *sc->auth_token
                                                                       : cfg.auth_token;

    return orchestrator::pool::select_backend_with_lease(candidates, model_out);
}

std::pair<std::string, orchestrator::pool::WorkerLease> resolve_validator_backend_with_lease(
    Agent target_agent,
    const config::Config& cfg,
    std::string& model_out,
    std::string& auth_token_out) {
    const config::SpecialistConfig* sc = nullptr;
    if (auto it = cfg.orchestration.specialists.find(std::string(agent_as_str(target_agent)));
        it != cfg.orchestration.specialists.end()) {
        sc = &it->second;
    }
    const config::SpecialistConfig* vc = nullptr;
    if (auto it = cfg.orchestration.specialists.find(std::string(agent_as_str(Agent::Validator)));
        it != cfg.orchestration.specialists.end()) {
        vc = &it->second;
    }

    if (sc && sc->validator_model.has_value() && !sc->validator_model->empty()) {
        model_out = *sc->validator_model;
    } else if (vc && vc->model.has_value() && !vc->model->empty()) {
        model_out = *vc->model;
    } else {
        model_out = cfg.model;
    }

    std::vector<std::string> candidates;
    if (sc && !sc->validator_backend_urls.empty()) {
        candidates = sc->validator_backend_urls;
    } else if (sc && sc->validator_backend_url.has_value() && !sc->validator_backend_url->empty()) {
        candidates = {*sc->validator_backend_url};
    } else if (vc && !vc->backend_urls.empty()) {
        candidates = vc->backend_urls;
    } else if (vc && vc->backend_url.has_value() && !vc->backend_url->empty()) {
        candidates = {*vc->backend_url};
    } else {
        candidates = cfg.effective_backend_urls();
    }
    if (candidates.empty()) {
        candidates.push_back(cfg.backend_url);
    }

    if (sc && sc->validator_auth_token.has_value() && !sc->validator_auth_token->empty()) {
        auth_token_out = *sc->validator_auth_token;
    } else if (vc && vc->auth_token.has_value() && !vc->auth_token->empty()) {
        auth_token_out = *vc->auth_token;
    } else {
        auth_token_out = cfg.auth_token;
    }

    return orchestrator::pool::select_backend_with_lease(candidates, model_out);
}

std::vector<types::ToolDef> assemble_tools(Agent agent,
                                           const std::vector<std::string>* explicit_allowlist,
                                           const config::Config& cfg) {
    auto reg = orchestrator::SpecialistRegistry::canonical();
    auto entry = reg.resolve(agent);

    harness::ToolCaller caller = explicit_allowlist
                                     ? harness::ToolCaller::for_specialist_with_tools(
                                           agent, *explicit_allowlist)
                                     : harness::ToolCaller::for_specialist(agent);
    const bool may_record = may_record_verdict(caller);

    std::vector<types::ToolDef> out;
    for (const auto& def : types::ToolDef::default_tools()) {
        const std::string& name = def.function.name;
        bool allowed = false;
        if (name == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
            allowed = true;
        } else if (validation::is_leave_verdict_tool(name)) {
            allowed = may_record && entry && entry->allows(name);
        } else if (explicit_allowlist != nullptr) {
            for (const auto& t : *explicit_allowlist) {
                if (t == name || harness::normalize_tool_name(t) == name) {
                    allowed = true;
                    break;
                }
            }
        } else if (entry) {
            allowed = entry->allows(name);
        }

        if (allowed) {
            out.push_back(def);
        }
    }

    auto mcp_servers = cfg.effective_specialist_mcp_servers(agent_as_str(agent));
    for (const auto& mtool : harness::allowed_mcp_tools(mcp_servers)) {
        std::optional<std::string_view> desc;
        if (mtool.description.has_value()) desc = std::string_view(*mtool.description);
        out.push_back(types::ToolDef::from_mcp(mtool.qualified_name(), desc, mtool.input_schema));
    }

    return advertised_tools_for_caller(out, caller);
}

std::uint64_t resolve_fix_loop_hard_cap_secs(std::uint64_t manager_hard_cap_secs) noexcept {
    if (manager_hard_cap_secs == 0) {
        return 0;
    }
    const std::uint64_t sliced = manager_hard_cap_secs / 6;
    return sliced < 60 ? 60 : sliced;
}

FixLoopResult run_fix_loop(const llm::ChatClient& client,
                           manager::ContextEngine& ctx,
                           const llm::StreamConfig& stream_cfg,
                           const std::vector<types::ToolDef>& tools,
                           const harness::ToolCaller& caller,
                           std::string_view worker_key,
                           harness::monitor::HarnessMonitor& monitor,
                           llm::StreamSink& sink,
                           const async::CancelToken& token,
                           const FixLoopBounds& bounds,
                           bool stop_on_leave_verdict) {
    FixLoopResult result;
    const auto advertised = advertised_tools_for_caller(tools, caller);
    ctx.set_tools(advertised);

    const bool verdict_authority = may_record_verdict(caller);
    const auto started = std::chrono::steady_clock::now();
    auto last_progress = started;
    std::size_t verdict_reminders = 0;
    std::size_t consecutive_malformed = 0;
    std::size_t consecutive_thinking_nudges = 0;
    std::size_t verdict_role_rejections = 0;
    std::size_t empty_nudges = 0;

    while (true) {
        ++result.turns;

        // Round cap check
        if (result.turns > bounds.max_rounds) {
            result.final_text =
                "fix-loop iteration cap: run exceeded its " + std::to_string(bounds.max_rounds) +
                " rounds without concluding";
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        // Wall-clock cap check
        if (bounds.wall_clock_cap_secs > 0) {
            const auto elapsed_s = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(now - started).count());
            if (elapsed_s >= bounds.wall_clock_cap_secs) {
                result.final_text =
                    "turn deadline (" + std::to_string(bounds.wall_clock_cap_secs) +
                    "s) exceeded";
                break;
            }
        }
        // Idle watchdog check (600s default, matching upstream FIX_LOOP_IDLE_LIMIT_SECS)
        if (bounds.idle_limit_secs > 0) {
            const auto idle_s = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(now - last_progress).count());
            if (idle_s >= bounds.idle_limit_secs) {
                result.final_text =
                    "fix-loop idle watchdog (" + std::to_string(bounds.idle_limit_secs) +
                    "s) exceeded with no observable progress";
                break;
            }
        }

        if (token.is_cancelled() || orchestrator::is_current_or_global_cancelled()) {
            result.aborted = true;
            break;
        }

        if (!worker_key.empty()) {
            orchestrator::update_active_worker_context(worker_key, ctx.token_count());
        }
        (void)inject_worker_notices(ctx, worker_key);

        // Periodic validator inspection reminders (turns 6, 10, 15, and every 10 turns >= 20)
        if (stop_on_leave_verdict &&
            (result.turns == 6 || result.turns == 10 || result.turns == 15 ||
             (result.turns >= 20 && result.turns % 10 == 0))) {
            session::mirror_append_here(
                ctx, types::Message::user(
                         "SYSTEM NOTICE: Validation turn " + std::to_string(result.turns) +
                         ". Once you have gathered enough concrete evidence to judge the "
                         "deliverable, call `leave_verdict` with your verdict ('APPROVED' or "
                         "'REJECTED') and specific comments."));
        }

        // Install CallClass::Validator around validator turns so pool accounting & diagnostics
        // distinguish validator calls from specialist implementation calls.
        auto turn_res = [&]() {
            if (stop_on_leave_verdict) {
                orchestrator::pool::CallContext val_ctx;
                val_ctx.call_class = orchestrator::pool::CallClass::Validator;
                if (auto prev = orchestrator::pool::current_call_context(); prev.has_value()) {
                    val_ctx.agent = prev->agent;
                    val_ctx.task_id = prev->task_id;
                } else {
                    val_ctx.agent = Agent::Validator;
                }
                orchestrator::pool::ScopedCallContext val_scope(std::move(val_ctx));
                return llm::chat_client_turn(client, ctx.messages(), stream_cfg, sink, advertised,
                                             &token);
            }
            return llm::chat_client_turn(client, ctx.messages(), stream_cfg, sink, advertised,
                                         &token);
        }();
        last_progress = std::chrono::steady_clock::now();

        if (!turn_res.is_ok()) {
            if (turn_res.error && turn_res.error->kind == llm::ChatErrorKind::Filtered) {
                result.content_filtered = true;
                result.final_text = turn_res.error->format();
                break;
            }
            if (token.is_cancelled() || orchestrator::is_current_or_global_cancelled()) {
                result.aborted = true;
                break;
            }
            result.final_text = turn_res.error ? turn_res.error->format() : "LLM call failed";
            break;
        }

        const llm::StreamedReply& reply = *turn_res.reply;
        if (reply.outcome == llm::ReplyOutcome::Cancelled || token.is_cancelled() ||
            orchestrator::is_current_or_global_cancelled()) {
            result.aborted = true;
            break;
        }
        if (reply.outcome == llm::ReplyOutcome::Filtered) {
            result.content_filtered = true;
            result.final_text = "backend filtered the reply";
            break;
        }

        update_revision(result.final_text, reply.content);

        std::vector<types::ToolCall> tool_calls = reply.tool_calls;
        if (tool_calls.empty() && !reply.content.empty()) {
            auto rescued = monitor.rescue_xml(reply.content);
            if (!rescued.empty()) {
                tool_calls = std::move(rescued);
            }
        }

        std::optional<std::string> asst_content =
            reply.content.empty()
                ? (tool_calls.empty() && !reply.reasoning.empty()
                       ? std::optional<std::string>(
                             "[Thinking completed without content or tool calls]")
                       : std::optional<std::string>(""))
                : std::optional<std::string>(reply.content);
        std::optional<std::string> asst_reasoning =
            reply.reasoning.empty() ? std::nullopt : std::optional<std::string>(reply.reasoning);

        session::mirror_append_here(
            ctx, types::Message::assistant(std::move(asst_content), std::move(asst_reasoning),
                                           tool_calls));

        // No tool calls in this turn
        if (tool_calls.empty()) {
            if (stop_on_leave_verdict) {
                if (!verdict_authority) {
                    result.final_text = verdict_role_rejection(caller, tool_names::TOOL_LEAVE_VERDICT) +
                                        " — " + std::string(NO_EXPLICIT_APPROVAL_REASON);
                    break;
                }
                if (verdict_reminders < MAX_VERDICT_REMINDERS) {
                    ++verdict_reminders;
                    session::mirror_append_here(
                        ctx, types::Message::user(
                                 "SYSTEM NOTICE: You MUST call the `leave_verdict` tool with "
                                 "`verdict` ('APPROVED' or 'REJECTED') and `comments` to record "
                                 "your validation verdict. Reminder " +
                                 std::to_string(verdict_reminders) + "/" +
                                 std::to_string(MAX_VERDICT_REMINDERS) + "."));
                    continue;
                }
                result.final_text =
                    "Validator did not call leave_verdict after reminders: " +
                    std::string(NO_EXPLICIT_APPROVAL_REASON);
                break;
            }

            if (monitor.feed_text(reply.content) && empty_nudges < 2) {
                ++empty_nudges;
                monitor.reset_text_break();
                session::mirror_append_here(
                    ctx, types::Message::user(
                             "SYSTEM NOTICE: Repetitive generation loop detected. Terminate debate "
                             "immediately and invoke your required tools or conclude with '" +
                             std::string(markers::MARKER_COMPLETE) + "'."));
                continue;
            }

            if (markers::has_terminal_marker(reply.content)) {
                break;
            }
            const auto demuxed_reply = llm::demux_stream(reply.content);
            const std::string_view visible_content = text_util::trim(demuxed_reply.content());
            const bool has_thinking_only =
                visible_content.empty() &&
                (!reply.reasoning.empty() || !text_util::trim(demuxed_reply.thinking()).empty());
            if (has_thinking_only) {
                ++consecutive_thinking_nudges;
                if (consecutive_thinking_nudges >= MAX_CONSECUTIVE_THINKING_NUDGES) {
                    result.final_text =
                        std::string(markers::MARKER_REPLAN) +
                        ": specialist exhausted thinking budget " +
                        std::to_string(MAX_CONSECUTIVE_THINKING_NUDGES) +
                        " consecutive times without producing actionable output or tool calls.";
                    break;
                }
                session::mirror_append_here(
                    ctx, types::Message::user(
                             "SYSTEM NOTICE: Your thoughts completed with no output text and no "
                             "tool calls. Execute required tools or conclude with '" +
                             std::string(markers::MARKER_COMPLETE) + "'."));
                continue;
            }
            if (empty_nudges < 2) {
                ++empty_nudges;
                session::mirror_append_here(
                    ctx, types::Message::user(
                             "SYSTEM NOTICE: You did not call any tools or output " +
                             std::string(markers::MARKER_COMPLETE) +
                             ". Immediately use your tools to perform the required work or "
                             "conclude with '" +
                             std::string(markers::MARKER_COMPLETE) + "'."));
                continue;
            }
            break;
        }

        consecutive_thinking_nudges = 0;
        bool turn_had_malformed = false;
        bool turn_had_ok = false;
        bool verdict_hit = false;

        // Pre-scan all tool calls for `leave_verdict` before dispatching side-effecting tools
        // (matching upstream fix_loop.rs:1246-1305).
        if (stop_on_leave_verdict && verdict_authority) {
            for (const auto& tc : tool_calls) {
                if (tc.is_malformed() || !validation::is_leave_verdict_tool(tc.function.name)) {
                    continue;
                }
                Json args_val = Json::try_parse(tc.function.arguments)
                                    .value_or(Json(tc.function.arguments));
                auto parsed = validation::parse_leave_verdict_args(args_val);
                bool approved = parsed.has_value() && parsed->is_approved();
                std::string comments =
                    parsed.has_value() ? parsed->text : std::string(NO_EXPLICIT_APPROVAL_REASON);
                debug_log::log_validation_verdict(caller.role_name(), approved, comments);

                result.verdict_recorded = true;
                result.verdict_payload = make_verdict_payload_json(approved, comments);
                std::string summary =
                    (approved ? "Verdict: APPROVED\n\nComments:\n"
                              : "Verdict: REJECTED\n\nCritique:\n") +
                    comments;
                update_revision(result.final_text, summary);
                session::mirror_append_here(
                    ctx, types::Message::tool(tc.id,
                                              "Verdict recorded via leave_verdict: " +
                                                  std::string(approved ? "APPROVED" : "REJECTED") +
                                                  " with comments: " + comments));
                verdict_hit = true;
                break;
            }
            if (verdict_hit) {
                break;
            }
        }

        for (const auto& tc : tool_calls) {
            if (token.is_cancelled() || orchestrator::is_current_or_global_cancelled()) {
                result.aborted = true;
                break;
            }
            if (tc.is_malformed()) {
                turn_had_malformed = true;
                std::string err_msg =
                    std::string(TOOL_ERROR_PREFIX) + "Invalid or truncated arguments for tool '" +
                    tc.function.name +
                    "': output was cut off or contained unterminated JSON. Please reissue the "
                    "tool call with complete, valid JSON arguments.";
                session::mirror_append_here(ctx, types::Message::tool(tc.id, std::move(err_msg)));
                continue;
            }

            Json args_val = Json::try_parse(tc.function.arguments)
                                .value_or(Json(tc.function.arguments));

            // Special handling for `leave_verdict`
            if (validation::is_leave_verdict_tool(tc.function.name)) {
                if (!verdict_authority) {
                    ++verdict_role_rejections;
                    std::string rej =
                        std::string(TOOL_ERROR_PREFIX) +
                        verdict_role_rejection(caller, tc.function.name);
                    session::mirror_append_here(ctx, types::Message::tool(tc.id, rej));
                    if (verdict_role_rejections >= MAX_CONSECUTIVE_VERDICT_ROLE_REJECTIONS) {
                        result.final_text = rej;
                        result.messages = ctx.messages();
                        return result;
                    }
                    continue;
                }

                auto parsed = validation::parse_leave_verdict_args(args_val);
                bool approved = parsed.has_value() && parsed->is_approved();
                std::string comments =
                    parsed.has_value() ? parsed->text : std::string(NO_EXPLICIT_APPROVAL_REASON);
                debug_log::log_validation_verdict(caller.role_name(), approved, comments);

                result.verdict_recorded = true;
                result.verdict_payload = make_verdict_payload_json(approved, comments);
                std::string summary =
                    (approved ? "Verdict: APPROVED\n\nComments:\n"
                              : "Verdict: REJECTED\n\nCritique:\n") +
                    comments;
                update_revision(result.final_text, summary);
                session::mirror_append_here(
                    ctx, types::Message::tool(tc.id,
                                              "Verdict recorded via leave_verdict: " +
                                                  std::string(approved ? "APPROVED" : "REJECTED") +
                                                  " with comments: " + comments));
                turn_had_ok = true;
                verdict_hit = true;
                if (stop_on_leave_verdict) {
                    break;
                }
                continue;
            }

            // Special handling for `rebirth`
            if (tc.function.name == tool_names::TOOL_REBIRTH) {
                std::string rb_out;
                bool rb_ok = false;
                handle_rebirth_for_engine(ctx, args_val, tc, rb_out, rb_ok);
                if (rb_ok) {
                    turn_had_ok = true;
                    break;
                }
                continue;
            }

            ctx.set_consecutive_rebirths(0);

            auto intervention = monitor.observe_tool(tc.function.name, args_val);
            if (intervention != harness::monitor::Intervention::None) {
                std::string err_msg = monitor.intervention_error(intervention)
                                          .value_or(std::string(TOOL_ERROR_PREFIX) +
                                                    "Tool repetition detected for '" +
                                                    tc.function.name + "'.");
                session::mirror_append_here(ctx, types::Message::tool(tc.id, std::move(err_msg)));
                continue;
            }

            if (!worker_key.empty()) {
                orchestrator::emit_status(std::string(worker_key) + ": running " +
                                          tc.function.name + "(" +
                                          tool_args::preview_tool_args(tc.function.name, args_val) +
                                          ")");
            }

            harness::ToolInvocation inv{tc.function.name, std::move(args_val)};
            harness::DispatchOutcome disp =
                (caller.kind == harness::ToolCallerKind::Manager)
                    ? harness::dispatch_manager(inv, &token)
                    : harness::dispatch_specialist(inv, caller, &token);
            ++result.tools_executed_count;
            last_progress = std::chrono::steady_clock::now();

            std::string tool_out;
            if (disp.is_ok()) {
                tool_out = std::move(disp.ok->content);
                if (!disp.ok->is_error) {
                    turn_had_ok = true;
                    empty_nudges = 0;
                }
            } else {
                tool_out = std::string(TOOL_ERROR_PREFIX) + disp.err->message();
            }
            session::mirror_append_here(ctx, types::Message::tool(tc.id, std::move(tool_out)));
        }

        if (result.aborted) break;
        if (verdict_hit && stop_on_leave_verdict) break;

        (void)inject_worker_notices(ctx, worker_key);

        if (turn_had_malformed) {
            ++consecutive_malformed;
            if (consecutive_malformed >= MAX_MALFORMED_TOOL_CALL_RETRIES) {
                result.final_text =
                    std::string(markers::MARKER_REPLAN) +
                    ": model repeatedly produced truncated or invalid tool calls " +
                    std::to_string(MAX_MALFORMED_TOOL_CALL_RETRIES) + " times consecutively.";
                break;
            }
        } else if (turn_had_ok) {
            consecutive_malformed = 0;
        }

        // Context budget management
        ctx.set_tools(advertised);
        if (ctx.should_compact()) {
            (void)ctx.compact_if_needed();
            session::mirror_collapse_here(ctx);
        } else if (ctx.should_advise_rebirth()) {
            if (ctx.inject_rebirth_advisory_if_needed()) {
                session::mirror_collapse_here(ctx);
            }
        }
    }

    result.messages = ctx.messages();
    return result;
}

std::string run_specialist_live(Agent agent,
                                const IsolatedContext& ctx,
                                const async::CancelToken& token) {
    config::Config cfg;
    if (auto active = config::get_active(); active.has_value()) {
        cfg = *active;
    } else {
        try {
            cfg = config::load(std::nullopt);
        } catch (...) {
            return "Specialist execution failed: configuration unavailable.\n\n" +
                   markers::failed_trailer("config_error");
        }
    }

    std::string model;
    std::string auth_token;
    auto [backend_url, lease] = resolve_specialist_backend_with_lease(agent, cfg, model, auth_token);
    (void)lease;
    if (backend_url.empty()) {
        return "Specialist execution failed: backend URL empty.\n\n" +
               markers::failed_trailer("config_error");
    }

    llm::ChatClient client(backend_url, model, auth_token);

    orchestrator::ScopedWorkerToken worker_tok_scope(token);
    orchestrator::pool::CallContext call_ctx;
    call_ctx.call_class = orchestrator::pool::CallClass::Specialist;
    call_ctx.agent = agent;
    call_ctx.task_id = ctx.task_id;
    orchestrator::pool::ScopedCallContext call_scope(call_ctx);

    std::optional<std::string> clean_tid;
    if (ctx.task_id.has_value()) {
        clean_tid = task_id::normalize_task_id(*ctx.task_id);
    }
    const std::string agent_tag =
        clean_tid.has_value() ? (std::string(agent_as_str(agent)) + "-" + *clean_tid)
                              : std::string(agent_as_str(agent));

    std::optional<std::string_view> clean_tid_sv;
    if (clean_tid.has_value()) clean_tid_sv = std::string_view(*clean_tid);
    auto active_guard = orchestrator::register_active_worker_with_token(
        agent_as_str(agent), clean_tid_sv, ctx.brief, token);

    const std::vector<std::string>* explicit_allow = ctx.allowed_tools();
    const auto tools = assemble_tools(agent, explicit_allow, cfg);
    const harness::ToolCaller caller =
        explicit_allow ? harness::ToolCaller::for_specialist_with_tools(agent, *explicit_allow)
                       : harness::ToolCaller::for_specialist(agent);

    const config::SpecialistConfig* sc = nullptr;
    if (auto it = cfg.orchestration.specialists.find(std::string(agent_as_str(agent)));
        it != cfg.orchestration.specialists.end()) {
        sc = &it->second;
    }

    // Build enhanced specialist system prompt
    std::string enhanced_sys = ctx.role_system_prompt;
    const std::string_view tool_guidance = prompts::tool_reasoning_guidance();
    if (enhanced_sys.find(tool_guidance) == std::string::npos) {
        enhanced_sys.append("\n\n");
        enhanced_sys.append(tool_guidance);
    }
    enhanced_sys.append("\n\n");
    enhanced_sys.append(prompts::format_environment_block());
    enhanced_sys.append("\n- Tools available: `");
    for (std::size_t i = 0; i < tools.size(); ++i) {
        if (i > 0) enhanced_sys.append("`, `");
        enhanced_sys.append(tools[i].function.name);
    }
    enhanced_sys.append("`.\n- You MUST save files and execute real work to complete the task.");

    if (sc && sc->prompt.has_value() && !text_util::trim(*sc->prompt).empty()) {
        enhanced_sys.append("\n\n");
        enhanced_sys.append(text_util::trim(*sc->prompt));
    }
    auto mcp_servers = cfg.effective_specialist_mcp_servers(agent_as_str(agent));
    std::string mcp_block = prompts::format_mcp_prompt_block(cfg, mcp_servers);
    if (!mcp_block.empty() && enhanced_sys.find("## MCP Server Guidance") == std::string::npos) {
        enhanced_sys.append(mcp_block);
    }
    auto git_ws = harness::workspace::detect_git_workspace(harness::get_workspace_root());
    std::string git_block = config::git_prompt_block(git_ws, cfg.git_workflow_policy);
    if (!git_block.empty()) {
        enhanced_sys.append(git_block);
    }

    manager::ContextEngineFactory factory(cfg.max_context_tokens);
    manager::ContextEngine engine = factory.specialist_context(std::move(enhanced_sys), ctx.brief);
    engine.set_tools(tools);
    if (!ctx.snippets.empty()) {
        std::string sn = "Snippets:\n";
        for (std::size_t i = 0; i < ctx.snippets.size(); ++i) {
            if (i > 0) sn.append("\n---\n");
            sn.append(ctx.snippets[i]);
        }
        engine.append(types::Message::user(std::move(sn)));
    }

    // Open session worker journal mirror for live durability.
    std::uint64_t worker_seq = 0;
    if (auto ent = orchestrator::get_worker_entry(active_guard.key()); ent.has_value()) {
        worker_seq = ent->worker_id_seq_value;
    }
    auto journal = session::open_worker_journal(active_guard.key(), worker_seq,
                                                cfg.session_worker_mirror_max_messages);
    session::ScopedWorkerJournal journal_scope(journal);
    if (journal) {
        journal->record_seed(engine, session::WorkerSeed::from_context(ctx));
    }

    // Configure stream tunables for specialist
    llm::StreamConfig scfg = llm::StreamConfig::from_config(cfg);
    scfg.model = model;
    scfg.mcp_servers = mcp_servers;
    if (sc && sc->max_thinking_tokens.has_value()) {
        scfg.max_thinking_tokens = std::max<std::size_t>(*sc->max_thinking_tokens, 256);
    }
    auto spec_effort = sc ? normalized_effort(sc->reasoning_effort) : std::nullopt;
    scfg.reasoning_effort =
        spec_effort.has_value() ? spec_effort : normalized_effort(cfg.reasoning_effort);

    config::MonitoringConfig mon_cfg = cfg.monitoring.value_or(config::MonitoringConfig{});
    harness::monitor::HarnessMonitor monitor(std::make_shared<harness::HarnessStats>(), mon_cfg);

    auto sink = orchestrator::preemption::PreemptibleStreamSink::register_full(
        agent_tag, std::string(agent_as_str(agent)), clean_tid, token, model);

    // Validation eligibility check
    const bool enable_val = (sc && sc->enable_validator.has_value()) ? *sc->enable_validator : true;
    const std::size_t max_val_iters =
        (sc && sc->max_validator_iterations.has_value()) ? *sc->max_validator_iterations : 5;
    const std::filesystem::path prompts_dir =
        harness::get_workspace_root() / std::string(manager::MARMEL_DIR) / "prompts";
    std::error_code p_ec;
    const bool has_prompts_dir = std::filesystem::is_directory(prompts_dir, p_ec);

    std::optional<std::string> skip_reason;
    std::optional<std::string> verdict_gap;
    if (has_prompts_dir && validation_configured_for_role(agent, enable_val) && max_val_iters > 0) {
        if (!clean_tid.has_value()) {
            verdict_gap = "the run carries no task id, so no `-validation.md` verdict file could "
                          "be located";
        } else {
            auto probe = validation::probe_validation_brief(prompts_dir, *clean_tid);
            if (probe.kind == validation::ValidationBriefKind::Absent) {
                skip_reason = read_skip_record(prompts_dir, *clean_tid);
                if (!skip_reason.has_value()) {
                    verdict_gap = (probe.path ? probe.path->string() : (*clean_tid + "-validation.md")) +
                                  " does not exist, so no validation verdict is recorded";
                }
            } else if (probe.kind == validation::ValidationBriefKind::Blank) {
                verdict_gap = "validation brief file is empty";
            } else if (probe.kind == validation::ValidationBriefKind::Unreadable) {
                verdict_gap = "validation brief file could not be read: " + probe.error;
            } else if (probe.kind == validation::ValidationBriefKind::InvalidTaskId) {
                verdict_gap = "invalid task id for validation brief";
            }
        }
    }

    const bool requires_validation = validation_configured_for_role(agent, enable_val) &&
                                     max_val_iters > 0 && !skip_reason.has_value();

    FixLoopBounds bounds;
    if (sc && sc->max_fix_loop_rounds.has_value()) {
        bounds.max_rounds = *sc->max_fix_loop_rounds;
    }
    bounds.wall_clock_cap_secs =
        resolve_fix_loop_hard_cap_secs(config::active_manager_turn_hard_cap_secs());

    std::string final_content;
    bool validation_passed = !requires_validation;
    std::optional<std::string> validator_critique;
    std::size_t val_iter = 0;
    std::size_t total_tools_executed = 0;

    while (true) {
        orchestrator::increment_worker_implementation_turns(active_guard.key());
        auto loop_res = run_fix_loop(client, engine, scfg, tools, caller, active_guard.key(),
                                     monitor, *sink, token, bounds, false);
        total_tools_executed += loop_res.tools_executed_count;

        if (loop_res.aborted || token.is_cancelled() ||
            orchestrator::is_current_or_global_cancelled()) {
            active_guard.set_final_status("Aborted");
            if (journal) journal->close();
            return markers::aborted_deliverable("aborted by user instruction");
        }
        if (loop_res.content_filtered) {
            active_guard.set_final_status("Filtered");
            if (journal) journal->close();
            return assemble_final_deliverable(loop_res.final_text, clean_tid_sv, false,
                                              "backend filtered the reply");
        }

        update_revision(final_content, loop_res.final_text);

        // Upstream zero-tool-execution gate (execution.rs:832-846):
        // if a specialist produced conversational text without executing any tools (and did not
        // record a verdict or explicit REPLAN), reject without invoking validation.
        if (total_tools_executed == 0 && !loop_res.verdict_recorded &&
            !markers::has_replan_marker(final_content) && !skip_reason.has_value() &&
            requires_validation) {
            validation_passed = false;
            validator_critique =
                "Specialist produced conversational text without executing any tools to perform "
                "or verify the requested work.";
            active_guard.set_final_status("Failed (no tools executed)");
            break;
        }

        if (!requires_validation || markers::has_replan_marker(final_content)) {
            break;
        }
        if (verdict_gap.has_value()) {
            validation_passed = false;
            validator_critique =
                "Validation was not performed — " + *verdict_gap +
                ". The deliverable is reported as not validated.";
            active_guard.set_final_status("Failed (no validation verdict file)");
            break;
        }
        if (val_iter >= max_val_iters) {
            validation_passed = false;
            active_guard.set_final_status("Failed (max validator iterations exceeded)");
            break;
        }

        ++val_iter;
        orchestrator::emit_status("validator-" + agent_tag + ": testing deliverable (pass " +
                                  std::to_string(val_iter) + "/" + std::to_string(max_val_iters) +
                                  ")...");
        validation::ValidationOutcome val_out;
        try {
            val_out = validation::run_automated_validation(agent, ctx, final_content, cfg, token,
                                                           val_iter);
        } catch (const std::exception& ex) {
            if (token.is_cancelled() || orchestrator::is_current_or_global_cancelled()) {
                val_out = validation::ValidationOutcome{validation::ValidationOutcomeKind::Aborted,
                                                        ex.what()};
            } else {
                val_out = validation::ValidationOutcome{validation::ValidationOutcomeKind::Rejected,
                                                        std::string("Validation error: ") + ex.what()};
            }
        }
        if (val_out.kind == validation::ValidationOutcomeKind::Aborted || token.is_cancelled()) {
            active_guard.set_final_status("Aborted");
            if (journal) journal->close();
            return markers::aborted_deliverable("aborted by user instruction");
        }
        if (val_out.is_approved()) {
            validation_passed = true;
            validator_critique = val_out.text.empty() ? "All verification checks passed." : val_out.text;
            orchestrator::record_worker_validation_round(active_guard.key(), *validator_critique);
            active_guard.set_final_status("Approved");
            break;
        }

        validator_critique =
            val_out.text.empty() ? "Deliverable failed verification checks." : val_out.text;
        orchestrator::record_worker_validation_round(active_guard.key(), *validator_critique);
        orchestrator::update_active_worker_status(
            active_guard.key(), "Revising (rejected pass " + std::to_string(val_iter) + "/" +
                                    std::to_string(max_val_iters) + ")");
        session::mirror_append_here(
            engine, types::Message::user(
                        "Validation feedback: The validator tested your changes and found issues:\n" +
                        *validator_critique +
                        "\n\nPlease address all validator critique points, verify your work with "
                        "available tools, and conclude with '" +
                        std::string(markers::MARKER_COMPLETE) + "'."));
    }

    if (journal) {
        journal->close();
    }
    if (skip_reason.has_value()) {
        active_guard.set_final_status("Completed (validation skipped by design)");
    } else if (validation_passed) {
        active_guard.set_final_status("Approved");
    } else if (validator_critique.has_value()) {
        active_guard.set_final_status("Rejected");
    } else {
        active_guard.set_final_status("Completed");
    }

    std::optional<std::string_view> crit_sv;
    if (validator_critique.has_value()) crit_sv = std::string_view(*validator_critique);
    return assemble_final_deliverable(final_content, clean_tid_sv, validation_passed, crit_sv);
}

std::string run_specialist_llm(Agent agent,
                               const IsolatedContext& ctx,
                               const async::CancelToken& token) {
    if (!is_test_runner()) {
        return run_specialist_live(agent, ctx, token);
    }

    std::string snippet_block = "(none)";
    if (!ctx.snippets.empty()) {
        snippet_block.clear();
        for (std::size_t i = 0; i < ctx.snippets.size(); ++i) {
            if (i > 0) snippet_block.append("\n---\n");
            snippet_block.append(ctx.snippets[i]);
        }
    }
    std::string_view role_line = text_util::trim(ctx.role_system_prompt);
    if (std::size_t nl = role_line.find('\n'); nl != std::string_view::npos) {
        role_line = role_line.substr(0, nl);
    }
    if (role_line.empty()) role_line = "specialist";

    return "Specialist role `" + std::string(role_line) +
           "` executed its isolated task to completion.\n\n"
           "TASK BRIEF:\n" +
           ctx.brief + "\n\nBOUNDED SNIPPETS (" + std::to_string(ctx.snippets.size()) + "):\n" +
           snippet_block + "\n\n" + std::string(markers::MARKER_COMPLETE);
}

} // namespace marmel::agents::runner
