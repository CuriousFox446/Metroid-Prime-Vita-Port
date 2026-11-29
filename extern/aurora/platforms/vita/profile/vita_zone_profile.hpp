#pragma once

// A small zone profiler for the PS Vita build, which has no Tracy: VITA_ZONE(name)
// times the rest of its scope and adds it to a per-call-site record, kept apart for
// the main thread and the others. Report() writes the zones that took the most main
// thread time since its last call, per frame. Aurora's own Tracy zones (ZoneScoped,
// ZoneScopedN) come here through the tracy/Tracy.hpp shim beside this file; the game
// marks its stages with PORT_ZONE (platform/include/port_profile.h).
//
// Times are inclusive (a zone counts the zones inside it). Reading the Vita's clock is a
// kernel call, which per-draw zones (thousands a frame) made dominate what they measured;
// so each site times its first kExactCalls calls in a report window, then one call in
// kSampleEvery, weighted by kSampleEvery. Calls are always counted exactly.

#include <atomic>
#include <cstdint>

namespace vita_profile {

constexpr uint32_t kExactCalls = 64;
constexpr uint32_t kSampleEvery = 16;

struct Site {
  const char* name;
  std::atomic<uint64_t> mainNs{0};
  std::atomic<uint64_t> otherNs{0};
  std::atomic<uint32_t> mainCalls{0};
  std::atomic<uint32_t> otherCalls{0};
  std::atomic<uint32_t> sequence{0}; // calls this report window, for sampling
  std::atomic<bool> linked{false};
  Site* next = nullptr;
  // 0.46.0 test 87: a span of report windows (BeginSpan, EndSpan), added up as Report takes each
  // window's, by the thread that reports.
  uint64_t spanMainNs = 0;
  uint64_t spanOtherNs = 0;
  uint64_t spanMainCalls = 0;
  uint64_t spanOtherCalls = 0;

  explicit Site(const char* siteName) noexcept : name(siteName) {}
};

uint64_t NowNs() noexcept;
bool Enabled() noexcept;
bool IsMainThread() noexcept;
// Adds a site to the list Report walks; once per site, on its first use.
void Link(Site& site) noexcept;
// The thread whose time Report lists; the first caller of Report otherwise.
void SetMainThread() noexcept;
// Writes the main thread's top zones since the last call, as milliseconds and calls
// per frame over `frames` frames, through `write` (one call per line), then the busiest
// zones on other threads ("[zones] other"). Resets the counts.
void Report(uint32_t frames, void (*write)(const char* line));
// 0.46.0 test 87: the report windows from the next Report's on added up, `skip` of them left out first
// (BeginSpan); then the span's every main-thread zone over 0.01 ms a frame and the other threads'
// busiest written through `write` ([szone] lines, after a heading naming `label` and its frames), and
// the span closed (EndSpan). For the probe's sections, whose zones below the top 48 a window lists
// were out of sight; the thread that calls Report.
void BeginSpan(uint32_t skip) noexcept;
void EndSpan(const char* label, void (*write)(const char* line)) noexcept;

class Zone {
public:
  explicit Zone(Site& site) noexcept : m_site(Enabled() ? &site : nullptr) {
    if (m_site != nullptr) {
      if (!site.linked.load(std::memory_order_acquire)) {
        Link(site);
      }
      const uint32_t n = site.sequence.fetch_add(1, std::memory_order_relaxed);
      m_weight = n < kExactCalls ? 1 : (n % kSampleEvery == 0 ? kSampleEvery : 0);
      if (m_weight != 0) {
        m_start = NowNs();
      }
    }
  }
  ~Zone() {
    if (m_site == nullptr) {
      return;
    }
    const uint64_t elapsed = m_weight != 0 ? (NowNs() - m_start) * m_weight : 0;
    if (IsMainThread()) {
      m_site->mainNs.fetch_add(elapsed, std::memory_order_relaxed);
      m_site->mainCalls.fetch_add(1, std::memory_order_relaxed);
    } else {
      m_site->otherNs.fetch_add(elapsed, std::memory_order_relaxed);
      m_site->otherCalls.fetch_add(1, std::memory_order_relaxed);
    }
  }
  Zone(const Zone&) = delete;
  Zone& operator=(const Zone&) = delete;

private:
  Site* m_site;
  uint64_t m_start = 0;
  uint32_t m_weight = 0;
};

// 0.46.0 test 79: a zone for code run thousands of times a frame (each surface's draw): one call in
// kSparseEvery is timed and counted, weighted by it; the others pay an increment of a plain counter
// and a test, where a Zone's two atomics a call were too dear there. For the main thread's per-draw
// code (the counter is no atomic: calls from two threads at once miscount the sampling, no more).
constexpr uint32_t kSparseEvery = 32;

class SparseZone {
public:
  SparseZone(Site& site, uint32_t& counter) noexcept {
    if ((++counter & (kSparseEvery - 1)) != 0 || !Enabled()) {
      return;
    }
    m_site = &site;
    if (!site.linked.load(std::memory_order_acquire)) {
      Link(site);
    }
    m_start = NowNs();
  }
  ~SparseZone() {
    if (m_site == nullptr) {
      return;
    }
    const uint64_t elapsed = (NowNs() - m_start) * kSparseEvery;
    if (IsMainThread()) {
      m_site->mainNs.fetch_add(elapsed, std::memory_order_relaxed);
      m_site->mainCalls.fetch_add(kSparseEvery, std::memory_order_relaxed);
    } else {
      m_site->otherNs.fetch_add(elapsed, std::memory_order_relaxed);
      m_site->otherCalls.fetch_add(kSparseEvery, std::memory_order_relaxed);
    }
  }
  SparseZone(const SparseZone&) = delete;
  SparseZone& operator=(const SparseZone&) = delete;

private:
  Site* m_site = nullptr;
  uint64_t m_start = 0;
};

} // namespace vita_profile

#define VITA_ZONE_CAT2(a, b) a##b
#define VITA_ZONE_CAT(a, b) VITA_ZONE_CAT2(a, b)
#define VITA_ZONE(name)                                                                                                \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  ::vita_profile::Zone VITA_ZONE_CAT(vitaZone_, __LINE__) { VITA_ZONE_CAT(vitaZoneSite_, __LINE__) }
#define VITA_ZONE_SPARSE(name)                                                                                         \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  static uint32_t VITA_ZONE_CAT(vitaZoneCount_, __LINE__) = 0;                                                         \
  ::vita_profile::SparseZone VITA_ZONE_CAT(vitaZone_, __LINE__) {                                                      \
    VITA_ZONE_CAT(vitaZoneSite_, __LINE__), VITA_ZONE_CAT(vitaZoneCount_, __LINE__)                                    \
  }
