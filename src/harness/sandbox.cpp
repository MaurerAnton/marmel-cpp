// SPDX-License-Identifier: AGPL-3.0-only
// Platform-neutral sandbox policy allow-list, fail-closed enforcement contract,
// Linux Landlock LSM syscall backend (v1-v5), macOS Seatbelt dispatch, and
// child re-entry protocol.
// Rust origin: src/harness/sandbox.rs.

#include "marmel/harness/sandbox.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "marmel/async_util.hpp"
#include "marmel/config.hpp"
#include "marmel/harness/sbpl.hpp"
#include "marmel/text_util.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#if defined(__has_include)
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#define MARMEL_HAVE_LINUX_LANDLOCK_H 1
#endif
#endif
#endif

namespace marmel::harness::sandbox {

namespace {

inline constexpr std::string_view SANDBOX_EXTRA_RO_PATHS_SEP = ":";

inline constexpr std::array<std::string_view, 13> BUILTIN_READONLY_PATHS = {
    "/usr",
    "/bin",
    "/lib",
    "/lib64",
    "/opt",
    "/etc",
    "/dev",
    "/proc",
    "/sys",
    "/run",
    "/var",
    "/nix/store",
    "/gnu/store",
};

inline constexpr std::array<std::string_view, 8> BUILTIN_READWRITE_DEVICES = {
    "/dev/null",
    "/dev/zero",
    "/dev/full",
    "/dev/tty",
    "/dev/urandom",
    "/dev/random",
    "/dev/pts",
    "/dev/shm",
};

std::optional<std::filesystem::path> env_path_opt(const char* name) {
    const char* raw = std::getenv(name);
    if (!raw || *raw == '\0') {
        return std::nullopt;
    }
    return std::filesystem::path(raw);
}

PolicyPath optional_policy_path(std::string_view path, Grant grant) {
    return PolicyPath{std::filesystem::path(std::string(path)), grant, false};
}

std::pair<std::vector<std::string>, std::vector<std::pair<std::string, ExtraPathSkip>>>
extra_readonly_rule_paths(const std::vector<std::string>& extras) {
    std::set<std::string_view> builtin(BUILTIN_READONLY_PATHS.begin(), BUILTIN_READONLY_PATHS.end());
    std::set<std::string> granted;
    std::vector<std::pair<std::string, ExtraPathSkip>> skipped;

    for (const auto& raw : extras) {
        std::string_view trimmed = text_util::trim(raw);
        if (trimmed.empty()) {
            continue;
        }
        std::string entry(trimmed);
        std::filesystem::path p(entry);

        std::optional<ExtraPathSkip> reason;
        if (!p.is_absolute()) {
            reason = ExtraPathSkip::NotAbsolute;
        } else if (builtin.count(trimmed) > 0) {
            reason = ExtraPathSkip::Duplicate;
        } else {
            std::error_code ec;
            if (!std::filesystem::exists(p, ec) || ec) {
                reason = ExtraPathSkip::Missing;
            }
        }

        if (reason.has_value()) {
            skipped.emplace_back(std::move(entry), *reason);
            continue;
        }
        auto [it, inserted] = granted.insert(entry);
        if (!inserted) {
            skipped.emplace_back(std::move(entry), ExtraPathSkip::Duplicate);
        }
    }

    return {std::vector<std::string>(granted.begin(), granted.end()), std::move(skipped)};
}

std::optional<std::filesystem::path> current_exe_resolved() {
#ifdef __linux__
    std::vector<char> buf(4096);
    ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
    if (n <= 0) {
        return std::nullopt;
    }
    buf[static_cast<std::size_t>(n)] = '\0';
    std::filesystem::path exe(buf.data());
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(exe, ec);
    return ec ? exe : canon;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        return std::nullopt;
    }
    std::vector<char> buf(size + 1, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) {
        return std::nullopt;
    }
    std::filesystem::path exe(buf.data());
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(exe, ec);
    return ec ? exe : canon;
#else
    return std::nullopt;
#endif
}

#ifdef __linux__

// Linux Landlock ABI v1-v5 raw syscall definitions with safe header fallbacks.
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_add_rule
#define SYS_landlock_add_rule 445
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif

inline constexpr std::uint32_t LL_CREATE_RULESET_VERSION = 1U << 0;
inline constexpr std::uint32_t LL_RULE_PATH_BENEATH = 1U;

inline constexpr std::uint64_t LL_FS_EXECUTE     = 1ULL << 0;
inline constexpr std::uint64_t LL_FS_WRITE_FILE  = 1ULL << 1;
inline constexpr std::uint64_t LL_FS_READ_FILE   = 1ULL << 2;
inline constexpr std::uint64_t LL_FS_READ_DIR    = 1ULL << 3;
inline constexpr std::uint64_t LL_FS_REMOVE_DIR  = 1ULL << 4;
inline constexpr std::uint64_t LL_FS_REMOVE_FILE = 1ULL << 5;
inline constexpr std::uint64_t LL_FS_MAKE_CHAR   = 1ULL << 6;
inline constexpr std::uint64_t LL_FS_MAKE_DIR    = 1ULL << 7;
inline constexpr std::uint64_t LL_FS_MAKE_REG    = 1ULL << 8;
inline constexpr std::uint64_t LL_FS_MAKE_SOCK   = 1ULL << 9;
inline constexpr std::uint64_t LL_FS_MAKE_FIFO   = 1ULL << 10;
inline constexpr std::uint64_t LL_FS_MAKE_BLOCK  = 1ULL << 11;
inline constexpr std::uint64_t LL_FS_MAKE_SYM    = 1ULL << 12;
inline constexpr std::uint64_t LL_FS_REFER       = 1ULL << 13; // ABI v2
inline constexpr std::uint64_t LL_FS_TRUNCATE    = 1ULL << 14; // ABI v3
inline constexpr std::uint64_t LL_FS_IOCTL_DEV   = 1ULL << 15; // ABI v5

inline constexpr std::uint64_t LL_FS_ABI_V1_ALL =
    LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE | LL_FS_READ_DIR |
    LL_FS_REMOVE_DIR | LL_FS_REMOVE_FILE | LL_FS_MAKE_CHAR | LL_FS_MAKE_DIR |
    LL_FS_MAKE_REG | LL_FS_MAKE_SOCK | LL_FS_MAKE_FIFO | LL_FS_MAKE_BLOCK |
    LL_FS_MAKE_SYM;

inline constexpr std::uint64_t LL_FS_READ_ONLY =
    LL_FS_EXECUTE | LL_FS_READ_FILE | LL_FS_READ_DIR;

// Rights that are valid on non-directory file descriptors (regular files, devices, etc.).
inline constexpr std::uint64_t LL_FS_FILE_ONLY_MASK =
    LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE | LL_FS_TRUNCATE | LL_FS_IOCTL_DEV;

struct LandlockRulesetAttr {
    std::uint64_t handled_access_fs = 0;
};

struct __attribute__((packed)) LandlockPathBeneathAttr {
    std::uint64_t allowed_access = 0;
    std::int32_t parent_fd = -1;
};

std::uint64_t landlock_all_for_abi(int abi) noexcept {
    std::uint64_t mask = LL_FS_ABI_V1_ALL;
    if (abi >= 2) {
        mask |= LL_FS_REFER;
    }
    if (abi >= 3) {
        mask |= LL_FS_TRUNCATE;
    }
    if (abi >= 5) {
        mask |= LL_FS_IOCTL_DEV;
    }
    return mask;
}

std::string errno_string(int err) {
    return std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ")";
}

struct ScopedFd {
    int fd = -1;
    ScopedFd() = default;
    explicit ScopedFd(int f) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
    ScopedFd& operator=(ScopedFd&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = std::exchange(o.fd, -1);
        }
        return *this;
    }
};

