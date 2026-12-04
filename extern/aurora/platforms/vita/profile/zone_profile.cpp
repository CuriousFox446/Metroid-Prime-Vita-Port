#include "vita_zone_profile.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#else
#include <chrono>
#include <thread>
#endif

namespace vita_profile {
namespace {
std::atomic<Site*> g_sites{nullptr};
#if defined(__vita__)
pthread_t g_mainThread{};
// 0.46.0 test 78: the main thread's stack, [low, high): a zone's thread is told by an address on
// its own stack, where pthread_self was a lookup in every zone's end (some 1,500 a frame).
uintptr_t g_mainStackLow = 0;
uintptr_t g_mainStackHigh = 0;
#else
std::thread::id g_mainThread{};
#endif
std::atomic<bool> g_mainSet{false};
// 0.46.0 test 87: a span of report windows (BeginSpan): on, the windows still to leave out first, and
// the frames and windows added. The thread that reports.
bool g_spanOn = false;
uint32_t g_spanSkip = 0;
uint64_t g_spanFrames = 0;
uint32_t g_spanWindows = 0;

// 0.46.0 test 121: the hitch zones' sites (HitchZone), linked on the main thread on their first use.
HitchSite* g_hitchSites = nullptr;

bool ReadEnabled() {
  const char* value = std::getenv("MP_PROFILE");
  return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}
} // namespace

uint64_t NowNs() noexcept {
#if defined(__vita__)
  // Microseconds; the difference of two floored readings is unbiased on average.
  return sceKernelGetProcessTimeWide() * 1000ull;
#else
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
#endif
}

bool Enabled() noexcept {
  static const bool enabled = ReadEnabled();
  return enabled;
}

bool IsMainThread() noexcept {
  if (!g_mainSet.load(std::memory_order_acquire)) {
    return false;
  }
#if defined(__vita__)
  if (g_mainStackHigh != 0) {
    volatile char probe = 0;
    const auto here = reinterpret_cast<uintptr_t>(&probe);
    return here >= g_mainStackLow && here < g_mainStackHigh;
  }
  return pthread_equal(pthread_self(), g_mainThread) != 0;
#else
  return std::this_thread::get_id() == g_mainThread;
#endif
}

void SetMainThread() noexcept {
#if defined(__vita__)
  g_mainThread = pthread_self();
  SceKernelThreadInfo info{};
  info.size = sizeof(info);
  volatile char probe = 0;
  const auto here = reinterpret_cast<uintptr_t>(&probe);
  if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 && info.stack != nullptr && info.stackSize > 0) {
    const auto low = reinterpret_cast<uintptr_t>(info.stack);
    const uintptr_t high = low + static_cast<uintptr_t>(info.stackSize);
    // The range must hold this very frame, or it is not this thread's stack.
    if (here >= low && here < high) {
      g_mainStackLow = low;
      g_mainStackHigh = high;
    }
  }
#else
  g_mainThread = std::this_thread::get_id();
#endif
  g_mainSet.store(true, std::memory_order_release);
}

void Link(Site& site) noexcept {
  bool expected = false;
  if (!site.linked.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return; // another thread linked it first
  }
  Site* head = g_sites.load(std::memory_order_relaxed);
  do {
    site.next = head;
  } while (!g_sites.compare_exchange_weak(head, &site, std::memory_order_release, std::memory_order_relaxed));
}

