// SPDX-License-Identifier: AGPL-3.0-only
// SpecialistRegistry: canonical role descriptors and tool-namespace allowlists.
// Rust origin: src/orchestrator/registry.rs.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "marmel/agents/roles.hpp"

namespace marmel::orchestrator {

struct SpecialistEntry {
    agents::Agent agent = agents::Agent::Coder;
    std::string module;
    std::vector<std::string> tool_namespaces;
    std::optional<std::string> model;

    bool allows(std::string_view tool) const;
};

class SpecialistRegistry {
public:
    static SpecialistRegistry canonical();

    void register_specialist(agents::Agent agent,
                             std::string module,
                             std::vector<std::string> tools,
                             std::optional<std::string> model = std::nullopt);

    std::shared_ptr<SpecialistEntry> resolve(agents::Agent agent) const;
    std::unique_ptr<agents::Specialist> worker(agents::Agent agent) const;
    std::vector<std::string> agent_ids() const;

private:
    std::map<agents::Agent, std::shared_ptr<SpecialistEntry>> entries_;
};

} // namespace marmel::orchestrator
