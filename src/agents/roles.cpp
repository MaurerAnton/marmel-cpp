// SPDX-License-Identifier: AGPL-3.0-only
// Canonical specialist Agent enum, DelegationRequest, AgentBlueprint helpers,
// IsolatedContext, Deliverable, and all 6 built-in Specialist implementations.
// Rust origin: src/agents/mod.rs + src/agents/{coder,researcher,debugger,validator,generalist,planner}.rs.

#include "marmel/agents/roles.hpp"
#include "marmel/agents/runner.hpp"

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "marmel/harness/pty.hpp"
#include "marmel/orchestrator/bus.hpp"
#include "marmel/prompts.hpp"
#include "marmel/text_util.hpp"
#include "marmel/tool_names.hpp"

namespace marmel::agents {

namespace {

// ---------------------------------------------------------------------------
// Built-in specialist role classes mirroring upstream src/agents/*.rs
// ---------------------------------------------------------------------------

class CoderSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Coder; }

    std::vector<std::string_view> tool_namespaces() const override {
        using namespace tool_names;
        return {
            TOOL_DELEGATE_TASK,
            TOOL_WRITE_FILE,
            TOOL_REPLACE,
            TOOL_READ_FILE,
            TOOL_RUN_COMMAND,
            TOOL_GREP_SEARCH,
            TOOL_GLOB,
            TOOL_REBIRTH,
            TOOL_SLEEP,
            TERMINAL_SLEEP,
            "kiwix__*",
            TOOL_REPLY_TO_ARBITRATOR,
        };
    }

    bool may_recurse() const noexcept override { return true; }
};

class ResearcherSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Researcher; }

    std::vector<std::string_view> tool_namespaces() const override {
        using namespace tool_names;
        return {
            TOOL_DELEGATE_TASK,
            TOOL_WRITE_FILE,
            TOOL_REPLACE,
            TOOL_READ_FILE,
            TOOL_RUN_COMMAND,
            TOOL_GREP_SEARCH,
            TOOL_GLOB,
            TOOL_REBIRTH,
            TOOL_SLEEP,
            TERMINAL_SLEEP,
            "kiwix__*",
            TOOL_REPLY_TO_ARBITRATOR,
        };
    }

    bool may_recurse() const noexcept override { return false; }
};

class DebuggerSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Debugger; }

    std::vector<std::string_view> tool_namespaces() const override {
        using namespace tool_names;
        return {
            TOOL_DELEGATE_TASK,
            TOOL_WRITE_FILE,
            TOOL_REPLACE,
            TOOL_READ_FILE,
            TOOL_RUN_COMMAND,
            TOOL_GREP_SEARCH,
            TOOL_GLOB,
            TOOL_PTY_SPAWN,
            TOOL_PTY_WRITE,
            TOOL_PTY_READ,
            TOOL_PTY_CLOSE,
            TOOL_PTY_LIST,
            "pty__*",
            "pty_*",
            "kiwix__*",
            TOOL_REBIRTH,
            TOOL_SLEEP,
            TERMINAL_SLEEP,
            TOOL_REPLY_TO_ARBITRATOR,
        };
    }

    bool may_recurse() const noexcept override { return false; }
};

class ValidatorSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Validator; }

    std::vector<std::string_view> tool_namespaces() const override {
        using namespace tool_names;
        return {
            TOOL_DELEGATE_TASK,
            TOOL_READ_FILE,
            TOOL_GREP_SEARCH,
            TOOL_GLOB,
            TOOL_RUN_COMMAND,
            TOOL_PTY_SPAWN,
            TOOL_PTY_WRITE,
            TOOL_PTY_READ,
            TOOL_PTY_CLOSE,
            TOOL_PTY_LIST,
            "pty__*",
            "pty_*",
            "kiwix__*",
            TOOL_LEAVE_VERDICT,
            TOOL_REBIRTH,
            TOOL_SLEEP,
            TERMINAL_SLEEP,
            TOOL_REPLY_TO_ARBITRATOR,
        };
    }

    bool may_recurse() const noexcept override { return false; }
};

class GeneralistSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Generalist; }

    std::vector<std::string_view> tool_namespaces() const override {
        return {"*"};
    }

    bool may_recurse() const noexcept override { return true; }
};

class PlannerSpecialist final : public Specialist {
public:
    Agent name() const noexcept override { return Agent::Planner; }

    std::vector<std::string_view> tool_namespaces() const override {
        using namespace tool_names;
        return {
            TOOL_CREATE_PLAN,
            TOOL_READ_FILE,
            TOOL_GREP_SEARCH,
            TOOL_GLOB,
            TOOL_REBIRTH,
            TOOL_SLEEP,
            TERMINAL_SLEEP,
            "kiwix__*",
            TOOL_REPLY_TO_ARBITRATOR,
        };
    }

    bool may_recurse() const noexcept override { return false; }
};

