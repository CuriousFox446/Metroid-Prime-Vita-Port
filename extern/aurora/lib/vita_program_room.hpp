#pragma once

// PS Vita, 0.46.0 test 142: which of the generated programs are let go, so that vitaGL never runs out of
// places for them (vita_gl.cpp, Program). Apart from the rest and with no GL in it, so that the PC plays a
// long session through the same code (~/tools/programroom).
//
// vitaGL has places for 1,024 programs (its MAX_CUSTOM_PROGRAMS). With none left glCreateProgram answers
// 0xFFFFFFFF, and the calls after it, which check nothing, read and write outside its table. A program was
// held for the session from its material's first draw, so a long session filled the table: a player's seven
// hours with release 1.12, through every world, ended at the 1,025th.
//
// So at the end of a frame with kHold held, those drawn with the longest ago are let go, down to a sixteenth
// below that. A round lets them go together: vitaGL waits for the GPU at each deletion, and only the first
// finds it busy. One drawn with again later is built again as at its first draw (its binary from the card, or
// its GXPs from the precompiled pack, some 100 ms, its draws with a stand-in or fixed-function meanwhile). One
// that neither has could not be, its sources gone since its first link, and stays.
//
// The FIFO thread's alone. That thread decides as it records a draw whether the draw needs a fixed-function
// part (its program not linked), so a frame recorded and not yet drawn must find its programs as they were:
// none drawn with in the last kRecentFrames goes, and three frames at most wait to be drawn.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace aurora::vita_gl::program_room {

constexpr uint32_t kPlaces = 1024; // vitaGL's MAX_CUSTOM_PROGRAMS
constexpr uint32_t kHold = 960;    // the rest: the copies' programs, the warm-up's, and room to spare
constexpr uint32_t kRecentFrames = 120;

// How many a round leaves held.
constexpr uint32_t kept(uint32_t hold) noexcept { return hold - std::max(hold / 16, 1u); }

// T (Program) has `keptIn`, the serial of the last frame recorded with it; `gone`, let go and not drawn with
// since; linked(), and unlink(), after which linked() is false till it is built again.
template <typename T>
class Room {
public:
  // A round's programs, unlinked for the draws recorded from now on, the longest undrawn first; and how many
  // frames ago its first and its last were drawn with.
  struct Gone {
    std::vector<std::shared_ptr<T>> programs;
    uint32_t longest = 0;
    uint32_t shortest = 0;
  };

  // Fewer held, for a test: rounds come within minutes, not hours.
  void hold_at_most(uint32_t count) noexcept { m_hold = std::clamp(count, 16u, kHold); }

  // A program just made, which takes a place at its first draw.
  void add(std::shared_ptr<T> program) {
    m_programs.push_back(std::move(program));
    ++m_held;
  }

  // The frame being recorded draws with `program`: let go before, it takes a place again.
  void drawn(T& program) noexcept {
    if (program.gone) {
      program.gone = false;
      ++m_held;
      ++m_back;
    }
  }

  // At the end of the frame `serial`: whether a round is due. After one that found too few to let go, not
  // before others can have gone undrawn for long enough.
  bool due(uint32_t serial) const noexcept {
    return m_held >= m_hold && (!m_short || serial - m_last > kRecentFrames);
  }

  // The round. comes_back(program): the card or the pack has it.
  template <typename ComesBack>
  Gone round(uint32_t serial, ComesBack&& comes_back) {
    struct Candidate {
      uint32_t age = 0; // frames since it was drawn with
      size_t at = 0;
    };
    std::vector<Candidate> candidates;
    for (size_t i = 0; i < m_programs.size(); ++i) {
      const T& program = *m_programs[i];
      const uint32_t age = serial - program.keptIn;
      if (!program.gone && program.linked() && age > kRecentFrames && comes_back(program)) {
        candidates.push_back({age, i});
      }
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& a, const Candidate& b) { return a.age > b.age; });
    const size_t wanted = m_held - kept(m_hold);
    m_short = candidates.size() < wanted;
    m_last = serial;
    if (!m_short) {
      candidates.resize(wanted);
    }
    Gone gone;
    gone.programs.reserve(candidates.size());
    for (const Candidate& candidate : candidates) {
      const std::shared_ptr<T>& program = m_programs[candidate.at];
      program->unlink();
      program->gone = true;
      gone.programs.push_back(program);
    }
    if (!candidates.empty()) {
      gone.longest = candidates.front().age;
      gone.shortest = candidates.back().age;
      ++m_rounds;
    }
    m_held -= static_cast<uint32_t>(candidates.size());
    m_letGo += static_cast<uint32_t>(candidates.size());
    return gone;
  }

  // Programs made and not let go (or drawn with again since): as many as hold a place, or will.
  uint32_t held() const noexcept { return m_held; }
  uint32_t hold() const noexcept { return m_hold; }
  // Since the start: let go, in how many rounds, and how many times one was drawn with again.
  uint32_t let_go() const noexcept { return m_letGo; }
  uint32_t rounds() const noexcept { return m_rounds; }
  uint32_t back() const noexcept { return m_back; }

private:
  std::vector<std::shared_ptr<T>> m_programs; // every one made: they stay for the session (vita_tev.cpp)
  uint32_t m_hold = kHold;
  uint32_t m_held = 0;
  uint32_t m_last = 0; // the last round's frame
  bool m_short = false;
  uint32_t m_letGo = 0;
  uint32_t m_rounds = 0;
  uint32_t m_back = 0;
};

} // namespace aurora::vita_gl::program_room
