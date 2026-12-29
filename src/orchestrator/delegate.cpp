// SPDX-License-Identifier: AGPL-3.0-only
// OrchestratorManager: fractal delegation coordinator, recursion depth limits,
// re-delegation guard, parallel delegation fan-out, event queue, and
// delegate_task tool handler.
// Rust origin: src/orchestrator/delegate.rs + delegation.rs + mod.rs.

#include "marmel/orchestrator/delegate.hpp"

#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/agents/catalog.hpp"
#include "marmel/agents/prompt_builder.hpp"
#include "marmel/agents/roles.hpp"
#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/debug_log.hpp"
#include "marmel/harness/harness.hpp"
#include "marmel/markers.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/orchestrator/pool.hpp"
#include "marmel/orchestrator/workers.hpp"
#include "marmel/plan_parse.hpp"
#include "marmel/task_id.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"
#include "marmel/ui/helpers.hpp"

namespace marmel::orchestrator {

namespace {

std::mutex g_orchestrator_mu;
std::shared_ptr<OrchestratorManager> g_global_orchestrator;

// Thread-local nesting depth for fractal specialist -> delegate_task calls.
thread_local std::size_t tls_delegation_depth = 0;

struct ScopedDelegationDepth {
    std::size_t prev = 0;
    explicit ScopedDelegationDepth(std::size_t next) : prev(tls_delegation_depth) {
        tls_delegation_depth = next;
    }
    ~ScopedDelegationDepth() { tls_delegation_depth = prev; }
    ScopedDelegationDepth(const ScopedDelegationDepth&) = delete;
    ScopedDelegationDepth& operator=(const ScopedDelegationDepth&) = delete;
};

std::optional<std::size_t> flat_group_end(std::string_view text, std::size_t open) noexcept {
    for (std::size_t i = open + 1; i < text.size(); ++i) {
        if (text[i] == ')') {
            return i;
        }
        if (text[i] == '(') {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::string strip_reserved_validation_tokens(std::string_view text) {
    if (text.find('(') == std::string_view::npos) {
        return std::string(text_util::trim(text));
    }
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    bool just_dropped = false;
    while (i < text.size()) {
        if (text[i] == '(') {
            auto close = flat_group_end(text, i);
            if (close.has_value()) {
                std::string_view inner = text.substr(i + 1, *close - (i + 1));
                auto dir = plan_parse::parse_validation_directive(inner);
                if (dir != plan_parse::ValidationDirective::Auto) {
                    i = *close + 1;
                    just_dropped = true;
                    continue;
                }
            }
        }
        if (text[i] == ' ' && just_dropped && (out.empty() || out.back() == ' ')) {
            ++i;
            continue;
        }
        just_dropped = false;
        out.push_back(text[i]);
        ++i;
    }
    return std::string(text_util::trim(out));
}

void push_event(const DelegationSinkPtr& sink, DelegationEvent ev) {
    if (sink) {
        std::lock_guard<std::mutex> lk(sink->mu);
        sink->events.push_back(ev);
    }
    auto global_sink = get_delegation_event_sink();
    if (global_sink && global_sink.get() != sink.get()) {
        std::lock_guard<std::mutex> lk(global_sink->mu);
        global_sink->events.push_back(std::move(ev));
    }
}

} // namespace

RuntimeOrchestrationConfig RuntimeOrchestrationConfig::from_config(const config::Config& cfg) {
    RuntimeOrchestrationConfig out;
    out.max_recursion_depth = cfg.orchestration.max_recursion_depth == 0
                                  ? config::DEFAULT_MAX_RECURSION_DEPTH
                                  : cfg.orchestration.max_recursion_depth;
    out.manager_module = cfg.orchestration.manager_module.empty()
                             ? "src/orchestrator/mod.rs"
                             : cfg.orchestration.manager_module;
    for (const auto& [k, spec] : cfg.orchestration.specialists) {
        out.specialists.emplace(k, spec.tools);
    }
    return out;
}

OrchestratorManager::OrchestratorManager(const config::Config& cfg)
    : orch_cfg_(RuntimeOrchestrationConfig::from_config(cfg)),
      registry_(SpecialistRegistry::canonical()),
      stats_(std::make_shared<harness::HarnessStats>()),
      event_sink_(std::make_shared<DelegationSink>()) {
    for (const auto& [name, spec] : cfg.orchestration.specialists) {
        auto agent_opt = agents::agent_from_str(name);
        if (!agent_opt.has_value()) {
            continue;
        }
        std::vector<std::string> tools = spec.tools;
        if (tools.empty()) {
            if (auto existing = registry_.resolve(*agent_opt)) {
                tools = existing->tool_namespaces;
            }
        }
        std::string module = spec.module;
        if (module.empty()) {
            if (auto existing = registry_.resolve(*agent_opt)) {
                module = existing->module;
            }
        }
        registry_.register_specialist(*agent_opt, std::move(module), std::move(tools), spec.model);
    }
    set_delegation_event_sink(event_sink_);
}

OrchestratorManager::OrchestratorManager()
    : orch_cfg_(),
      registry_(SpecialistRegistry::canonical()),
      stats_(std::make_shared<harness::HarnessStats>()),
      event_sink_(std::make_shared<DelegationSink>()) {
    set_delegation_event_sink(event_sink_);
}

DelegationResult OrchestratorManager::delegate(
    const agents::DelegationRequest& req,
    std::size_t depth,
    const async::CancelToken* cancel,
    const std::optional<manager::Plan>& plan_override) {
    // 1. Resolve role against registry.
    auto entry = registry_.resolve(req.agent_name);
    if (!entry) {
        return DelegationResult{
            std::nullopt,
            DelegationError{
                DelegationErrorKind::UnknownRole,
                "unknown specialist: " + std::string(agents::agent_as_str(req.agent_name)),
            },
        };
    }

    // 2. Enforce fractal recursion depth bound unconditionally BEFORE emitting Started.
    if (depth >= orch_cfg_.max_recursion_depth) {
        return DelegationResult{
            std::nullopt,
            DelegationError{
                DelegationErrorKind::RecursionLimitExceeded,
                "recursion depth " + std::to_string(depth + 1) + " exceeds max " +
                    std::to_string(orch_cfg_.max_recursion_depth),
            },
        };
    }

    const manager::Plan plan = plan_override.has_value() ? *plan_override : manager::Plan();

    // 3. Re-delegation guard for already completed tasks.
    if (req.task_id.has_value() && !req.task_id->empty()) {
        if (auto content = plan.read(); content.has_value()) {
            std::string clean_tid =
                task_id::normalize_task_id(*req.task_id).value_or(*req.task_id);
            if (!clean_tid.empty() && plan_parse::is_checked_task(*content, clean_tid)) {
                async::log_warn("orchestrator",
                                "Rejecting re-delegation of already completed task [" +
                                    clean_tid + "]");
                return DelegationResult{
                    std::nullopt,
                    DelegationError{
                        DelegationErrorKind::TaskAlreadyCompleted,
                        "Task '" + clean_tid +
                            "' is already completed and checked off in the execution plan. "
                            "Do not re-delegate completed tasks. Proceed with your final report synthesis.",
                    },
                };
            }
        }
    }

    // 4. Surface Started lifecycle event.
    DelegationEvent start_ev;
    start_ev.kind = DelegationEventKind::Started;
    start_ev.agent = entry->agent;
    start_ev.task = req.task_id;
    push_event(event_sink_, start_ev);

    debug_log::log_delegation_start(
        agents::agent_as_str(entry->agent),
        req.task_id.has_value() ? std::optional<std::string_view>(*req.task_id) : std::nullopt,
        req.prompt,
        req.snippets.size());
    const auto start_time = std::chrono::steady_clock::now();

    // 5. Resolve config & workspace root + disk-first blueprint lookup.
    const config::Config cfg = config::get_active().value_or(config::Config{});
    const std::filesystem::path ws_root = harness::get_workspace_root();
    const std::filesystem::path prompts_dir = plan.dir() / "prompts";

    plan_parse::ValidationDirective directive = plan_parse::ValidationDirective::Auto;
    if (req.task_id.has_value() && !req.task_id->empty()) {
        if (auto content = plan.read(); content.has_value()) {
            if (auto tl = plan_parse::find_task_line(*content, *req.task_id); tl.has_value()) {
                directive = tl->validation_directive;
            }
        }
    }

    std::optional<agents::AgentBlueprint> blueprint;
    if (req.task_id.has_value() && !req.task_id->empty()) {
        auto val = task_id::validate_task_id(*req.task_id);
        if (val.is_ok()) {
            blueprint = agents::PromptBuilder::load_saved_blueprint(prompts_dir, *req.task_id);
        } else {
            async::log_warn("orchestrator",
                            "Rejected task id '" + *req.task_id +
                                "' during saved prompt lookup (" +
                                (val.err.has_value() ? val.err->message() : "invalid") +
                                "); falling back to JIT prompt synthesis");
        }
    }

    async::CancelToken child_token =
        cancel ? cancel->child_token() : global_cancellation_token().child_token();

    if (!blueprint.has_value()) {
        auto catalog = agents::Catalog::discover(ws_root);
        std::optional<std::string_view> tid_view;
        if (req.task_id.has_value() && !req.task_id->empty()) {
            tid_view = *req.task_id;
        }
        blueprint = agents::PromptBuilder::build_blueprint_llm(
            entry->agent, req.prompt, tid_view, directive, catalog, cfg, &child_token);
        if (tid_view.has_value() && task_id::validate_task_id(*tid_view).is_ok()) {
            (void)agents::PromptBuilder::save_blueprint(prompts_dir, *tid_view, *blueprint);
        }
    }

    agents::IsolatedContext iso =
        agents::IsolatedContext::from_request(blueprint->system_prompt, req)
            .with_blueprint(*blueprint);

    if (std::string proj_instr = agents::load_project_instructions(ws_root); !proj_instr.empty()) {
        iso.role_system_prompt.push_back('\n');
        iso.role_system_prompt.append(proj_instr);
    }

    // 6. Register active worker & execute specialist under scoped token + call context.
    auto active_guard = register_active_worker_with_token(
        agents::agent_as_str(entry->agent),
        req.task_id.has_value() ? std::optional<std::string_view>(*req.task_id) : std::nullopt,
        req.prompt,
        child_token);

    agents::Deliverable deliverable;
    if (child_token.is_cancelled() || is_globally_cancelled()) {
        deliverable.marker = markers::MissionMarker::make_failed(std::string(markers::ABORT_REASON));
        deliverable.content = markers::aborted_deliverable("aborted by user instruction");
        deliverable.task_id = req.task_id;
    } else {
        ScopedWorkerToken scoped_tok(child_token);
        ScopedDelegationDepth scoped_depth(depth + 1);
        pool::CallContext call_ctx;
        call_ctx.call_class = pool::CallClass::Specialist;
        call_ctx.agent = entry->agent;
        call_ctx.task_id = req.task_id;
        call_ctx.worker_key = active_guard.key();
        pool::ScopedCallContext scoped_call(std::move(call_ctx));

        auto worker = registry_.worker(entry->agent);
        deliverable = worker->run(iso, child_token);
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_time).count();
    std::string_view marker_str = "UNKNOWN";
    if (deliverable.marker.kind == markers::MissionMarkerKind::Complete) {
        marker_str = markers::MARKER_COMPLETE;
    } else if (deliverable.marker.kind == markers::MissionMarkerKind::Failed) {
        marker_str = markers::MARKER_FAILED;
    } else if (deliverable.marker.kind == markers::MissionMarkerKind::Replan) {
        marker_str = markers::MARKER_REPLAN;
    }
    debug_log::log_delegation_finish(
        agents::agent_as_str(entry->agent),
        req.task_id.has_value() ? std::optional<std::string_view>(*req.task_id) : std::nullopt,
        marker_str,
        static_cast<std::uint64_t>(elapsed_ms < 0 ? 0 : elapsed_ms),
        deliverable.content);

    // 7. Emit Completed / Failed lifecycle event.
    if (deliverable.marker.kind == markers::MissionMarkerKind::Failed) {
        active_guard.set_final_status("Failed");
        DelegationEvent ev;
        ev.kind = DelegationEventKind::Failed;
        ev.agent = entry->agent;
        ev.task = req.task_id;
        ev.reason = deliverable.marker.reason.empty()
                        ? ui::extract_failure_reason(deliverable.content)
                        : ui::extract_failure_reason(deliverable.marker.reason);
        push_event(event_sink_, std::move(ev));
    } else {
        active_guard.set_final_status("Completed");
        DelegationEvent ev;
        ev.kind = DelegationEventKind::Completed;
        ev.agent = entry->agent;
        ev.task = req.task_id;
        push_event(event_sink_, std::move(ev));
    }

    // 8. Deliverable-gated plan check-off (strict double check on marker & body).
    if (!deliverable.task_id.has_value() && req.task_id.has_value()) {
        deliverable.task_id = req.task_id;
    }
    if (deliverable.marker.kind == markers::MissionMarkerKind::Complete) {
        auto body_marker = markers::MissionMarker::parse(deliverable.content);
        if (body_marker.has_value() &&
            body_marker->kind == markers::MissionMarkerKind::Complete) {
            std::optional<std::string_view> tid_v;
            if (deliverable.task_id.has_value()) {
                tid_v = *deliverable.task_id;
            }
            if (plan.check_plan_on_deliverable(deliverable.marker, deliverable.content, tid_v) &&
                tid_v.has_value()) {
                debug_log::log_plan_update("check_off",
                                           "Task [" + std::string(*tid_v) +
                                               "] marked completed [x] on disk");
            }
        }
    }

    return DelegationResult{std::move(deliverable), std::nullopt};
}

std::vector<DelegationResult> OrchestratorManager::delegate_parallel(
    const std::vector<agents::DelegationRequest>& requests,
    std::size_t depth,
    const async::CancelToken* cancel,
    const std::optional<manager::Plan>& plan_override) {
    std::vector<std::future<DelegationResult>> futures;
    futures.reserve(requests.size());
    const auto ws_root = harness::get_workspace_root();
    const auto mcp_gate = harness::current_mcp_gate();
    for (const auto& req : requests) {
        futures.push_back(std::async(
            std::launch::async,
            [this, req, depth, cancel, plan_override, ws_root, mcp_gate]() {
                harness::ScopedWorkspaceRoot ws_scope(ws_root);
                harness::ScopedMcpGate mcp_scope(mcp_gate);
                return this->delegate(req, depth, cancel, plan_override);
            }));
    }
    std::vector<DelegationResult> results;
    results.reserve(futures.size());
    for (auto& fut : futures) {
        results.push_back(fut.get());
    }
    return results;
}

std::vector<DelegationEvent> OrchestratorManager::drain_events() {
    std::vector<DelegationEvent> drained;
    if (event_sink_) {
        std::lock_guard<std::mutex> lk(event_sink_->mu);
        drained.swap(event_sink_->events);
    }
    return drained;
}

void set_global_orchestrator(std::shared_ptr<OrchestratorManager> mgr) {
    std::lock_guard<std::mutex> lk(g_orchestrator_mu);
    g_global_orchestrator = std::move(mgr);
}

std::shared_ptr<OrchestratorManager> get_global_orchestrator() {
    std::lock_guard<std::mutex> lk(g_orchestrator_mu);
    return g_global_orchestrator;
}

harness::DispatchOutcome handle_delegate_task_tool(const Json& args,
                                                   const async::CancelToken* cancel) {
    std::string parse_err;
    auto req_opt = agents::DelegationRequest::from_json(args, &parse_err);
    if (!req_opt.has_value()) {
        return harness::DispatchOutcome{
            std::nullopt,
            harness::ToolError::bad_arguments(
                std::string(tool_names::TOOL_DELEGATE_TASK),
                parse_err.empty() ? "invalid delegate_task arguments" : parse_err),
        };
    }

    agents::DelegationRequest req = std::move(*req_opt);

    // Strip reserved plan-line validation directives from the brief.
    std::string stripped = strip_reserved_validation_tokens(req.prompt);
    if (stripped != text_util::trim(req.prompt)) {
        async::log_debug("delegate",
                         "Stripped reserved validation directive from delegate_task brief");
    }
    req.prompt = std::move(stripped);
    if (text_util::trim(req.prompt).empty()) {
        return harness::DispatchOutcome{
            std::nullopt,
            harness::ToolError::bad_arguments(
                std::string(tool_names::TOOL_DELEGATE_TASK),
                "`prompt` must be a non-empty, self-contained task brief"),
        };
    }

    // task_id is mandatory for execution-plan binding.
    std::string raw_tid = req.task_id.has_value() ? std::string(text_util::trim(*req.task_id)) : "";
    if (raw_tid.empty()) {
        return harness::DispatchOutcome{
            std::nullopt,
            harness::ToolError::bad_arguments(
                std::string(tool_names::TOOL_DELEGATE_TASK),
                "`task_id` is mandatory: you must specify the execution_plan.md task id (e.g. 't-001') to delegate work"),
        };
    }
    auto clean_tid_opt = task_id::normalize_task_id(raw_tid);
    std::string clean_tid = clean_tid_opt.value_or(raw_tid);
    if (clean_tid.empty()) {
        return harness::DispatchOutcome{
            std::nullopt,
            harness::ToolError::bad_arguments(
                std::string(tool_names::TOOL_DELEGATE_TASK), "`task_id` cannot be empty"),
        };
    }
    req.task_id = clean_tid;

    auto mgr = get_global_orchestrator();
    if (!mgr) {
        const config::Config cfg = config::get_active().value_or(config::Config{});
        mgr = std::make_shared<OrchestratorManager>(cfg);
    }

    const std::size_t current_depth = tls_delegation_depth;
    DelegationResult res = mgr->delegate(req, current_depth, cancel);
    if (!res.is_ok()) {
        const auto& err = *res.error;
        if (err.kind == DelegationErrorKind::TaskAlreadyCompleted) {
            return harness::DispatchOutcome{harness::ToolResult::err(err.message), std::nullopt};
        }
        return harness::DispatchOutcome{
            std::nullopt,
            harness::ToolError::execution(err.message),
        };
    }

    const auto& deliv = *res.deliverable;
    const std::string tid = deliv.task_id.value_or("unknown");
    std::string content(text_util::trim(deliv.content));

    if (deliv.marker.kind == markers::MissionMarkerKind::Complete) {
        const std::string token = markers::decorated(markers::MARKER_COMPLETE, tid);
        if (content.find(token) == std::string::npos) {
            if (!content.empty()) {
                content.append("\n\n");
            }
            content.append(token);
        }
        return harness::DispatchOutcome{harness::ToolResult::ok(std::move(content)), std::nullopt};
    }

    if (deliv.marker.kind == markers::MissionMarkerKind::Replan) {
        if (!markers::has_replan_marker(content)) {
            if (!content.empty()) {
                content.append("\n\n");
            }
            content.append(markers::MARKER_REPLAN);
            content.append(": ");
            content.append(deliv.marker.reason);
        }
        return harness::DispatchOutcome{harness::ToolResult::err(std::move(content)), std::nullopt};
    }

    if (!markers::has_failure_marker(content)) {
        if (!content.empty()) {
            content.append("\n\n");
        }
        content.append(markers::MARKER_FAILED);
        content.append(": ");
        content.append(deliv.marker.reason);
    }
    return harness::DispatchOutcome{harness::ToolResult::err(std::move(content)), std::nullopt};
}

} // namespace marmel::orchestrator