bool parse_string_array(const Json& val, std::vector<std::string>& out, std::string* err_out, std::string_view field) {
    if (!val.is_array()) {
        if (err_out) {
            *err_out = std::string(field) + " must be an array of strings";
        }
        return false;
    }
    out.clear();
    out.reserve(val.as_array().size());
    for (const auto& item : val.as_array()) {
        auto sv = item.as_str_opt();
        if (!sv.has_value()) {
            if (err_out) {
                *err_out = std::string(field) + " must contain only strings";
            }
            return false;
        }
        out.emplace_back(*sv);
    }
    return true;
}

} // namespace

std::string_view agent_as_str(Agent agent) noexcept {
    switch (agent) {
        case Agent::Coder: return "coder";
        case Agent::Researcher: return "researcher";
        case Agent::Debugger: return "debugger";
        case Agent::Validator: return "validator";
        case Agent::Generalist: return "generalist";
        case Agent::Planner: return "planner";
    }
    return "coder";
}

const std::string& agent_system_prompt(Agent agent) {
    switch (agent) {
        case Agent::Coder: return prompts::coder_prompt();
        case Agent::Researcher: return prompts::researcher_prompt();
        case Agent::Debugger: return prompts::debugger_prompt();
        case Agent::Validator: return prompts::validator_prompt();
        case Agent::Generalist: return prompts::generalist_prompt();
        case Agent::Planner: return prompts::planner_prompt();
    }
    return prompts::coder_prompt();
}

std::optional<Agent> agent_from_str(std::string_view s) noexcept {
    std::string lower = text_util::to_ascii_lower(text_util::trim(s));
    if (lower == "coder") return Agent::Coder;
    if (lower == "researcher") return Agent::Researcher;
    if (lower == "debugger") return Agent::Debugger;
    if (lower == "validator") return Agent::Validator;
    if (lower == "generalist" || lower == "deepbrain") return Agent::Generalist;
    if (lower == "planner") return Agent::Planner;
    return std::nullopt;
}

bool is_test_runner() {
    if (std::getenv("MARMEL_LIVE_TEST") != nullptr) {
        return false;
    }
    // Production marmel binary explicitly registers sandbox re-entry support
    // (name-blind C++ equivalent of Rust !cfg!(test)); never misclassify a
    // production executable running from a build directory as a test runner.
    if (harness::pty::is_sandbox_reentry_supported()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::path exe_path;
#if defined(__linux__)
    exe_path = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) {
        exe_path.clear();
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::vector<char> buf(size + 1, '\0');
        if (::_NSGetExecutablePath(buf.data(), &size) == 0) {
            exe_path = std::filesystem::path(buf.data());
        }
    }
#endif
    if (exe_path.empty()) {
        return false;
    }
    const std::string full = exe_path.string();
    const std::string fname = exe_path.filename().string();
    return full.find("/deps/") != std::string::npos ||
           full.find("\\deps\\") != std::string::npos ||
           fname.rfind("test_", 0) == 0 ||
           fname.rfind("test-", 0) == 0;
}

Json DelegationRequest::to_json() const {
    Json obj = Json::object();
    obj["agent_name"] = std::string(agent_as_str(agent_name));
    obj["prompt"] = prompt;

    Json snippets_arr = Json::array();
    for (const auto& s : snippets) {
        snippets_arr.push_back(s);
    }
    obj["snippets"] = std::move(snippets_arr);

    if (task_id.has_value()) {
        obj["task_id"] = *task_id;
    } else {
        obj["task_id"] = nullptr;
    }

    if (image_urls.has_value()) {
        Json imgs = Json::array();
        for (const auto& u : *image_urls) {
            imgs.push_back(u);
        }
        obj["image_urls"] = std::move(imgs);
    }

    if (audio_urls.has_value()) {
        Json auds = Json::array();
        for (const auto& u : *audio_urls) {
            auds.push_back(u);
        }
        obj["audio_urls"] = std::move(auds);
    }

    obj["recursion_granted"] = recursion_granted;
    return obj;
}

