#!/usr/bin/env bash
# Hard gate: verify hapsim runtime/build code contains zero DevEco Studio,
# OpenHarmony SDK, Huawei SDK, or proprietary jsMockHmos.abc dependencies.
#
# Usage:
#   ./scripts/check-no-deveco.sh                   # scan all runtime/build dirs
#   ./scripts/check-no-deveco.sh host native/window hapsim
#   ./scripts/check-no-deveco.sh --strict          # also check comment lines
set -euo pipefail

SRC="${BASH_SOURCE[0]}"
while [[ -L "$SRC" ]]; do
  LINK="$(readlink "$SRC")"
  if [[ "$LINK" == /* ]]; then SRC="$LINK"; else SRC="${SRC%/*}/$LINK"; fi
done
SCRIPT_DIR="$(cd -- "${SRC%/*}" && pwd -P)"
ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd -P)"

STRICT=0
TARGETS=()
for arg in "$@"; do
  if [[ "$arg" == "--strict" ]]; then
    STRICT=1
  else
    TARGETS+=("$arg")
  fi
done

if [[ ${#TARGETS[@]} -eq 0 ]]; then
  for d in host native runtime polyfills linux prototypes go rust hapsim; do
    if [[ -e "$ROOT/$d" ]]; then
      TARGETS+=("$d")
    fi
  done
fi

exec python3 - "$ROOT" "$STRICT" "${TARGETS[@]}" <<'PY'
import os
import re
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
strict = sys.argv[2] == "1"
targets = sys.argv[3:]

# Forbidden patterns (runtime/build hard gate per docs/STANDALONE_NO_DEVECO_PLAN.md)
FORBIDDEN_PATTERNS = [
    ("DevEco-Studio", re.compile(r"DevEco-Studio", re.IGNORECASE)),
    ("OpenHarmony/Sdk", re.compile(r"OpenHarmony/Sdk", re.IGNORECASE)),
    ("Huawei/Sdk", re.compile(r"Huawei/Sdk", re.IGNORECASE)),
    ("jsMockHmos.abc", re.compile(r"jsMockHmos\.abc", re.IGNORECASE)),
    ("hms/previewer", re.compile(r"hms/previewer", re.IGNORECASE)),
]

SKIP_DIRS = {
    ".git",
    "work",
    "__pycache__",
    "build",
    "target",
    "bin",
    "node_modules",
    ".pytest_cache",
    "docs",
    "diagnostics",
}

CODE_EXTS = {
    ".py", ".c", ".h", ".m", ".mm", ".cpp", ".cc", ".cxx", ".hpp",
    ".go", ".rs", ".toml",
    ".sh", ".bash", ".zsh", ".js", ".mjs", ".cjs", ".ts", ".ets",
    ".json", ".mk", ".cmake", ".gn", ".gni", ".patch",
}
CODE_NAMES = {
    "Makefile", "GNUmakefile", "CMakeLists.txt", "Dockerfile", "hapsim",
    "go.mod", "Cargo.toml",
}

def is_code_file(p: Path) -> bool:
    if p.name == "check-no-deveco.sh":
        return False
    if p.name in CODE_NAMES or p.name.startswith("Dockerfile."):
        return True
    return p.suffix.lower() in CODE_EXTS

def is_comment_line(line: str, ext: str) -> bool:
    s = line.lstrip()
    if not s:
        return True
    if ext in (".py", ".sh", ".bash", ".zsh", ".mk", ".cmake", ".gn", ".gni", ".toml", "") or ext == ".dockerfile":
        if s.startswith("#"):
            return True
    if ext in (".c", ".h", ".m", ".mm", ".cpp", ".cc", ".cxx", ".hpp", ".go", ".rs", ".js", ".mjs", ".cjs", ".ts", ".ets"):
        if s.startswith("//") or s.startswith("/*") or s.startswith("*"):
            return True
    return False

files_checked = 0
violations = []

def scan_file(p: Path) -> None:
    global files_checked
    files_checked += 1
    try:
        raw = p.read_bytes()
    except OSError:
        return
    if b"\x00" in raw[:4096]:
        return
    text = raw.decode("utf-8", errors="replace")
    ext = p.suffix.lower()
    if p.name.startswith("Dockerfile"):
        ext = ".dockerfile"
    rel = p.relative_to(root)
    for lineno, line in enumerate(text.splitlines(), 1):
        if not strict and is_comment_line(line, ext):
            continue
        # Allow explicit negative assertions in verification scripts/tests
        # that check a mock/runtime config does NOT contain jsMockHmos
        if not strict and "jsMockHmos" in line and ("not in" in line or 'in raw_mock' in line or "FORBIDDEN" in line):
            continue
        for label, pat in FORBIDDEN_PATTERNS:
            if pat.search(line):
                violations.append((str(rel), lineno, label, line.strip()[:160]))
                break

for t in targets:
    tp = (root / t).resolve()
    if not tp.exists():
        continue
    if tp.is_file():
        if is_code_file(tp):
            scan_file(tp)
        continue
    for dirpath, dirnames, filenames in os.walk(tp):
        dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
        for fn in sorted(filenames):
            fp = Path(dirpath) / fn
            if fp.is_symlink() or not fp.is_file():
                continue
            if is_code_file(fp):
                scan_file(fp)

mode = "strict" if strict else "code"
if violations:
    print(f"[check-no-deveco] FAIL ({mode} mode): {len(violations)} violation(s) across {files_checked} files:")
    for rel, lineno, label, snippet in violations:
        print(f"  {rel}:{lineno} [{label}] {snippet}")
    sys.exit(1)

print(f"[check-no-deveco] PASS ({mode} mode): 0 violations across {files_checked} code files ({', '.join(targets)})")
PY
