#ifndef AURORA_GFX_H
#define AURORA_GFX_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stddef.h"
#include "stdint.h"
#endif

#if !defined(NDEBUG) && !defined(AURORA_GFX_DEBUG_GROUPS)
#define AURORA_GFX_DEBUG_GROUPS
#endif

void push_debug_group(const char* label);
void pop_debug_group();

typedef struct {
  uint32_t queuedPipelines;
  uint32_t createdPipelines;
  uint32_t drawCallCount;
  uint32_t mergedDrawCallCount;
  uint32_t renderPassCount; // render passes the frame's EFB recording encoded
  uint32_t lastVertSize;
  uint32_t lastUniformSize;
  uint32_t lastIndexSize;
  uint32_t lastStorageSize;
  uint32_t lastTextureUploadSize;
} AuroraStats;

const AuroraStats* aurora_get_stats();
// Live GPU textures: [0] sampled only, [1] render targets/copies, [2] Remastered lighting (room cubes,
// ambient volumes, baked lightmaps and the fixed BRDF/empty ones). Bytes are the mip chain's size.
typedef struct {
  uint32_t count[3];
  uint64_t bytes[3];
} AuroraTextureStats;
void aurora_get_texture_stats(AuroraTextureStats* out);
// Dawn's own estimate of the device's GPU memory (all textures and buffers, whoever made them) and what its
// backend allocator holds. false until the device exists.
typedef struct {
  uint64_t total, textures, buffers; // ComputeEstimatedMemoryUsageInfo
  uint64_t allocatorUsed, allocatorAllocated; // GetAllocatorMemoryInfo
} AuroraDawnMemory;
bool aurora_get_dawn_memory(AuroraDawnMemory* out);
// Any thread: within a second, hand the GPU memory Dawn keeps for reuse back to the driver. The submit
// thread also does it on its own once that memory grows by 64 MiB.
void aurora_reduce_gpu_memory(void);
// Windows: the adapter's local memory budget and this process's use of it (DXGI QueryVideoMemoryInfo;
// on an integrated GPU, shared system memory). False elsewhere, or when DXGI can't say.
bool aurora_get_gpu_memory_budget(uint64_t* budget, uint64_t* usage);
// Any thread: the memory left before the system runs short (the smallest of free RAM, free commit
// and the GPU budget, as the caller measured it), and the levels below which texture replacements
// lighten their load. Under `moderateBytes` replacements idle for 10 s are freed and new loads stop
// at 2048 px; under `severeBytes` all but the ones the last second drew are freed, new loads stop at
// 1024 px and drawn ones above that reload smaller. The bytes replacements publish count against
// `headroomBytes` until the next call. A level of 0 is off; both 0 (the default) turn this off.
void aurora_set_memory_pressure(int64_t headroomBytes, int64_t moderateBytes, int64_t severeBytes);
// Pipeline eviction (the pipeline cache keeps its rows, so an evicted pipeline rebuilds on its next draw).
// Idle eviction: built pipelines no draw used for `idleFrames` frames are released; 0 turns it off.
void aurora_set_pipeline_eviction(uint32_t idleFrames);
// Any thread: at the next frame start, release the built pipelines unused for `idleFrames` frames
// (at least 16 are always kept). Android onTrimMemory and the console use it.
void aurora_trim_pipelines(uint32_t idleFrames);
// Built pipelines held now.
uint32_t aurora_get_pipeline_count(void);
// Pipeline use contexts. Draws record the pipelines they use under the current context, so a later
// session can build them before they are needed. GLOBAL pipelines (player, gun, HUD) are built at
// startup and never evicted; FRONTEND is the default; an area is (uint64_t(mlvl) << 32) | areaIdx.
#define AURORA_PIPELINE_CONTEXT_GLOBAL 0ull
#define AURORA_PIPELINE_CONTEXT_FRONTEND 1ull
#define AURORA_PIPELINE_CONTEXT_AREA(mlvl, area) ((((uint64_t)(uint32_t)(mlvl)) << 32) | (uint32_t)(area))
// Prefetch only: every area of world `mlvl`. Draws never record under it.
#define AURORA_PIPELINE_CONTEXT_WORLD(mlvl) AURORA_PIPELINE_CONTEXT_AREA(mlvl, 0xFFFFFFFFu)
// Draw thread: the context the draws that follow record under; returns the previous one. Every frame
// starts in FRONTEND.
uint64_t aurora_pipeline_set_context(uint64_t context);
// Any thread: queue background builds of the pipelines `context` used before, plus those shared by
// several areas. Lazy pipeline cache only; a context prefetched in the last 600 frames is skipped.
// An AREA's rows still queued by a WORLD prefetch move ahead of the rest.
void aurora_pipeline_prefetch(uint64_t context);
typedef struct {
  uint64_t skippedDraws; // draws dropped because their pipeline was not built yet
  uint64_t newMisses;    // draw lookups of a pipeline the cache had never recorded
  uint64_t knownMisses;  // draw lookups of a recorded pipeline that was not built or queued
  uint64_t lateMisses;   // draw lookups of a pipeline still waiting in the background queue
  uint64_t prefetches;   // prefetch requests run
  uint64_t prefetchQueued; // rows those requests queued for a build
  uint32_t pinned;       // GLOBAL pipelines kept from eviction
  uint32_t known;        // pipelines the cache has rows for (lazy only)
  uint32_t pending;      // pipelines queued or building
} AuroraPipelineStats;
void aurora_get_pipeline_stats(AuroraPipelineStats* out);
// Live sampled/target TextureRefs grouped by creation label, size and format, most numerous first. Fills up to
// `cap` groups and returns how many exist; `totals` (optional) gets the count and bytes over all of them.
typedef struct {
  const char* label;
  char format[24];
  uint32_t width, height, mips;
  uint32_t count;
  uint64_t bytes; // all of the group's textures together
} AuroraTextureGroup;
uint32_t aurora_get_texture_groups(AuroraTextureGroup* out, uint32_t cap);
// Textures made by each direct CreateTexture call site that is not a TextureRef (cumulative, not live).
typedef struct AuroraTextureSite {
  const char* site; // file:line under extern/aurora/lib
  uint64_t count;
  uint64_t bytes;
} AuroraTextureSite;
// Returns the number of sites; fills up to `cap`.
uint32_t aurora_get_texture_sites(AuroraTextureSite* out, uint32_t cap);
// The AuroraConfig::frameBufferScale in use: the device may allow less than was asked for.
uint32_t aurora_get_frame_buffer_scale();
// Takes the frame limits AuroraConfig::frameBuffersDeferred held back, at the start of the next
// frame (with no frame in flight). Safe from any thread; nothing when none are held.
void aurora_reserve_frame_buffers();
// The AuroraConfig::frameStorageScale in use (the array buffer's, in units of its 8 MiB at 1).
uint32_t aurora_get_frame_storage_scale();
// The MiB set aside for AuroraConfig::residentGeometryMiB: the device may allow less.
uint32_t aurora_get_resident_geometry_mib();
// The bytes of it in use, as of the last frame processed.
uint64_t aurora_get_resident_geometry_used();
float aurora_get_fps();
// Nanoseconds the render worker thread has spent on work items since it started (it
// processes the GX FIFO and encodes the frame); sampled twice, the difference is its load.
uint64_t aurora_render_worker_busy_ns();
// 0.46.0 test 121: the game thread's last aurora_begin_frame, taken and cleared: the gfx frame it began
// (the id the PS Vita's [hitch fifo] and [hitch render] lines name; 0 when it began none) and its waits
// in microseconds for the FIFO thread to end the frame before and for a frame slot (the render worker
// done with an older frame).
void aurora_take_begin_frame_waits(uint64_t* frameId, uint64_t* fifoWaitUs, uint64_t* slotWaitUs);
// What became of retained display lists' calls (GXPortRetainResident) since the last read:
// drawn from their resident triangle lists, or sent as they are; and the conversions, with
// why each that failed did.
typedef struct {
  uint32_t calls;          // resident calls the processor took
  uint32_t drawnResident;  // drawn from the resident triangle lists
  uint32_t sent;           // processed as sent: not convertible, or no room
  uint32_t builds;         // conversions tried
  uint32_t failCommand;    // held a command other than a triangle draw...
  uint8_t lastCommand;     // ...the last such byte seen
  uint32_t failIndices;    // a draw that makes no whole triangles, or too many indices
  uint32_t failVertexSize; // a vertex format the processor has no size for, or a short list
  uint32_t failRoom;       // no room in the resident buffers
  uint32_t rebuilds;       // converted again: the vertex format changed since
} AuroraResidentDlStats;
void aurora_take_resident_dl_stats(AuroraResidentDlStats* out);

