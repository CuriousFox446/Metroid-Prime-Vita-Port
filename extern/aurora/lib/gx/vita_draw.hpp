#pragma once

// The Vita's draws through vitaGL (../vita_gl.hpp, docs/VITA_PHASE2.md), on the FIFO thread.
// The retained display lists (the retail world and models, MP_RETAIL_RESIDENT) are decoded once
// into triangles and drawn each time they are called, with GX's position matrix and projection;
// a call whose positions the CPU makes each frame (skinned models) and the immediate draws are
// decoded each time. Lists with per-vertex matrices, lines and points are not drawn yet.

#include "resident.hpp"

#include <aurora/gfx.h>

#include <cstddef>
#include <span>

namespace aurora::vita_gl {
struct ReadBack;
} // namespace aurora::vita_gl

namespace aurora::gx::vita {
#ifdef AURORA_VITA_GL
// 0.46.0 test 86: the FIFO commands processed so far, each counted as command_processor's loop
// reads it (its no-ops apart: they change nothing). An immediate draw whose command's number follows
// the last immediate draw's had nothing between them (draw_immediate's join_run). FIFO thread.
extern u32 g_commandSerial;
// A call of a retained display list (call_resident_dl); false when this path cannot draw it.
bool draw_resident(const void* key, const resident::Entry& entry, u32 size) noexcept;
// An immediate draw: one primitive's vertices as the FIFO carries them (draw_prim), or an
// indexed draw's vertices and its host-order 16-bit indices (GX_AURORA_DRAW_INDEXED). False when
// this path cannot draw it.
bool draw_immediate(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, std::span<const u8> vertices) noexcept;
bool draw_indexed(GXVtxFmt fmt, u16 vtxCount, std::span<const u8> vertices, std::span<const u8> indices) noexcept;
// The list was released (GX_AURORA_RESIDENT_RELEASE): its decoded triangles go.
void release(const void* key) noexcept;
// A list was retained (GX_AURORA_RESIDENT_RETAIN): which arrays are resident may have changed.
void retained() noexcept;
// An EFB copy into a texture (BP 0x52): the copy of its source from the screen, in the frame's
// draws at this point, into the destination's Vita texture (a depth copy is not made: transparent
// black stands in for it); then, when it clears, the clear of its source.
void record_copy() noexcept;
void record_copy_clear() noexcept;
// The GPU self-test (0.46.0 test 134, gfx/selftest.cpp), FIFO thread, in the stream's order: its
// copies made whatever the frame's count and kept out of it (set_selftest_copies), and each case's
// copy read back on the CPU after them (record_selftest_reads; `into[i]` done at once, empty, for a
// destination with no copy).
void set_selftest_copies(bool on) noexcept;
void record_selftest_reads(const void* const* dests, vita_gl::ReadBack* into, size_t count) noexcept;
// A copy destination let go (GX_AURORA_DESTROY_COPY_TEX, beside evict_copy_texture): this path's texture
// for it. Its copy surfaces, each a framebuffer with a GXM render target, go once the frame's draws and
// the materials are done with them. 0.46.0 test 141: before, a destination went only when a texture was
// loaded at its address, and at the next log line: each shadow and reflection the game had thrown away
// kept a render target, till GXM had no more (vita_gl.cpp, kTargetBudget). FIFO thread.
void forget_copy(const void* dest) noexcept;
// Destinations let go with Aurora's copies of them (0.46.0 test 136: the GPU self-test's, once its reads
// are recorded: test 134's run held its 18 for good). FIFO thread.
void release_copies(const void* const* dests, size_t count) noexcept;
// Logs what became of the calls since the last call (FIFO thread, at a frame end).
void log_stats() noexcept;
// Frees the cached materials holding a texture nothing else holds (FIFO thread, at a frame end).
void drop_lone_textures() noexcept;
// The generated programs' warm-up, a step (vita_tev.hpp: FIFO thread, at a frame end).
void warm_up_step() noexcept;
// What the core 0 helper still writes into the frame being recorded (a skinned call's vertices,
// 0.46.0 test 4), waited for: at the frame's end, before its draws go to the render worker (FIFO
// thread).
void finish_helper_jobs() noexcept;
// A GXSetDrawSync token, published by the core 0 helper once the calls handed to it before are
// done, when there are any (true: the caller does not publish it). 0.46.0 test 5. FIFO thread.
bool defer_draw_sync(u16 token) noexcept;
// A draw done: what the helper still reads, finished first (FIFO thread).
void finish_helper_jobs_for_draw_done() noexcept;
// The probe run's totals (aurora_probe_totals, 0.46.0 test 74): published at a frame's end (FIFO
// thread), and the FIFO processor's part of them read (any thread).
void publish_probe_totals() noexcept;
void probe_totals(AuroraProbeTotals& out) noexcept;
#else
inline bool draw_resident(const void*, const resident::Entry&, u32) noexcept { return false; }
inline bool draw_immediate(GXPrimitive, GXVtxFmt, u16, std::span<const u8>) noexcept { return false; }
inline bool draw_indexed(GXVtxFmt, u16, std::span<const u8>, std::span<const u8>) noexcept { return false; }
inline void release(const void*) noexcept {}
inline void retained() noexcept {}
inline void record_copy() noexcept {}
inline void record_copy_clear() noexcept {}
inline void set_selftest_copies(bool) noexcept {}
inline void record_selftest_reads(const void* const*, vita_gl::ReadBack*, size_t) noexcept {}
inline void forget_copy(const void*) noexcept {}
inline void release_copies(const void* const*, size_t) noexcept {}
inline void log_stats() noexcept {}
inline void drop_lone_textures() noexcept {}
inline void warm_up_step() noexcept {}
inline void finish_helper_jobs() noexcept {}
inline bool defer_draw_sync(u16) noexcept { return false; }
inline void finish_helper_jobs_for_draw_done() noexcept {}
inline void publish_probe_totals() noexcept {}
inline void probe_totals(AuroraProbeTotals&) noexcept {}
#endif
} // namespace aurora::gx::vita
