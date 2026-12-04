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
// kSampleEvery, and Report scales the sampled calls' time to the calls they stand for.
// Calls are always counted exactly.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace vita_profile {

constexpr uint32_t kExactCalls = 64;
// 0.46.0 test 89: was 16, each sampled call weighted by it. A site called a multiple of 2, 4 or 8
// times a frame sampled the same few calls of each frame only (CGuiFrame's drawWarped, 8 a frame:
// always the first), and a window ending a call or two past a sample still counted it 16 times
// (the GUI frames, 3 a frame and some 66 a window: one call counted as 16). A prime stride turns
// the sampled call round the frame, and Report scales the samples' time to the calls after the
// exact ones (exact time + sampled time * (calls - exact) / samples), as the [think] scopes have
// since test 87.
constexpr uint32_t kSampleEvery = 17;

struct Site {
  const char* name;
  // Apart for the main thread and the others: the exactly timed calls' time and number, the sampled
  // calls' time (as measured) and number, and every call. A sparse zone's samples (below), weighted
  // by kSparseEvery, go in as exact time and calls, with no exact count.
  std::atomic<uint64_t> mainNs{0};
  std::atomic<uint64_t> otherNs{0};
  std::atomic<uint32_t> mainCalls{0};
  std::atomic<uint32_t> otherCalls{0};
  std::atomic<uint32_t> mainExact{0};
  std::atomic<uint32_t> otherExact{0};
  std::atomic<uint64_t> mainSampleNs{0};
  std::atomic<uint64_t> otherSampleNs{0};
  std::atomic<uint32_t> mainSamples{0};
  std::atomic<uint32_t> otherSamples{0};
  std::atomic<uint32_t> sequence{0}; // calls this report window, for sampling
  // 0.46.0 test 89: where the sampling stride stands as a window begins, carried on from the last
  // (Report): restarted with each window, the first sample after the exact calls fell on the same
  // call of the frame every window (drawWarped's first, a cheap one, twice in 9 samples).
  std::atomic<uint32_t> phase{0};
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
      m_kind = n < kExactCalls ? kExact
                               : ((n - kExactCalls + site.phase.load(std::memory_order_relaxed)) % kSampleEvery == 0
                                      ? kSampled
                                      : kCounted);
      if (m_kind != kCounted) {
        m_start = NowNs();
      }
    }
  }
  ~Zone() {
    if (m_site == nullptr) {
      return;
    }
    const uint64_t elapsed = m_kind != kCounted ? NowNs() - m_start : 0;
    const bool main = IsMainThread();
    (main ? m_site->mainCalls : m_site->otherCalls).fetch_add(1, std::memory_order_relaxed);
    if (m_kind == kExact) {
      (main ? m_site->mainNs : m_site->otherNs).fetch_add(elapsed, std::memory_order_relaxed);
      (main ? m_site->mainExact : m_site->otherExact).fetch_add(1, std::memory_order_relaxed);
    } else if (m_kind == kSampled) {
      (main ? m_site->mainSampleNs : m_site->otherSampleNs).fetch_add(elapsed, std::memory_order_relaxed);
      (main ? m_site->mainSamples : m_site->otherSamples).fetch_add(1, std::memory_order_relaxed);
    }
  }
  Zone(const Zone&) = delete;
  Zone& operator=(const Zone&) = delete;

private:
  enum Kind : uint8_t { kCounted, kExact, kSampled };
  Site* m_site;
  uint64_t m_start = 0;
  Kind m_kind = kCounted;
};

// 0.46.0 test 79: a zone for code run thousands of times a frame (each surface's draw): one call in
// kSparseEvery is timed and counted, weighted by it; the others pay an increment of a plain counter
// and a test, where a Zone's two atomics a call were too dear there. For the main thread's per-draw
// code (the counter is no atomic: calls from two threads at once miscount the sampling, no more).
// 0.46.0 test 89: was 32 (a mask). A site called an even number of times a frame sampled half its
// calls only, the same half every frame (the HUD's 38 model widgets), and an odd number sampled
// each call on frames of one parity only, blind to costs that come every other frame. A prime,
// counted up to: a count two threads leave past it samples at once and starts again.
constexpr uint32_t kSparseEvery = 31;

