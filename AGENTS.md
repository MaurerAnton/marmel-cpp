# AGENTS.md

Working rules for AI agents and contributors in `marmel-cpp` (C++20, CMake + Ninja, AGPL-3.0-only).

## Repository Conventions

- **Language:** All code, comments, logs, commit messages, tests, and documentation must be written in English.
- **License:** Every source and header file carries `// SPDX-License-Identifier: AGPL-3.0-only`. Upstream MIT attribution is preserved in `NOTICE`.
- **Zero stubs:** Every module, tool, transport, sandbox backend, TUI renderer, and `zim-search` engine component must be fully implemented. Do not replace features with stubs or placeholders.
- **CI builds:** All compilation and test runs execute in GitHub Actions CI (`.github/workflows/ci.yml`).
- **Compiler warnings:** Code must compile cleanly under `-Wall -Wextra -Wpedantic` with GCC and Clang.
- **Testing:** Tests must be hermetic (using process-unique temporary directories and the loopback `MockHttpServer`); never touch real user home directories or external network hosts.
