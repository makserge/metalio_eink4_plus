#pragma once
// Lightweight microsecond timing (esp_timer_get_time). No heap, no locks; safe from any task.
// Compiled out unless CROSSPOINT_PERF_LOG is non-zero. Default: on for the Metalio E-Ink4 Plus
// build, off elsewhere. Override with -DCROSSPOINT_PERF_LOG=0 or =1.
//
//   PERF_MARK(name)            store "now" in the named mark (marks are declared below)
//   PERF_ELAPSED(name)         microseconds since PERF_MARK(name), 0 if never set
//   PERF_PENDING(name)         true if the mark was set and not cleared
//   PERF_CLEAR(name)           forget the mark
//   PERF_LAP(from, label)      LOG_INF("PERF", "<label>: <us> us") since mark `from`
//   PERF_SCOPE(name)           logs "<name>: <us> us" when the scope exits
// Add new marks with PERF_DEFINE_MARK(name) at namespace scope.

#ifndef CROSSPOINT_PERF_LOG
#if defined(FREEINK_DEVICE_METALIO_EINK4_PLUS) && FREEINK_DEVICE_METALIO_EINK4_PLUS
#define CROSSPOINT_PERF_LOG 1
#else
#define CROSSPOINT_PERF_LOG 0
#endif
#endif

#if CROSSPOINT_PERF_LOG

#include <Logging.h>
#include <esp_timer.h>

#include <cstdint>

#define PERF_DEFINE_MARK(name) inline volatile int64_t perfMark_##name = 0;
#define PERF_NOW_US() (static_cast<long long>(esp_timer_get_time()))
#define PERF_MARK(name) (perfMark_##name = esp_timer_get_time())
#define PERF_PENDING(name) (perfMark_##name != 0)
#define PERF_CLEAR(name) (perfMark_##name = 0)
#define PERF_ELAPSED(name) (perfMark_##name == 0 ? 0LL : static_cast<long long>(esp_timer_get_time() - perfMark_##name))
#define PERF_LAP(from, label) LOG_INF("PERF", "%s: %lld us", label, PERF_ELAPSED(from))

namespace perf_detail {
struct Scope {
  const char* name;
  int64_t start;
  explicit Scope(const char* n) : name(n), start(esp_timer_get_time()) {}
  ~Scope() { LOG_INF("PERF", "%s: %lld us", name, static_cast<long long>(esp_timer_get_time() - start)); }
};
}  // namespace perf_detail
#define PERF_CONCAT2(a, b) a##b
#define PERF_CONCAT(a, b) PERF_CONCAT2(a, b)
#define PERF_SCOPE(name) perf_detail::Scope PERF_CONCAT(perfScope_, __LINE__)(name)

#else

#define PERF_DEFINE_MARK(name)
#define PERF_NOW_US() 0LL
#define PERF_MARK(name) ((void)0)
#define PERF_PENDING(name) false
#define PERF_CLEAR(name) ((void)0)
#define PERF_ELAPSED(name) 0LL
#define PERF_LAP(from, label) ((void)0)
#define PERF_SCOPE(name) ((void)0)

#endif

#if CROSSPOINT_PERF_LOG
// Marks used by the reader (declared even when logging is on only).
PERF_DEFINE_MARK(turn_input)
PERF_DEFINE_MARK(turn_draw)
PERF_DEFINE_MARK(turn_done)
PERF_DEFINE_MARK(chapter_open)
#endif
