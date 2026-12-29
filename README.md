# marmel-cpp

Complete, zero-stub **C++20** port of [Marmel (`Na1w/marmel`)](https://github.com/Na1w/marmel), including the multi-agent Manager/Specialist orchestration runtime, live steering arbitration, OS sandboxing (Linux Landlock LSM + macOS Seatbelt), durable session persistence, interactive 4-mode TUI + headless raw mode, Model Context Protocol (MCP) client, and the bundled `zim-search` offline ZIM/BM25/MCP/HTTP archive engine.

## Highlights & Upstream Feature Parity

- **Core Configuration & Domain Engine**: Full TOML v1.0 parser (`marmel.toml`), RFC 8259 JSON DOM, PCRE2 Rust-compatible regex engine (`(?i)/(?m)/(?s)` + capture replacement), task ID canonicalizer, 41-entry tool alias resolution, execution plan parser, mission marker extractor (`COMPLETE` / `FAILED` / `BLOCKED` / `REPLAN`), and embedded upstream prompts (`prompts/**/*.md`, verified verbatim in CI).
- **LLM Streaming & Thinking Demuxer**: OpenAI-compatible `/chat/completions` client over `libcurl` + OpenSSL with SSE incremental framing, `<think>`/`<thought>`/`<thinking>`/`<|thought|>` demuxer, reasoning effort, streaming tool-call delta accumulation, malformed tool-call sanitization, TTFT/idle/overall watchdogs, mid-stream retry ban, `content_filter` handling, and non-fatal TLS trust-store diagnostics.
- **Model Context Protocol (MCP)**: Stdio (POSIX `pipe`/`fork`/`execvp` process-group isolated) and Streamable HTTP/SSE transports, strict `server__tool` name policy (built-in tools always take priority), on-demand server lifecycle with idle reaper, server `instructions` injection, and asynchronous background boot.
- **Tool Harness, PTY & OS Sandboxing**:
  - Workspace confinement with symlink resolution & escape rejection.
  - Atomic `write_file` (temp+rename with FNV-1a sharded locks), bounded 256 KiB `read_file` with structured truncation notices, exact & regex `replace_in_file`, `.gitignore`-aware `grep_search` & brace-expanded `glob`.
  - Streaming/turn monitor with XML tool-call rescue, tool-loop repetition detection, and text ngram loop detection.
  - Real POSIX PTY (`openpty`/`fork`), bounded 256 KiB ring buffer, `RLIMIT_FSIZE`, process-group teardown, and deferred zombie reaper.
  - **Linux Landlock LSM** (ABI v1–v5 raw syscalls + `PR_SET_NO_NEW_PRIVS` + fail-closed `Enforce` / `BestEffort` / `Off` modes) and **macOS Seatbelt** (`sandbox_init_with_parameters` + SBPL profile emitter).
- **Multi-Agent Orchestration & Validation**:
  - Per-backend concurrency pools with FIFO ticket queue (`position/of`), internal reserve slots (`Arbitrator`, `NoticeEval`, `Validator`), spillover, and round-robin scheduling.
  - Active/completed worker registry with RAII guards, cooperative `pause_subagent`/`resume_subagent`, conditional stream preemption during live steering arbitration, and bounded worker notice inboxes with TTL and explicit `reply_to_arbitrator` verification.
  - 6 built-in specialist roles (`explorer`, `strategist`, `coder`, `verifier`, `validator`, `researcher`), custom `ARCHETYPES.md`, `skills/*.md` YAML frontmatter, nested `AGENTS.md`/`CLAUDE.md`/`GEMINI.md` discovery, isolated git worktrees (`.worktrees/<task_id>` committing as `"Marmel Coder"`), and validator rejection-revision-approval fix loops.
- **Context Engine & Durable Session Persistence**:
  - BPE-class token counting, tool schema budget charging, 80% rebirth advisory, 90%→70% compaction, bidirectional tool-call pair repair, and forced rebirth checkpoints.
  - Atomic manifest-last session bundles (`workers/<escaped>.json` → `ui.json` → `manager.json` → `manifest.json`), verify-before-parse L0–L9 restore ladder (FNV-1a 64-bit fingerprint, strict unknown-field refusal, pin verification, single corrupt-worker tolerance, 2-pass idempotent N0–N6 normalization), and exit code `3` on refused `--resume`.
- **Interactive TUI & Headless Raw Mode**:
  - Four view modes (`M1 Transcript`, `M2 Plan`, `M3 Workers`, `M4 Split`), narrow/short terminal degradation ladder, focus ring (`Tab`/`Shift+Tab`), multi-line undo/redo composer, Help (`?`/`F1`) & destructive Confirm (`y`/`n`) overlays, slash commands, terminal Unicode math formatter (strictly guarded against shell/currency/code corruption), sticky-error recall (`e`), and headless `TestBackend` verification in CI.
  - Pipe-friendly `--raw` renderer streaming labeled lines (`[assistant]`, `[thinking]`, `[tool]`, `[delegation]`, `[done]`).
- **Bundled `zim-search`**: Native C++20 ZIM v5/v6 binary reader (uncompressed, zlib, LZMA2/XZ, zstd), HTML-to-text extractor, disk-backed Okapi BM25 inverted index & opt-in dense vector store (`ZIM_EMBED_ENDPOINT` OpenAI-compatible HTTP embedder or `--mock-embedder` for offline tests), multi-archive manager, JSON-RPC 2.0 MCP stdio server, and embedded HTTP/1.1 archive web viewer (`zim-search serve`).

## Architecture & Upstream Parity Summary

Ported from upstream `Na1w/marmel` (`f1e8519`, 157 commits) with **zero stubs**, **zero TODOs**, and **21/21 verbatim upstream prompts** (`prompts/**/*.md`, verified via `diff -ru` on every commit):

| Subsystem | Upstream Rust Prod LOC | C++20 Prod LOC | C++/Rust Ratio |
|---|---:|---:|---:|
| `core` (`json`, `toml`, `regex`, `config`, `markers`, `plan_parse`, `types`, `prompts`) | 4,784 | 8,270 | 1.73x |
| `net` (`http`, `sse`, `retry`, TLS trust-store probe) | 248 | 654 | 2.64x |
| `llm` (`ChatClient`, streaming, thinking demuxer, watchdogs, recovery) | 3,357 | 2,262 | 0.67x |
| `mcp` (`stdio` + Streamable HTTP/SSE transports, name policy, idle reaper) | 1,251 | 2,303 | 1.84x |
| `harness` (workspace FS, search, PTY, Landlock LSM, macOS Seatbelt SBPL, monitor) | 7,155 | 7,876 | 1.10x |
| `agents` (6 specialist roles, catalog, JIT `PromptBuilder`, validator fix loops) | 6,383 | 4,354 | 0.68x |
| `manager` (BPE-class `ContextEngine`, compaction, rebirth, turn bounds, plans) | 718 | 2,636 | 3.67x |
| `orchestrator` (concurrency pools, worker registry, preemption, live steering) | 4,466 | 5,991 | 1.34x |
| `session` (atomic bundles, L0–L9 restore ladder, N0–N6 normalization, worker journals) | 5,835 | 6,966 | 1.19x |
| `ui` (4-mode TUI, `TestBackend`, math formatter, `--raw` renderer, session runner) | 18,622 | 14,428 | 0.77x |
| `crates/zim-search` (ZIM v5/v6 reader/writer, BM25, vector index, MCP, HTTP viewer) | 6,618 | 8,749 | 1.32x |
| **Total Production Code** | **59,437** | **64,489** | **1.08x** |

### Test Suite (15 CTest Targets, 97 Test Cases, 6,500+ LOC)

`test_core`, `test_net_llm`, `test_mcp`, `test_harness`, `test_harness_git_seatbelt`, `test_orchestrator_pool`, `test_orchestrator_concurrency`, `test_agents_validation`, `test_validation_and_roles`, `test_manager_session`, `test_session_restore_matrix`, `test_ui_tui`, `test_tui_session_e2e`, `test_cli_e2e`, and `test_zim_search` — exercising hermetic loopback HTTP/SSE mocks, real POSIX subprocesses & PTYs, git worktrees, fail-closed session corruption ladders, headless TUI rendering, and live JSON-RPC 2.0 MCP servers.

## Building from Source

### System Dependencies

- **Ubuntu / Debian**:
  ```bash
  sudo apt-get install -y cmake ninja-build g++ pkg-config \
    libcurl4-openssl-dev libssl-dev libpcre2-dev zlib1g-dev liblzma-dev libzstd-dev python3
  ```
- **macOS (Homebrew)**:
  ```bash
  brew install cmake ninja pkg-config openssl@3 pcre2 zstd xz
  ```

### Configure, Build, and Test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMARMEL_WARNINGS_AS_ERRORS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Usage

```bash
# Interactive TUI
./build/marmel "Inspect the repository and summarize the architecture"

# Headless pipe-friendly mode
./build/marmel --raw "Explain src/config.cpp"

# Resume / Fresh session control
./build/marmel --resume
./build/marmel --fresh

# Offline ZIM archive indexing, search, MCP server, and web viewer
./build/crates/zim-search/zim-search --help
```

## Continuous Integration

GitHub Actions (`.github/workflows/ci.yml`) continuously builds and verifies every commit across:

1. **Linux GCC** (`RelWithDebInfo`, `-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wformat=2 -Werror` + 15/15 `ctest` suites + CLI smoke tests).
2. **Linux Clang Release** (`Release -O3`, `-Werror` + 15/15 `ctest` suites + CLI smoke tests).
3. **Linux Clang + ASan/UBSan** (`Debug`, AddressSanitizer & UndefinedBehaviorSanitizer across all 15/15 `ctest` suites).
4. **No-trust-store guard (Linux)** (verifies actionable non-fatal TLS trust-store diagnostics when system CA roots are unavailable).
5. **LOC Parity & Repository Audit** (verifies English-only sources, verbatim prompt parity with `Na1w/marmel`, and subsystem-by-subsystem LOC parity via `scripts/parity.sh`).

An on-demand **macOS Clang (Seatbelt + Build & Test)** workflow is also provided in `.github/workflows/macos.yml` (`workflow_dispatch`, `macos-latest`).

## License

This project is licensed under the **GNU Affero General Public License v3.0 only (`AGPL-3.0-only`)**. See [LICENSE](LICENSE) for the full license text and [NOTICE](NOTICE) for upstream MIT copyright attribution (`Copyright (c) 2026 Fredrik Andersson`).
