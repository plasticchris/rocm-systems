#!/usr/bin/env bash
# Standalone signal regression + independent negative controls. No GPU kernels.
# Usage: bash run_idle_signal_wait_test.sh CANDIDATE_LIB [BASELINE_LIB]
# Runtime signal/event allocations only; must not be mistaken for a model gate.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
root=$(cd -- "$here/../../.." && pwd)
candidate=$(realpath -- "${1:?candidate library directory required}")
baseline=${2:-}
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pthread \
 "$here/idle_signal_wait_test.cpp" -I"$root/runtime/hsa-runtime/inc" \
 -L"$candidate" -lhsa-runtime64 -o "$work/test"
# This asgard regression opens no GPU queues; still isolate GPU0 and
# fail closed before each test process if the discrete card lacks headroom.
export ROCR_VISIBLE_DEVICES=0 HIP_VISIBLE_DEVICES=0
check_headroom() {
 local dev=/sys/bus/pci/devices/0000:07:00.0 total used
 total=$(<"$dev/mem_info_vram_total")
 used=$(<"$dev/mem_info_vram_used")
 [[ "$total" =~ ^[0-9]+$ && "$used" =~ ^[0-9]+$ ]] &&
   (( total == 25753026560 && total - used >= 1073741824 )) || {
     echo 'Refusing HSA probe: GPU0 has less than 1 GiB headroom' >&2
     exit 1
   }
}
# Prevent ambient HSA settings from changing the path this test is qualifying.
unset HSA_ENABLE_INTERRUPT HSA_ENABLE_MWAITX HSA_WAIT_ANY_DEBUG
unset HSA_SIGNAL_WAIT_SPIN_BUDGET_US HSA_SIGNAL_WAIT_ABORT_TIMEOUT
export HSA_ENABLE_INTERRUPT=1
export HSA_ENABLE_MWAITX=0
for round in 1 2 3; do
 echo "candidate round=$round"
 check_headroom
 LD_LIBRARY_PATH="$candidate:${ROCM_PATH:-/opt/rocm}/lib" timeout 30 "$work/test"
done
if [[ -n "$baseline" ]]; then
 baseline=$(realpath -- "$baseline")
 for kind in blocked async; do
  echo "negative control: unpatched --only-$kind MUST FAIL"
  check_headroom
  if LD_LIBRARY_PATH="$baseline:${ROCM_PATH:-/opt/rocm}/lib" \
    timeout 30 "$work/test" "--only-$kind" > "$work/negative-$kind.log" 2>&1; then
   echo "FAIL: unpatched $kind control passed" >&2; exit 1
  else
   rc=$?
   [[ $rc == 1 ]] || { cat "$work/negative-$kind.log"; echo "unexpected negative rc=$rc"; exit 1; }
  fi
  cat "$work/negative-$kind.log"
  grep -q 'spins at idle' "$work/negative-$kind.log"
 done
fi
echo 'idle signal regression + controls PASS'
