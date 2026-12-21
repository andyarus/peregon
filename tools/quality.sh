#!/usr/bin/env bash
# T-26. Linux examples from the repository root:
#   bash tools/quality.sh static ../build-static
#   bash tools/quality.sh coverage ../build-coverage
#   bash tools/quality.sh tsan ../build-tsan
set -euo pipefail

if [[ $# != 2 || ! $1 =~ ^(static|coverage|tsan)$ ]]; then
    echo "Usage: $0 {static|coverage|tsan} NEW_BUILD_DIR" >&2
    exit 2
fi

# Never mix old counters, compiler flags or reports into this run.
mkdir -- "$2"
build=$(realpath -- "$2")
cd "$(dirname -- "$0")/.."

static_checks() {
    clang-format --version
    clang-format --dry-run --Werror --style='{BasedOnStyle: LLVM, IndentWidth: 4, ColumnLimit: 100}' \
        core/model/quality.hpp tests/link_quality_test.cpp tests/quality_panel_test.cpp
    cmake -S . -B "$build" -DBUILD_TESTING=ON -DPEREGON_WITH_GTEST=ON \
        -DCMAKE_BUILD_TYPE=Debug -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    clang-tidy --version
    clang-tidy -p "$build" --checks='-*,clang-analyzer-*' --warnings-as-errors='*' \
        --header-filter='^.*/core/.*' core/*/*.c core/*/*.cpp \
        tests/link_quality_test.cpp tests/quality_panel_test.cpp
}

core_tests() {
    cmake -S . -B "$build" -DBUILD_TESTING=ON -DPEREGON_WITH_GTEST=ON \
        -DPEREGON_WITH_QT=OFF -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_C_FLAGS="$1" -DCMAKE_CXX_FLAGS="$1"
    cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}"
    python3 tools/run_tests.py "$build" --config Debug --core-only
}

coverage_report() {
    local report="$build/coverage"
    mkdir "$report"
    gcovr --version
    gcovr --root . --filter 'core/.*\.(c|cpp)$' --merge-lines --no-markers \
        --print-summary --json-summary "$report/summary.json" --html-details "$report/index.html" "$build"
    # gcovr rounds percentages. Check exact counts and the set of contributing files.
    python3 - "$report/summary.json" <<'PY'
import json
from pathlib import Path
import sys

summary = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
expected = sorted(str(p) for p in Path("core").rglob("*") if p.suffix in {".c", ".cpp"})
actual = sorted(f["filename"] for f in summary["files"] if f["line_total"] > 0)
if not expected or actual != expected:
    sys.exit(f"Expected core implementations {expected}, measured {actual}")
covered, total = summary["line_covered"], summary["line_total"]
print(f"Executable core lines covered: {covered}/{total}")
if total <= 0 or 100 * covered < 85 * total:
    sys.exit("Core line coverage below 85%")
PY
}

case $1 in
    static) static_checks ;;
    coverage)
        core_tests --coverage
        coverage_report
        ;;
    tsan)
        export TSAN_OPTIONS=halt_on_error=1
        core_tests '-fsanitize=thread -fno-omit-frame-pointer'
        ;;
esac 2>&1 | tee "$build/quality.log"