void Report(uint32_t frames, void (*write)(const char* line)) {
  if (!Enabled() || frames == 0 || write == nullptr) {
    return;
  }
  if (!g_mainSet.load(std::memory_order_acquire)) {
    SetMainThread();
  }
  struct Row {
    const char* name;
    uint64_t ns;
    uint32_t calls;
  };
  std::vector<Row> main, other;
  const bool spanCounts = g_spanOn && g_spanSkip == 0;
  // 0.46.0 test 89: the window's time is the exactly timed calls' plus the sampled calls' scaled to
  // the calls after the exact ones; a sparse zone's are weighted already (no exact count, no
  // samples), and a thread with calls after the exact ones but none of the samples (a site the two
  // kinds of thread share) takes the exact calls' mean for them.
  const auto estimate = [](uint64_t exactNs, uint32_t exact, uint64_t sampleNs, uint32_t samples,
                           uint32_t calls) {
    uint64_t ns = exactNs;
    if (calls > exact) {
      const uint64_t rest = calls - exact;
      if (samples != 0) {
        ns += sampleNs * rest / samples;
      } else if (exact != 0) {
        ns += exactNs * rest / exact;
      }
    }
    return ns;
  };
  for (Site* site = g_sites.load(std::memory_order_acquire); site != nullptr; site = site->next) {
    const uint32_t mainCalls = site->mainCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t mainExactNs = site->mainNs.exchange(0, std::memory_order_relaxed);
    const uint32_t mainExact = site->mainExact.exchange(0, std::memory_order_relaxed);
    const uint64_t mainSampleNs = site->mainSampleNs.exchange(0, std::memory_order_relaxed);
    const uint32_t mainSamples = site->mainSamples.exchange(0, std::memory_order_relaxed);
    const uint32_t otherCalls = site->otherCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t otherExactNs = site->otherNs.exchange(0, std::memory_order_relaxed);
    const uint32_t otherExact = site->otherExact.exchange(0, std::memory_order_relaxed);
    const uint64_t otherSampleNs = site->otherSampleNs.exchange(0, std::memory_order_relaxed);
    const uint32_t otherSamples = site->otherSamples.exchange(0, std::memory_order_relaxed);
    const uint32_t sequence = site->sequence.exchange(0, std::memory_order_relaxed);
    if (sequence > kExactCalls) {
      site->phase.store((site->phase.load(std::memory_order_relaxed) + (sequence - kExactCalls)) % kSampleEvery,
                        std::memory_order_relaxed);
    }
    const uint64_t mainNs = estimate(mainExactNs, mainExact, mainSampleNs, mainSamples, mainCalls);
    const uint64_t otherNs = estimate(otherExactNs, otherExact, otherSampleNs, otherSamples, otherCalls);
    if (spanCounts) {
      site->spanMainNs += mainNs;
      site->spanMainCalls += mainCalls;
      site->spanOtherNs += otherNs;
      site->spanOtherCalls += otherCalls;
    }
    if (mainCalls != 0) {
      main.push_back({site->name, mainNs, mainCalls});
    }
    if (otherCalls != 0) {
      other.push_back({site->name, otherNs, otherCalls});
    }
  }
  if (g_spanOn) {
    if (g_spanSkip != 0) {
      --g_spanSkip;
    } else {
      g_spanFrames += frames;
      ++g_spanWindows;
    }
  }
  const auto byTime = [](const Row& a, const Row& b) { return a.ns > b.ns; };
  std::sort(main.begin(), main.end(), byTime);
  std::sort(other.begin(), other.end(), byTime);
  const double perFrame = 1.0 / static_cast<double>(frames);
  char line[512];
  // Room for the game tick's zones beside the draw's, and for the tick's parts within them (the
  // player's input, the HUD, the camera: 0.42.0 test 12).
  constexpr size_t kMainRows = 48;
  for (size_t i = 0; i < main.size() && i < kMainRows; ++i) {
    std::snprintf(line, sizeof(line), "[zones]   %6.2f ms %7.1f calls  %s\n",
                  static_cast<double>(main[i].ns) / 1e6 * perFrame, main[i].calls * perFrame, main[i].name);
    write(line);
  }
  constexpr size_t kOtherRows = 12;
  for (size_t i = 0; i < other.size() && i < kOtherRows; ++i) {
    std::snprintf(line, sizeof(line), "[zones] other %6.2f ms %7.1f calls  %s\n",
                  static_cast<double>(other[i].ns) / 1e6 * perFrame, other[i].calls * perFrame, other[i].name);
    write(line);
  }
}

void BeginSpan(uint32_t skip) noexcept {
  for (Site* site = g_sites.load(std::memory_order_acquire); site != nullptr; site = site->next) {
    site->spanMainNs = site->spanOtherNs = 0;
    site->spanMainCalls = site->spanOtherCalls = 0;
  }
  g_spanOn = true;
  g_spanSkip = skip;
  g_spanFrames = 0;
  g_spanWindows = 0;
}

