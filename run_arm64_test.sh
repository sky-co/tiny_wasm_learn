#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf 'Usage:\n' >&2
    printf '  %s all\n' "$0" >&2
    printf '  %s ChapterNN\n' "$0" >&2
    printf '  %s ChapterNN [input.wast ...]\n' "$0" >&2
}

root_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
shared_test_src="$root_dir/tests/wasm_shared_test.cpp"

declare -A chapter_wast_map=(
    ["Chapter02"]="local.wast"
    ["Chapter03"]="arithmetic.wast"
    ["Chapter04"]="if.wast"
    ["Chapter05"]="div.wast"
    ["Chapter06"]="block.wast"
    ["Chapter07"]="loop.wast"
    ["Chapter08"]="call.wast"
    ["Chapter09"]="call_indirect.wast"
    ["Chapter10"]="global.wast"
    ["Chapter11"]="data.wast grow.wast load.wast store.wast"
)
chapter_order=(Chapter02 Chapter03 Chapter04 Chapter05 Chapter06 Chapter07 Chapter08 Chapter09 Chapter10 Chapter11)

if [[ -n "${GTEST_SOURCE_DIR:-}" ]]; then
    gtest_source_dir="$GTEST_SOURCE_DIR"
elif [[ -f "$root_dir/../googletest/googletest/src/gtest-all.cc" ]]; then
    gtest_source_dir="$root_dir/../googletest"
else
    gtest_source_dir=/usr/src/googletest
fi
aarch64_cxx="${AARCH64_CXX:-aarch64-linux-gnu-g++}"
qemu_aarch64="${QEMU_AARCH64:-qemu-aarch64}"
aarch64_sysroot="${AARCH64_SYSROOT:-/usr/aarch64-linux-gnu}"

for tool in "$aarch64_cxx" "$qemu_aarch64" wast2json; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        printf 'Required tool not found: %s\n' "$tool" >&2
        exit 1
    fi
done

if [[ ! -f "$gtest_source_dir/googletest/src/gtest-all.cc" || ! -f "$gtest_source_dir/googletest/src/gtest_main.cc" ]]; then
    printf 'GoogleTest sources not found under %s\n' "$gtest_source_dir" >&2
    exit 1
fi