// What the game sent through GX, by a source the game names (game thread only): immediate
// primitives (GXBegin) and display list calls, sent as they are or resident. Source 0 is
// whatever is sent with no source set. 48 since 0.46.0 test 76 (the GUI's passes added 11).
#define AURORA_GX_SOURCES 48
typedef struct {
  uint32_t begins;        // GXBegin calls
  uint32_t beginVertices; // their vertices
  uint32_t lists;         // GXCallDisplayList calls sent through the FIFO
  uint32_t listKiB;       // ...and their size, KiB
  uint32_t residentLists; // calls of retained display lists (drawn from their GPU copy)
} AuroraGxSourceCounts;
// Returns the source it replaces.
uint32_t aurora_gx_set_source(uint32_t source);
// Copies the counts since the last call and resets them.
void aurora_take_gx_source_counts(AuroraGxSourceCounts out[AURORA_GX_SOURCES]);
// Extension commands (GX_AURORA) the FIFO processor has handled since it started, by opcode;
// opcodes from AURORA_GX_OPCODES - 1 up share the last slot. Any thread.
#define AURORA_GX_OPCODES 128
void aurora_read_aurora_op_counts(uint32_t out[AURORA_GX_OPCODES]);
// Register writes it has handled since it started: BP, CP and XF commands, and the XF words those
// carry. Any thread.
void aurora_read_register_counts(uint32_t out[4]);
// fifo::drain calls the game waited in, by call site. caller is the return address in the
// function that called drain; origin, for GXDrawDone, AuroraGXSync and GXSetDrawSync, the one
// in their caller (else null). Offsets from aurora_drain_anchor() locate both in the binary.
#define AURORA_DRAIN_SITES 16
typedef struct {
  const void* caller;
  const void* origin;
  uint32_t calls;
  uint64_t waitNs;
} AuroraDrainSite;
// Copies the sites since the last call, returns how many, and resets them. Game thread.
uint32_t aurora_take_drain_sites(AuroraDrainSite out[AURORA_DRAIN_SITES]);
const void* aurora_drain_anchor(void);
// The probe run's totals (the game's PortProbe, 0.46.0 test 74): what the PS Vita's renderer has done
// since it started, read at a probe section's start and end so the section's own can be told apart.
// The render worker's part is as of its last present, the FIFO processor's as of its last frame end.
// All zero elsewhere. Any thread.
typedef struct {
  // The render worker's presents and their draws.
  uint64_t presents;
  uint64_t framesWithDraws;
  uint64_t draws;
  uint64_t programDraws;     // drawn with their generated program (a stand-in's among them)
  uint64_t standIns;         // with another light count's program while theirs was on its way
  uint64_t fixedWaiting;     // drawn fixed-function while their program was on its way
  uint64_t leftOutWaiting;   // left out while their program was on its way
  uint64_t programsBuilt;    // generated programs built: compiled, loaded or linked from the pack
  uint64_t programsFailed;
  uint64_t programsLoaded;   // of them, read from the card
  uint64_t programsFromPack; // of them, linked from the precompiled pack
  double compileMs;          // the compiler thread's time on them
  uint64_t copies;           // EFB copies made on the GPU
  uint64_t copiesWaiting;    // left unmade while the copy program was being built
  uint64_t gpuBusyUs;        // the GPU's busy time (vitaGL's scene fences)
  uint64_t pacing[5];        // presents 1 or less, 2, 3, 4, 5 or more vblanks after the one before
  // The FIFO processor's: what the Vita leaves out or draws otherwise.
  uint64_t immediateDraws;
  uint64_t lines;                 // immediate line draws
  uint64_t linesNarrowed;         // of them, GX's wider than a pixel, drawn a pixel wide
  uint64_t points;                // immediate point draws
  uint64_t immediateUndecodable;  // immediate draws this path cannot decode
  uint64_t listsUndrawable;       // display list calls this path cannot draw
  uint64_t callsUndecodable;      // list calls with positions made each frame, not decodable
  uint64_t noTevMaterials;        // materials whose layout no program can draw (fixed-function, no TEV)
  uint64_t indirectMaterials;     // materials that read an indirect stage (water, heat haze)
  uint64_t indirectFixed;         // of them, left fixed-function
  uint64_t texturesWithoutCopy;   // draws' textures left out for want of a Vita copy
  uint64_t copyBlack;             // materials given transparent black for an EFB copy not made
  uint64_t copiesAsked;           // EFB copies the game made
  uint64_t copiesOverLimit;       // of them, past a frame's limit: not made
  uint64_t depthCopies;           // of them, depth copies: not made (transparent black)
  uint64_t alphaRejected;         // draws whose alpha test rejects every pixel: drawn for nothing
} AuroraProbeTotals;
void aurora_probe_totals(AuroraProbeTotals* out);
// PS Vita: each named thread (the [threads] log's) and its time on a CPU so far, in microseconds (the
// kernel's run clock); returns how many, up to `cap`. 0 elsewhere. Any thread.
typedef struct {
  char name[40];
  uint64_t runUs;
} AuroraThreadRun;
uint32_t aurora_thread_runs(AuroraThreadRun* out, uint32_t cap);
// Whether the device samples BC and ASTC 4x4 compressed textures (false until it exists).
void aurora_get_texture_support(bool* bc, bool* astc);
// A GX texture object's (GXTexObj*) base level decoded to RGBA8 into `out` (cap bytes); false for
// palette or compressed PC formats and when it does not fit.
bool aurora_gx_texobj_rgba8(const void* obj, uint32_t* width, uint32_t* height, uint8_t* out, size_t cap);

void aurora_enable_vsync(bool enabled);

#ifdef __cplusplus
}
#endif

#endif