SandboxAttempt attempt_landlock(const std::filesystem::path& workspace_root,
                                const std::vector<std::string>& extra_readonly_paths) {
    long abi_ret = ::syscall(SYS_landlock_create_ruleset,
                             nullptr,
                             static_cast<std::size_t>(0),
                             LL_CREATE_RULESET_VERSION);
    if (abi_ret < 0) {
        int err = errno;
        return SandboxAttempt{
            SandboxAttemptKind::Unavailable,
            {},
            "creating Landlock ruleset (ABI query): " + errno_string(err),
        };
    }

    const int kernel_abi = static_cast<int>(abi_ret);
    if (kernel_abi < 1) {
        return SandboxAttempt{
            SandboxAttemptKind::NotEnforced,
            {},
            "kernel reported Landlock ABI version 0",
        };
    }

    const int effective_abi = kernel_abi > 5 ? 5 : kernel_abi;
    const std::uint64_t all_access = landlock_all_for_abi(effective_abi);
    const std::uint64_t read_access = LL_FS_READ_ONLY;

    LandlockRulesetAttr attr{};
    attr.handled_access_fs = all_access;

    long ruleset_ret = ::syscall(SYS_landlock_create_ruleset,
                                 &attr,
                                 sizeof(attr),
                                 static_cast<std::uint32_t>(0));
    if (ruleset_ret < 0) {
        int err = errno;
        return SandboxAttempt{
            SandboxAttemptKind::Unavailable,
            {},
            "creating Landlock ruleset: " + errno_string(err),
        };
    }
    ScopedFd ruleset_fd(static_cast<int>(ruleset_ret));

    for (const auto& entry : policy_paths(workspace_root, extra_readonly_paths)) {
        const std::string path_str = entry.path.string();
        int raw_fd = ::open(path_str.c_str(), O_PATH | O_CLOEXEC);
        if (raw_fd < 0) {
            int err = errno;
            if (entry.required) {
                return SandboxAttempt{
                    SandboxAttemptKind::RuleFailed,
                    path_str,
                    "opening workspace root: " + errno_string(err),
                };
            }
            // Optional allow-list entries absent on this host widen nothing.
            continue;
        }
        ScopedFd fd(raw_fd);

        struct stat st{};
        bool is_dir = true;
        if (::fstat(fd.fd, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
        }

        std::uint64_t access = (entry.grant == Grant::ReadWrite) ? all_access : read_access;
        if (!is_dir) {
            access &= LL_FS_FILE_ONLY_MASK;
        }
        if (access == 0) {
            continue;
        }

        LandlockPathBeneathAttr rule{};
        rule.allowed_access = access;
        rule.parent_fd = fd.fd;

        if (::syscall(SYS_landlock_add_rule,
                      ruleset_fd.fd,
                      LL_RULE_PATH_BENEATH,
                      &rule,
                      static_cast<std::uint32_t>(0)) < 0) {
            int err = errno;
            return SandboxAttempt{
                SandboxAttemptKind::RuleFailed,
                path_str,
                "adding Landlock rule: " + errno_string(err),
            };
        }
    }

    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
        int err = errno;
        return SandboxAttempt{
            SandboxAttemptKind::EnforcementFailed,
            {},
            "prctl(PR_SET_NO_NEW_PRIVS): " + errno_string(err),
        };
    }

    if (::syscall(SYS_landlock_restrict_self, ruleset_fd.fd, static_cast<std::uint32_t>(0)) < 0) {
        int err = errno;
        return SandboxAttempt{
            SandboxAttemptKind::EnforcementFailed,
            {},
            "landlock_restrict_self: " + errno_string(err),
        };
    }

    if (effective_abi >= 5) {
        return SandboxAttempt{SandboxAttemptKind::FullyEnforced, {}, {}};
    }
    return SandboxAttempt{
        SandboxAttemptKind::PartiallyEnforced,
        {},
        "the running kernel enforces only part of the requested Landlock ABI (ABI v" +
            std::to_string(effective_abi) + " < v5)",
    };
}