run_single_chapter() {
    local chapter="$1"
    shift
    local -a wast_files=("$@")
    local chapter_name="${chapter,,}"
    local cli_name="${chapter_name}_main"
    local chapter_dir="$root_dir/$chapter"
    local build_dir="${BUILD_DIR:-${root_dir}/build/${chapter_name}-arm64-test}"

    if [[ ${#wast_files[@]} -eq 0 ]]; then
        printf 'No WAST test sets specified for %s\n' "$chapter" >&2
        return 1
    fi

    for wast_file in "${wast_files[@]}"; do
        if [[ ! -f "$chapter_dir/$wast_file" ]]; then
            printf 'Required test file not found: %s\n' "$chapter_dir/$wast_file" >&2
            return 1
        fi
    done
    for source in "$chapter_dir/${chapter_name}_main.cpp" "$shared_test_src"; do
        if [[ ! -f "$source" ]]; then
            printf 'Required source not found: %s\n' "$source" >&2
            return 1
        fi
    done

    if ! mkdir -p "$build_dir"; then
        printf 'Failed to create build directory: %s\n' "$build_dir" >&2
        return 1
    fi
    if ! build_dir="$(cd "$build_dir" && pwd)"; then
        printf 'Failed to resolve build directory: %s\n' "$build_dir" >&2
        return 1
    fi

    if ! "$aarch64_cxx" \
        -std=c++17 -Wall -Wextra -O0 -g \
        "$chapter_dir/${chapter_name}_main.cpp" \
        -o "$build_dir/$cli_name"; then
        printf 'Failed to compile %s\n' "$chapter_dir/${chapter_name}_main.cpp" >&2
        return 1
    fi

    if ! "$aarch64_cxx" \
        -std=c++17 -Wall -Wextra -O0 -g -pthread \
        -I"$gtest_source_dir/googletest/include" \
        -I"$gtest_source_dir/googletest" \
        "$shared_test_src" \
        "$gtest_source_dir/googletest/src/gtest-all.cc" \
        "$gtest_source_dir/googletest/src/gtest_main.cc" \
        -o "$build_dir/wasm_${chapter_name}_test"; then
        printf 'Failed to compile shared tests for %s\n' "$chapter" >&2
        return 1
    fi

    local suite_failed=0
    local passed_suites=0
    local failed_suites=0
    local -a suite_summary=()
    for wast_file in "${wast_files[@]}"; do
        local suite_name="${wast_file%.wast}"
        local json_path="$build_dir/$suite_name.json"
        printf '%s\n' "--- $chapter: $wast_file ---"
        if ! wast2json "$chapter_dir/$wast_file" -o "$json_path"; then
            printf 'Failed to convert %s to JSON\n' "$wast_file" >&2
            suite_failed=1
            failed_suites=$((failed_suites + 1))
            suite_summary+=("$wast_file: FAIL (WAST conversion)")
            continue
        fi

        if ! (
            cd "$build_dir"
            export WASM_TEST_JSON="$json_path"
            "$qemu_aarch64" -L "$aarch64_sysroot" "$build_dir/$cli_name" &&
                "$qemu_aarch64" -L "$aarch64_sysroot" "$build_dir/wasm_${chapter_name}_test"
        ); then
            printf '*** %s (%s) failed ***\n' "$chapter" "$wast_file" >&2
            suite_failed=1
            failed_suites=$((failed_suites + 1))
            suite_summary+=("$wast_file: FAIL")
        else
            passed_suites=$((passed_suites + 1))
            suite_summary+=("$wast_file: PASS")
        fi
    done

    printf '\n=== %s Test Suite Summary ===\n' "$chapter"
    for result in "${suite_summary[@]}"; do
        printf '%s\n' "$result"
    done
    printf 'Total: %d, Passed: %d, Failed: %d\n' \
        "${#wast_files[@]}" "$passed_suites" "$failed_suites"

    return "$suite_failed"
}

if [[ $# -eq 1 && "$1" == "all" ]]; then
    failed_chapters=()
    passed_chapters=()
    chapter_summary=()
    for chapter in "${chapter_order[@]}"; do
        read -r -a wast_files <<< "${chapter_wast_map[$chapter]}"
        printf '=== Running %s (%s) ===\n' "$chapter" "${wast_files[*]}"
        if ! run_single_chapter "$chapter" "${wast_files[@]}"; then
            failed_chapters+=("$chapter")
            chapter_summary+=("$chapter: FAIL")
            printf '*** %s failed ***\n' "$chapter" >&2
        else
            passed_chapters+=("$chapter")
            chapter_summary+=("$chapter: PASS")
        fi
    done
    printf '\n=== Chapter Test Summary ===\n'
    for result in "${chapter_summary[@]}"; do
        printf '%s\n' "$result"
    done
    printf 'Total: %d, Passed: %d, Failed: %d\n' \
        "${#chapter_order[@]}" "${#passed_chapters[@]}" "${#failed_chapters[@]}"
    if [[ ${#failed_chapters[@]} -gt 0 ]]; then
        printf '\nFailed chapters (%d): %s\n' "${#failed_chapters[@]}" "${failed_chapters[*]}" >&2
        exit 1
    fi
    printf '\nAll chapters passed.\n'
    exit 0
fi

if [[ $# -eq 1 && "$1" =~ ^Chapter[0-9]+$ ]]; then
    chapter="$1"
    if [[ -z "${chapter_wast_map[$chapter]:-}" ]]; then
        printf 'No default .wast mapping for %s\n' "$chapter" >&2
        exit 1
    fi
    read -r -a wast_files <<< "${chapter_wast_map[$chapter]}"
    run_single_chapter "$chapter" "${wast_files[@]}"
    exit 0
fi

if [[ $# -ge 2 && "$1" =~ ^Chapter[0-9]+$ ]]; then
    run_single_chapter "$@"
    exit 0
fi

usage
exit 1
