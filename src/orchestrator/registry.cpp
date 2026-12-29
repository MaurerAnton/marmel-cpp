// SPDX-License-Identifier: AGPL-3.0-only
// SpecialistRegistry: canonical role descriptors and tool-namespace allowlists.
// Rust origin: src/orchestrator/registry.rs.

#include "marmel/orchestrator/registry.hpp"

#include <utility>

#include "marmel/tool_names.hpp"

namespace marmel::orchestrator {

namespace {

std::string_view strip_terminal_prefix(std::string_view s) noexcept {
    if (s.size() >= tool_names::TERMINAL_PREFIX.size() &&
        s.substr(0, tool_names::TERMINAL_PREFIX.size()) == tool_names::TERMINAL_PREFIX) {
        return s.substr(tool_names::TERMINAL_PREFIX.size());
    }
    return s;
}

} // namespace

bool SpecialistEntry::allows(std::string_view tool) const {
    std::string_view bare = strip_terminal_prefix(tool);
    if (bare == tool_names::TOOL_REPLY_TO_ARBITRATOR) {
        return true;
    }

    for (const auto& ns : tool_namespaces) {
        std::string_view ns_view = ns;
        std::string_view ns_bare = strip_terminal_prefix(ns_view);
        if (ns_view == "*" || ns_bare == "*") {
            return true;
        }
        if (!ns_view.empty() && ns_view.back() == '*') {
            std::string_view p = ns_view.substr(0, ns_view.size() - 1);
            std::string_view p_bare = strip_terminal_prefix(p);
            if ((tool.size() >= p.size() && tool.substr(0, p.size()) == p) ||
                (bare.size() >= p_bare.size() && bare.substr(0, p_bare.size()) == p_bare)) {
                return true;
            }
        }
        if (ns_view == tool || ns_bare == bare || ns_view == bare || ns_bare == tool) {
            return true;
        }
    }
    return false;
}

SpecialistRegistry SpecialistRegistry::canonical() {
    SpecialistRegistry reg;
    const std::pair<agents::Agent, const char*> canonical_specs[] = {
        {agents::Agent::Coder, "src/agents/coder.rs"},
        {agents::Agent::Researcher, "src/agents/researcher.rs"},
        {agents::Agent::Debugger, "src/agents/debugger.rs"},
        {agents::Agent::Validator, "src/agents/validator.rs"},
        {agents::Agent::Generalist, "src/agents/generalist.rs"},
        {agents::Agent::Planner, "src/agents/planner.rs"},
    };

    for (const auto& [agent, module] : canonical_specs) {
        auto worker = reg.worker(agent);
        std::vector<std::string> tools;
        if (worker) {
            for (auto ns : worker->tool_namespaces()) {
                tools.emplace_back(ns);
            }
        }
        reg.register_specialist(agent, module, std::move(tools), std::nullopt);
    }
    return reg;
}

void SpecialistRegistry::register_specialist(agents::Agent agent,
                                             std::string module,
                                             std::vector<std::string> tools,
                                             std::optional<std::string> model) {
    auto entry = std::make_shared<SpecialistEntry>();
    entry->agent = agent;
    entry->module = std::move(module);
    entry->tool_namespaces = std::move(tools);
    entry->model = std::move(model);
    entries_[agent] = std::move(entry);
}

std::shared_ptr<SpecialistEntry> SpecialistRegistry::resolve(agents::Agent agent) const {
    auto it = entries_.find(agent);
    if (it == entries_.end()) {
        return nullptr;
    }
    return it->second;
}

std::unique_ptr<agents::Specialist> SpecialistRegistry::worker(agents::Agent agent) const {
    return agents::make_specialist(agent);
}

std::vector<std::string> SpecialistRegistry::agent_ids() const {
    std::vector<std::string> ids;
    ids.reserve(entries_.size());
    for (const auto& [agent, entry] : entries_) {
        (void)entry;
        ids.emplace_back(agents::agent_as_str(agent));
    }
    return ids;
}

} // namespace marmel::orchestrator
