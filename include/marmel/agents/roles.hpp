// SPDX-License-Identifier: AGPL-3.0-only
// Canonical specialist Agent enum, DelegationRequest, AgentBlueprint,
// IsolatedContext, Deliverable, and Specialist interface.
// Rust origin: src/agents/mod.rs + role definitions.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/json.hpp"
#include "marmel/markers.hpp"

namespace marmel::agents {

enum class Agent {
    Coder,
    Researcher,
    Debugger,
    Validator,
    Generalist,
    Planner,
};

std::string_view agent_as_str(Agent agent) noexcept;
const std::string& agent_system_prompt(Agent agent);
std::optional<Agent> agent_from_str(std::string_view s) noexcept;

/// True when running inside a test executable (unless MARMEL_LIVE_TEST is set).
bool is_test_runner();

struct AgentBlueprint {
    std::string role_name;
    Agent base_agent = Agent::Coder;
    std::string system_prompt;
    std::vector<std::string> allowed_tools;
    std::vector<std::string> skills;
    std::optional<std::string> reasoning;
    std::optional<std::string> validation_brief;
    bool no_validate = false;
    std::string raw_markdown;

    static std::optional<AgentBlueprint> parse_from_markdown(std::string_view markdown,
                                                             std::string* err_out = nullptr);
    std::string to_markdown() const;
};

struct DelegationRequest {
    Agent agent_name = Agent::Coder;
    std::string prompt;
    std::vector<std::string> snippets;
    std::optional<std::string> task_id;
    std::optional<std::vector<std::string>> image_urls;
    std::optional<std::vector<std::string>> audio_urls;
    bool recursion_granted = false;

    Json to_json() const;
    static std::optional<DelegationRequest> from_json(const Json& j, std::string* err_out = nullptr);
    bool operator==(const DelegationRequest& o) const = default;
};

struct IsolatedContext {
    std::string role_system_prompt;
    std::string brief;
    std::optional<std::string> task_id;
    std::vector<std::string> snippets;
    std::vector<std::string> image_urls;
    std::vector<std::string> audio_urls;
    std::optional<AgentBlueprint> blueprint;

    static IsolatedContext from_request(std::string role_system_prompt, const DelegationRequest& req);
    IsolatedContext& with_blueprint(AgentBlueprint bp);
    const std::vector<std::string>* allowed_tools() const noexcept;
};

struct Deliverable {
    markers::MissionMarker marker;
    std::string content;
    std::optional<std::string> task_id;
};

class Specialist {
public:
    virtual ~Specialist() = default;
    virtual Agent name() const noexcept = 0;
    virtual std::vector<std::string_view> tool_namespaces() const = 0;
    virtual bool may_recurse() const noexcept { return false; }
    virtual Deliverable run(const IsolatedContext& ctx, const async::CancelToken& token) const;
};

std::unique_ptr<Specialist> make_specialist(Agent agent);
std::vector<std::string_view> default_tool_namespaces(Agent agent);

} // namespace marmel::agents