#endif // __linux__

SandboxAttempt attempt_backend(const std::filesystem::path& workspace_root,
                               const std::vector<std::string>& extra_readonly_paths) {
#ifdef __linux__
    return attempt_landlock(workspace_root, extra_readonly_paths);
#elif defined(__APPLE__)
    std::vector<std::filesystem::path> extra_paths;
    extra_paths.reserve(extra_readonly_paths.size());
    for (const auto& p : extra_readonly_paths) {
        extra_paths.emplace_back(p);
    }
    return sbpl::attempt_seatbelt(workspace_root, extra_paths);
#else
    (void)workspace_root;
    (void)extra_readonly_paths;
    return SandboxAttempt{
        SandboxAttemptKind::Unavailable,
        {},
        "this platform has no Landlock or Seatbelt sandbox support",
    };
#endif
}

ReentryAction refuse(std::string reason) {
    return ReentryAction{
        ReentryActionKind::Refuse,
        std::move(reason),
        SANDBOX_REFUSE_EXIT_CODE,
    };
}

} // namespace

std::string_view SandboxError::kind_str() const noexcept {
    switch (kind) {
        case SandboxErrorKind::Unavailable: return "unavailable";
        case SandboxErrorKind::RuleSetup:   return "rule-setup";
        case SandboxErrorKind::Enforcement: return "enforcement";
    }
    return "unavailable";
}

