#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build-coverage"

usage() {
    cat <<'EOF'
Usage: scripts/coverage.sh [--clean]

Configures, builds, and runs tests under the CMake 'coverage' preset, then
emits a per-file and total line/function coverage summary filtered strictly
to include/ and src/.

Options:
  --clean   Remove build-coverage/ before configuring (useful when switching compilers)
  -h,--help Show this help message
EOF
}

CLEAN=0
for arg in "$@"; do
    case "${arg}" in
        --clean)
            CLEAN=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: ${arg}" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ "${CLEAN}" -eq 1 ]]; then
    rm -rf "${BUILD_DIR}"
fi

JOBS="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)"

cd "${REPO_ROOT}"
cmake --preset coverage
cmake --build --preset coverage -j"${JOBS}"

COMPILER_ID="$(
    grep -m1 '^set(CMAKE_CXX_COMPILER_ID ' "${BUILD_DIR}"/CMakeFiles/*/CMakeCXXCompiler.cmake 2>/dev/null \
        | sed -E 's/^set\(CMAKE_CXX_COMPILER_ID "([^"]+)"\).*$/\1/'
)"

if [[ -z "${COMPILER_ID}" ]]; then
    echo "Error: could not determine CMAKE_CXX_COMPILER_ID from ${BUILD_DIR}" >&2
    exit 1
fi

run_clang_coverage() {
    local llvm_profdata="${LLVM_PROFDATA:-llvm-profdata}"
    local llvm_cov="${LLVM_COV:-llvm-cov}"

    if ! command -v "${llvm_profdata}" >/dev/null 2>&1 || ! command -v "${llvm_cov}" >/dev/null 2>&1; then
        echo "Error: Clang coverage reporting requires '${llvm_profdata}' and '${llvm_cov}' in PATH." >&2
        exit 1
    fi

    find "${BUILD_DIR}" -maxdepth 1 \( -name '*.profraw' -o -name 'coverage.profdata' \) -delete

    LLVM_PROFILE_FILE="${BUILD_DIR}/coverage-%p-%m.profraw" \
        ctest --preset coverage --output-on-failure

    shopt -s nullglob
    local profraw_files=("${BUILD_DIR}"/coverage-*.profraw)
    shopt -u nullglob
    if [[ "${#profraw_files[@]}" -eq 0 ]]; then
        echo "Error: no .profraw files generated in ${BUILD_DIR}" >&2
        exit 1
    fi

    "${llvm_profdata}" merge -sparse "${profraw_files[@]}" -o "${BUILD_DIR}/coverage.profdata"

    echo ""
    echo "=== Coverage Summary (Clang / llvm-cov) ==="
    "${llvm_cov}" report \
        "${BUILD_DIR}/easyiex_tests" \
        -instr-profile="${BUILD_DIR}/coverage.profdata" \
        "${REPO_ROOT}/include" \
        "${REPO_ROOT}/src"
}

run_gcc_gcov_fallback() {
    local gcov_bin="${GCOV:-gcov}"
    python3 - "${REPO_ROOT}" "${BUILD_DIR}" "${gcov_bin}" <<'PY'
import json
import os
import subprocess
import sys
from collections import defaultdict

repo_root = os.path.realpath(sys.argv[1])
build_dir = os.path.realpath(sys.argv[2])
gcov_bin = sys.argv[3]

allowed_prefixes = (
    os.path.join(repo_root, "include") + os.sep,
    os.path.join(repo_root, "src") + os.sep,
)

gcno_files = []
for dirpath, _, filenames in os.walk(build_dir):
    for name in filenames:
        if name.endswith(".gcno"):
            gcno_files.append(os.path.join(dirpath, name))
gcno_files.sort()

if not gcno_files:
    sys.stderr.write(f"Error: no .gcno files found in {build_dir}\n")
    sys.exit(1)

line_counts = defaultdict(lambda: defaultdict(int))
func_counts = defaultdict(lambda: defaultdict(int))

for gcno in gcno_files:
    proc = subprocess.run(
        [gcov_bin, "--json-format", "--stdout", gcno],
        cwd=build_dir,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        sys.stderr.write(f"Error: {gcov_bin} failed on {gcno}: {proc.stderr}\n")
        sys.exit(1)

    for raw_line in proc.stdout.splitlines():
        raw_line = raw_line.strip()
        if not raw_line:
            continue
        payload = json.loads(raw_line)
        cwd = payload.get("current_working_directory", build_dir)
        for entry in payload.get("files", []):
            fpath = entry.get("file", "")
            if not fpath:
                continue
            if not os.path.isabs(fpath):
                fpath = os.path.join(cwd, fpath)
            real = os.path.realpath(fpath)
            if not real.startswith(allowed_prefixes):
                continue
            rel = os.path.relpath(real, repo_root)
            for line in entry.get("lines", []):
                ln = line["line_number"]
                line_counts[rel][ln] += line.get("count", 0)
            for fn in entry.get("functions", []):
                key = (fn.get("name", ""), fn.get("start_line", 0))
                func_counts[rel][key] += fn.get("execution_count", 0)

files = sorted(set(line_counts.keys()) | set(func_counts.keys()))
if not files:
    sys.stderr.write("Error: no coverage data matched include/ or src/\n")
    sys.exit(1)

def fmt(hit, total):
    pct = (100.0 * hit / total) if total else 0.0
    return f"{pct:6.1f}% ({hit}/{total})"

name_w = max(len("File"), max(len(f) for f in files))
col_w = 20
sep = "-" * (name_w + 2 + col_w + 2 + col_w)

print("")
print("=== Coverage Summary (GCC / gcov) ===")
print(f"{'File':<{name_w}}  {'Lines':>{col_w}}  {'Functions':>{col_w}}")
print(sep)

tot_lines = tot_lines_hit = 0
tot_funcs = tot_funcs_hit = 0

for rel in files:
    l_map = line_counts[rel]
    f_map = func_counts[rel]
    l_tot = len(l_map)
    l_hit = sum(1 for c in l_map.values() if c > 0)
    f_tot = len(f_map)
    f_hit = sum(1 for c in f_map.values() if c > 0)

    tot_lines += l_tot
    tot_lines_hit += l_hit
    tot_funcs += f_tot
    tot_funcs_hit += f_hit

    print(f"{rel:<{name_w}}  {fmt(l_hit, l_tot):>{col_w}}  {fmt(f_hit, f_tot):>{col_w}}")

print(sep)
print(
    f"{'TOTAL':<{name_w}}  "
    f"{fmt(tot_lines_hit, tot_lines):>{col_w}}  "
    f"{fmt(tot_funcs_hit, tot_funcs):>{col_w}}"
)
PY
}

run_gcc_coverage() {
    find "${BUILD_DIR}" -name '*.gcda' -delete

    ctest --preset coverage --output-on-failure

    if command -v gcovr >/dev/null 2>&1; then
        echo ""
        echo "=== Coverage Summary (GCC / gcovr) ==="
        gcovr \
            --root "${REPO_ROOT}" \
            --filter 'include/' \
            --filter 'src/' \
            --exclude-unreachable-branches \
            --exclude-throw-branches \
            --print-summary \
            "${BUILD_DIR}"
    elif command -v "${GCOV:-gcov}" >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
        run_gcc_gcov_fallback
    else
        echo "Error: GCC coverage reporting requires 'gcovr' (or 'gcov' + 'python3') in PATH." >&2
        exit 1
    fi
}

case "${COMPILER_ID}" in
    *Clang*)
        run_clang_coverage
        ;;
    GNU)
        run_gcc_coverage
        ;;
    *)
        echo "Error: unsupported compiler '${COMPILER_ID}' for coverage reporting (expected GCC or Clang)." >&2
        exit 1
        ;;
esac
