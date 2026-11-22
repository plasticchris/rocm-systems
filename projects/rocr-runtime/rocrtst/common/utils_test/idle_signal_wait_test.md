# Event-less signal idle CPU regression

`InterruptSignal::AttachEvent` keeps a valid signal when `EventPool::alloc`
returns null. This can happen after exhausting the per-process KFD event
capacity, even when the runtime globally has interrupts enabled.

Two wait paths previously spun indefinitely in that case:

* `InterruptSignal::WaitRelaxed` passed the null event to
  `hsaKmtWaitOnEvent_Ext`, which returned immediately. It then retried until
  the wait timeout expired, spending a full CPU core in a BLOCKED wait.
* `Runtime::AsyncEventsLoop` detected the absent event and switched to
  polling, but only slept when **global** interrupt support was disabled.
  The native mixed-interrupt path therefore spent a full core scanning signals.

## Fix boundaries

* Preserve the initial 200us poll and explicit ACTIVE hint in `WaitRelaxed`.
* After that poll, BLOCKED waits with a null event nap for the existing 20us
  polling floor instead of issuing a known-invalid thunk wait.
* Only force a competing waiter ACTIVE on old KFDs if an event actually exists.
  Event-less waiters have no event notification to steal.
* Let the async monitor nap when any signal forces polling. With global
  interrupts available, keep the nap at the fixed 20us floor; do not escalate
  to the polling-only runtime's 2ms ceiling, since interrupt-backed handlers
  share the same monitor.
* Leave interrupt-backed waits, event-age handling, timeout checks, acquire
  fences, and producer notification logic unchanged.

The polling fallback necessarily trades a small amount of observation latency
for reduced idle CPU usage. It is not an interrupt-based wakeup for event-less
signals. No inference-throughput or model-correctness claim follows from this
standalone test.

## Run

Build the runtime separately (do not overwrite a library mapped by a live
process). Run:

```
bash run_idle_signal_wait_test.sh /path/to/candidate/rocr/lib /path/to/baseline/rocr/lib
```

The runner builds with C++17, warnings-as-errors, and pthreads. It selects only
GPU0, enables interrupts, and disables MWAITX so the test exercises the native
mixed-interrupt fallback. No GPU queues or kernels are created; HSA initialization
and signal/event allocations are used. The allocation loop is bounded at 65,536
signals and each subprocess at 30 seconds.

The test first checks normal interrupt-backed signals, then keeps signals live
until `hsa_amd_signal_get_event_id` reports zero. In both configurations it checks:

* finite BLOCKED timeouts and zero-timeout behavior;
* two concurrent waiters on one signal, with 20 repeated wakeups;
* idle CPU consumption (process CPU time / monotonic wall time, in CPU cores);
* async callbacks, including an interrupt-backed callback sharing the monitor
  with event-less callbacks;
* 32 handlers completed in a permutation to exercise list compaction/removal.

Three candidate runs must pass. Independent baseline controls select BLOCKED
and async paths separately; both must exit 1 specifically for idle CPU spin,
not compilation failure, timeout, or an unrelated HSA error. `--measure` prints
measurements without the CPU thresholds; it still enforces correctness.

## Asgard qualification, 2026-11-22

Base: `0900204aed`, isolated ROCr 1.22.0 with supported image targets and
`-Wl,-z,defs`. Separate candidate build uses the same configuration. On the
installed KFD, the first event-less allocation was signal 4,094.

Canonical test runner output:
`/mnt/scratch/hsafix/idle-cpu-20261122/regression-final.log`.
The final build also passes RTLD_NOW loading, `ldd -r`, and exact parity of
all 284 HSA-prefixed dynamic exports against the selected baseline. Candidate
SHA256: `d91fa711e2e49138095ac0a4516319a3d3024ebb4c52a50ca747ba2d06717103`.

| Path | Baseline cores | Candidate cores (3 runs) |
| --- | ---: | ---: |
| Event-less BLOCKED wait | 0.9981 | 0.0306 / 0.0308 / 0.0307 |
| Event-less async monitor | 0.9985 | 0.0074 / 0.0054 / 0.0071 |

All functional checks passed; both independent baseline controls failed with
the expected idle-spin assertion. The reported `*_wake_us` values include the
test observer's polling/scheduling delay, not a precise wakeup-latency benchmark.

A pre-fix live TP0 native profile showed roughly one core in each of
`AsyncEventsLoop` and `InterruptSignal::WaitRelaxed` from `Hostcall Listen`:
`/mnt/scratch/hsafix/idle-cpu-20261122/live-native-profile.txt`. The other TP workers each consumed about two
cores during a two-second idle CPU sample. The event count/null-event state was
not directly read from the live process; the standalone exhaustion fixture
reproduces the same two hot paths.

**Not deployed or model-qualified in this round:** another active session owns
the model/cache experiment and stopped its server during inspection. A coordinated
full-model smoke/latency comparison and launcher cutover remain necessary. The
system ROCr symlink and the previously selected runtime are not changed.