class SparseZone {
public:
  SparseZone(Site& site, uint32_t& counter) noexcept {
    if (++counter < kSparseEvery) {
      return;
    }
    counter = 0;
    if (!Enabled()) {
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

// 0.46.0 test 89: a zone timed at every call, for a few calls a frame whose rare dear ones a sample
// would miss (the HUD's eased warp and its parts, 8 calls a frame, for the helmet's spikes).
class ExactZone {
public:
  explicit ExactZone(Site& site) noexcept : m_site(Enabled() ? &site : nullptr) {
    if (m_site != nullptr) {
      if (!site.linked.load(std::memory_order_acquire)) {
        Link(site);
      }
      m_start = NowNs();
    }
  }
  ~ExactZone() {
    if (m_site == nullptr) {
      return;
    }
    const uint64_t elapsed = NowNs() - m_start;
    const bool main = IsMainThread();
    (main ? m_site->mainCalls : m_site->otherCalls).fetch_add(1, std::memory_order_relaxed);
    (main ? m_site->mainNs : m_site->otherNs).fetch_add(elapsed, std::memory_order_relaxed);
    (main ? m_site->mainExact : m_site->otherExact).fetch_add(1, std::memory_order_relaxed);
  }
  ExactZone(const ExactZone&) = delete;
  ExactZone& operator=(const ExactZone&) = delete;

private:
  Site* m_site;
  uint64_t m_start = 0;
};

// 0.46.0 test 121 ("the door stutter"): a zone timed at every call, as ExactZone, whose main-thread
// time also goes to the frame's [hitch] line (main.cpp, TakeHitch): for the rare dear stages a long
// frame is looked into for (an area's setup, a door's room made visible, a resource made at once).
// Its frame totals are the main thread's alone, kept beside the call site, and linked into a list of
// their own on their first use there.
struct HitchSite {
  const char* name;
  uint64_t frameNs = 0;
  uint32_t frameCalls = 0;
  bool linked = false;
  HitchSite* next = nullptr;

  explicit HitchSite(const char* siteName) noexcept : name(siteName) {}
};
// Main thread.
void LinkHitch(HitchSite& site) noexcept;

class HitchZone {
public:
  HitchZone(Site& site, HitchSite& hitch) noexcept : m_site(Enabled() ? &site : nullptr), m_hitch(&hitch) {
    if (m_site != nullptr && !site.linked.load(std::memory_order_acquire)) {
      Link(site);
    }
    m_start = NowNs();
  }
  ~HitchZone() {
    const uint64_t elapsed = NowNs() - m_start;
    const bool main = IsMainThread();
    if (m_site != nullptr) {
      (main ? m_site->mainCalls : m_site->otherCalls).fetch_add(1, std::memory_order_relaxed);
      (main ? m_site->mainNs : m_site->otherNs).fetch_add(elapsed, std::memory_order_relaxed);
      (main ? m_site->mainExact : m_site->otherExact).fetch_add(1, std::memory_order_relaxed);
    }
    if (main) {
      if (!m_hitch->linked) {
        LinkHitch(*m_hitch);
      }
      m_hitch->frameNs += elapsed;
      ++m_hitch->frameCalls;
    }
  }
  HitchZone(const HitchZone&) = delete;
  HitchZone& operator=(const HitchZone&) = delete;

private:
  Site* m_site;
  HitchSite* m_hitch;
  uint64_t m_start = 0;
};

// 0.46.0 test 121: the most a hitch zone's site took on the main thread this frame (zones nest, so
// this is the outermost's), its totals left as they are.
uint64_t HitchMax() noexcept;
// 0.46.0 test 121: with `out`, this frame's hitch zones over `floorNs`, the most first (at most 16),
// written there as "name ms (calls)" items joined by ", " (cut short at `size`, "..." at the end);
// every site's frame totals cleared either way. Main thread, once a frame.
void TakeHitch(char* out, size_t size, uint64_t floorNs) noexcept;

} // namespace vita_profile

#define VITA_ZONE_CAT2(a, b) a##b
#define VITA_ZONE_CAT(a, b) VITA_ZONE_CAT2(a, b)
#define VITA_ZONE(name)                                                                                                \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  ::vita_profile::Zone VITA_ZONE_CAT(vitaZone_, __LINE__) { VITA_ZONE_CAT(vitaZoneSite_, __LINE__) }
#define VITA_ZONE_EXACT(name)                                                                                          \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  ::vita_profile::ExactZone VITA_ZONE_CAT(vitaZone_, __LINE__) { VITA_ZONE_CAT(vitaZoneSite_, __LINE__) }
#define VITA_ZONE_SPARSE(name)                                                                                         \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  static uint32_t VITA_ZONE_CAT(vitaZoneCount_, __LINE__) = 0;                                                         \
  ::vita_profile::SparseZone VITA_ZONE_CAT(vitaZone_, __LINE__) {                                                      \
    VITA_ZONE_CAT(vitaZoneSite_, __LINE__), VITA_ZONE_CAT(vitaZoneCount_, __LINE__)                                    \
  }
// 0.46.0 test 121: a hitch zone (HitchZone): timed at every call, its main-thread time also in the
// frame's [hitch] line.
#define VITA_ZONE_HITCH(name)                                                                                          \
  static ::vita_profile::Site VITA_ZONE_CAT(vitaZoneSite_, __LINE__){name};                                            \
  static ::vita_profile::HitchSite VITA_ZONE_CAT(vitaHitchSite_, __LINE__){name};                                      \
  ::vita_profile::HitchZone VITA_ZONE_CAT(vitaZone_, __LINE__) {                                                       \
    VITA_ZONE_CAT(vitaZoneSite_, __LINE__), VITA_ZONE_CAT(vitaHitchSite_, __LINE__)                                    \
  }
