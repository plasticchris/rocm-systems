// SPDX-License-Identifier: MIT
#ifndef HSA_RUNTIME_CORE_UTIL_EVENTLESS_POLL_H_
#define HSA_RUNTIME_CORE_UTIL_EVENTLESS_POLL_H_

namespace rocr {
namespace core {

// In a mixed async monitor, an event-less signal forces polling for all
// handlers. Do not increase this interval and penalize event-backed handlers.
inline constexpr int kEventlessPollUs = 20;

}  // namespace core
}  // namespace rocr

#endif  // HSA_RUNTIME_CORE_UTIL_EVENTLESS_POLL_H_
