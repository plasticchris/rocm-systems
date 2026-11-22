// SPDX-License-Identifier: MIT
// Standalone regression: no GPU queues or kernels; HSA signal allocations only.
// Build: c++ -std=c++17 -O2 -pthread idle_signal_wait_test.cpp
// (continued) -I<rocr>/runtime/hsa-runtime/inc -L<build>/rocr/lib
// (continued) -lhsa-runtime64 -o idle_signal_wait_test
// Run with LD_LIBRARY_PATH selecting the runtime, HIP_VISIBLE_DEVICES=0,
// and an external 30-second timeout. --measure reports without CPU assertions.
#include <hsa.h>
#include <hsa_ext_amd.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <time.h>
#include <vector>

using Clock = std::chrono::steady_clock;
static bool measure = false;
static bool only_blocked = false;
static bool only_async = false;
static void require(bool ok, const char* message) {
  if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static void check(hsa_status_t status) {
  if (status != HSA_STATUS_SUCCESS) {
    const char* message = nullptr; hsa_status_string(status, &message);
    std::fprintf(stderr, "HSA status 0x%x: %s\n", status, message ? message : "unknown");
  }
  require(status == HSA_STATUS_SUCCESS, "HSA status");
}
static double cpu_seconds() {
  timespec ts{}; require(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0, "CPU clock");
  return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static uint64_t ticks(double seconds) {
  uint64_t frequency; check(hsa_system_get_info(HSA_SYSTEM_INFO_TIMESTAMP_FREQUENCY, &frequency));
  return static_cast<uint64_t>(frequency * seconds);
}
static void idle_waits() {
  hsa_signal_t s; check(hsa_signal_create(1, 0, nullptr, &s));
  // Bump the event age without satisfying the later wait; tests repeated waits
  // after an event has already fired (and a pooled/reused event).
  hsa_signal_store_screlease(s, 2);
  double cpu = cpu_seconds(); auto start = Clock::now();
  for (int i = 0; i < 40; ++i) {
    auto before = Clock::now();
    auto value = hsa_signal_wait_scacquire(s, HSA_SIGNAL_CONDITION_EQ, 0,
                                         ticks(.008), HSA_WAIT_STATE_BLOCKED);
    require(value == 2, "timeout must return unsatisfied current value");
    require(Clock::now() - before >= std::chrono::milliseconds(7), "early timeout");
  }
  double wall = std::chrono::duration<double>(Clock::now() - start).count();
  double ratio = (cpu_seconds() - cpu) / wall;
  std::printf("idle_blocked_wait cpu_cores=%.4f wall=%.4f\n", ratio, wall);
  if (!measure) require(ratio < .20, "blocked wait spins at idle");
  // Zero timeout remains immediate; active waits preserve their hint.
  start = Clock::now();
  require(hsa_signal_wait_scacquire(s, HSA_SIGNAL_CONDITION_EQ, 0, 0,
                                  HSA_WAIT_STATE_BLOCKED) == 2, "zero timeout value");
  require(Clock::now() - start < std::chrono::milliseconds(10), "zero timeout delayed");
  check(hsa_signal_destroy(s));
}
static void concurrent_waiters() {
  for (int round = 0; round < 20; ++round) {
    hsa_signal_t s; check(hsa_signal_create(1, 0, nullptr, &s));
    std::atomic<int> ready{0}, done{0};
    auto wait = [&] {
      ++ready;
      auto v = hsa_signal_wait_scacquire(s, HSA_SIGNAL_CONDITION_EQ, 0,
                                        ticks(.5), HSA_WAIT_STATE_BLOCKED);
      require(v == 0, "concurrent waiter missed notification"); ++done;
    };
    std::thread a(wait), b(wait);
    while (ready.load() != 2) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    hsa_signal_store_screlease(s, 0);
    a.join(); b.join(); require(done == 2, "waiter count"); check(hsa_signal_destroy(s));
  }
  std::puts("concurrent_waiters PASS");
}
static bool callback(hsa_signal_value_t value, void* p) {
  require(value == 0, "async value");
  static_cast<std::atomic<int>*>(p)->fetch_add(1); return false;
}
static void async_waits(bool exhausted, hsa_signal_t* interrupt = nullptr) {
  hsa_signal_t s;
  check(hsa_signal_create(1, 0, nullptr, &s));
  std::atomic<int> done{0}, interrupt_done{0};
  check(hsa_amd_signal_async_handler(s, HSA_SIGNAL_CONDITION_EQ, 0, callback, &done));
  if (interrupt != nullptr) {
    // Exercise an interrupt-backed callback on the SAME monitor as an
    // event-less callback. The mixed fallback must not lose either wakeup.
    hsa_signal_store_screlease(*interrupt, 1);
    check(hsa_amd_signal_async_handler(*interrupt, HSA_SIGNAL_CONDITION_EQ, 0,
                                     callback, &interrupt_done));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  double cpu = cpu_seconds(); auto start = Clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  double wall = std::chrono::duration<double>(Clock::now() - start).count();
  double ratio = (cpu_seconds() - cpu) / wall;
  std::printf("async_%s cpu_cores=%.4f\n", exhausted ? "eventless" : "interrupt", ratio);
  if (interrupt != nullptr) {
    auto sent = Clock::now();
    hsa_signal_store_screlease(*interrupt, 0);
    while (!interrupt_done && Clock::now() - sent < std::chrono::seconds(1))
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    require(interrupt_done == 1, "mixed monitor missed interrupt-backed callback");
    std::printf("mixed_interrupt_wake_us=%.1f\n",
                std::chrono::duration<double, std::micro>(Clock::now() - sent).count());
  }
  auto sent = Clock::now();
  hsa_signal_store_screlease(s, 0);
  auto deadline = Clock::now() + std::chrono::seconds(1);
  while (!done && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::microseconds(20));
  require(done == 1, "async callback missed or duplicated");
  std::printf("async_wake_us=%.1f\n",
              std::chrono::duration<double, std::micro>(Clock::now() - sent).count());
  // Callback removes itself, but let the runtime finish releasing its reference.
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  check(hsa_signal_destroy(s));
  if (!measure) require(ratio < .20, "async wait spins at idle");
}
static void async_churn(hsa_signal_t* interrupt = nullptr) {
  constexpr int count = 32;
  hsa_signal_t signals[count]; std::atomic<int> done[count]{};
  for (int i = 0; i < count; ++i) {
    check(hsa_signal_create(1, 0, nullptr, &signals[i]));
    check(hsa_amd_signal_async_handler(signals[i], HSA_SIGNAL_CONDITION_EQ, 0,
                                      callback, &done[i]));
  }
  std::atomic<int> interrupt_done{0};
  if (interrupt != nullptr) {
    hsa_signal_store_screlease(*interrupt, 1);
    check(hsa_amd_signal_async_handler(*interrupt, HSA_SIGNAL_CONDITION_EQ, 0,
                                      callback, &interrupt_done));
  }
  // Odd multiplier permutes all slots, stressing handler-list compaction.
  for (int i = 0; i < count; ++i) {
    int j = (i * 13) % count;
    hsa_signal_store_screlease(signals[j], 0);
    std::this_thread::sleep_for(std::chrono::microseconds(30));
  }
  if (interrupt != nullptr) hsa_signal_store_screlease(*interrupt, 0);
  auto deadline = Clock::now() + std::chrono::seconds(1);
  for (int i = 0; i < count; ++i) {
    while (!done[i] && Clock::now() < deadline) std::this_thread::yield();
    require(done[i] == 1, "async list churn missed or duplicated callback");
  }
  if (interrupt != nullptr) {
    while (!interrupt_done && Clock::now() < deadline) std::this_thread::yield();
    require(interrupt_done == 1, "async churn lost mixed interrupt callback");
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  for (auto s : signals) check(hsa_signal_destroy(s));
  std::puts("async_churn PASS");
}
static void exhausted_events() {
  // InterruptSignal remains a valid signal when the per-process KFD event
  // capacity is exhausted. Keep those events live to force the null-event
  // fallback, including on a runtime where global interrupts remain enabled.
  std::vector<hsa_signal_t> signals;
  bool exhausted = false;
  for (int i = 0; i < 65536; ++i) {
    hsa_signal_t s; check(hsa_signal_create(1, 0, nullptr, &s));
    signals.push_back(s);
    uint32_t event_id; check(hsa_amd_signal_get_event_id(s, &event_id));
    if (event_id == 0) { exhausted = true; break; }
  }
  require(exhausted, "could not exercise eventless fallback within allocation bound");
  std::printf("event_exhaustion signals=%zu\n", signals.size());
  if (!only_async) { idle_waits(); concurrent_waiters(); }
  if (!only_blocked) { async_waits(true, &signals.front()); async_churn(&signals.front()); }
  for (auto s : signals) check(hsa_signal_destroy(s));
}
int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--measure") == 0) measure = true;
    else if (std::strcmp(argv[i], "--only-blocked") == 0) only_blocked = true;
    else if (std::strcmp(argv[i], "--only-async") == 0) only_async = true;
    else require(false, "unknown argument");
  }
  require(!(only_blocked && only_async), "incompatible selectors");
  check(hsa_init());
  if (!only_async) { idle_waits(); concurrent_waiters(); }
  if (!only_blocked) { async_waits(false); async_churn(); }
  exhausted_events();
  check(hsa_shut_down()); std::puts("idle_signal_wait_test PASS");
}
