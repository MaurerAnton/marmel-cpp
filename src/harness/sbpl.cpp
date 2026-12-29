// SPDX-License-Identifier: AGPL-3.0-only
// macOS Seatbelt SBPL profile emitter (cross-platform testable) and macOS
// Seatbelt enforcement backend (sandbox_init_with_parameters / sandbox_check).
// Rust origin: src/harness/sbpl.rs + src/harness/sandbox_seatbelt.rs.

#include "marmel/harness/sbpl.hpp"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/harness/sandbox.hpp"
#include "marmel/text_util.hpp"

#ifdef __APPLE__
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <sys/types.h>
#include <unistd.h>

#include "marmel/harness/pty.hpp"
#endif

namespace marmel::harness::sbpl {

namespace {

inline constexpr std::string_view TMPDIR_FALLBACK = "/private/var/folders";

struct PathPrefixPair {
    std::string_view link;
    std::string_view real;
};

// FHS prefixes macOS serves as symlinks into /private, as (link, real) pairs.
inline constexpr std::array<PathPrefixPair, 3> PRIVATE_PATH_PREFIXES = {{
    {"/tmp", "/private/tmp"},
    {"/var", "/private/var"},
    {"/etc", "/private/etc"},
}};

// Policy entries known to be single files rather than directories.
inline constexpr std::array<std::string_view, 6> SINGLE_FILE_POLICY_PATHS = {
    "/dev/null",
    "/dev/zero",
    "/dev/full",
    "/dev/tty",
    "/dev/urandom",
    "/dev/random",
};

// Basenames of policy entries that are plain files wherever they appear.
inline constexpr std::array<std::string_view, 2> SINGLE_FILE_BASENAMES = {
    ".gitconfig",
    ".CFUserTextEncoding",
};

// Read-only roots a macOS shell and toolchain needs with no Linux counterpart.
inline constexpr std::array<std::string_view, 5> MACOS_READONLY_ADDITIONS = {
    "/System",
    "/Library",
    "/Library/Developer/CommandLineTools",
    "/Applications/Xcode.app",
    "/private",
};

// Exact paths that must be readable without granting the surrounding tree.
inline constexpr std::array<std::string_view, 1> MACOS_LITERAL_READONLY = {"/"};

inline constexpr std::array<std::string_view, 1> MACOS_HOME_LITERAL_READONLY = {
    ".CFUserTextEncoding",
};

inline constexpr std::array<std::string_view, 2> MACOS_HOME_READWRITE = {
    "Library/Caches",
    "Library/Keychains",
};

struct DeviceExtraRule {
    std::string_view operation;
    std::string_view filter_kind;
    std::string_view path;
};

inline constexpr std::array<DeviceExtraRule, 5> MACOS_DEVICE_EXTRA = {{
    {"file-write*", "prefix", "/dev/ttys"},
    {"file-read*", "literal", "/dev/fd"},
    {"file-read*", "literal", "/dev/stdin"},
    {"file-read*", "literal", "/dev/stdout"},
    {"file-read*", "literal", "/dev/stderr"},
}};

inline constexpr std::array<std::string_view, 6> SECTION_POLICY_COMMENT = {
    "; --- 1. The shared policy allow-list (sandbox::policy_paths), in policy order and with",
    ";     the grant that list states: file-read* + file-write* for a read-write entry and",
    ";     file-read* for a read-only one. Entries that only exist on a Linux host (`/lib64`,",
    ";     `/proc`, `~/.npm`) match nothing here and therefore grant nothing, which is why",
    ";     they are rendered verbatim rather than filtered out. `subpath` covers a path and",
    ";     everything below it, `literal` the exact path alone.",
};

inline constexpr std::array<std::string_view, 8> SECTION_MACOS_COMMENT = {
    "; --- 2. macOS-only file grants, with no counterpart in the Linux policy: the TMPDIR of",
    ";     the confined process (writable, because rustc, cc, mktemp and tempfile all die",
    ";     without it) and the toolchain roots a Mac needs. [verify-on-Mac] for those roots.",
    ";     The rest of the section is the floor the known-working reference profiles run on:",
    ";     the root directory, `$HOME/.CFUserTextEncoding`, the private tree read-only, the",
    ";     per-user caches and keychain directory, the pty nodes behind `/dev/tty` and every",
    ";     directory of `$PATH`.",
};

inline constexpr std::array<std::string_view, 4> SECTION_DENY_COMMENT = {
    "; Explicit denial of the SSH and GnuPG homes. (deny default) already covers them, so these",
    "; clauses are redundant by design: they make the denial log-visible and they outlast any",
    "; grant of $HOME higher up in this profile. They are also the paths the enforcement probe",
    "; of harness::sandbox_seatbelt asks libSystem about, which is why they are spelled here.",
};

inline constexpr std::array<std::string_view, 3> SECTION_NON_FILE_COMMENT = {
    "; --- 3. Non-file operations Seatbelt mediates and Landlock never does. The vocabulary is",
    ";     Apple-private, so every clause below is [verify-on-Mac] against the target host:",
    ";     the breadth is the floor a shell plus a toolchain needs, not a tuned policy.",
};

inline constexpr std::array<std::string_view, 2> SECTION_DYLD_COMMENT = {
    "; --- 4. Dynamic linker block, inlined from /System/Library/Sandbox/Profiles/",
    ";     dyld-support.sb (Chromium common.sb:276-282), [verify-on-Mac].",
};

inline constexpr std::array<std::string_view, 11> NON_FILE_ALLOW_BLOCK = {
    "(allow process-exec process-fork)",
    "(allow signal (target self))",
    "(allow sysctl-read)",
    "(allow mach-lookup)",
    "(allow ipc-posix-shm)",
    "(allow system-socket)",
    "(allow network-outbound network-inbound network-bind)",
    "(allow process-info-pidinfo (target self))",
    "(allow file-read-metadata)",
    "(allow file-ioctl (subpath \"/dev\") (literal \"/dev/dtracehelper\"))",
    "(allow file-map-executable)",
};

inline constexpr std::string_view DYLD_SUPPORT_BLOCK =
    "(allow file-read* file-map-executable "
    "(subpath \"/System/Cryptexes/App\") "
    "(subpath \"/System/Cryptexes/OS\") "
    "(subpath \"/System/Volumes/Preboot/Cryptexes/App/System\") "
    "(subpath \"/System/Volumes/Preboot/Cryptexes/OS\"))";

std::string quote(std::string_view text) {
    std::string quoted;
    quoted.reserve(text.size() + 2);
    quoted.push_back('"');
    quoted.append(escape_sbpl_string(text));
    quoted.push_back('"');
    return quoted;
}

std::string quote_path(const std::filesystem::path& path) {
    return quote(path.string());
}

std::string normalize_slashes(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        out.push_back(c == '\\' ? '/' : c);
    }
    return out;
}

std::string trim_trailing_slashes(std::string s) {
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::optional<std::filesystem::path> env_path_opt(const char* name) {
    const char* val = std::getenv(name);
    if (!val || *val == '\0') {
        return std::nullopt;
    }
    return std::filesystem::path(val);
}

std::optional<std::string> env_string_opt(const char* name) {
    const char* val = std::getenv(name);
    if (!val) {
        return std::nullopt;
    }
    return std::string(val);
}

std::vector<std::filesystem::path> path_dirs_from_value(std::optional<std::string_view> raw) {
    std::set<std::filesystem::path> dirs;
    if (raw.has_value()) {
        std::string_view sv = *raw;
        std::size_t start = 0;
        while (start <= sv.size()) {
            std::size_t colon = sv.find(':', start);
            std::string_view part = (colon == std::string_view::npos)
                                        ? sv.substr(start)
                                        : sv.substr(start, colon - start);
            std::string_view trimmed = text_util::trim(part);
            if (!trimmed.empty() && trimmed.front() == '/') {
                dirs.emplace(std::string(trimmed));
            }
            if (colon == std::string_view::npos) {
                break;
            }
            start = colon + 1;
        }
    }
    return std::vector<std::filesystem::path>(dirs.begin(), dirs.end());
}

std::vector<std::string> macos_spellings(const std::filesystem::path& path) {
    std::string text = path.string();
    std::vector<std::string> spellings;
    spellings.push_back(text);

    for (const auto& pair : PRIVATE_PATH_PREFIXES) {
        if (text.size() < pair.link.size() || text.compare(0, pair.link.size(), pair.link) != 0) {
            continue;
        }
        std::string_view rest = std::string_view(text).substr(pair.link.size());
        if (!rest.empty() && rest.front() != '/') {
            continue;
        }
        std::string translated;
        translated.reserve(pair.real.size() + rest.size());
        translated.append(pair.real);
        translated.append(rest);
        if (translated != text) {
            spellings.push_back(std::move(translated));
        }
        break;
    }
    return spellings;
}

bool is_single_file(const std::filesystem::path& path) {
    std::string text = path.string();
    for (std::string_view single : SINGLE_FILE_POLICY_PATHS) {
        if (text == single) {
            return true;
        }
    }
    std::string name = path.filename().string();
    if (name.empty()) {
        return false;
    }
    for (std::string_view base : SINGLE_FILE_BASENAMES) {
        if (name == base) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> policy_rules(const sandbox::PolicyPath& entry) {
    std::vector<std::string> rules;
    const bool is_rw = (entry.grant == sandbox::Grant::ReadWrite);
    const std::string_view kind = is_single_file(entry.path) ? "literal" : "subpath";

    for (const std::string& spelling : macos_spellings(entry.path)) {
        std::string filter = "(" + std::string(kind) + " " + quote(spelling) + ")";
        rules.push_back("(allow file-read* " + filter + ")");
        if (is_rw) {
            rules.push_back("(allow file-write* " + filter + ")");
        }
    }
    return rules;
}

std::vector<std::string> tmpdir_rules(const std::optional<std::filesystem::path>& tmpdir) {
    sandbox::PolicyPath entry;
    entry.path = tmpdir.has_value() ? *tmpdir : std::filesystem::path(std::string(TMPDIR_FALLBACK));
    entry.grant = sandbox::Grant::ReadWrite;
    entry.required = false;
    return policy_rules(entry);
}

std::vector<std::string> sensitive_deny_rules(const std::optional<std::filesystem::path>& home) {
    if (!home.has_value()) {
        return {};
    }
    std::string home_trimmed = trim_trailing_slashes(normalize_slashes(home->string()));
    std::vector<std::string> rules;
    rules.reserve(SENSITIVE_DENIED_BASENAMES.size());
    for (std::string_view base : SENSITIVE_DENIED_BASENAMES) {
        std::string path = home_trimmed + "/" + std::string(base);
        rules.push_back("(deny file-read* (subpath " + quote(path) + "))");
    }
    return rules;
}

std::vector<std::string> macos_floor_rules(const std::optional<std::filesystem::path>& home,
                                           const std::vector<std::filesystem::path>& path_dirs) {
    std::vector<std::string> rules;

    for (std::string_view path : MACOS_LITERAL_READONLY) {
        rules.push_back("(allow file-read* (literal " + quote(path) + "))");
    }

    if (home.has_value()) {
        std::string home_trimmed = trim_trailing_slashes(normalize_slashes(home->string()));
        for (std::string_view name : MACOS_HOME_LITERAL_READONLY) {
            std::string path = home_trimmed + "/" + std::string(name);
            rules.push_back("(allow file-read* (literal " + quote(path) + "))");
        }
        for (std::string_view name : MACOS_HOME_READWRITE) {
            std::string path = home_trimmed + "/" + std::string(name);
            std::string granted = quote(path);
            rules.push_back("(allow file-read* (subpath " + granted + "))");
            rules.push_back("(allow file-write* (subpath " + granted + "))");
        }
    }

    for (const auto& extra : MACOS_DEVICE_EXTRA) {
        rules.push_back("(allow " + std::string(extra.operation) + " (" +
                        std::string(extra.filter_kind) + " " + quote(extra.path) + "))");
    }

    for (const auto& dir : path_dirs) {
        rules.push_back("(allow file-read* (subpath " + quote_path(dir) + "))");
    }

    return rules;
}

std::string render_policy_profile_impl(const std::vector<sandbox::PolicyPath>& policy,
                                       const std::optional<std::filesystem::path>& tmpdir,
                                       const std::optional<std::filesystem::path>& home,
                                       const std::vector<std::filesystem::path>& path_dirs) {
    std::vector<std::string> lines;
    lines.reserve(160);
    lines.push_back("(version 1)");
    lines.emplace_back();
    lines.push_back("; Everything below is an allow-list on top of this deny-default baseline.");
    lines.push_back("(deny default)");
    lines.emplace_back();

    // 1. The shared allow-list.
    for (std::string_view line : SECTION_POLICY_COMMENT) {
        lines.emplace_back(line);
    }
    for (const auto& entry : policy) {
        for (auto& rule : policy_rules(entry)) {
            lines.push_back(std::move(rule));
        }
    }

    // 2. macOS-only file grants and floor.
    lines.emplace_back();
    for (std::string_view line : SECTION_MACOS_COMMENT) {
        lines.emplace_back(line);
    }
    for (auto& rule : tmpdir_rules(tmpdir)) {
        lines.push_back(std::move(rule));
    }
    for (std::string_view path : MACOS_READONLY_ADDITIONS) {
        lines.push_back("(allow file-read* (subpath " + quote(path) + "))");
    }
    for (auto& rule : macos_floor_rules(home, path_dirs)) {
        lines.push_back(std::move(rule));
    }

    // Explicit denials emitted last in the file-grant section.
    lines.emplace_back();
    for (std::string_view line : SECTION_DENY_COMMENT) {
        lines.emplace_back(line);
    }
    for (auto& rule : sensitive_deny_rules(home)) {
        lines.push_back(std::move(rule));
    }

    // 3. Non-file operations Seatbelt mediates.
    lines.emplace_back();
    for (std::string_view line : SECTION_NON_FILE_COMMENT) {
        lines.emplace_back(line);
    }
    for (std::string_view rule : NON_FILE_ALLOW_BLOCK) {
        lines.emplace_back(rule);
    }

    // 4. Dynamic linker block.
    lines.emplace_back();
    for (std::string_view line : SECTION_DYLD_COMMENT) {
        lines.emplace_back(line);
    }
    lines.emplace_back(DYLD_SUPPORT_BLOCK);

    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        out.append(lines[i]);
    }
    return out;
}

} // namespace

std::string escape_sbpl_string(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

std::string render_profile(const std::filesystem::path& workspace_root,
                           const std::vector<std::filesystem::path>& extra_readonly_paths) {
    SbplEnv env;
    env.home = env_path_opt("HOME");
    env.cargo_home = env_path_opt("CARGO_HOME");
    env.rustup_home = env_path_opt("RUSTUP_HOME");
    env.tmpdir = env_path_opt(std::string(TMPDIR_ENV).c_str());
    env.path_env = env_string_opt(std::string(PATH_ENV).c_str());

    return render_profile_with_env(workspace_root, extra_readonly_paths, env);
}

std::string render_profile_with_env(const std::filesystem::path& workspace_root,
                                    const std::vector<std::filesystem::path>& extra_readonly_paths,
                                    const SbplEnv& env) {
    std::vector<std::string> extras_str;
    extras_str.reserve(extra_readonly_paths.size());
    for (const auto& p : extra_readonly_paths) {
        extras_str.push_back(p.string());
    }

    const auto policy = sandbox::policy_paths_with_env(
        workspace_root, extras_str, env.home, env.cargo_home, env.rustup_home);
    const auto path_dirs = env.path_env.has_value()
                               ? path_dirs_from_value(std::optional<std::string_view>(*env.path_env))
                               : std::vector<std::filesystem::path>{};

    return render_policy_profile_impl(policy, env.tmpdir, env.home, path_dirs);
}

#ifndef __APPLE__

sandbox::SandboxAttempt attempt_seatbelt(const std::filesystem::path&,
                                         const std::vector<std::filesystem::path>&) {
    return sandbox::SandboxAttempt{
        sandbox::SandboxAttemptKind::Unavailable,
        {},
        "Seatbelt backend is unavailable on this platform (macOS only)",
    };
}

#else // __APPLE__

namespace {

// The flags argument of sandbox_init_with_parameters: zero.
inline constexpr std::uint64_t SEATBELT_INIT_FLAGS = 0;

// enum sandbox_filter_type constants.
inline constexpr int SANDBOX_FILTER_NONE = 0;
inline constexpr int SANDBOX_FILTER_PATH = 1;

inline constexpr std::string_view PROBE_OPERATION = "file-read*";

inline constexpr std::string_view SEATBELT_TEST_BAD_PROFILE_ENV =
    "MARMEL_SEATBELT_TEST_BAD_PROFILE";
inline constexpr std::string_view BROKEN_PROFILE_TAIL =
    "\n(deny file-read* (subpath \"unterminated\n";

extern "C" {
int sandbox_init_with_parameters(const char* profile,
                                 std::uint64_t flags,
                                 const char* const* parameters,
                                 char** errorbuf);
void sandbox_free_error(char* errorbuf);
int sandbox_check(pid_t pid, const char* operation, int filter_type, ...);
}

bool bad_profile_requested() {
    const char* raw = std::getenv(std::string(SEATBELT_TEST_BAD_PROFILE_ENV).c_str());
    return raw != nullptr && pty::is_optout_value(raw);
}

std::string break_profile_for_test_env(std::string text, bool requested) {
    if (!requested) {
        return text;
    }
    async::log_warn("sandbox_seatbelt",
                    std::string(SEATBELT_TEST_BAD_PROFILE_ENV) +
                        " is set: handing libSystem a deliberately unparsable "
                        "Seatbelt profile (test knob only, no production run sets it)");
    text.append(BROKEN_PROFILE_TAIL);
    return text;
}

struct Probe {
    std::filesystem::path path;
    enum class AnswerKind { Allowed, Denied, Unavailable };
    AnswerKind answer = AnswerKind::Unavailable;
    std::string reason;
};

std::optional<bool> confinement() {
    int rc = sandbox_check(::getpid(), nullptr, SANDBOX_FILTER_NONE);
    if (rc == 1) {
        return true;
    }
    if (rc == 0) {
        return false;
    }
    async::log_debug(
        "sandbox_seatbelt",
        "Seatbelt: sandbox_check confinement answer " + std::to_string(rc) +
            " is not 0 or 1");
    return std::nullopt;
}

Probe path_answer(const std::filesystem::path& path) {
    Probe probe;
    probe.path = path;

    std::string path_str = path.string();
    if (path_str.find('\0') != std::string::npos) {
        probe.answer = Probe::AnswerKind::Unavailable;
        probe.reason = path_str + ": cannot be passed to sandbox_check: embedded NUL byte";
        return probe;
    }
    if (PROBE_OPERATION.find('\0') != std::string_view::npos) {
        probe.answer = Probe::AnswerKind::Unavailable;
        probe.reason = std::string(PROBE_OPERATION) +
                       ": cannot be passed to sandbox_check: embedded NUL byte";
        return probe;
    }

    std::string operation(PROBE_OPERATION.data(), PROBE_OPERATION.size());
    int rc = sandbox_check(::getpid(),
                           operation.c_str(),
                           SANDBOX_FILTER_PATH,
                           path_str.c_str());
    if (rc == 0) {
        probe.answer = Probe::AnswerKind::Allowed;
    } else if (rc == 1) {
        probe.answer = Probe::AnswerKind::Denied;
    } else {
        probe.answer = Probe::AnswerKind::Unavailable;
        probe.reason = "sandbox_check(" + std::string(PROBE_OPERATION) + ", " +
                       std::to_string(SANDBOX_FILTER_PATH) + ", " + path_str +
                       ") returned " + std::to_string(rc) +
                       ", which is neither 0 (allowed) nor 1 (denied)";
    }
    return probe;
}

std::vector<Probe> probe_denials() {
    auto home = env_path_opt("HOME");
    if (!home.has_value()) {
        return {};
    }
    std::vector<Probe> probes;
    probes.reserve(SENSITIVE_DENIED_BASENAMES.size());
    for (std::string_view base : SENSITIVE_DENIED_BASENAMES) {
        std::filesystem::path p = home->string().empty()
                                      ? std::filesystem::path(std::string(base))
                                      : (*home / std::string(base));
        probes.push_back(path_answer(p));
    }
    return probes;
}

sandbox::SandboxAttempt verdict(std::optional<bool> confined, const std::vector<Probe>& probes) {
    std::vector<std::string> allowed;
    for (const auto& probe : probes) {
        if (probe.answer == Probe::AnswerKind::Allowed) {
            allowed.push_back(probe.path.string());
        }
    }
    if (!allowed.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < allowed.size(); ++i) {
            if (i > 0) {
                joined.append(", ");
            }
            joined.append(allowed[i]);
        }
        return sandbox::SandboxAttempt{
            sandbox::SandboxAttemptKind::EnforcementFailed,
            {},
            "Seatbelt installed a profile that does not deny a read of " + joined +
                " (sandbox_check(file-read*, filter 1 answered 0): the policy enforcing this "
                "run is not the policy it rendered)",
        };
    }

    if (!confined.has_value()) {
        std::vector<std::string> unusable;
        for (const auto& probe : probes) {
            if (probe.answer == Probe::AnswerKind::Unavailable) {
                unusable.push_back(probe.path.string());
            }
        }
        std::string scope;
        if (probes.empty()) {
            scope = "no probe path exists to ask about, because the profile carries no "
                    "home-relative clause";
        } else if (unusable.empty()) {
            scope = "every probe path answered that its read was denied";
        } else {
            std::string joined;
            for (std::size_t i = 0; i < unusable.size(); ++i) {
                if (i > 0) {
                    joined.append(", ");
                }
                joined.append(unusable[i]);
            }
            scope = joined + " gave no usable answer";
        }
        return sandbox::SandboxAttempt{
            sandbox::SandboxAttemptKind::PartiallyEnforced,
            {},
            "Seatbelt installed the profile, but enforcement was not confirmed by probe: "
            "sandbox_check(getpid(), NULL, 0) returned a value that is neither 1 (confined) "
            "nor 0 (not confined), and " +
                scope + ", so enforcement rests on sandbox_init_with_parameters alone",
        };
    }

    if (*confined) {
        return sandbox::SandboxAttempt{sandbox::SandboxAttemptKind::FullyEnforced, {}, {}};
    }

    return sandbox::SandboxAttempt{
        sandbox::SandboxAttemptKind::EnforcementFailed,
        {},
        "Seatbelt reported a successful init, but sandbox_check(getpid(), NULL, 0) answered "
        "that this process is not confined: nothing restricts it",
    };
}

std::optional<std::string> take_error_text(char* errorbuf) {
    if (errorbuf == nullptr) {
        return std::nullopt;
    }
    std::string text = errorbuf;
    sandbox_free_error(errorbuf);
    std::string_view trimmed = text_util::trim(text);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

std::string init_failure_reason(int rc, const std::optional<std::string>& diagnostic) {
    if (diagnostic.has_value()) {
        return "Seatbelt rejected the profile (sandbox_init_with_parameters rc " +
               std::to_string(rc) + "): " + *diagnostic;
    }
    return "Seatbelt rejected the profile (sandbox_init_with_parameters rc " +
           std::to_string(rc) +
           "); libSystem returned no diagnostic in its errorbuf. A Seatbelt profile applies "
           "once per process, so an already confined process cannot be narrowed or widened "
           "by a second call.";
}

} // namespace

sandbox::SandboxAttempt attempt_seatbelt(
    const std::filesystem::path& workspace_root,
    const std::vector<std::filesystem::path>& extra_readonly_paths) {
    std::error_code ec;
    (void)std::filesystem::status(workspace_root, ec);
    if (ec) {
        return sandbox::SandboxAttempt{
            sandbox::SandboxAttemptKind::RuleFailed,
            workspace_root.string(),
            "opening workspace root: " + ec.message(),
        };
    }

    std::string rendered = render_profile(workspace_root, extra_readonly_paths);
    std::string profile = break_profile_for_test_env(std::move(rendered), bad_profile_requested());

    if (profile.find('\0') != std::string::npos) {
        return sandbox::SandboxAttempt{
            sandbox::SandboxAttemptKind::RuleFailed,
            workspace_root.string(),
            "rendering the Seatbelt profile as a C string: interior NUL byte",
        };
    }

    char* errorbuf = nullptr;
    const char* parameters[1] = {nullptr};
    int rc = sandbox_init_with_parameters(profile.c_str(),
                                          SEATBELT_INIT_FLAGS,
                                          parameters,
                                          &errorbuf);
    if (rc != 0) {
        auto diagnostic = take_error_text(errorbuf);
        return sandbox::SandboxAttempt{
            sandbox::SandboxAttemptKind::EnforcementFailed,
            {},
            init_failure_reason(rc, diagnostic),
        };
    }

    if (errorbuf != nullptr) {
        if (auto text = take_error_text(errorbuf); text.has_value()) {
            async::log_debug("sandbox_seatbelt",
                             "Seatbelt: libSystem left an errorbuf on a successful init: " +
                                 *text);
        }
    }

    const auto confined = confinement();
    const auto probes = probe_denials();
    auto attempt = verdict(confined, probes);

    if (attempt.kind == sandbox::SandboxAttemptKind::FullyEnforced) {
        std::size_t unproven = 0;
        for (const auto& probe : probes) {
            if (probe.answer != Probe::AnswerKind::Denied) {
                ++unproven;
            }
        }
        if (unproven == 0) {
            async::log_debug(
                "sandbox_seatbelt",
                "Seatbelt: profile active (" + std::to_string(profile.size()) +
                    " bytes), confinement and the denied paths confirmed by sandbox_check");
        } else {
            async::log_warn(
                "sandbox_seatbelt",
                "Seatbelt: confinement confirmed by sandbox_check, but " +
                    std::to_string(unproven) + " of " + std::to_string(probes.size()) +
                    " probe path(s) gave no usable answer (profile " +
                    std::to_string(profile.size()) + " bytes)");
        }
    } else if (attempt.kind == sandbox::SandboxAttemptKind::PartiallyEnforced) {
        async::log_warn("sandbox_seatbelt", "Seatbelt: " + attempt.reason);
    }

    return attempt;
}

#endif // __APPLE__

} // namespace marmel::harness::sbpl
