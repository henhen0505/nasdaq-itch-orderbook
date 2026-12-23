#!/usr/bin/env bash
# Scale runs on WSL: one bench_pipeline process per cell, cell order
# shuffled by --seed. Method: bench/results/scale_preregistration.md.
#
# Usage: bash bench/run_scale.sh --invocation ID --seed S [--pilot] [--dry-run]
#
# Needs the release binary from `bash scripts/wsl_test.sh wsl-gcc-release`.
# Appends to bench/results/wsl_inv<ID>.csv (pilot: wsl_pilot.csv) and writes
# bench/results/wsl_env_inv<ID>.txt. Stops at the first non-zero exit.

set -euo pipefail

INVOCATION=""
SEED=""
PILOT=0
DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --invocation) INVOCATION="${2:?--invocation needs a value}"; shift 2 ;;
        --seed) SEED="${2:?--seed needs a value}"; shift 2 ;;
        --pilot) PILOT=1; shift ;;
        --dry-run) DRY=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$INVOCATION" ] && [ -n "$SEED" ] || { echo "usage: $0 --invocation ID --seed S [--pilot] [--dry-run]" >&2; exit 2; }
case "$SEED" in *[!0-9]*) echo "--seed must be a non-negative integer" >&2; exit 2 ;; esac

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RESULTS="${SCRIPT_DIR}/results"
BIN="${HOME}/build/market-data-engine/wsl-gcc-release/bench_pipeline"
export GLIBC_TUNABLES="glibc.malloc.arena_max=1:glibc.malloc.mmap_threshold=33554432:glibc.malloc.trim_threshold=4294967296"

if [ "$PILOT" -eq 1 ]; then
    CSV="${RESULTS}/wsl_pilot.csv"
else
    CSV="${RESULTS}/wsl_inv${INVOCATION}.csv"
fi
ENVFILE="${RESULTS}/wsl_env_inv${INVOCATION}.txt"

# Canonical cell list: "manager tickers variants". Pilot ignores the variants.
CELLS=()
for t in fixed5 top:5 top:25 top:100 top:256 all; do
    CELLS+=("std ${t} single,spsc")
done
for t in fixed5 top:5 top:25 top:100 top:256; do
    CELLS+=("pool ${t} single,spsc,mutex")
done

ORDER="$(python3 -c '
import random, sys
seed, n = int(sys.argv[1]), int(sys.argv[2])
idx = list(range(n))
random.Random(seed).shuffle(idx)
print(" ".join(map(str, idx)))
' "$SEED" "${#CELLS[@]}")"
echo "cell order (seed ${SEED}): ${ORDER}"

if [ "$DRY" -eq 0 ]; then
    [ -x "$BIN" ] || { echo "missing binary: $BIN (run scripts/wsl_test.sh wsl-gcc-release)" >&2; exit 1; }
    mkdir -p "$RESULTS"
    {
        echo "invocation: ${INVOCATION}  seed: ${SEED}  pilot: ${PILOT}  date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
        echo "uname: $(uname -a)"
        echo "glibc: $(ldd --version | head -1)"
        echo "THP: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unknown)"
        echo "nproc: $(nproc)"
        echo "cpu: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
        echo "free -g:"
        free -g
        echo "g++: $(g++ --version | head -1)"
        echo "GLIBC_TUNABLES=${GLIBC_TUNABLES}"
        echo "binary: ${BIN}"
    } > "$ENVFILE"
    echo "wrote ${ENVFILE}"
fi

for i in $ORDER; do
    read -r MANAGER TICKERS VARIANTS <<< "${CELLS[$i]}"
    CELL_SEED=$((SEED * 1000 + i))
    CMD=("$BIN" --scale --manager "$MANAGER" --tickers "$TICKERS" --blocks 10 --seed "$CELL_SEED"
         --invocation "$INVOCATION" --platform wsl --csv "$CSV")
    if [ "$PILOT" -eq 1 ]; then
        CMD+=(--pilot)
    else
        CMD+=(--variants "$VARIANTS")
    fi
    echo "+ GLIBC_TUNABLES=${GLIBC_TUNABLES} ${CMD[*]}"
    if [ "$DRY" -eq 0 ]; then
        "${CMD[@]}" || { echo "cell failed: ${MANAGER} ${TICKERS} (exit $?)" >&2; exit 1; }
    fi
done
echo "done: ${CSV}"