std::optional<DelegationRequest> DelegationRequest::from_json(const Json& j, std::string* err_out) {
    if (!j.is_object()) {
        if (err_out) *err_out = "DelegationRequest must be a JSON object";
        return std::nullopt;
    }

    DelegationRequest req;

    const Json* agent_val = j.get("agent_name");
    if (!agent_val) {
        if (err_out) *err_out = "missing required field `agent_name`";
        return std::nullopt;
    }
    auto agent_sv = agent_val->as_str_opt();
    if (!agent_sv.has_value()) {
        if (err_out) *err_out = "field `agent_name` must be a string";
        return std::nullopt;
    }
    auto parsed_agent = agent_from_str(*agent_sv);
    if (!parsed_agent.has_value()) {
        if (err_out) *err_out = "unknown agent_name: " + std::string(*agent_sv);
        return std::nullopt;
    }
    req.agent_name = *parsed_agent;

    const Json* prompt_val = j.get("prompt");
    if (!prompt_val) {
        if (err_out) *err_out = "missing required field `prompt`";
        return std::nullopt;
    }
    auto prompt_sv = prompt_val->as_str_opt();
    if (!prompt_sv.has_value()) {
        if (err_out) *err_out = "field `prompt` must be a string";
        return std::nullopt;
    }
    req.prompt = std::string(*prompt_sv);

    if (const Json* snippets_val = j.get("snippets"); snippets_val && !snippets_val->is_null()) {
        if (!parse_string_array(*snippets_val, req.snippets, err_out, "snippets")) {
            return std::nullopt;
        }
    }

    if (const Json* tid_val = j.get("task_id"); tid_val && !tid_val->is_null()) {
        auto tid_sv = tid_val->as_str_opt();
        if (!tid_sv.has_value()) {
            if (err_out) *err_out = "field `task_id` must be a string or null";
            return std::nullopt;
        }
        req.task_id = std::string(*tid_sv);
    }

    if (const Json* img_val = j.get("image_urls"); img_val && !img_val->is_null()) {
        std::vector<std::string> imgs;
        if (!parse_string_array(*img_val, imgs, err_out, "image_urls")) {
            return std::nullopt;
        }
        req.image_urls = std::move(imgs);
    }

    if (const Json* aud_val = j.get("audio_urls"); aud_val && !aud_val->is_null()) {
        std::vector<std::string> auds;
        if (!parse_string_array(*aud_val, auds, err_out, "audio_urls")) {
            return std::nullopt;
        }
        req.audio_urls = std::move(auds);
    }

    if (const Json* rec_val = j.get("recursion_granted"); rec_val && !rec_val->is_null()) {
        auto rec_b = rec_val->as_bool_opt();
        if (!rec_b.has_value()) {
            if (err_out) *err_out = "field `recursion_granted` must be a boolean";
            return std::nullopt;
        }
        req.recursion_granted = *rec_b;
    }

    return req;
}

IsolatedContext IsolatedContext::from_request(std::string role_system_prompt, const DelegationRequest& req) {
    IsolatedContext ctx;
    ctx.blueprint = AgentBlueprint::parse_from_markdown(role_system_prompt);
    ctx.role_system_prompt = std::move(role_system_prompt);
    ctx.brief = req.prompt;
    ctx.task_id = req.task_id;
    ctx.snippets = req.snippets;
    if (req.image_urls.has_value()) {
        ctx.image_urls = *req.image_urls;
    }
    if (req.audio_urls.has_value()) {
        ctx.audio_urls = *req.audio_urls;
    }
    return ctx;
}

IsolatedContext& IsolatedContext::with_blueprint(AgentBlueprint bp) {
    blueprint = std::move(bp);
    return *this;
}

const std::vector<std::string>* IsolatedContext::allowed_tools() const noexcept {
    if (blueprint.has_value()) {
        return &blueprint->allowed_tools;
    }
    return nullptr;
}

Deliverable Specialist::run(const IsolatedContext& ctx, const async::CancelToken& token) const {
    bool worker_cancelled = false;
    if (auto wt = orchestrator::current_worker_token()) {
        worker_cancelled = wt->is_cancelled();
    }
    if (token.is_cancelled() ||
        (!is_test_runner() && orchestrator::is_globally_cancelled()) ||
        worker_cancelled) {
        Deliverable d;
        d.marker = markers::MissionMarker::make_failed(std::string(markers::ABORT_REASON));
        d.content = markers::aborted_deliverable("aborted by user instruction");
        d.task_id = ctx.task_id;
        return d;
    }

    std::string content = runner::run_specialist_llm(name(), ctx, token);
    auto parsed = markers::MissionMarker::parse(content);
    markers::MissionMarker marker = parsed.has_value()
        ? *parsed
        : markers::MissionMarker::make_failed("no terminal marker");
    Deliverable d;
    d.marker = std::move(marker);
    d.content = std::move(content);
    d.task_id = ctx.task_id;
    return d;
}

std::unique_ptr<Specialist> make_specialist(Agent agent) {
    switch (agent) {
        case Agent::Coder: return std::make_unique<CoderSpecialist>();
        case Agent::Researcher: return std::make_unique<ResearcherSpecialist>();
        case Agent::Debugger: return std::make_unique<DebuggerSpecialist>();
        case Agent::Validator: return std::make_unique<ValidatorSpecialist>();
        case Agent::Generalist: return std::make_unique<GeneralistSpecialist>();
        case Agent::Planner: return std::make_unique<PlannerSpecialist>();
    }
    return std::make_unique<CoderSpecialist>();
}

std::vector<std::string_view> default_tool_namespaces(Agent agent) {
    auto sp = make_specialist(agent);
    return sp->tool_namespaces();
}

} // namespace marmel::agents
