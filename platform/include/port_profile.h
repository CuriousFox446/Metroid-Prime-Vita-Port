#pragma once

// PORT_ZONE("name") marks a stage of the game's frame for the PS Vita build:
//  - the zone profiler (extern/aurora/platforms/vita/profile) times the rest of the
//    enclosing scope, reported with MP_PROFILE beside the [split] timing lines;
//  - while it runs, what the game sends through GX (immediate primitives, display
//    lists) is counted under its name (aurora_gx_set_source), reported as [gxsrc]
//    lines with MP_TRACE_TIMING. The innermost stage takes the count.
// PORT_ZONE_TIMED("name") only times: for helpers every stage calls (a model's surface
// draw, skinning), which would otherwise take every stage's count.
// PORT_THINK_SCOPE(entity, kThink or kPreThink) times one entity's Think or PreThink by its
// class (typeid), for the report's [think] lines.
// Elsewhere all are nothing.

#if defined(__vita__)
#include <vita_zone_profile.hpp>

#include <cstdint>
#include <typeinfo>

namespace PortThinkProfile {
// kMove: CGameCollision::Move in MovePlatforms/MoveDoors; kTouch: CrossTouchActors per actor
// (0.42.0 test 22: a fight's physics moves took 5 ms a tick in test 21).
enum Pass : uint8_t { kPreThink, kThink, kMove, kTouch, kPassCount };

// Times what its scope runs under the entity class `type`: a class's first calls in a report window,
// then one in seven, the rest estimated from those; a class whose calls averaged under 2 us the window
// before (the scripts' thousands), its first four, then one in 31 (0.46.0 test 87; the strides primes
// since test 89). Game thread only.
class Scope {
public:
  Scope(const std::type_info& type, Pass pass) noexcept;
  ~Scope();
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  struct Type* m_type = nullptr;
  uint64_t m_start = 0;
  uint32_t m_weight = 0; // untimed, timed exactly, or a sample (vita_think_profile.cpp)
  Pass m_pass = kThink;
};

// Writes, through `write`, the classes whose Think or PreThink took the most time per frame over
// `frames` frames ([think] lines: ms and calls a frame, the pass, the class). Resets the counts.
void Report(uint32_t frames, void (*write)(const char* line));
// 0.46.0 test 87: the report windows from the next Report's on added up, `skip` of them left out
// first (BeginSpan); then every class's pass of the span over 0.01 ms a frame written through
// `write` ([sthink] lines, after a heading naming `label`), and the span closed (EndSpan). For the
// probe's sections; the thread that calls Report.
void BeginSpan(uint32_t skip) noexcept;
void EndSpan(const char* label, void (*write)(const char* line)) noexcept;
} // namespace PortThinkProfile

namespace PortGxSource {
// The source index for a stage's name, 1-31, once per call site; 0 once all are taken.
uint32_t Register(const char* name);

class Scope {
public:
  explicit Scope(uint32_t source) noexcept;
  ~Scope();
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  uint32_t m_previous;
};

// Writes, through `write`, what each source sent per frame over `frames` frames, and the
// heap in use. Resets the counts.
void Report(uint32_t frames, void (*write)(const char* line));
} // namespace PortGxSource

#define PORT_ZONE(name)                                                                                                \
  VITA_ZONE(name);                                                                                                     \
  static const uint32_t VITA_ZONE_CAT(portGxSource_, __LINE__) = ::PortGxSource::Register(name);                       \
  ::PortGxSource::Scope VITA_ZONE_CAT(portGxScope_, __LINE__) { VITA_ZONE_CAT(portGxSource_, __LINE__) }
#define PORT_ZONE_TIMED(name) VITA_ZONE(name)
// 0.46.0 test 79: as PORT_ZONE_TIMED for code run thousands of times a frame on the game thread
// (each surface's draw): one call in 31 is timed, weighted (vita_profile::SparseZone).
#define PORT_ZONE_SPARSE(name) VITA_ZONE_SPARSE(name)
// 0.46.0 test 89: as PORT_ZONE_TIMED with every call timed, for a few calls a frame whose rare dear
// ones a sample would miss (vita_profile::ExactZone).
#define PORT_ZONE_EXACT(name) VITA_ZONE_EXACT(name)
// 0.46.0 test 121: as PORT_ZONE_EXACT, its main-thread time also listed in the frame's [hitch] line
// (main.cpp): for the rare dear stages a long frame is looked into for (an area's setup, a door's room
// made visible, a resource made at once). PORT_PROFILE_HITCH_MAX: the most one took this frame;
// PORT_PROFILE_TAKE_HITCH: those over a floor written out (out may be null), and all cleared.
#define PORT_ZONE_HITCH(name) VITA_ZONE_HITCH(name)
#define PORT_PROFILE_HITCH_MAX() ::vita_profile::HitchMax()
#define PORT_PROFILE_TAKE_HITCH(out, size, floorNs) ::vita_profile::TakeHitch(out, size, floorNs)
#define PORT_THINK_SCOPE(entity, pass)                                                                                 \
  ::PortThinkProfile::Scope VITA_ZONE_CAT(portThink_, __LINE__) { typeid(entity), ::PortThinkProfile::pass }
#define PORT_PROFILE_SET_MAIN_THREAD() ::vita_profile::SetMainThread()
#define PORT_PROFILE_REPORT(frames, write)                                                                             \
  do {                                                                                                                 \
    ::vita_profile::Report(frames, write);                                                                             \
    ::PortGxSource::Report(frames, write);                                                                             \
    ::PortThinkProfile::Report(frames, write);                                                                         \
  } while (0)
// 0.46.0 test 87: a span of report windows (the probe's sections), its zones and classes listed whole
// at its end ([szone], [sthink]).
#define PORT_PROFILE_SPAN_BEGIN(skip)                                                                                  \
  do {                                                                                                                 \
    ::vita_profile::BeginSpan(skip);                                                                                   \
    ::PortThinkProfile::BeginSpan(skip);                                                                               \
  } while (0)
#define PORT_PROFILE_SPAN_END(label, write)                                                                            \
  do {                                                                                                                 \
    ::vita_profile::EndSpan(label, write);                                                                             \
    ::PortThinkProfile::EndSpan(label, write);                                                                         \
  } while (0)
#else
#define PORT_ZONE(name)
#define PORT_ZONE_TIMED(name)
#define PORT_ZONE_SPARSE(name)
#define PORT_ZONE_EXACT(name)
#define PORT_ZONE_HITCH(name)
#define PORT_PROFILE_HITCH_MAX() 0ull
#define PORT_PROFILE_TAKE_HITCH(out, size, floorNs) static_cast< void >(0)
#define PORT_THINK_SCOPE(entity, pass)
#define PORT_PROFILE_SET_MAIN_THREAD()
#define PORT_PROFILE_REPORT(frames, write)
#define PORT_PROFILE_SPAN_BEGIN(skip)
#define PORT_PROFILE_SPAN_END(label, write)
#endif