void EndSpan(const char* label, void (*write)(const char* line)) noexcept {
  if (!g_spanOn) {
    return;
  }
  g_spanOn = false;
  if (!Enabled() || write == nullptr || g_spanFrames == 0) {
    return;
  }
  struct Row {
    const char* name;
    uint64_t ns;
    uint64_t calls;
  };
  std::vector<Row> main, other;
  for (Site* site = g_sites.load(std::memory_order_acquire); site != nullptr; site = site->next) {
    if (site->spanMainCalls != 0) {
      main.push_back({site->name, site->spanMainNs, site->spanMainCalls});
    }
    if (site->spanOtherCalls != 0) {
      other.push_back({site->name, site->spanOtherNs, site->spanOtherCalls});
    }
  }
  const auto byTime = [](const Row& a, const Row& b) { return a.ns > b.ns; };
  std::sort(main.begin(), main.end(), byTime);
  std::sort(other.begin(), other.end(), byTime);
  const double perFrame = 1.0 / static_cast<double>(g_spanFrames);
  char line[512];
  std::snprintf(line, sizeof(line),
                "[szone] %s: %llu frames (%u report windows, the first after it began left out): the game "
                "thread's zones over 0.01 ms a frame, then the other threads' busiest\n",
                label, static_cast<unsigned long long>(g_spanFrames), g_spanWindows);
  write(line);
  constexpr size_t kMainRows = 400;
  for (size_t i = 0; i < main.size() && i < kMainRows; ++i) {
    const double ms = static_cast<double>(main[i].ns) / 1e6 * perFrame;
    if (ms < 0.01) {
      break;
    }
    std::snprintf(line, sizeof(line), "[szone]   %8.3f ms %8.2f calls  %s\n", ms,
                  static_cast<double>(main[i].calls) * perFrame, main[i].name);
    write(line);
  }
  constexpr size_t kOtherRows = 24;
  for (size_t i = 0; i < other.size() && i < kOtherRows; ++i) {
    std::snprintf(line, sizeof(line), "[szone] other %8.3f ms %8.2f calls  %s\n",
                  static_cast<double>(other[i].ns) / 1e6 * perFrame, static_cast<double>(other[i].calls) * perFrame,
                  other[i].name);
    write(line);
  }
}

void LinkHitch(HitchSite& site) noexcept {
  site.linked = true;
  site.next = g_hitchSites;
  g_hitchSites = &site;
}

uint64_t HitchMax() noexcept {
  uint64_t most = 0;
  for (const HitchSite* site = g_hitchSites; site != nullptr; site = site->next) {
    most = std::max(most, site->frameNs);
  }
  return most;
}

void TakeHitch(char* out, size_t size, uint64_t floorNs) noexcept {
  if (out != nullptr && size != 0) {
    out[0] = '\0';
    constexpr uint32_t kTop = 16;
    HitchSite* top[kTop];
    uint32_t count = 0;
    for (HitchSite* site = g_hitchSites; site != nullptr; site = site->next) {
      if (site->frameCalls == 0 || site->frameNs < floorNs) {
        continue;
      }
      uint32_t at;
      if (count < kTop) {
        at = count++;
      } else if (site->frameNs > top[kTop - 1]->frameNs) {
        at = kTop - 1;
      } else {
        continue;
      }
      while (at > 0 && top[at - 1]->frameNs < site->frameNs) {
        top[at] = top[at - 1];
        --at;
      }
      top[at] = site;
    }
    size_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const int n = std::snprintf(out + used, size - used, "%s%s %.1f (%u)", i == 0 ? "" : ", ", top[i]->name,
                                  static_cast<double>(top[i]->frameNs) / 1e6, top[i]->frameCalls);
      if (n < 0 || used + static_cast<size_t>(n) >= size) {
        if (size >= 4) {
          std::memcpy(out + size - 4, "...", 4);
        }
        break;
      }
      used += static_cast<size_t>(n);
    }
  }
  for (HitchSite* site = g_hitchSites; site != nullptr; site = site->next) {
    site->frameNs = 0;
    site->frameCalls = 0;
  }
}

} // namespace vita_profile
