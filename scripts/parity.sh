#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Honest subsystem-by-subsystem LOC and test parity report against upstream Na1w/marmel HEAD.
#
# Usage: bash scripts/parity.sh <upstream-clone-dir> [cpp-repo-dir]
set -euo pipefail

UP="${1:-upstream}"
CPP="${2:-.}"

python3 - "$UP" "$CPP" <<'PYEOF'
import pathlib, re, subprocess, sys

up = pathlib.Path(sys.argv[1]).resolve()
cpp = pathlib.Path(sys.argv[2]).resolve()

def git_info(repo):
    try:
        sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "--short", "HEAD"], text=True).strip()
        cnt = subprocess.check_output(["git", "-C", str(repo), "rev-list", "--count", "HEAD"], text=True).strip()
        return sha, cnt
    except Exception:
        return "unknown", "0"

up_sha, up_cnt = git_info(up)
cpp_sha, _ = git_info(cpp)

def classify_rust(rel: str):
    if rel.startswith("crates/zim-search/"):
        return "zim-search"
    if rel.startswith("tests/"):
        return "integration-tests"
    parts = pathlib.Path(rel).parts
    if len(parts) >= 2 and parts[0] == "src":
        if len(parts) == 2 or parts[1] == "types":
            return "core"
        return parts[1]
    return "other"

def classify_cpp(rel: str):
    if rel.startswith("crates/zim-search/"):
        return "zim-search"
    if rel.startswith("tests/"):
        return "tests"
    if rel.startswith("apps/"):
        return "core"
    parts = pathlib.Path(rel).parts
    if len(parts) >= 2 and parts[0] == "src":
        if len(parts) == 2 or parts[1] == "types":
            return "core"
        return parts[1]
    if len(parts) >= 3 and parts[0] == "include" and parts[1] == "marmel":
        if len(parts) == 3:
            return "core"
        return parts[2]
    return "other"

rust_prod = {}
rust_test = {}
for p in sorted(up.rglob("*.rs")):
    if "target" in p.parts:
        continue
    rel = p.relative_to(up).as_posix()
    lines = p.read_text(errors="ignore").splitlines()
    n = len(lines)
    grp = classify_rust(rel)
    if rel.startswith("tests/") or p.name.endswith("_tests.rs") or p.name in ("tests.rs", "tests_new_ui.rs", "test_scratch.rs"):
        rust_test[grp] = rust_test.get(grp, 0) + n
    else:
        idx = next((i for i, l in enumerate(lines) if re.match(r"^\s*#\[cfg\(test\)\]", l)), None)
        if idx is not None:
            rust_prod[grp] = rust_prod.get(grp, 0) + idx
            rust_test[grp] = rust_test.get(grp, 0) + (n - idx)
        else:
            rust_prod[grp] = rust_prod.get(grp, 0) + n

cpp_prod = {}
cpp_test = {}
cpp_exts = {".cpp", ".cc", ".cxx", ".hpp", ".h"}
for p in sorted(cpp.rglob("*")):
    if not p.is_file() or p.suffix not in cpp_exts:
        continue
    if any(part in ("build", ".git", "generated", "commits") for part in p.parts):
        continue
    rel = p.relative_to(cpp).as_posix()
    n = len(p.read_text(errors="ignore").splitlines())
    grp = classify_cpp(rel)
    if rel.startswith("tests/") or "/tests/" in rel or p.name.startswith("test_"):
        cpp_test[grp] = cpp_test.get(grp, 0) + n
    else:
        cpp_prod[grp] = cpp_prod.get(grp, 0) + n

subsystems = [
    "core", "net", "llm", "mcp", "harness", "agents",
    "manager", "orchestrator", "session", "ui", "zim-search"
]

print("# LOC Parity Report (marmel-cpp vs upstream Na1w/marmel)\n")
print(f"- Upstream HEAD: `{up_sha}` ({up_cnt} commits)")
print(f"- C++20 HEAD: `{cpp_sha}`")
print()
print("## Production Code by Subsystem\n")
print("| Subsystem | Upstream Rust Prod LOC | C++20 Prod LOC | C++/Rust Ratio |")
print("|---|---:|---:|---:|")

tot_rp = 0
tot_cp = 0
for s in subsystems:
    rp = rust_prod.get(s, 0)
    cp = cpp_prod.get(s, 0)
    tot_rp += rp
    tot_cp += cp
    ratio = f"{cp / rp:.2f}" if rp > 0 else "n/a"
    print(f"| `{s}` | {rp} | {cp} | {ratio} |")

tot_ratio = f"{tot_cp / tot_rp:.2f}" if tot_rp > 0 else "n/a"
print(f"| **Total Production** | **{tot_rp}** | **{tot_cp}** | **{tot_ratio}** |")
print()

tot_rt = sum(rust_test.values())
tot_ct = sum(cpp_test.values())
test_ratio = f"{tot_ct / tot_rt:.2f}" if tot_rt > 0 else "n/a"
tot_r_all = tot_rp + tot_rt
tot_c_all = tot_cp + tot_ct
all_ratio = f"{tot_c_all / tot_r_all:.2f}" if tot_r_all > 0 else "n/a"

print("## Summary (Production + Tests)\n")
print("| Category | Upstream Rust LOC | C++20 LOC | C++/Rust Ratio |")
print("|---|---:|---:|---:|")
print(f"| Production (`src` + `include` + `apps` + `zim-search`) | {tot_rp} | {tot_cp} | {tot_ratio} |")
print(f"| Tests (unit + integration) | {tot_rt} | {tot_ct} | {test_ratio} |")
print(f"| **Grand Total** | **{tot_r_all}** | **{tot_c_all}** | **{all_ratio}** |")
PYEOF