std::string SandboxError::message() const {
    switch (kind) {
        case SandboxErrorKind::Unavailable:
            return "no sandbox backend is available here: " + reason;
        case SandboxErrorKind::RuleSetup:
            return "sandbox policy could not be built for " + path + ": " + reason;
        case SandboxErrorKind::Enforcement:
            return "sandbox enforcement failed, this process is NOT restricted: " + reason;
    }
    return reason;
}

std::string_view extra_path_skip_reason(ExtraPathSkip skip) noexcept {
    switch (skip) {
        case ExtraPathSkip::NotAbsolute: return "not absolute";
        case ExtraPathSkip::Duplicate:   return "already covered by the built-in allow-list";
        case ExtraPathSkip::Missing:     return "does not exist";
    }
    return "invalid";
}

std::string extra_path_skip_note(std::string_view path, ExtraPathSkip skip) {
    return "warning: ignoring sandbox_extra_readonly_paths entry \"" + std::string(path) +
           "\": " + std::string(extra_path_skip_reason(skip));
}

bool backend_supports_current_platform() noexcept {
#if defined(__linux__) || defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

std::optional<SandboxError> sandbox_outcome(const SandboxAttempt& attempt) {
    switch (attempt.kind) {
        case SandboxAttemptKind::FullyEnforced:
        case SandboxAttemptKind::PartiallyEnforced:
            return std::nullopt;
        case SandboxAttemptKind::NotEnforced:
            return SandboxError{
                SandboxErrorKind::Unavailable,
                {},
                "the kernel accepted the ruleset but reports that nothing is enforced",
            };
        case SandboxAttemptKind::Unavailable:
            return SandboxError{
                SandboxErrorKind::Unavailable,
                {},
                attempt.reason,
            };
        case SandboxAttemptKind::RuleFailed:
            return SandboxError{
                SandboxErrorKind::RuleSetup,
                attempt.path,
                attempt.reason,
            };
        case SandboxAttemptKind::EnforcementFailed:
            return SandboxError{
                SandboxErrorKind::Enforcement,
                {},
                attempt.reason,
            };
    }
    return SandboxError{SandboxErrorKind::Unavailable, {}, "unknown sandbox attempt state"};
}

pty::OptOut opt_out_from_env() {
    const char* raw = std::getenv(std::string(pty::SANDBOX_OPTOUT_ENV).c_str());
    if (!raw) {
        return opt_out_from_value(std::nullopt);
    }
    return opt_out_from_value(std::string_view(raw));
}

pty::OptOut opt_out_from_value(std::optional<std::string_view> raw) {
    if (raw.has_value() && pty::is_optout_value(*raw)) {
        return pty::OptOut::make_explicit(std::string(pty::SANDBOX_OPTOUT_ENV) + "=" +
                                          std::string(*raw));
    }
    return pty::OptOut::none();
}

std::vector<std::string> extra_readonly_paths_from_env() {
    const char* raw = std::getenv(std::string(SANDBOX_EXTRA_RO_PATHS_ENV).c_str());
    if (!raw) {
        return {};
    }
    return extra_readonly_paths_from_value(std::string_view(raw));
}

std::vector<std::string> extra_readonly_paths_from_value(std::optional<std::string_view> raw) {
    std::vector<std::string> result;
    if (!raw.has_value()) {
        return result;
    }
    std::string_view sv = *raw;
    std::size_t start = 0;
    while (start <= sv.size()) {
        std::size_t sep = sv.find(SANDBOX_EXTRA_RO_PATHS_SEP, start);
        std::string_view part = (sep == std::string_view::npos)
                                    ? sv.substr(start)
                                    : sv.substr(start, sep - start);
        std::string_view trimmed = text_util::trim(part);
        if (!trimmed.empty()) {
            result.emplace_back(trimmed);
        }
        if (sep == std::string_view::npos) {
            break;
        }
        start = sep + SANDBOX_EXTRA_RO_PATHS_SEP.size();
    }
    return result;
}

std::optional<std::string> extra_readonly_paths_to_env(const std::vector<std::string>& paths) {
    std::string joined;
    for (const auto& p : paths) {
        std::string_view trimmed = text_util::trim(p);
        if (trimmed.empty()) {
            continue;
        }
        if (!joined.empty()) {
            joined.append(SANDBOX_EXTRA_RO_PATHS_SEP);
        }
        joined.append(trimmed);
    }
    if (joined.empty()) {
        return std::nullopt;
    }
    return joined;
}

std::vector<PolicyPath> policy_paths(const std::filesystem::path& workspace_root,
                                     const std::vector<std::string>& extra_readonly_paths) {
    return policy_paths_with_env(workspace_root,
                                 extra_readonly_paths,
                                 env_path_opt("HOME"),
                                 env_path_opt("CARGO_HOME"),
                                 env_path_opt("RUSTUP_HOME"));
}

std::vector<PolicyPath> policy_paths_with_env(
    const std::filesystem::path& workspace_root,
    const std::vector<std::string>& extra_readonly_paths,
    const std::optional<std::filesystem::path>& home,
    const std::optional<std::filesystem::path>& cargo_home,
    const std::optional<std::filesystem::path>& rustup_home) {
    std::vector<PolicyPath> paths;
    paths.reserve(32 + extra_readonly_paths.size());

    // 1. Workspace root (ReadWrite, required).
    paths.push_back(PolicyPath{workspace_root, Grant::ReadWrite, true});

    // 2. Temporary directories (ReadWrite).
    paths.push_back(optional_policy_path("/tmp", Grant::ReadWrite));
    paths.push_back(optional_policy_path("/var/tmp", Grant::ReadWrite));

    // 3. User build caches and toolchains under HOME.
    if (home.has_value()) {
        for (std::string_view dir_name : {".cargo", ".cache", ".npm"}) {
            paths.push_back(PolicyPath{*home / std::string(dir_name), Grant::ReadWrite, false});
        }
        for (std::string_view entry : {".rustup", ".config", ".local", ".gitconfig"}) {
            paths.push_back(PolicyPath{*home / std::string(entry), Grant::ReadOnly, false});
        }
    }

    // Custom CARGO_HOME / RUSTUP_HOME if set.
    if (cargo_home.has_value()) {
        paths.push_back(PolicyPath{*cargo_home, Grant::ReadWrite, false});
    }
    if (rustup_home.has_value()) {
        paths.push_back(PolicyPath{*rustup_home, Grant::ReadOnly, false});
    }

    // 4. Essential device nodes (ReadWrite).
    for (std::string_view dev : BUILTIN_READWRITE_DEVICES) {
        paths.push_back(optional_policy_path(dev, Grant::ReadWrite));
    }

    // 5. Built-in read-only system toolchains, runtime dirs, and package stores.
    for (std::string_view ro : BUILTIN_READONLY_PATHS) {
        paths.push_back(optional_policy_path(ro, Grant::ReadOnly));
    }

    // 6. Operator-configured extra read-only paths.
    for (const auto& extra : extra_readonly_paths) {
        paths.push_back(PolicyPath{std::filesystem::path(extra), Grant::ReadOnly, false});
    }

    return paths;
}

std::optional<SandboxError> apply_sandbox(const std::filesystem::path& workspace_root) {
    return apply_sandbox_with_extra_readonly_paths(workspace_root, extra_readonly_paths_from_env());
}

std::optional<SandboxError> apply_sandbox_with_extra_readonly_paths(
    const std::filesystem::path& workspace_root,
    const std::vector<std::string>& extra_readonly_paths) {
    auto [granted, skipped] = extra_readonly_rule_paths(extra_readonly_paths);
    for (const auto& [path, skip] : skipped) {
        std::cerr << extra_path_skip_note(path, skip) << '\n';
    }
    if (!granted.empty()) {
        async::log_debug("sandbox",
                         "sandbox: extending the read-only allow-list with " +
                             std::to_string(granted.size()) + " operator-configured path(s)");
    }

    SandboxAttempt attempt = attempt_backend(workspace_root, granted);
    auto outcome = sandbox_outcome(attempt);

    if (!outcome.has_value()) {
        if (attempt.kind == SandboxAttemptKind::PartiallyEnforced) {
            async::log_warn("sandbox",
                            "the sandbox backend active here is only PARTIALLY enforced for " +
                                workspace_root.string() + ": " + attempt.reason);
        } else {
            async::log_debug("sandbox",
                             "sandbox established for " + workspace_root.string() +
                                 " by the backend this host selected");
        }
    } else {
        async::log_error("sandbox",
                         "sandbox NOT established (kind=" + std::string(outcome->kind_str()) +
                             ", workspace_root=" + workspace_root.string() + "): " +
                             outcome->message());
    }

    return outcome;
}

ReentryAction reentry_action(const pty::SandboxDecision& decision, const Enforcement& enforcement) {
    // 1. Explicit opt-out: allowed only when decision and enforcement agree on the setting.
    if (decision.kind == pty::SandboxDecisionKind::Skip &&
        decision.skip.has_value() &&
        decision.skip->kind == pty::SandboxSkipKind::OptOut &&
        enforcement.kind == EnforcementKind::Skipped &&
        decision.skip->setting == enforcement.setting) {
        return ReentryAction{ReentryActionKind::Exec, {}, 0};
    }

    // 2. Enforcement required and established.
    if (decision.kind == pty::SandboxDecisionKind::Apply &&
        enforcement.kind == EnforcementKind::Established) {
        return ReentryAction{ReentryActionKind::Exec, {}, 0};
    }

    // 3. Fail closed for every other combination.
    if (enforcement.kind == EnforcementKind::Failed) {
        return refuse(enforcement.reason);
    }

    if (decision.kind == pty::SandboxDecisionKind::Apply) {
        std::string kind_desc =
            (enforcement.kind == EnforcementKind::Skipped)
                ? ("Skipped(" + enforcement.setting + ")")
                : "NotEstablished";
        return refuse(
            "the sandbox decision requires enforcement, but enforcement did not establish it (" +
            kind_desc + ")");
    }

    if (decision.kind == pty::SandboxDecisionKind::Skip) {
        std::string label = decision.skip.has_value() ? decision.skip->label() : "unknown";
        return refuse("sandbox re-entry was requested, but this host has no sandbox backend (" +
                      label + ")");
    }

    return refuse(
        "sandbox re-entry needs a resolved executable path; refusing to run the command unsandboxed");
}

std::string refusal_message(std::string_view reason) {
    return "error: refusing to run the command: " + std::string(reason) +
           ". The sandbox is enabled by default on every platform that has a backend; set " +
           std::string(pty::SANDBOX_OPTOUT_ENV) + "=1 to run it unsandboxed.";
}

std::string optout_warning(std::string_view setting) {
    return "warning: sandbox DISABLED by " + std::string(setting) +
           ": this command runs WITHOUT the sandbox backend this platform would otherwise use "
           "(Landlock on Linux, Seatbelt on macOS).";
}

int run_sandbox_reentry(const std::filesystem::path& workspace_root,
                        const std::string& shell_command) {
    pty::SandboxInputs inputs;
    inputs.backend_supported = backend_supports_current_platform();
    inputs.test_harness_exe = false;
    inputs.resolved_exe = current_exe_resolved();
    inputs.opt_out = opt_out_from_env();

    const pty::SandboxDecision decision = pty::should_apply_sandbox(inputs);

    Enforcement enforcement;
    if (decision.kind == pty::SandboxDecisionKind::Skip &&
        decision.skip.has_value() &&
        decision.skip->kind == pty::SandboxSkipKind::OptOut) {
        std::cerr << optout_warning(decision.skip->setting) << '\n';
        enforcement = Enforcement::skipped(decision.skip->setting);
    } else if (decision.kind == pty::SandboxDecisionKind::Apply) {
        auto err = apply_sandbox(workspace_root);
        if (!err.has_value()) {
            enforcement = Enforcement::established();
        } else {
            enforcement = Enforcement::failed(err->message());
        }
    } else {
        std::string reason = decision.skip.has_value()
                                 ? decision.skip->label()
                                 : "executable path could not be resolved";
        enforcement = Enforcement::failed(reason);
    }

    const ReentryAction action = reentry_action(decision, enforcement);
    if (action.kind == ReentryActionKind::Refuse) {
        std::cerr << refusal_message(action.reason) << '\n';
        return action.exit_code;
    }

#ifndef _WIN32
    if (!workspace_root.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(workspace_root, ec)) {
            if (::chdir(workspace_root.c_str()) != 0) {
                // Best-effort chdir in confined child before exec.
            }
        }
    }
    ::execl("/bin/sh", "sh", "-c", shell_command.c_str(), static_cast<char*>(nullptr));
    int err = errno;
    std::cerr << "error: failed to exec /bin/sh: " << std::strerror(err) << '\n';
    return 127;
#else
    (void)shell_command;
    std::cerr << refusal_message("sandbox re-entry is not supported on Windows") << '\n';
    return SANDBOX_REFUSE_EXIT_CODE;
#endif
}

} // namespace marmel::harness::sandbox
