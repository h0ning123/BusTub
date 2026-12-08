#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(cd "$(dirname "$0")" && pwd)
build_dir=${1:-"$repo_dir/build"}
tests=(
  b_plus_tree_insert_test        # Includes ScaleTestC1
  b_plus_tree_delete_test
  b_plus_tree_concurrent_test
  b_plus_tree_contention_test
  b_plus_tree_rebalance_test
)

cmake -S "$repo_dir" -B "$build_dir"
build_dir=$(cd "$build_dir" && pwd)
cmake --build "$build_dir" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}" --target "${tests[@]}"

# Some course tests create and remove test.db in the current directory.
run_dir=$(mktemp -d)
trap 'rm -rf "$run_dir"' EXIT
cd "$run_dir"
for test_name in "${tests[@]}"; do
  "$build_dir/test/$test_name" --gtest_also_run_disabled_tests
done
