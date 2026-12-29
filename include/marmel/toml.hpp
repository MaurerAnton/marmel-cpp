// SPDX-License-Identifier: AGPL-3.0-only
// Full TOML 1.0 parser producing a marmel::Json tree for marmel-cpp configuration.
// Supports standard tables, dotted keys, quoted keys (e.g. URL keys in
// [orchestration.concurrency]), inline tables, arrays, arrays of tables,
// basic/literal/multiline strings, integers (dec/hex/oct/bin/underscores),
// floats, booleans, and strict TOML syntax error reporting.
#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

#include "marmel/json.hpp"

namespace marmel::toml {

class TomlParseError : public std::runtime_error {
public:
    explicit TomlParseError(const std::string& msg) : std::runtime_error(msg) {}
};

/// Parse a TOML 1.0 document into a Json::Object tree.
/// Throws TomlParseError on any syntax or duplicate-key violation.
Json parse(std::string_view input);

} // namespace marmel::toml
