#pragma once

// PS Vita: Tracy's headers, with its CPU zones sent to the Vita zone profiler
// (vita_zone_profile.hpp). Found before Tracy's own include directory, which
// #include_next reaches; the rest of Tracy stays compiled out (TRACY_ENABLE is off).

#include_next <tracy/Tracy.hpp>

#include "../vita_zone_profile.hpp"

#undef ZoneScoped
#undef ZoneScopedN
#undef ZoneScopedS
#define ZoneScoped VITA_ZONE(__func__)
#define ZoneScopedN(name) VITA_ZONE(name)
#define ZoneScopedS(depth) VITA_ZONE(__func__)
// 0.46.0 test 82: for code run thousands of times a frame (the FIFO processor's per-draw functions):
// one call in kSparseEvery timed and counted (VITA_ZONE_SPARSE), where a zone's three atomics a call
// came to some 1.5 ms of the FIFO processor's frame in Chozo Ruins' Main Plaza. Elsewhere (no shim)
// the files that use it define it as ZoneScoped.
#define ZoneScopedSparse VITA_ZONE_SPARSE(__func__)
