// The entities' Think and PreThink by class: the profile report's [think] lines (see
// port_profile.h). The zone profiler times "SM: Think (all entities)" as one; this says which
// classes its 4 ms a tick go to in a heavy room (0.42.0 test 11).

#include "port_profile.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace PortThinkProfile {
// What each call reads first (`info`, its pass's `calls`) together; the times after; the span's last.
struct Type {
  const std::type_info* info = nullptr;
  uint32_t calls[kPassCount] = {};    // calls this report window
  bool cheap[kPassCount] = {};        // its calls under kCheapNs on average the window before
  uint64_t exactNs[kPassCount] = {};  // the window's first calls' time (as many as `first` says)
  uint64_t sampleNs[kPassCount] = {}; // the sampled calls' time
  uint32_t samples[kPassCount] = {};  // and how many were sampled
  // The windows of a span (BeginSpan, EndSpan: the probe's sections), their estimates added up.
  uint64_t spanNs[kPassCount] = {};
  uint64_t spanCalls[kPassCount] = {};
};

namespace {
// A class's pass has the first calls of a report window timed, then one call in so many from there on,
// the rest's time their samples' mean times the calls they stand for (estimate). A timed call is two
// readings of the clock (a kernel call, 0.73 us apiece), and most of the calls are the scripts' cheap
// ones by the thousand (waypoints, sounds, timers, debris: under a microsecond each, some 3,000 a
// frame in Magmoor's Lava Lake): 0.46.0 test 87 times a pass whose calls averaged under kCheapNs the
// window before its first kCheapExact calls, then one in kCheapEvery; the others as before, the first
// kExactCalls, then one in kSampleEvery (offline, ~/scratch/profiler: their error as it was, the cheap
// ones' a few percent of their small totals). Calls are still counted one by one.
// 0.46.0 test 89: the strides were 8 and 32. A class with a multiple of 8 entities a tick (Hydra's
// space pirates, in list order every tick) had the same entity sampled every time, its cost standing
// for all of them. Primes turn the sampled entity round the list.
constexpr uint32_t kExactCalls = 32;
constexpr uint32_t kSampleEvery = 7;
constexpr uint32_t kCheapExact = 4;
constexpr uint32_t kCheapEvery = 31;
constexpr uint64_t kCheapNs = 2000;
constexpr uint32_t kUntimed = 0, kExact = 1, kSampled = 2; // Scope::m_weight

// By the type_info's address, open addressing: the game has a few hundred entity classes. Game
// thread only, as Think is.
constexpr size_t kSlots = 1024;
Type sTypes[kSlots];

// A span of report windows (BeginSpan): on, the windows still to leave out first, and the frames of
// the ones added.
bool sSpanOn = false;
uint32_t sSpanSkip = 0;
uint64_t sSpanFrames = 0;

Type* find(const std::type_info* info) noexcept {
  size_t i = (reinterpret_cast<uintptr_t>(info) >> 3) & (kSlots - 1);
  for (size_t n = 0; n < kSlots; ++n, i = (i + 1) & (kSlots - 1)) {
    if (sTypes[i].info == info) {
      return &sTypes[i];
    }
    if (sTypes[i].info == nullptr) {
      sTypes[i].info = info;
      return &sTypes[i];
    }
  }
  return nullptr;
}

// A class's time in a pass this window: its first calls' as timed, the others' as their samples' mean
// has it (a class past its exact calls has a sample: the first one after them is one).
uint64_t estimate(const Type& type, int pass) noexcept {
  const uint32_t calls = type.calls[pass];
  const uint32_t exact = std::min(calls, type.cheap[pass] ? kCheapExact : kExactCalls);
  uint64_t ns = type.exactNs[pass];
  if (calls > exact && type.samples[pass] != 0) {
    ns += type.sampleNs[pass] * (calls - exact) / type.samples[pass];
  }
  return ns;
}

// An Itanium-mangled class name as written: "13CScriptEffect" is CScriptEffect; a nested one
// stays mangled.
const char* readable(const char* mangled) noexcept {
  const char* p = mangled;
  while (*p >= '0' && *p <= '9') {
    ++p;
  }
  return p != mangled && *p != '\0' ? p : mangled;
}

constexpr const char* kPassNames[kPassCount] = {"PreThink", "Think", "Move", "Touch"};
} // namespace

Scope::Scope(const std::type_info& type, Pass pass) noexcept {
  if (!vita_profile::Enabled()) {
    return;
  }
  Type* entry = find(&type);
  if (entry == nullptr) {
    return;
  }
  m_type = entry;
  m_pass = pass;
  const uint32_t n = entry->calls[pass]++;
  const bool cheap = entry->cheap[pass];
  const uint32_t first = cheap ? kCheapExact : kExactCalls;
  const uint32_t every = cheap ? kCheapEvery : kSampleEvery;
  m_weight = n < first ? kExact : ((n - first) % every == 0 ? kSampled : kUntimed);
  if (m_weight != kUntimed) {
    m_start = vita_profile::NowNs();
  }
}

