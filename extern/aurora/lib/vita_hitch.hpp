#pragma once

// PS Vita, 0.46.0 test 121 ("the door stutter"): the FIFO thread's and the render worker's long
// frames, each with the first-time work done in it, as [hitch fifo] and [hitch render] lines (the game
// thread's [hitch] line is the game's, main.cpp; the three name a frame by the same gfx frame id, the
// one gfx::begin_frame gave it). A frame is long when its busy time is past the usual (an average of
// the frames that were not long) by 15 ms and by six tenths of the usual, or when its first-time work
// came to 8 ms or more; at most 8 lines a second each, with MP_TRACE_TIMING. First-time work is timed
// only where it happens (a display list decoded, a material worked out, a texture made, a program
// linked, a shader vitaGL compiles itself, a copy's surface made, programs let go): rare enough that the clock's reads
// cost nothing seen. A scope's time is its own: one inside it (a texture made for a material) is taken
// out of it.

#include <cstdint>

namespace aurora::vita_gl::hitch {
enum Work : uint8_t {
  kDecode,       // FIFO: a display list decoded into a mesh (gx/vita_draw.cpp lookup, a miss)
  kMaterial,     // FIFO: a material worked out (current_material, a miss)
  kTexture,      // a texture's Vita copy made (gfx/texture.cpp make_vita_texture), the FIFO thread's mostly
  kLinkLoaded,   // render worker: a program linked from the card's binary (Program::link_loaded)
  kLinkCompiled, // render worker: a program linked once compiled (Program::link_compiled)
  kVitaShader,   // render worker: a shader vitaGL compiled for itself (fixed function), in a draw
  kCopySurface,  // render worker: an EFB copy's surface made, its first draw included (0.46.0 test 141)
  kProgramsGone, // render worker: a round of programs let go, its wait for the GPU included (0.46.0 test 142)
  kWorkCount
};

#ifdef AURORA_VITA_GL
uint64_t now_us() noexcept;
void add(Work work, uint64_t us) noexcept;

class Scope {
public:
  explicit Scope(Work work) noexcept : m_work(work), m_parent(t_current), m_start(now_us()) { t_current = this; }
  ~Scope() {
    const uint64_t elapsed = now_us() - m_start;
    t_current = m_parent;
    if (m_parent != nullptr) {
      m_parent->m_childUs += elapsed;
    }
    add(m_work, elapsed > m_childUs ? elapsed - m_childUs : 0);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  Work m_work;
  Scope* m_parent;
  uint64_t m_start;
  uint64_t m_childUs = 0;
  inline static thread_local Scope* t_current = nullptr;
};

// FIFO thread: the time it waited for the game's commands (gx/fifo.cpp worker_main).
void fifo_idle(uint64_t us) noexcept;
// The thread that ran a frame's end task (the FIFO thread with a deferred frame end): the gfx frame
// `frameId` ended.
void fifo_frame_end(uint64_t frameId) noexcept;
// Render worker: the gfx frame `frameId`'s end item done; its work items' time since the last end
// item's, and the time since that ended.
void render_frame_end(uint64_t frameId, uint64_t busyUs, uint64_t wallUs) noexcept;
#else
inline uint64_t now_us() noexcept { return 0; }
inline void add(Work, uint64_t) noexcept {}
class Scope {
public:
  explicit Scope(Work) noexcept {}
};
inline void fifo_idle(uint64_t) noexcept {}
inline void fifo_frame_end(uint64_t) noexcept {}
inline void render_frame_end(uint64_t, uint64_t, uint64_t) noexcept {}
#endif
} // namespace aurora::vita_gl::hitch
