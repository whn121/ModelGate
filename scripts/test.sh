#!/usr/bin/env bash
set -euo pipefail

root_dir=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
build_dir="$root_dir/build/local-main-release"

if [[ $# -gt 1 || ( $# -eq 1 && -z $1 ) ]]; then
    printf 'Usage: bash scripts/test.sh [--quick]\n' >&2
    exit 2
fi
build_args=()
test_args=(-LE '^real_model$')
log_name=test-results.log
mode='full local regression (no real model)'
case "${1-}" in
    '') ;;
    --quick)
        build_args=(--target modelgate)
        test_args+=(-R '^integration_(batch_tpm|keep_alive)$')
        log_name=test-results-quick.log
        mode='quick regression (HTTP keep-alive and shared batch TPM)'
        ;;
    *) printf 'Usage: bash scripts/test.sh [--quick]\n' >&2; exit 2 ;;
esac

python=$(command -v python3) || { printf 'python3 is required for integration tests.\n' >&2; exit 1; }
cmake -S "$root_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release \
    -DPython3_EXECUTABLE="$python" -DMODELGATE_REAL_MODEL_TEST=OFF \
    -DMODELGATE_SANITIZE=OFF -DMODELGATE_TSAN=OFF
cmake --build "$build_dir" "${build_args[@]}" --parallel 4

log_file="$build_dir/$log_name"
printf '\n== ModelGate: %s ==\nCTest log: %s\n' "$mode" "$log_file"
env -u PYTHONOPTIMIZE PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1 \
    ctest --test-dir "$build_dir" --no-tests=error "${test_args[@]}" -V -O "$log_file"