Scope::~Scope() {
  if (m_type == nullptr || m_weight == kUntimed) {
    return;
  }
  const uint64_t elapsed = vita_profile::NowNs() - m_start;
  if (m_weight == kExact) {
    m_type->exactNs[m_pass] += elapsed;
  } else {
    m_type->sampleNs[m_pass] += elapsed;
    ++m_type->samples[m_pass];
  }
}

void Report(uint32_t frames, void (*write)(const char* line)) {
  if (frames == 0 || !vita_profile::Enabled()) {
    return;
  }
  struct Row {
    const Type* type;
    Pass pass;
    uint64_t ns;
  };
  const bool spanCounts = sSpanOn && sSpanSkip == 0;
  std::vector<Row> rows;
  for (Type& type : sTypes) {
    for (int pass = 0; type.info != nullptr && pass < kPassCount; ++pass) {
      if (type.calls[pass] != 0) {
        const uint64_t ns = estimate(type, pass);
        rows.push_back({&type, static_cast<Pass>(pass), ns});
        if (spanCounts) {
          type.spanNs[pass] += ns;
          type.spanCalls[pass] += type.calls[pass];
        }
        // How the next window times it: by this one's mean a call.
        type.cheap[pass] = ns < kCheapNs * type.calls[pass];
      }
    }
  }
  if (sSpanOn) {
    if (sSpanSkip != 0) {
      --sSpanSkip;
    } else {
      sSpanFrames += frames;
    }
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });
  constexpr size_t kShown = 20;
  char line[192];
  for (size_t i = 0; i < std::min(rows.size(), kShown); ++i) {
    const Row& row = rows[i];
    std::snprintf(line, sizeof(line), "[think] %8.3f ms %7.2f calls  %s %s\n",
                  static_cast<double>(row.ns) / 1e6 / frames,
                  static_cast<double>(row.type->calls[row.pass]) / frames, kPassNames[row.pass],
                  readable(row.type->info->name()));
    write(line);
  }
  for (Type& type : sTypes) {
    for (int pass = 0; pass < kPassCount; ++pass) {
      type.calls[pass] = 0;
      type.exactNs[pass] = 0;
      type.sampleNs[pass] = 0;
      type.samples[pass] = 0;
    }
  }
}

void BeginSpan(uint32_t skip) noexcept {
  for (Type& type : sTypes) {
    for (int pass = 0; pass < kPassCount; ++pass) {
      type.spanNs[pass] = 0;
      type.spanCalls[pass] = 0;
    }
  }
  sSpanOn = true;
  sSpanSkip = skip;
  sSpanFrames = 0;
}

void EndSpan(const char* label, void (*write)(const char* line)) noexcept {
  if (!sSpanOn) {
    return;
  }
  sSpanOn = false;
  if (!vita_profile::Enabled() || write == nullptr || sSpanFrames == 0) {
    return;
  }
  struct Row {
    const Type* type;
    Pass pass;
  };
  std::vector<Row> rows;
  for (const Type& type : sTypes) {
    for (int pass = 0; type.info != nullptr && pass < kPassCount; ++pass) {
      if (type.spanCalls[pass] != 0) {
        rows.push_back({&type, static_cast<Pass>(pass)});
      }
    }
  }
  std::sort(rows.begin(), rows.end(),
            [](const Row& a, const Row& b) { return a.type->spanNs[a.pass] > b.type->spanNs[b.pass]; });
  const double perFrame = 1.0 / static_cast<double>(sSpanFrames);
  char line[256];
  std::snprintf(line, sizeof(line), "[sthink] %s: %llu frames, the classes' passes over 0.01 ms a frame:\n", label,
                static_cast<unsigned long long>(sSpanFrames));
  write(line);
  constexpr size_t kShown = 60;
  for (size_t i = 0; i < std::min(rows.size(), kShown); ++i) {
    const Row& row = rows[i];
    const double ms = static_cast<double>(row.type->spanNs[row.pass]) / 1e6 * perFrame;
    if (ms < 0.01) {
      break;
    }
    std::snprintf(line, sizeof(line), "[sthink] %8.3f ms %8.2f calls  %s %s\n", ms,
                  static_cast<double>(row.type->spanCalls[row.pass]) * perFrame, kPassNames[row.pass],
                  readable(row.type->info->name()));
    write(line);
  }
}
} // namespace PortThinkProfile
