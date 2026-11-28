#pragma once

#include <aurora/time.hpp>

#include <cstdint>

namespace aurora::time::internal {

enum class PauseReason : uint32_t {
  Window = 1u << 0,
  Surface = 1u << 1,
  Background = 1u << 2,
};

void set_pause_reason(PauseReason reason, bool paused) noexcept;

using NowFunction = native_clock::time_point (*)() noexcept;

// Test hooks
void set_now_function(NowFunction function) noexcept;
void reset() noexcept;

// 0.46.0 test 78 (PS Vita): the game clock in whole microseconds, when its native clock is the
// default one (the process's microsecond clock), it runs unscaled and unpaused, and its anchors are
// whole microseconds: what game_clock::now gives then, divided by 1000 exactly, with no division
// or double maths (OSGetTime, thousands of calls a frame, took 2.16 us a call). False otherwise.
bool game_now_micros(int64_t& micros) noexcept;

} // namespace aurora::time::internal
