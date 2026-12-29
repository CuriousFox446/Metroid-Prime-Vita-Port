#include "vita_draw.hpp"

#include "../gfx/texture.hpp"
#include "../gfx/texture_convert.hpp"
#include "../internal.hpp"
#include "../vita_gl.hpp"
#include "../vita_hitch.hpp"
#include "../vita_side_jobs.hpp"
#include "gx.hpp"
#include "shader_info.hpp"
#include "texture.hpp"
#include "vita_tev.hpp"

#include <absl/container/flat_hash_set.h>
#include <dolphin/gx/GXCommandList.h>
#include <fmt/format.h>

#include <tracy/Tracy.hpp>
#include <xxhash.h>
#ifndef ZoneScopedSparse
#define ZoneScopedSparse ZoneScoped // the Vita's Tracy shim samples it (platforms/vita/profile)
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace aurora::gx::vita {
namespace {
constexpr Module Log{"aurora::gx::vita"};
using vita_gl::kProgramCoords;
using vita_gl::kSamplers;
using vita_gl::kTexCoords;
using vita_gl::kTexUnits;

// The vertex attribute each of a mesh's texture coordinate sets comes from (GX_VA_TEX0..7), or none.
constexpr u8 kNoTexAttr = 0xFF;
using TexAttrs = std::array<u8, kTexCoords>;
constexpr TexAttrs kNoTexAttrs{kNoTexAttr, kNoTexAttr, kNoTexAttr, kNoTexAttr};

// GL's enums for the samplers and state (vitaGL.h is not included here).
constexpr u16 kGlNearest = 0x2600;
constexpr u16 kGlLinear = 0x2601;
constexpr u16 kGlNearestMipmapNearest = 0x2700;
constexpr u16 kGlLinearMipmapNearest = 0x2701;
constexpr u16 kGlNearestMipmapLinear = 0x2702;
constexpr u16 kGlLinearMipmapLinear = 0x2703;
constexpr u16 kGlRepeat = 0x2901;
constexpr u16 kGlClampToEdge = 0x812F;
constexpr u16 kGlMirroredRepeat = 0x8370;
constexpr u16 kGlZero = 0;
constexpr u16 kGlOne = 1;
constexpr u16 kGlSrcColor = 0x0300;
constexpr u16 kGlOneMinusSrcColor = 0x0301;
constexpr u16 kGlSrcAlpha = 0x0302;
constexpr u16 kGlOneMinusSrcAlpha = 0x0303;
constexpr u16 kGlDstAlpha = 0x0304;
constexpr u16 kGlOneMinusDstAlpha = 0x0305;
constexpr u16 kGlDstColor = 0x0306;
constexpr u16 kGlOneMinusDstColor = 0x0307;
constexpr u16 kGlFuncAdd = 0x8006;
constexpr u16 kGlFuncReverseSubtract = 0x800B;
constexpr u16 kGlNever = 0x0200; // GL's compare functions run in GX's order from here
constexpr u16 kGlAlways = 0x0207;
constexpr u16 kGlModulate = 0x2100;
constexpr u16 kGlAdd = 0x0104;
constexpr u16 kGlFront = 0x0404;
constexpr u16 kGlBack = 0x0405;
constexpr u16 kGlFrontAndBack = 0x0408;

// A hash of the vertex descriptor and the vertex formats in `fmtMask`, worked out once a layout:
// remembered for each mask until a descriptor or format write moves GXState::vtxLayoutVersion.
// The current state is hot (the FIFO thread just wrote it), so a list call compares one number.
u64 layout_hash(u8 fmtMask) noexcept {
  struct Memo {
    u32 version = 0;
    u64 hash = 0;
  };
  static std::array<Memo, 256> sMemo;
  Memo& memo = sMemo[fmtMask];
  if (memo.version == g_gxState.vtxLayoutVersion) {
    return memo.hash;
  }
  u64 hash = XXH3_64bits_withSeed(g_gxState.vtxDesc.data(), sizeof(g_gxState.vtxDesc), fmtMask);
  for (u32 fmt = 0; fmt < MaxVtxFmt; ++fmt) {
    if ((fmtMask & (1u << fmt)) != 0) {
      hash = XXH3_64bits_withSeed(&g_gxState.vtxFmts[fmt], sizeof(VtxFmt), hash);
    }
  }
  memo = {g_gxState.vtxLayoutVersion, hash};
  return hash;
}

// The GX state a decode read: the vertex descriptor and the vertex formats the list's primitives
// name (as layout_hash), the attributes the texture units' coordinates come from, and the arrays
// of the position, colour and those coordinates. The same list called with other state is decoded
// again; formats the list does not use change all the time (the HUD, particles) and do not count.
// Kept small: every list call compares it, from memory gone cold since the last frame (it held
// all eight formats once, 2.6 KiB, which cost some 8 us a call).
struct DecodeState {
  struct ArrayRef {
    const void* data = nullptr;
    u32 stride = 0;
    u32 baseIndex = 0;
  };
  u64 layout = 0;
  u8 fmtMask = 0;
  TexAttrs texAttrs = kNoTexAttrs;
  std::array<ArrayRef, 2 + kTexCoords> arrays{}; // as array_attrs lists them

  std::array<u8, 2 + kTexCoords> array_attrs() const noexcept {
    return {GX_VA_POS, GX_VA_CLR0, texAttrs[0], texAttrs[1], texAttrs[2], texAttrs[3]};
  }

  // After a decode with `wanted` that named the formats in fmtMask: the current state.
  void capture(const TexAttrs& wanted) noexcept {
    texAttrs = wanted;
    layout = layout_hash(fmtMask);
    const auto attrs = array_attrs();
    for (size_t i = 0; i < attrs.size(); ++i) {
      const AttrArray* current = attrs[i] == kNoTexAttr ? nullptr : &g_gxState.arrays[attrs[i]];
      arrays[i] = current == nullptr ? ArrayRef{} : ArrayRef{current->data, current->stride, current->baseIndex};
    }
  }

  // skipPositions: the position array does not count (a skinned template reads it as it is).
  bool matches_current(const TexAttrs& wanted, bool skipPositions = false) const noexcept {
    if (texAttrs != wanted || layout != layout_hash(fmtMask)) {
      return false;
    }
    // An array counts only when the descriptor (the same, as the layout is) indexes it.
    const auto attrs = array_attrs();
    for (size_t i = skipPositions ? 1 : 0; i < attrs.size(); ++i) {
      if (attrs[i] == kNoTexAttr ||
          (g_gxState.vtxDesc[attrs[i]] != GX_INDEX8 && g_gxState.vtxDesc[attrs[i]] != GX_INDEX16)) {
        continue;
      }
      const AttrArray& current = g_gxState.arrays[attrs[i]];
      if (arrays[i].data != current.data || arrays[i].stride != current.stride ||
          arrays[i].baseIndex != current.baseIndex) {
        return false;
      }
    }
    return true;
  }
};

// A list's decoded triangles, and the state they were decoded with. A list can be called in a
// few states in turn (one model's lists under two vertex formats), so a few are kept.
struct Cached {
  std::shared_ptr<vita_gl::Mesh> mesh; // null: the list cannot be drawn this way
  DecodeState state;
};
constexpr size_t kVariantsPerList = 4;
struct CachedList {
  std::array<Cached, kVariantsPerList> variants;
  size_t count = 0;
  size_t nextReplace = 0;
  size_t newest = 0;
};
std::unordered_map<const void*, CachedList> sCache;

// The last position array a list call was over and whether it is retained (a list call over one
// that is not is a skinned one): a model's lists follow each other over one array, and the
// retained arrays' map is large and cold. Forgotten when a list is retained or released.
const void* sLastPosArray = nullptr;
bool sLastPosResident = false;
bool sPosAnswerKnown = false;

bool position_array_resident(const void* data) noexcept {
  if (!sPosAnswerKnown || data != sLastPosArray) {
    sLastPosArray = data;
    sLastPosResident = resident::find(data) != nullptr;
    sPosAnswerKnown = true;
  }
  return sLastPosResident;
}

// A vertex's position and normal array indices (UINT32_MAX: in the list itself, or none).
struct VertexIndices {
  u32 pos = UINT32_MAX;
  u32 nrm = UINT32_MAX;
};

// A list called with positions the CPU makes each frame (skinned models): decoded once into its
// triangles with, for each vertex, the array indices its position and normal come from; each call
// copies them and reads the positions and normals again from the arrays as they are now (CPU
// skinning writes both). The faces keep the fixed-function shading of the pose the template was
// made in.
struct SkinnedTemplate {
  DecodeState state; // compared without the position array (matches_current's skipPositions)
  GXVtxFmt fmt = GX_VTXFMT0; // the one vertex format the list's primitives name
  std::vector<vita_gl::Vertex> vertices;
  std::vector<VertexIndices> indices;
  // The distinct position and normal index pairs the vertices read, each vertex's among them, and
  // the largest indices: a call reads each pair once (a vertex is in several triangles), and
  // checks the arrays once for all.
  std::vector<VertexIndices> distinct;
  std::vector<u32> slots;
  u32 maxPos = 0;
  u32 maxNrm = 0;
  bool anyNormal = false;
  // For a draw with a program, which reads no face's shading (vita_tev.cpp: the position, the
  // normal, the coordinates and the vertex colour): the vertices made unique (the same distinct
  // pair, coordinates and vertex colour), each with the distinct pair it is posed from, and the
  // corners as 16-bit indices into them, copied to each call's frame (vita_gl::frame_indices). A
  // call poses and copies its unique vertices, not every corner. No order: more of them than 16
  // bits index.
  std::vector<vita_gl::Vertex> unique;
  std::vector<u32> uniqueSlots;
  std::shared_ptr<const std::vector<u16>> order;
  // 0.46.0 test 58: the unique vertices on the GPU (a Mesh made from them once, uploaded at its first
  // draw), whose attributes but the position and the normal a program's draw reads there; each call
  // writes only its posed part (vita_gl::PosedPart) into the frame. Let go of with the template (the
  // frames that drew it hold it till they go). Since test 59 made at its second call, not its
  // first: a template made for one call alone costs no copy and no upload.
  std::shared_ptr<vita_gl::Mesh> unpaired;
  u32 calls = 0;
  // The core 0 helper's last job reading it (0.46.0 test 4): waited for before it changes or goes.
  u32 helperJob = 0;
};
// A skinned list's templates, one for each state it is called in, a few kept (as CachedList keeps a
// list's triangles), each where it was made (the core 0 helper's jobs read it there). 0.46.0 test 59:
// in test 58's Metroid Prime fight the boss's lists were called in two states in turn (its body drawn
// twice a frame), and the one template each kept was made again at nearly every call (4,416 of 6,048
// in one report): 4.5 ms a call on the FIFO processor, 63 calls a frame, 4 FPS.
struct SkinnedList {
  std::array<std::unique_ptr<SkinnedTemplate>, kVariantsPerList> variants;
  size_t next = 0; // the one made again when none matches and all are in use (in turn)
};
std::unordered_map<const void*, SkinnedList> sSkinned;

// A skinned call's distinct vertices as posed (skinned_from_template), and the immediate draws'
// vertices before they are made triangles (draw_immediate): the FIFO thread's, kept for their
// room.
struct PosedVertex {
  float pos[3];
  int8_t normal[3];
  bool hasNormal;
};
std::vector<PosedVertex> sPosed;
std::vector<vita_gl::Vertex> sPrims;

// For log_stats: what became of the calls since the last report, and why lists were not drawn.
struct Stats {
  u32 calls = 0;
  u32 decoded = 0;
  // List calls whose positions the CPU makes each frame (skinned models), decoded each call.
  u32 perCall = 0;
  u32 perCallFailed = 0;
  // Immediate draws (GXBegin, uncalled display lists, GXBeginIndexed).
  u32 immediate = 0;
  u32 immediateLines = 0;
  u32 immediateLinesNarrowed = 0; // of the line draws, those GX asked wider than a pixel (line_width)
  u32 immediatePoints = 0;
  u32 immediateFailed = 0;
  u32 recorded = 0;
  u32 failMatrixIndex = 0;
  u32 failArray = 0;
  u32 failCommand = 0;
  u32 failEmpty = 0;
  // Decodes of a list already cached, by what differed from its newest variant (the layout: the
  // descriptor or a vertex format the list names).
  u32 redecodeTex = 0;
  u32 redecodeFmt = 0;
  u32 redecodeArray = 0;
  // Recorded draws by how many textures they take, and textures left out for want of a Vita copy
  // (EFB copies, dynamic textures).
  std::array<u32, kTexUnits + 1> drawsByUnits{};
  u32 unitsWithoutCopy = 0;
  u32 copyStandIns = 0; // materials given the transparent black stand-in for an EFB copy (one not made)
  u32 copyTextures = 0; // materials given an EFB copy's Vita texture
  u32 depthReads = 0;   // materials left out for reading a depth copy (reads_depth_copy)
  u32 loneTextures = 0; // materials freed for holding a texture nothing else held (drop_lone_textures)
  // EFB copies the game made, the alpha copies among them, and those not recorded (record_copy):
  // depth copies, repeats of the last one into their destination, and those past a frame's limit.
  u32 copies = 0;
  u32 alphaCopies = 0;
  u32 depthCopies = 0;
  u32 copiesRepeated = 0;
  u32 copiesOverLimit = 0;
  u32 copiesForgotten = 0; // destinations let go with their memory (forget_copy)
  // Recorded draws by their state (after the constant alpha is folded in).
  u32 blended = 0;
  u32 alphaTested = 0;
  u32 culled = 0;
  u32 depthRanged = 0; // drawn with a viewport depth range other than [0, 1]
  u32 cornered = 0;    // drawn with a viewport other than the whole screen
  u32 copyClears = 0;  // EFB copies' clears recorded
  u32 maskedClears = 0; // of them, drawn as a quad: the colour or the alpha alone (record_masked_clear)
  u32 paletteCopies = 0; // copies converted through a palette (copy_texture_for)
  // TEV's final alpha: a constant worked out, of those the draws its alpha test rejects outright,
  // and the draws whose alpha reads a texture; the rest depend on a lit or vertex alpha.
  u32 alphaConstant = 0;
  u32 alphaRejected = 0;
  u32 alphaTexture = 0;
  // Vita copies made for textures cached before the Vita path drew with them.
  u32 lateCopies = 0;
  // Second units added on top (GL_ADD) rather than modulated.
  u32 additiveUnits = 0;
  // Draws whose material (current_material) was the last draw's, was in the cache, was worked out.
  u32 materialReused = 0;
  u32 materialHits = 0;
  u32 materialMisses = 0;
  // Skinned list calls drawn from their template, and templates made; of the calls those drawn by
  // index (a program's), with the corners they drew and the vertices they posed for them.
  u32 skinnedFromTemplate = 0;
  u32 skinnedTemplates = 0;
  u32 skinnedIndexed = 0;
  u64 skinnedCorners = 0;
  u64 skinnedVertices = 0;
  // 0.46.0 test 58: those drawn by index with their posed parts alone in the frame (VertexLayout::
  // Posed), and the immediate draws in compact vertices (VertexLayout::Compact) and their vertices.
  u32 skinnedPosed = 0;
  u32 immediateCompact = 0;
  u64 immediateCompactVertices = 0;
  // 0.46.0 test 86: immediate draws added to the draw before them as they came (join_run), their
  // vertices, and those that took a draw of their own for indices in another chunk.
  u32 immediateJoined = 0;
  u64 immediateJoinedVertices = 0;
  u32 immediateJoinedApart = 0;
  // Materials worked out whose stages read an indirect stage (water, heat haze, distortion), and
  // of those the ones left without a program: a layout a program cannot draw, or a texture
  // without a Vita copy.
  u32 indirectMaterials = 0;
  u32 indirectUnsupported = 0;
  u32 indirectWithoutCopy = 0;
  // Materials worked out, indirect or not, whose layout no program can draw: drawn fixed-function,
  // which has no TEV (Magmoor's lava drew black so before emboss coordinates, 0.42.0 test 13).
  u32 layoutUnsupported = 0;
  // Draws recorded with a generated program (vita_tev.hpp), and their constant arrays (vertex and
  // fragment) put in the frame's rows, and pointed at the last ones as they repeated them.
  u32 withProgram = 0;
  u32 constantsRecorded = 0;
  u32 constantsShared = 0;
  // Of those, the ones recorded with a stand-in while theirs was not linked (tev_stand_in).
  u32 standIns = 0;
  // Draws recorded with a fixed-function part (0.46.0 test 45: no program, or one not yet linked).
  u32 fixedParts = 0;
  // 0.46.0 test 46: materials worked out with GX's "alpha > 0" left out (alpha_test_unseen), and
  // alpha passes recorded (DstAlpha::Second: GXSetDstAlpha's constant).
  u32 alphaTestsLeftOut = 0;
  u32 alphaPasses = 0;
  // Materials worked out that sample an EFB copy (their hash moves with every copy), and those
  // that replaced another still in use this window.
  u32 materialMissesCopy = 0;
  u32 materialEvictions = 0;
  // The material key's parts worked out again (material_hash).
  u32 keyPipelines = 0;
  u32 keyTextures = 0;
  // Skinned calls posed on the core 0 helper (0.46.0 test 4), and the FIFO processor's waits for it:
  // at its frames' ends (how long in all), and for the frame's vertices to grow.
  u32 skinnedOnHelper = 0;
  u32 helperFrameWaits = 0;
  u64 helperWaitUs = 0;
  u32 helperRoomWaits = 0;
  // GXSetDrawSync's tokens the helper published after the calls before them (defer_draw_sync,
  // 0.46.0 test 5), and the draw-done waits for it.
  u32 helperTokens = 0;
  u32 helperDrawDones = 0;
  // Immediate draws decoded on the helper (decode_on_helper, 0.46.0 test 7), their vertices, and
  // the waits for it when the copies' room ran out.
  u32 immediateOnHelper = 0;
  u64 immediateVerticesOnHelper = 0;
  u32 helperStageWaits = 0;
};
Stats sStats;
// 0.46.0 test 74, the probe run (aurora_probe_totals): what the Vita leaves out or draws otherwise, as
// totals since the start. The windows log_stats has logged are added up here as it resets them; at
// each frame's end the totals so far, those and the open window's, are published for the game thread
// (publish_probe_totals), which reads them at a probe section's start and end.
struct LostTotals {
  uint64_t immediate = 0;
  uint64_t lines = 0;
  uint64_t linesNarrowed = 0;
  uint64_t points = 0;
  uint64_t immediateFailed = 0;
  uint64_t listsFailed = 0;
  uint64_t callsFailed = 0;
  uint64_t layoutUnsupported = 0;
  uint64_t indirectMaterials = 0;
  uint64_t indirectFixed = 0;
  uint64_t unitsWithoutCopy = 0;
  uint64_t copyStandIns = 0;
  uint64_t copies = 0;
  uint64_t copiesOverLimit = 0;
  uint64_t depthCopies = 0;
  uint64_t alphaRejected = 0;
};
void add_window(LostTotals& t, const Stats& s) noexcept {
  t.immediate += s.immediate;
  t.lines += s.immediateLines;
  t.linesNarrowed += s.immediateLinesNarrowed;
  t.points += s.immediatePoints;
  t.immediateFailed += s.immediateFailed;
  t.listsFailed += s.failMatrixIndex + s.failArray + s.failCommand + s.failEmpty;
  t.callsFailed += s.perCallFailed;
  t.layoutUnsupported += s.layoutUnsupported;
  t.indirectMaterials += s.indirectMaterials;
  t.indirectFixed += s.indirectUnsupported + s.indirectWithoutCopy;
  t.unitsWithoutCopy += s.unitsWithoutCopy;
  t.copyStandIns += s.copyStandIns + s.depthReads;
  t.copies += s.copies;
  t.copiesOverLimit += s.copiesOverLimit;
  t.depthCopies += s.depthCopies;
  t.alphaRejected += s.alphaRejected;
}
LostTotals sLostBase;
std::mutex sLostMutex;
LostTotals sLostPublished;
enum class Fail { None, MatrixIndex, Array, Command, Empty };
Fail sLastFail = Fail::None;
bool sFirstFailLogged = false;

u16 read16(const u8* p, bool le) noexcept {
  return le ? static_cast<u16>(p[0] | (p[1] << 8)) : static_cast<u16>((p[0] << 8) | p[1]);
}

u32 read32(const u8* p, bool le) noexcept {
  return le ? static_cast<u32>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24))
            : static_cast<u32>((p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}

// `count` components of `type` in a row (GX's byte order, or the host's where `le`), the integer
// ones times `scale` (component_scale: 1 / 2^frac), the type and the scale worked out once for the
// vector rather than for each component.
void read_components(const u8* p, GXCompType type, float scale, bool le, u32 count, float* out) noexcept {
  switch (type) {
  case GX_U8:
    for (u32 c = 0; c < count; ++c) {
      out[c] = p[c] * scale;
    }
    break;
  case GX_S8:
    for (u32 c = 0; c < count; ++c) {
      out[c] = static_cast<s8>(p[c]) * scale;
    }
    break;
  case GX_U16:
    for (u32 c = 0; c < count; ++c) {
      out[c] = read16(p + c * 2, le) * scale;
    }
    break;
  case GX_S16:
    for (u32 c = 0; c < count; ++c) {
      out[c] = static_cast<s16>(read16(p + c * 2, le)) * scale;
    }
    break;
  case GX_F32:
    for (u32 c = 0; c < count; ++c) {
      out[c] = std::bit_cast<float>(read32(p + c * 4, le));
    }
    break;
  default:
    for (u32 c = 0; c < count; ++c) {
      out[c] = 0.f;
    }
    break;
  }
}

float component_scale(u8 frac) noexcept { return 1.f / static_cast<float>(1u << frac); }

void read_color(const u8* p, GXCompType type, u8 out[4]) noexcept {
  switch (type) {
  case GX_RGB565: {
    const u16 v = read16(p, false);
    out[0] = static_cast<u8>(((v >> 11) & 31) * 255 / 31);
    out[1] = static_cast<u8>(((v >> 5) & 63) * 255 / 63);
    out[2] = static_cast<u8>((v & 31) * 255 / 31);
    out[3] = 255;
    break;
  }
  case GX_RGB8:
  case GX_RGBX8:
    out[0] = p[0];
    out[1] = p[1];
    out[2] = p[2];
    out[3] = 255;
    break;
  case GX_RGBA4: {
    const u16 v = read16(p, false);
    out[0] = static_cast<u8>(((v >> 12) & 15) * 17);
    out[1] = static_cast<u8>(((v >> 8) & 15) * 17);
    out[2] = static_cast<u8>(((v >> 4) & 15) * 17);
    out[3] = static_cast<u8>((v & 15) * 17);
    break;
  }
  case GX_RGBA6: {
    const u32 v = (u32(p[0]) << 16) | (u32(p[1]) << 8) | p[2];
    out[0] = static_cast<u8>(((v >> 18) & 63) * 255 / 63);
    out[1] = static_cast<u8>(((v >> 12) & 63) * 255 / 63);
    out[2] = static_cast<u8>(((v >> 6) & 63) * 255 / 63);
    out[3] = static_cast<u8>((v & 63) * 255 / 63);
    break;
  }
  case GX_RGBA8:
    std::memcpy(out, p, 4);
    break;
  default:
    out[0] = out[1] = out[2] = out[3] = 255;
    break;
  }
}

// A normal as a vertex holds it: unit length, times 127 (zero stays zero).
void pack_normal(const float n[3], int8_t out[3]) noexcept {
  const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
  const float scale = len > 1e-8f ? 127.f / len : 0.f;
  for (int c = 0; c < 3; ++c) {
    // std::lround's rounding (half away from zero) without its library call: the fraction a
    // truncation leaves is exact at these magnitudes.
    const float v = std::clamp(n[c] * scale, -127.f, 127.f);
    const int whole = static_cast<int>(v);
    const float fraction = v - static_cast<float>(whole);
    out[c] = static_cast<int8_t>(fraction >= 0.5f ? whole + 1 : fraction <= -0.5f ? whole - 1 : whole);
  }
}

// How one of the descriptor's attributes decodes (decode_vertices): where its bytes are and what of
// it a vertex takes, worked out once for a primitive's vertices. Going through all of GX's 21
// attributes for each vertex instead, sizes and coordinate sets found again every time, was most
// of the FIFO thread's 30 ms a frame of immediate draws in Tallon Overworld's heavy rooms.
struct AttrDecode {
  const AttrArray* array = nullptr; // an indexed one's
  float scale = 1.f;
  GXCompType type{};
  u8 attr = 0;
  u8 advance = 0;  // its bytes in the list: its own (direct) or its index (three of them for NBT3)
  u8 elemSize = 0; // the bytes read where it is
  u8 count = 0;    // the components read
  u8 sets = 0;     // a texture coordinate's: the mesh's coordinate sets it fills, a bit each
  bool direct = false;
  bool index16 = false;
  bool wanted = false; // the position, normal, colour and the units' coordinates
};
using DecodePlan = std::array<AttrDecode, GX_VA_TEX7 + 1>;

// The descriptor's attributes in GX's order as format `fmt` has them, `steps` of them. False when
// one is a per-vertex matrix index (not drawn yet).
bool plan_vertices(const VtxFmt& fmt, const TexAttrs& texAttrs, DecodePlan& plan, u32& steps) noexcept {
  steps = 0;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto attr = static_cast<GXAttr>(i);
    const GXAttrType type = g_gxState.vtxDesc[i];
    if (type == GX_NONE) {
      continue;
    }
    if (attr == GX_VA_PNMTXIDX) {
      sLastFail = Fail::MatrixIndex;
      return false;
    }
    const VtxAttrFmt& attrFmt = fmt.attrs[i];
    AttrDecode& d = plan[steps++];
    d = {};
    d.attr = static_cast<u8>(i);
    d.direct = type == GX_DIRECT;
    d.index16 = type != GX_INDEX8;
    d.elemSize = attr <= GX_VA_TEX7MTXIDX
                     ? 1
                     : static_cast<u8>(comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt));
    const bool nbt3 = attr == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3;
    d.advance = d.direct ? d.elemSize : static_cast<u8>((d.index16 ? 2 : 1) * (nbt3 ? 3 : 1));
    for (int set = 0; set < kTexCoords; ++set) {
      d.sets |= texAttrs[set] == i ? static_cast<u8>(1u << set) : 0;
    }
    d.wanted = attr == GX_VA_POS || attr == GX_VA_NRM || attr == GX_VA_CLR0 || d.sets != 0;
    if (!d.wanted) {
      continue;
    }
    d.type = attrFmt.type;
    d.scale = component_scale(attrFmt.frac);
    // The normal is the first three components (of a normal, binormal and tangent's nine too).
    const u32 cnt = comp_cnt_count(attr, attrFmt.cnt);
    d.count = static_cast<u8>(attr == GX_VA_POS   ? std::min<u32>(cnt, 3)
                              : attr == GX_VA_NRM ? 3
                                                  : std::min<u32>(cnt, 2));
    d.array = d.direct ? nullptr : &g_gxState.arrays[i];
  }
  return true;
}

// An indexed normal's packing by its index (decode_list_fast, 0.46.0 test 134): read and packed
// once (read_components, pack_normal: a square root and a division), then taken from here by every
// vertex naming it again. Direct-mapped by the index's low bits; an entry's key is the index with
// the vertex format above it (`tag`: a format's normal may be of another type or scale), good for
// one list's decode (its arrays are the list's).
struct NormalCache {
  static constexpr u32 kSize = 512;
  struct Entry {
    u32 key = UINT32_MAX;
    int8_t packed[3] = {};
  };
  std::array<Entry, kSize> entries;
  u32 tag = 0;
  u32 packs = 0; // normals read and packed (the rest of the indexed ones were taken from here)
  u32 taken = 0;
  void clear() noexcept {
    for (Entry& e : entries) {
      e.key = UINT32_MAX;
    }
    packs = 0;
    taken = 0;
  }
};

// One GX vertex's position, normal, colour (grey without one) and the texture units'
// coordinates, from its bytes in the list (which advance past it), by the plan's `steps`. False
// when it reads outside an array. indices, when given, gets the position's and the normal's array
// indices (UINT32_MAX for one in the list, or none). normals, when given, packs an indexed normal
// once for its index (NormalCache: the same values).
bool decode_vertex(const u8*& vtx, const AttrDecode* plan, u32 steps, u8 grey, vita_gl::Vertex& out,
                   VertexIndices* indices, NormalCache* normals = nullptr) noexcept {
  out = {};
  out.color[0] = out.color[1] = out.color[2] = grey;
  out.color[3] = 255;
  out.raw[0] = out.raw[1] = out.raw[2] = out.raw[3] = 255;
  for (u32 s = 0; s < steps; ++s) {
    const AttrDecode& d = plan[s];
    const u8* data = vtx;
    bool le = false;
    u32 index = 0;
    if (d.direct) {
      vtx += d.advance;
      if (!d.wanted) {
        continue;
      }
    } else {
      index = d.index16 ? read16(vtx, false) : vtx[0];
      vtx += d.advance;
      if (!d.wanted) {
        continue;
      }
      if (indices != nullptr && d.attr == GX_VA_POS) {
        indices->pos = index;
      } else if (indices != nullptr && d.attr == GX_VA_NRM) {
        indices->nrm = index;
      }
      const AttrArray& array = *d.array;
      const u64 offset = u64(index + array.baseIndex) * array.stride;
      if (array.data == nullptr || offset + d.elemSize > array.size) {
        sLastFail = Fail::Array;
        if (!sFirstFailLogged) {
          sFirstFailLogged = true;
          Log.warn("first list not drawn: attribute {} index {} (+{}) stride {} past its array ({} bytes at {})",
                   static_cast<int>(d.attr), index, array.baseIndex, array.stride, array.size, array.data);
        }
        return false;
      }
      data = static_cast<const u8*>(array.data) + offset;
      le = array.le;
    }
    switch (d.attr) {
    case GX_VA_POS:
      read_components(data, d.type, d.scale, le, d.count, out.pos);
      break;
    case GX_VA_NRM: {
      if (normals != nullptr && !d.direct) {
        const u32 key = normals->tag | index;
        NormalCache::Entry& e = normals->entries[index & (NormalCache::kSize - 1)];
        if (e.key != key) {
          float n[3];
          read_components(data, d.type, d.scale, le, 3, n);
          pack_normal(n, e.packed);
          e.key = key;
          ++normals->packs;
        } else {
          ++normals->taken;
        }
        std::memcpy(out.normal, e.packed, sizeof(out.normal));
        break;
      }
      float n[3];
      read_components(data, d.type, d.scale, le, 3, n);
      pack_normal(n, out.normal);
      break;
    }
    case GX_VA_CLR0:
      read_color(data, d.type, out.color);
      std::memcpy(out.raw, out.color, sizeof(out.raw));
      break;
    default: {
      float st[2] = {};
      read_components(data, d.type, d.scale, le, d.count, st);
      for (int set = 0; set < kTexCoords; ++set) {
        if ((d.sets & (1u << set)) != 0) {
          out.uv[set][0] = st[0];
          out.uv[set][1] = st[1];
        }
      }
      break;
    }
    }
  }
  return true;
}

void append_triangle(std::vector<vita_gl::Vertex>& out, const vita_gl::Vertex& a, const vita_gl::Vertex& b,
                     const vita_gl::Vertex& c, bool textured) {
  // A face normal, in the model's space, shades the face (the fixed-function draw has no light):
  // up-facing brightest (the game's world is Z-up), walls by which way they face, so the shapes
  // read. Less of it on textured faces, whose lightmaps carry their own light.
  const float u[3] = {b.pos[0] - a.pos[0], b.pos[1] - a.pos[1], b.pos[2] - a.pos[2]};
  const float v[3] = {c.pos[0] - a.pos[0], c.pos[1] - a.pos[1], c.pos[2] - a.pos[2]};
  float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
  const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
  float shade = 1.f;
  if (len > 1e-8f) {
    const float facing = (0.65f * std::fabs(n[2]) + 0.35f * std::fabs(n[0])) / len;
    shade = textured ? 0.6f + 0.4f * facing : 0.3f + 0.7f * facing;
  }
  // The generated programs take the shading on its own, as the light a lit channel adds to its
  // ambient colour (vita_tev.cpp), from the same face normal without the textured damping.
  const float light = len > 1e-8f ? 0.3f + 0.7f * (0.65f * std::fabs(n[2]) + 0.35f * std::fabs(n[0])) / len : 1.f;
  for (const vita_gl::Vertex* src : {&a, &b, &c}) {
    vita_gl::Vertex vertex = *src;
    for (int i = 0; i < 3; ++i) {
      vertex.color[i] = static_cast<u8>(std::min(255.f, vertex.color[i] * shade));
    }
    vertex.shade = static_cast<u8>(std::min(255.f, light * 255.f));
    out.push_back(vertex);
  }
}

// Without a colour of their own, textured faces take their textures' as they are.
u8 grey_for(const TexAttrs& texAttrs) noexcept { return texAttrs[0] != kNoTexAttr ? 255 : 200; }

// A primitive whose attributes all sit in the list (an immediate draw's, as the particles, the snow
// and the HUD send them): each attribute's reading worked out once into an operation of its own,
// the vertex started from one made once, run in a tight loop (0.42.0 test 24: the decode was 4 ms a
// frame of the FIFO thread's in Magmoor and 32 to 39 in Phendrana's snow, ~27,000 vertices). The
// common layouts read with straight code, the others through read_components and read_color as
// decode_vertex does: the vertices are decode_vertex's, value for value.
enum class DirectOp : u8 {
  Skip,      // not wanted: its bytes passed over
  PosF32x3,  // three f32
  PosS16x3,  // three s16 times the scale
  PosAny,    // read_components into the position
  Normal,    // read_components then pack_normal
  ClrRgba8,  // four bytes as they are
  ClrAny,    // read_color
  TexF32x2,  // two f32 into the sets
  TexS16x2,  // two s16 times the scale
  TexU8x2,   // two u8 times the scale
  TexS8x2,   // two s8 times the scale
  TexAny,    // read_components into the sets
};

struct DirectStep {
  DirectOp op = DirectOp::Skip;
  u8 advance = 0;
  u8 count = 0;
  u8 sets = 0;
  GXCompType type{};
  float scale = 1.f;
};

// The plan's steps as operations, and the bytes a vertex takes; false when one is an index (the
// general path then).
bool plan_direct(const AttrDecode* plan, u32 steps, DirectStep* out, u32& stride) noexcept {
  stride = 0;
  for (u32 s = 0; s < steps; ++s) {
    const AttrDecode& d = plan[s];
    if (!d.direct) {
      return false;
    }
    DirectStep& o = out[s];
    o = {};
    o.advance = d.advance;
    stride += d.advance;
    if (!d.wanted) {
      continue;
    }
    o.count = d.count;
    o.sets = d.sets;
    o.type = d.type;
    o.scale = d.scale;
    switch (d.attr) {
    case GX_VA_POS:
      o.op = d.type == GX_F32 && d.count == 3   ? DirectOp::PosF32x3
             : d.type == GX_S16 && d.count == 3 ? DirectOp::PosS16x3
                                                : DirectOp::PosAny;
      break;
    case GX_VA_NRM:
      o.op = DirectOp::Normal;
      break;
    case GX_VA_CLR0:
      o.op = d.type == GX_RGBA8 ? DirectOp::ClrRgba8 : DirectOp::ClrAny;
      break;
    default:
      o.op = d.count != 2         ? DirectOp::TexAny
             : d.type == GX_F32 ? DirectOp::TexF32x2
             : d.type == GX_S16 ? DirectOp::TexS16x2
             : d.type == GX_U8  ? DirectOp::TexU8x2
             : d.type == GX_S8  ? DirectOp::TexS8x2
                                : DirectOp::TexAny;
      break;
    }
  }
  return stride != 0;
}

inline void put_sets(vita_gl::Vertex& v, u8 sets, float s, float t) noexcept {
  for (int set = 0; set < kTexCoords; ++set) {
    if ((sets & (1u << set)) != 0) {
      v.uv[set][0] = s;
      v.uv[set][1] = t;
    }
  }
}

// The frame's own vertices are written once each, whole (0.46.0 test 56): since then they are in the
// GPU's memory as a rule (vita_gl's VertexArena), uncached, where each store goes out to memory on
// its own, so a vertex is made in a local and stored in one piece (a field set twice, the base's
// and then its own, would go out twice). Test 55 asked for the lines being written ahead of time
// (PLD), which changed nothing in its log (0.74 us an immediate vertex against test 53's 0.70);
// only what the loops read is still asked for ahead: a skinned template's vertices and the posed
// arrays (kReadAhead vertices on, two lines each, a 56-byte vertex spanning at most three, its last
// the next one's first). The addresses are worked out as integers: past an array's end they are
// only hints, never pointers into it, and PLD never faults.
constexpr u32 kReadAhead = 6;
inline void prefetch_at(uintptr_t at) noexcept { __builtin_prefetch(reinterpret_cast<const void*>(at)); }
inline void prefetch_vertex(const vita_gl::Vertex* v, u32 index) noexcept {
  const uintptr_t at = reinterpret_cast<uintptr_t>(v) + uintptr_t{index} * sizeof(vita_gl::Vertex);
  prefetch_at(at);
  prefetch_at(at + 32);
}

// The snow's and the ash's (CEnvFxManager: an s16 position and s8 coordinates, 8 bytes) and the
// particles' (a float position, an RGBA8 colour and float coordinates) in loops of their own, as
// the general loop's steps decode them; the general loop's switch, its targets taken in turn from
// one branch, mispredicts each step.
bool decode_direct_known(const u8* vtx, const DirectStep* steps, u32 nsteps, u32 stride, u32 count,
                         const vita_gl::Vertex& base, vita_gl::Vertex* out) noexcept {
  if (nsteps == 2 && steps[0].op == DirectOp::PosS16x3 && steps[1].op == DirectOp::TexS8x2) {
    const float ps = steps[0].scale;
    const float ts = steps[1].scale;
    const u8 sets = steps[1].sets;
    const u32 texAt = steps[0].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::Vertex v = base;
      v.pos[0] = static_cast<s16>(read16(vtx, false)) * ps;
      v.pos[1] = static_cast<s16>(read16(vtx + 2, false)) * ps;
      v.pos[2] = static_cast<s16>(read16(vtx + 4, false)) * ps;
      put_sets(v, sets, static_cast<s8>(vtx[texAt]) * ts, static_cast<s8>(vtx[texAt + 1]) * ts);
      out[i] = v;
    }
    return true;
  }
  if (nsteps == 3 && steps[0].op == DirectOp::PosF32x3 && steps[1].op == DirectOp::ClrRgba8 &&
      steps[2].op == DirectOp::TexF32x2) {
    const u8 sets = steps[2].sets;
    const u32 clrAt = steps[0].advance;
    const u32 texAt = clrAt + steps[1].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::Vertex v = base;
      v.pos[0] = std::bit_cast<float>(read32(vtx, false));
      v.pos[1] = std::bit_cast<float>(read32(vtx + 4, false));
      v.pos[2] = std::bit_cast<float>(read32(vtx + 8, false));
      std::memcpy(v.color, vtx + clrAt, 4);
      std::memcpy(v.raw, vtx + clrAt, 4);
      put_sets(v, sets, std::bit_cast<float>(read32(vtx + texAt, false)),
               std::bit_cast<float>(read32(vtx + texAt + 4, false)));
      out[i] = v;
    }
    return true;
  }
  // 0.46.0 test 86: the water's and the lava's (CFluidPlaneRender: a float position, an s8 normal,
  // or the bump-mapped water's three of which the first is read, then an RGBA8 colour), as the
  // general loop's Normal step reads it (read_components' S8 case, then pack_normal).
  if (nsteps == 3 && steps[0].op == DirectOp::PosF32x3 && steps[1].op == DirectOp::Normal &&
      steps[1].type == GX_S8 && steps[2].op == DirectOp::ClrRgba8) {
    const float ns = steps[1].scale;
    const u32 nrmAt = steps[0].advance;
    const u32 clrAt = nrmAt + steps[1].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::Vertex v = base;
      v.pos[0] = std::bit_cast<float>(read32(vtx, false));
      v.pos[1] = std::bit_cast<float>(read32(vtx + 4, false));
      v.pos[2] = std::bit_cast<float>(read32(vtx + 8, false));
      const float n[3] = {static_cast<s8>(vtx[nrmAt]) * ns, static_cast<s8>(vtx[nrmAt + 1]) * ns,
                          static_cast<s8>(vtx[nrmAt + 2]) * ns};
      pack_normal(n, v.normal);
      std::memcpy(v.color, vtx + clrAt, 4);
      std::memcpy(v.raw, vtx + clrAt, 4);
      out[i] = v;
    }
    return true;
  }
  return false;
}

// `count` vertices of `stride` bytes each from `vtx` (room for them checked by the caller).
void decode_direct(const u8* vtx, const DirectStep* steps, u32 nsteps, u32 stride, u32 count, u8 grey,
                   vita_gl::Vertex* out) noexcept {
  vita_gl::Vertex base{};
  base.color[0] = base.color[1] = base.color[2] = grey;
  base.color[3] = 255;
  base.raw[0] = base.raw[1] = base.raw[2] = base.raw[3] = 255;
  if (decode_direct_known(vtx, steps, nsteps, stride, count, base, out)) {
    return;
  }
  for (u32 i = 0; i < count; ++i, vtx += stride) {
    vita_gl::Vertex v = base;
    const u8* p = vtx;
    for (u32 s = 0; s < nsteps; ++s) {
      const DirectStep& d = steps[s];
      switch (d.op) {
      case DirectOp::Skip:
        break;
      case DirectOp::PosF32x3:
        v.pos[0] = std::bit_cast<float>(read32(p, false));
        v.pos[1] = std::bit_cast<float>(read32(p + 4, false));
        v.pos[2] = std::bit_cast<float>(read32(p + 8, false));
        break;
      case DirectOp::PosS16x3:
        v.pos[0] = static_cast<s16>(read16(p, false)) * d.scale;
        v.pos[1] = static_cast<s16>(read16(p + 2, false)) * d.scale;
        v.pos[2] = static_cast<s16>(read16(p + 4, false)) * d.scale;
        break;
      case DirectOp::PosAny:
        read_components(p, d.type, d.scale, false, d.count, v.pos);
        break;
      case DirectOp::Normal: {
        float n[3];
        read_components(p, d.type, d.scale, false, 3, n);
        pack_normal(n, v.normal);
        break;
      }
      case DirectOp::ClrRgba8:
        std::memcpy(v.color, p, 4);
        std::memcpy(v.raw, p, 4);
        break;
      case DirectOp::ClrAny:
        read_color(p, d.type, v.color);
        std::memcpy(v.raw, v.color, sizeof(v.raw));
        break;
      case DirectOp::TexF32x2:
        put_sets(v, d.sets, std::bit_cast<float>(read32(p, false)), std::bit_cast<float>(read32(p + 4, false)));
        break;
      case DirectOp::TexS16x2:
        put_sets(v, d.sets, static_cast<s16>(read16(p, false)) * d.scale,
                 static_cast<s16>(read16(p + 2, false)) * d.scale);
        break;
      case DirectOp::TexU8x2:
        put_sets(v, d.sets, p[0] * d.scale, p[1] * d.scale);
        break;
      case DirectOp::TexS8x2:
        put_sets(v, d.sets, static_cast<s8>(p[0]) * d.scale, static_cast<s8>(p[1]) * d.scale);
        break;
      case DirectOp::TexAny: {
        float st[2] = {};
        read_components(p, d.type, d.scale, false, d.count, st);
        put_sets(v, d.sets, st[0], st[1]);
        break;
      }
      }
      p += d.advance;
    }
    out[i] = v;
  }
}

// 0.46.0 test 58. An immediate draw's vertices as compact ones (vita_gl::CompactVertex: the
// position, the raw colour and one coordinate pair, 24 bytes where a whole vertex is 56) where they
// all sit in the list (decode_direct's), a position, at most a colour and one pair, no normal; and
// where its program and its alpha pass's read nothing else (no normal, their coordinates' inputs that
// pair's sets alone). The snow's and the ash's, the particles' quads: in test 56's ending some
// 27,000 vertices a frame, the core 0 helper's (and the FIFO processor's) writes. The values are
// decode_direct's: the colour as raw (255s without one), the pair the coordinates' input.
struct CompactPlan {
  DirectStep steps[GX_VA_TEX7 + 1];
  u32 nsteps = 0;
  u32 stride = 0;
  u8 uvSets = 0;
};

bool compact_plan(GXVtxFmt fmt, const TexAttrs& texAttrs, const TevProgram* program, const TevProgram* alphaProgram,
                  u32 count, const u8* vtx, const u8* end, CompactPlan& cp) noexcept {
  DecodePlan plan;
  u32 steps = 0;
  if (!plan_vertices(g_gxState.vtxFmts[fmt], texAttrs, plan, steps) || steps == 0 ||
      !plan_direct(plan.data(), steps, cp.steps, cp.stride)) {
    return false;
  }
  if (vtx > end || static_cast<u64>(count) * cp.stride > static_cast<u64>(end - vtx)) {
    return false;
  }
  cp.nsteps = steps;
  cp.uvSets = 0;
  int positions = 0;
  int colors = 0;
  int pairs = 0;
  for (u32 s = 0; s < steps; ++s) {
    const DirectStep& d = cp.steps[s];
    switch (d.op) {
    case DirectOp::Skip:
      break;
    case DirectOp::PosF32x3:
    case DirectOp::PosS16x3:
    case DirectOp::PosAny:
      positions += d.count <= 3 ? 1 : 2;
      break;
    case DirectOp::ClrRgba8:
    case DirectOp::ClrAny:
      ++colors;
      break;
    case DirectOp::TexF32x2:
    case DirectOp::TexS16x2:
    case DirectOp::TexU8x2:
    case DirectOp::TexS8x2:
    case DirectOp::TexAny:
      pairs += d.count <= 2 ? 1 : 2;
      cp.uvSets = d.sets;
      break;
    case DirectOp::Normal:
      return false;
    }
  }
  if (positions != 1 || colors > 1 || pairs > 1) {
    return false;
  }
  for (const TevProgram* p : {program, alphaProgram}) {
    if (p != nullptr && (p->normalInput || (p->uvInputs & ~cp.uvSets) != 0)) {
      return false;
    }
  }
  return true;
}

// `count` compact vertices of `stride` bytes each from `vtx` (room for them checked by the caller),
// each made whole and stored once (the comment at kReadAhead).
void decode_compact(const u8* vtx, const CompactPlan& cp, u32 count, vita_gl::CompactVertex* out) noexcept {
  const DirectStep* const steps = cp.steps;
  const u32 nsteps = cp.nsteps;
  const u32 stride = cp.stride;
  vita_gl::CompactVertex base{};
  base.raw[0] = base.raw[1] = base.raw[2] = base.raw[3] = 255;
  // The snow's and the ash's (CEnvFxManager) and the particles' layouts in loops of their own, as
  // decode_direct_known has them.
  if (nsteps == 2 && steps[0].op == DirectOp::PosS16x3 && steps[1].op == DirectOp::TexS8x2) {
    const float ps = steps[0].scale;
    const float ts = steps[1].scale;
    const u32 texAt = steps[0].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::CompactVertex v = base;
      v.pos[0] = static_cast<s16>(read16(vtx, false)) * ps;
      v.pos[1] = static_cast<s16>(read16(vtx + 2, false)) * ps;
      v.pos[2] = static_cast<s16>(read16(vtx + 4, false)) * ps;
      v.uv[0] = static_cast<s8>(vtx[texAt]) * ts;
      v.uv[1] = static_cast<s8>(vtx[texAt + 1]) * ts;
      out[i] = v;
    }
    return;
  }
  if (nsteps == 3 && steps[0].op == DirectOp::PosF32x3 && steps[1].op == DirectOp::ClrRgba8 &&
      steps[2].op == DirectOp::TexF32x2) {
    const u32 clrAt = steps[0].advance;
    const u32 texAt = clrAt + steps[1].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::CompactVertex v;
      v.pos[0] = std::bit_cast<float>(read32(vtx, false));
      v.pos[1] = std::bit_cast<float>(read32(vtx + 4, false));
      v.pos[2] = std::bit_cast<float>(read32(vtx + 8, false));
      std::memcpy(v.raw, vtx + clrAt, 4);
      v.uv[0] = std::bit_cast<float>(read32(vtx + texAt, false));
      v.uv[1] = std::bit_cast<float>(read32(vtx + texAt + 4, false));
      out[i] = v;
    }
    return;
  }
  // 0.46.0 test 86: a basic particle's (CElementGen: a float position, an RGBA8 colour, its constant
  // s8 pair) and the water's without normals (a float position and an RGBA8 colour), as the loop
  // below decodes them: every field the first sets, the second's pair the base's zeros.
  if (nsteps == 3 && steps[0].op == DirectOp::PosF32x3 && steps[1].op == DirectOp::ClrRgba8 &&
      steps[2].op == DirectOp::TexS8x2) {
    const float ts = steps[2].scale;
    const u32 clrAt = steps[0].advance;
    const u32 texAt = clrAt + steps[1].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::CompactVertex v;
      v.pos[0] = std::bit_cast<float>(read32(vtx, false));
      v.pos[1] = std::bit_cast<float>(read32(vtx + 4, false));
      v.pos[2] = std::bit_cast<float>(read32(vtx + 8, false));
      std::memcpy(v.raw, vtx + clrAt, 4);
      v.uv[0] = static_cast<s8>(vtx[texAt]) * ts;
      v.uv[1] = static_cast<s8>(vtx[texAt + 1]) * ts;
      out[i] = v;
    }
    return;
  }
  if (nsteps == 2 && steps[0].op == DirectOp::PosF32x3 && steps[1].op == DirectOp::ClrRgba8) {
    const u32 clrAt = steps[0].advance;
    for (u32 i = 0; i < count; ++i, vtx += stride) {
      vita_gl::CompactVertex v = base;
      v.pos[0] = std::bit_cast<float>(read32(vtx, false));
      v.pos[1] = std::bit_cast<float>(read32(vtx + 4, false));
      v.pos[2] = std::bit_cast<float>(read32(vtx + 8, false));
      std::memcpy(v.raw, vtx + clrAt, 4);
      out[i] = v;
    }
    return;
  }
  for (u32 i = 0; i < count; ++i, vtx += stride) {
    vita_gl::CompactVertex v = base;
    const u8* p = vtx;
    for (u32 s = 0; s < nsteps; ++s) {
      const DirectStep& d = steps[s];
      switch (d.op) {
      case DirectOp::Skip:
      case DirectOp::Normal:
        break;
      case DirectOp::PosF32x3:
        v.pos[0] = std::bit_cast<float>(read32(p, false));
        v.pos[1] = std::bit_cast<float>(read32(p + 4, false));
        v.pos[2] = std::bit_cast<float>(read32(p + 8, false));
        break;
      case DirectOp::PosS16x3:
        v.pos[0] = static_cast<s16>(read16(p, false)) * d.scale;
        v.pos[1] = static_cast<s16>(read16(p + 2, false)) * d.scale;
        v.pos[2] = static_cast<s16>(read16(p + 4, false)) * d.scale;
        break;
      case DirectOp::PosAny:
        read_components(p, d.type, d.scale, false, d.count, v.pos);
        break;
      case DirectOp::ClrRgba8:
        std::memcpy(v.raw, p, 4);
        break;
      case DirectOp::ClrAny:
        read_color(p, d.type, v.raw);
        break;
      case DirectOp::TexF32x2:
        v.uv[0] = std::bit_cast<float>(read32(p, false));
        v.uv[1] = std::bit_cast<float>(read32(p + 4, false));
        break;
      case DirectOp::TexS16x2:
        v.uv[0] = static_cast<s16>(read16(p, false)) * d.scale;
        v.uv[1] = static_cast<s16>(read16(p + 2, false)) * d.scale;
        break;
      case DirectOp::TexU8x2:
        v.uv[0] = p[0] * d.scale;
        v.uv[1] = p[1] * d.scale;
        break;
      case DirectOp::TexS8x2:
        v.uv[0] = static_cast<s8>(p[0]) * d.scale;
        v.uv[1] = static_cast<s8>(p[1]) * d.scale;
        break;
      case DirectOp::TexAny:
        read_components(p, d.type, d.scale, false, d.count, v.uv);
        break;
      }
      p += d.advance;
    }
    out[i] = v;
  }
}

// Decodes `count` vertices from `vtx` (which advances past them) into `out`, room for them, false
// when one cannot be. indices, when given, gets each one's position and normal indices
// (decode_vertex).
bool decode_vertices(const u8*& vtx, const u8* end, GXVtxFmt fmt, u32 count, const TexAttrs& texAttrs,
                     vita_gl::Vertex* out, VertexIndices* indices = nullptr) noexcept {
  if (count == 0) {
    return vtx <= end;
  }
  const u8 grey = grey_for(texAttrs);
  DecodePlan plan;
  u32 steps = 0;
  if (!plan_vertices(g_gxState.vtxFmts[fmt], texAttrs, plan, steps)) {
    return false;
  }
  // All in the list: every vertex takes `stride` bytes, so the general loop's checks (each vertex
  // starting before `end`, the last ending by it) come to the last one ending by `end`.
  DirectStep direct[GX_VA_TEX7 + 1];
  u32 stride = 0;
  if (indices == nullptr && steps != 0 && plan_direct(plan.data(), steps, direct, stride)) {
    if (vtx > end || static_cast<u64>(count) * stride > static_cast<u64>(end - vtx)) {
      return false;
    }
    decode_direct(vtx, direct, steps, stride, count, grey, out);
    vtx += static_cast<size_t>(count) * stride;
    return true;
  }
  for (u32 i = 0; i < count; ++i) {
    // Made whole here, then stored (out may be the GPU's memory: the comment at kReadAhead).
    vita_gl::Vertex v;
    if (vtx >= end || !decode_vertex(vtx, plan.data(), steps, grey, v, indices != nullptr ? &indices[i] : nullptr)) {
      return false;
    }
    out[i] = v;
  }
  return vtx <= end;
}

bool decode_vertices(const u8*& vtx, const u8* end, GXVtxFmt fmt, u32 count, const TexAttrs& texAttrs,
                     std::vector<vita_gl::Vertex>& out, std::vector<VertexIndices>* indices = nullptr) noexcept {
  out.resize(count);
  if (indices != nullptr) {
    indices->assign(count, VertexIndices{});
  }
  return decode_vertices(vtx, end, fmt, count, texAttrs, out.data(), indices != nullptr ? indices->data() : nullptr);
}

// The vertices of a primitive of `count` as triangles, three indices apiece, appended to `order`.
// Lines and points add none.
void triangle_order(GXPrimitive type, u32 count, std::vector<u32>& order) noexcept {
  const auto add = [&order](u32 a, u32 b, u32 c) {
    order.push_back(a);
    order.push_back(b);
    order.push_back(c);
  };
  switch (type) {
  case GX_TRIANGLES:
    for (u32 i = 0; i + 2 < count; i += 3) {
      add(i, i + 1, i + 2);
    }
    break;
  case GX_TRIANGLESTRIP:
    for (u32 i = 0; i + 2 < count; ++i) {
      if ((i & 1) == 0) {
        add(i, i + 1, i + 2);
      } else {
        add(i + 1, i, i + 2);
      }
    }
    break;
  case GX_TRIANGLEFAN:
    for (u32 i = 1; i + 1 < count; ++i) {
      add(0, i, i + 1);
    }
    break;
  case GX_QUADS:
    for (u32 i = 0; i + 3 < count; i += 4) {
      add(i, i + 1, i + 2);
      add(i, i + 2, i + 3);
    }
    break;
  default:
    break; // lines and points: not drawn yet
  }
}

// A primitive's triangles as indices into its vertices, for an immediate draw with a program,
// which reads no face's shading (vita_tev.cpp): its vertices are drawn as decoded, none copied to
// each triangle's corners. Shared by every draw of the same primitive and vertex count (a
// particle's quad, a strip of the water's), padded for vitaGL's pool
// (vita_gl::pad_triangle_indices). Null for one that makes no triangle.
std::shared_ptr<const std::vector<u16>> triangle_indices(GXPrimitive type, u16 count) noexcept {
  static std::unordered_map<u32, std::shared_ptr<const std::vector<u16>>> sPatterns;
  const u32 key = static_cast<u32>(type) << 16 | count;
  if (const auto it = sPatterns.find(key); it != sPatterns.end()) {
    return it->second;
  }
  static std::vector<u32> order;
  order.clear();
  triangle_order(type, count, order);
  if (order.empty()) {
    return nullptr;
  }
  auto indices = std::make_shared<std::vector<u16>>(order.begin(), order.end());
  vita_gl::pad_triangle_indices(*indices);
  // A bound on what odd counts leave behind.
  if (sPatterns.size() >= 4096) {
    sPatterns.clear();
  }
  sPatterns.emplace(key, indices);
  return indices;
}

// One primitive's vertices as triangles, appended to `triangles`; with primPos given, outPos gets
// the indices of each vertex appended.
void triangulate(GXPrimitive type, const std::vector<vita_gl::Vertex>& prim, bool textured,
                 std::vector<vita_gl::Vertex>& triangles, const std::vector<VertexIndices>* primPos = nullptr,
                 std::vector<VertexIndices>* outPos = nullptr) noexcept {
  static std::vector<u32> order;
  order.clear();
  triangle_order(type, static_cast<u32>(prim.size()), order);
  // Room for them at once (a list's primitives append in turn: the room grows by doubling).
  if (const size_t needed = triangles.size() + order.size(); needed > triangles.capacity()) {
    triangles.reserve(std::max(needed, triangles.capacity() * 2));
  }
  for (size_t i = 0; i + 2 < order.size(); i += 3) {
    append_triangle(triangles, prim[order[i]], prim[order[i + 1]], prim[order[i + 2]], textured);
    if (primPos != nullptr && outPos != nullptr) {
      for (size_t k = 0; k < 3; ++k) {
        outPos->push_back((*primPos)[order[i + k]]);
      }
    }
  }
}

// decode_list_fast's vertices of a primitive (FIFO thread), kept between lists.
std::vector<vita_gl::Vertex> sFastPrim;

// The list's triangles, or none when it holds anything this path cannot draw yet; fmtMask gets
// the vertex formats it read, and posIndices (when given) each triangle vertex's position and normal
// indices.
std::vector<vita_gl::Vertex> decode_list(const std::vector<u8>& bytes, u32 size, const TexAttrs& texAttrs,
                                         u8& fmtMask, std::vector<VertexIndices>* posIndices = nullptr) noexcept {
  const bool textured = texAttrs[0] != kNoTexAttr;
  std::vector<vita_gl::Vertex> triangles;
  std::vector<vita_gl::Vertex> prim;
  std::vector<VertexIndices> primPos;
  size_t pos = 0;
  const size_t end = std::min<size_t>(size, bytes.size());
  while (pos < end) {
    const u8 cmd = bytes[pos++];
    if (cmd == GX_NOP) {
      continue;
    }
    if (cmd < 0x80 || end - pos < 2) {
      sLastFail = Fail::Command;
      return {};
    }
    const auto fmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK);
    fmtMask |= static_cast<u8>(1u << fmt);
    const auto type = static_cast<GXPrimitive>(cmd & GX_OPCODE_MASK);
    const u16 count = static_cast<u16>((bytes[pos] << 8) | bytes[pos + 1]);
    pos += 2;
    const u8* vtx = bytes.data() + pos;
    if (!decode_vertices(vtx, bytes.data() + end, fmt, count, texAttrs, prim,
                         posIndices != nullptr ? &primPos : nullptr)) {
      return {};
    }
    pos = static_cast<size_t>(vtx - bytes.data());
    triangulate(type, prim, textured, triangles, posIndices != nullptr ? &primPos : nullptr, posIndices);
  }
  return triangles;
}

// 0.46.0 test 134 ("the decodes"): decode_list's triangles, value for value, with less work around
// the vertices. Test 133's probe decoded 11,012 lists at 0.5 ms each, 5.5 s of the FIFO thread's:
// most of a warp's first frame (682 of the heaviest one's 1,014 ms) and a door's stutter.
// - Each vertex format's plan worked out once for the list (decode_vertices made it for every
//   primitive, plan_vertices going through GX's 21 attributes and the units' coordinates each time;
//   a room's strips are tens of vertices).
// - The triangles' room reserved once, from a first pass over the commands adding up their
//   primitives' corners (it grew by doubling, each growth copying all it held).
// - A primitive's triangles made straight from its vertices, in triangle_order's order, not through
//   a list of their indices read back.
// - An indexed normal packed once for its index (NormalCache).
// A list the first pass finds anything odd in (a command, a format with matrix indices or no bytes,
// a primitive past the list's end) goes to decode_list as it is, to fail there as it did. Every
// 64th list is decoded by decode_list too and the two compared, and both timed ([decode] line).
struct ListFormat {
  DecodePlan plan;
  DirectStep direct[GX_VA_TEX7 + 1];
  u32 steps = 0;
  u32 stride = 0;      // a vertex's bytes in the list
  bool planned = false; // the format's first primitive was seen
  bool ok = false;      // plan_vertices took it
  bool allDirect = false;
};

// The triangle corners a primitive of `count` vertices makes (triangle_order's three a triangle).
u32 corner_count(GXPrimitive type, u32 count) noexcept {
  switch (type) {
  case GX_TRIANGLES:
    return count / 3 * 3;
  case GX_TRIANGLESTRIP:
  case GX_TRIANGLEFAN:
    return count >= 3 ? (count - 2) * 3 : 0;
  case GX_QUADS:
    return count / 4 * 6;
  default:
    return 0;
  }
}

struct DecodeStats {
  u32 lists = 0;          // decoded here
  u32 fellBack = 0;       // given to decode_list
  u32 failed = 0;         // decoded here into nothing (an array read past its end)
  u64 prims = 0;
  u64 vertices = 0;       // GX's, decoded
  u64 corners = 0;        // the triangles' vertices made
  u64 normalPacks = 0;    // indexed normals read and packed
  u64 normalsTaken = 0;   // indexed normals taken from the cache
  u64 us = 0;             // the lists decoded here, in all
  u32 sampled = 0;        // lists timed in their parts (every 16th)
  u64 sampledPrims = 0;   // their primitives (each timed with two more reads of the clock)
  u64 sampledUs = 0;      // those lists' time
  u64 sampledDecodeUs = 0; // of it, their vertices'
  u64 sampledEmitUs = 0;   // of it, their triangles'
  u32 checked = 0;        // lists decoded by decode_list too
  u32 differed = 0;
  u64 checkedFastUs = 0;
  u64 checkedOldUs = 0;
};
DecodeStats sDecodeStats;
u32 sDecodeSerial = 0;
bool sDecodeDiffLogged = false;
NormalCache sNormalCache;
// decode_list_fast's formats (FIFO thread): each list plans the ones it names again (`planned`
// cleared at its start), kept here rather than made on the stack for each list (6 KiB).
std::array<ListFormat, 8> sListFormats;

std::vector<vita_gl::Vertex> decode_list_fast(const std::vector<u8>& bytes, u32 size, const TexAttrs& texAttrs,
                                              u8& fmtMask, bool sample, bool& fellBack) noexcept {
  fellBack = false;
  const bool textured = texAttrs[0] != kNoTexAttr;
  const u8 grey = grey_for(texAttrs);
  const size_t end = std::min<size_t>(size, bytes.size());
  std::array<ListFormat, 8>& formats = sListFormats;
  for (ListFormat& f : formats) {
    f.planned = false;
  }
  // The first pass: the commands as decode_list reads them, each format planned once, the corners
  // added up.
  size_t pos = 0;
  size_t corners = 0;
  while (pos < end) {
    const u8 cmd = bytes[pos++];
    if (cmd == GX_NOP) {
      continue;
    }
    if (cmd < 0x80 || end - pos < 2) {
      fellBack = true;
      return {};
    }
    ListFormat& f = formats[cmd & GX_VAT_MASK];
    if (!f.planned) {
      f.planned = true;
      f.stride = 0;
      f.allDirect = false;
      f.ok = plan_vertices(g_gxState.vtxFmts[cmd & GX_VAT_MASK], texAttrs, f.plan, f.steps);
      if (f.ok) {
        for (u32 i = 0; i < f.steps; ++i) {
          f.stride += f.plan[i].advance;
        }
        u32 directStride = 0;
        f.allDirect = f.steps != 0 && plan_direct(f.plan.data(), f.steps, f.direct, directStride);
      }
    }
    const u32 count = static_cast<u32>((bytes[pos] << 8) | bytes[pos + 1]);
    pos += 2;
    const u64 span = static_cast<u64>(count) * f.stride;
    if (!f.ok || (count != 0 && f.stride == 0) || span > end - pos) {
      fellBack = true;
      return {};
    }
    pos += static_cast<size_t>(span);
    corners += corner_count(static_cast<GXPrimitive>(cmd & GX_OPCODE_MASK), count);
  }
  // The second: each primitive's vertices decoded, then its triangles made.
  std::vector<vita_gl::Vertex> triangles;
  triangles.reserve(corners);
  std::vector<vita_gl::Vertex>& prim = sFastPrim;
  NormalCache& normals = sNormalCache;
  normals.clear();
  u64 decodeUs = 0;
  u64 emitUs = 0;
  u64 vertices = 0;
  u32 prims = 0;
  pos = 0;
  while (pos < end) {
    const u8 cmd = bytes[pos++];
    if (cmd == GX_NOP) {
      continue;
    }
    const u32 fmt = cmd & GX_VAT_MASK;
    fmtMask |= static_cast<u8>(1u << fmt);
    const auto type = static_cast<GXPrimitive>(cmd & GX_OPCODE_MASK);
    const u32 count = static_cast<u32>((bytes[pos] << 8) | bytes[pos + 1]);
    pos += 2;
    const ListFormat& f = formats[fmt];
    const u8* vtx = bytes.data() + pos;
    const u64 t0 = sample ? vita_gl::hitch::now_us() : 0;
    // Only grown (resize's growth zeroes the vertices it adds, all written here anyway).
    if (prim.size() < count) {
      prim.resize(count);
    }
    if (count != 0 && f.allDirect) {
      // decode_vertices' path for a primitive whose attributes all sit in the list.
      decode_direct(vtx, f.direct, f.steps, f.stride, count, grey, prim.data());
      vtx += static_cast<size_t>(count) * f.stride;
    } else {
      normals.tag = fmt << 16;
      for (u32 i = 0; i < count; ++i) {
        // Made whole here, then stored, as decode_vertices does.
        vita_gl::Vertex v;
        if (!decode_vertex(vtx, f.plan.data(), f.steps, grey, v, nullptr, &normals)) {
          ++sDecodeStats.failed;
          return {};
        }
        prim[i] = v;
      }
    }
    pos = static_cast<size_t>(vtx - bytes.data());
    const u64 t1 = sample ? vita_gl::hitch::now_us() : 0;
    const vita_gl::Vertex* const p = prim.data();
    switch (type) {
    case GX_TRIANGLES:
      for (u32 i = 0; i + 2 < count; i += 3) {
        append_triangle(triangles, p[i], p[i + 1], p[i + 2], textured);
      }
      break;
    case GX_TRIANGLESTRIP:
      for (u32 i = 0; i + 2 < count; ++i) {
        if ((i & 1) == 0) {
          append_triangle(triangles, p[i], p[i + 1], p[i + 2], textured);
        } else {
          append_triangle(triangles, p[i + 1], p[i], p[i + 2], textured);
        }
      }
      break;
    case GX_TRIANGLEFAN:
      for (u32 i = 1; i + 1 < count; ++i) {
        append_triangle(triangles, p[0], p[i], p[i + 1], textured);
      }
      break;
    case GX_QUADS:
      for (u32 i = 0; i + 3 < count; i += 4) {
        append_triangle(triangles, p[i], p[i + 1], p[i + 2], textured);
        append_triangle(triangles, p[i], p[i + 2], p[i + 3], textured);
      }
      break;
    default:
      break; // lines and points: not drawn yet (triangle_order's)
    }
    if (sample) {
      const u64 t2 = vita_gl::hitch::now_us();
      decodeUs += t1 - t0;
      emitUs += t2 - t1;
    }
    vertices += count;
    ++prims;
  }
  DecodeStats& st = sDecodeStats;
  st.prims += prims;
  st.vertices += vertices;
  st.corners += triangles.size();
  st.normalPacks += normals.packs;
  st.normalsTaken += normals.taken;
  if (sample) {
    st.sampledPrims += prims;
    st.sampledDecodeUs += decodeUs;
    st.sampledEmitUs += emitUs;
  }
  return triangles;
}

// The list's triangles (decode_list_fast; decode_list for a list it gives back), with every 64th
// decoded by decode_list too and compared.
std::vector<vita_gl::Vertex> decode_list_checked(const std::vector<u8>& bytes, u32 size, const TexAttrs& texAttrs,
                                                 u8& fmtMask) noexcept {
  DecodeStats& st = sDecodeStats;
  const u32 serial = sDecodeSerial++;
  const bool sample = (serial & 15) == 0;
  const bool check = (serial & 63) == 0;
  // What decode_list finds as it is (its first pass reads nothing into them).
  const u8 maskIn = fmtMask;
  const Fail failIn = sLastFail;
  const u64 t0 = vita_gl::hitch::now_us();
  bool fellBack = false;
  std::vector<vita_gl::Vertex> triangles = decode_list_fast(bytes, size, texAttrs, fmtMask, sample, fellBack);
  if (fellBack) {
    ++st.fellBack;
    sLastFail = failIn; // the first pass's plan_vertices may have set it
    return decode_list(bytes, size, texAttrs, fmtMask);
  }
  const u64 t1 = vita_gl::hitch::now_us();
  ++st.lists;
  st.us += t1 - t0;
  if (sample) {
    ++st.sampled;
    st.sampledUs += t1 - t0;
  }
  if (check) {
    const Fail fail = sLastFail;
    sLastFail = failIn;
    u8 oldMask = maskIn;
    const u64 t2 = vita_gl::hitch::now_us();
    const std::vector<vita_gl::Vertex> old = decode_list(bytes, size, texAttrs, oldMask);
    const u64 t3 = vita_gl::hitch::now_us();
    sLastFail = fail;
    ++st.checked;
    st.checkedFastUs += t1 - t0;
    st.checkedOldUs += t3 - t2;
    const bool same = old.size() == triangles.size() && oldMask == fmtMask &&
                      (old.empty() || std::memcmp(old.data(), triangles.data(), old.size() * sizeof(vita_gl::Vertex)) == 0);
    if (!same) {
      ++st.differed;
      if (!sDecodeDiffLogged) {
        sDecodeDiffLogged = true;
        size_t at = 0;
        while (at < std::min(old.size(), triangles.size()) &&
               std::memcmp(&old[at], &triangles[at], sizeof(vita_gl::Vertex)) == 0) {
          ++at;
        }
        Log.warn("[decode] the fast decode differed from decode_list: {} vertices against {}, formats {:02x} "
                 "against {:02x}, the first differing vertex {}",
                 triangles.size(), old.size(), fmtMask, oldMask, at);
      }
    }
  }
  return triangles;
}

// The list's entry for the current state and texture coordinates, decoding it into a new or the
// oldest variant when none matches.
const Cached& lookup(const void* key, const resident::Entry& entry, u32 size, const TexAttrs& texAttrs) noexcept {
  // An unordered_map's elements stay where they are; the entry goes only with the list
  // (GX_AURORA_RESIDENT_RELEASE releases both).
  auto* known = static_cast<CachedList*>(entry.vitaList);
  if (known == nullptr) {
    known = &sCache[key];
    entry.vitaList = known;
  }
  CachedList& list = *known;
  for (size_t i = 0; i < list.count; ++i) {
    if (list.variants[i].state.matches_current(texAttrs)) {
      return list.variants[i];
    }
  }
  ZoneScopedN("vita: decode a display list");
  vita_gl::hitch::Scope hitchScope{vita_gl::hitch::kDecode};
  if (list.count != 0) {
    const DecodeState& last = list.variants[list.newest].state;
    if (last.texAttrs != texAttrs) {
      ++sStats.redecodeTex;
    } else if (last.layout != layout_hash(last.fmtMask)) {
      ++sStats.redecodeFmt; // the descriptor or a format the list names
    } else {
      ++sStats.redecodeArray;
    }
  }
  list.newest = list.count < kVariantsPerList ? list.count++ : list.nextReplace++ % kVariantsPerList;
  Cached& cached = list.variants[list.newest];
  sLastFail = Fail::None;
  DecodeState& state = cached.state;
  state.fmtMask = 0;
  std::vector<vita_gl::Vertex> triangles = decode_list_checked(*entry.bytes, size, texAttrs, state.fmtMask);
  if (triangles.empty()) {
    switch (sLastFail) {
    case Fail::MatrixIndex:
      ++sStats.failMatrixIndex;
      break;
    case Fail::Array:
      ++sStats.failArray;
      break;
    case Fail::Command:
      ++sStats.failCommand;
      break;
    default:
      ++sStats.failEmpty;
      break;
    }
  } else {
    ++sStats.decoded;
  }
  cached.mesh = triangles.empty() ? nullptr : vita_gl::make_mesh(std::move(triangles), vita_gl::MeshKind::List);
  state.capture(texAttrs);
  return cached;
}

// A TEV stage's texture as a unit of the draw, and whether the stage adds it to what came
// before (d a register, the texture's colour among a, b and c: a glow or incandescence pass, whose
// texture is black but for its lights) rather than multiplying or blending with it.
struct UnitChoice {
  GXTexMapID map;
  const TcgConfig* tcg;
  bool additive;
  GXTexCoordID coord;
};

bool adds_texture(const TevStage& stage) noexcept {
  const auto& pass = stage.colorPass;
  const bool registerD = pass.d == GX_CC_CPREV || pass.d == GX_CC_C0 || pass.d == GX_CC_C1 || pass.d == GX_CC_C2;
  return registerD && stage.colorOp.op == GX_TEV_ADD;
}

// The textures a draw takes, in TEV order: those of stages whose colour reads their texture
// (TEXC), with coordinates a matrix makes from a vertex attribute the list has, up to the units
// there are. A lightmap and a diffuse pass modulate as GX's stages would; the rest of GX's
// combinations (reflections, glow, alpha) come with the materials (milestone 4).
int choose_units(UnitChoice out[kTexUnits]) noexcept {
  int count = 0;
  for (u32 s = 0; s < g_gxState.numTevStages && s < MaxTevStages && count < kTexUnits; ++s) {
    const TevStage& stage = g_gxState.tevStages[s];
    if (stage.texMapId >= MaxTextures || stage.texCoordId >= MaxTexCoord) {
      continue;
    }
    const auto& pass = stage.colorPass;
    if (pass.a != GX_CC_TEXC && pass.b != GX_CC_TEXC && pass.c != GX_CC_TEXC && pass.d != GX_CC_TEXC) {
      continue;
    }
    bool repeated = false;
    for (int unit = 0; unit < count; ++unit) {
      repeated = repeated || out[unit].map == stage.texMapId;
    }
    const TcgConfig& tcg = g_gxState.tcgs[stage.texCoordId];
    if (repeated || (tcg.type != GX_TG_MTX2x4 && tcg.type != GX_TG_MTX3x4) || tcg.src < GX_TG_TEX0 ||
        tcg.src > GX_TG_TEX7 || g_gxState.vtxDesc[GX_VA_TEX0 + (tcg.src - GX_TG_TEX0)] == GX_NONE) {
      continue;
    }
    out[count++] = {stage.texMapId, &tcg, adds_texture(stage), stage.texCoordId};
  }
  return count;
}

// The texture coordinates' matrix, GX's rows 0 and 1 folded for GL: GX multiplies (s, t, 1, 1),
// vitaGL's fixed-function shader (s, t, 0, 1), so column 3 takes columns 2 and 3. A 3x4 matrix's
// third row (a projection) is dropped; the attribute sources used here do not need it.
void tex_matrix(const TcgConfig& tcg, float out[8]) noexcept {
  static constexpr float kIdentityRows[8] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f};
  const float* rows = kIdentityRows;
  if (tcg.mtx != GX_IDENTITY) {
    // GX numbers the position matrices first, then the texture matrices, three rows apiece.
    const u32 index = static_cast<u32>(tcg.mtx) / 3;
    if (index < MaxPnMtx) {
      rows = reinterpret_cast<const float*>(&g_gxState.pnMtx[index].pos);
    } else if (index - MaxPnMtx < MaxTexMtx) {
      rows = reinterpret_cast<const float*>(&g_gxState.texMtxs[index - MaxPnMtx]);
    }
  }
  for (int r = 0; r < 2; ++r) {
    out[r * 4 + 0] = rows[r * 4 + 0];
    out[r * 4 + 1] = rows[r * 4 + 1];
    out[r * 4 + 2] = 0.f;
    out[r * 4 + 3] = rows[r * 4 + 2] + rows[r * 4 + 3];
  }
}

u16 gl_compare(GXCompare compare) noexcept { return static_cast<u16>(kGlNever + (compare & 7)); }

// GX's blend factors as Aurora's WebGPU path maps them (gx.cpp): the colour factors name the
// other side's colour (a source factor of SRCCLR is the destination's colour).
u16 gl_blend_factor(GXBlendFactor factor, bool isDst) noexcept {
  switch (factor) {
  case GX_BL_ZERO:
    return kGlZero;
  case GX_BL_ONE:
    return kGlOne;
  case GX_BL_SRCCLR:
    return isDst ? kGlSrcColor : kGlDstColor;
  case GX_BL_INVSRCCLR:
    return isDst ? kGlOneMinusSrcColor : kGlOneMinusDstColor;
  case GX_BL_SRCALPHA:
    return kGlSrcAlpha;
  case GX_BL_INVSRCALPHA:
    return kGlOneMinusSrcAlpha;
  case GX_BL_DSTALPHA:
    return kGlDstAlpha;
  case GX_BL_INVDSTALPHA:
    return kGlOneMinusDstAlpha;
  default:
    return isDst ? kGlZero : kGlOne;
  }
}

// The EFB has alpha only with GX's RGBA6 pixel format (the frames of the Phazon Suit's effect, the
// thermal visor, the morph ball's shadow, the fog volumes); without, GX reads its alpha as one and
// writes none (Aurora's gx.cpp does the same).
bool efb_alpha() noexcept { return g_gxState.pixelFmt == GX_PF_RGBA6_Z24; }

// How a draw writes GXSetDstAlpha's constant into the EFB's alpha, as Aurora's WebGPU path does
// without dual-source blending (gx.cpp, dst_alpha_mode): None (it is off, or nothing takes it: the
// blended alpha as it is), Zero (the alpha blended to zero by factors of its own, no program
// needed: the frame-long zero of those frames), or Replace (the program returns the constant as
// its alpha, written as it is: the morph ball shadow's IDs, the Phazon Suit's 255), where the
// colour's blending reads no source alpha. One the colour's blending reads takes Second (0.46.0
// test 46): drawn as it is, then again into the alpha alone, the program returning the constant
// (record_draw's alpha pass). Before, its constant went unwritten: the pause screen's Samus is drawn
// blended (CModelData::MultiLightingDraw: a depth pass of alpha 0, then the colour blended), so
// the Phazon Suit's mask held only what the blended alpha left (none of the depth pass, some of the
// rest), and its aura, the mask blurred, barely showed.
enum class DstAlpha : u8 { None, Zero, Replace, Second };

DstAlpha dst_alpha_mode() noexcept {
  const GXState& s = g_gxState;
  if (s.dstAlpha == UINT32_MAX || !s.alphaUpdate || !efb_alpha()) {
    return DstAlpha::None;
  }
  if ((s.dstAlpha & 0xFF) == 0) {
    return DstAlpha::Zero;
  }
  // Subtracting blends the alpha the other way (GL's reverse subtract): the constant is not kept.
  if (s.blendMode == GX_BM_SUBTRACT) {
    return DstAlpha::None;
  }
  const auto readsSourceAlpha = [](GXBlendFactor factor) {
    return factor == GX_BL_SRCALPHA || factor == GX_BL_INVSRCALPHA;
  };
  const bool needsSourceAlpha = s.colorUpdate && s.blendMode == GX_BM_BLEND &&
                                (readsSourceAlpha(s.blendFacSrc) || readsSourceAlpha(s.blendFacDst));
  return needsSourceAlpha ? DstAlpha::Second : DstAlpha::Replace;
}

// 0.46.0 test 46. GX's alpha test "alpha > 0" alone (CElementGen's particles set it for every
// draw) changes nothing where a fragment it fails, of alpha 0 (under 0.5/255), adds nothing: the
// colour blended by its alpha (SRCALPHA) onto INVSRCALPHA or ONE of the destination (0 or under
// half a step of its 8 bits), no depth written, the EFB's alpha blended the same way or not written
// (no GXSetDstAlpha constant). Left out there (current_material), its program has no discard, which
// on this GPU is costly twice: the test's own instructions (13 of a particle program's 40), and a
// discarding program's pass type, the depth unit waiting on its fragments. Transport Tunnel B's dust
// (some 220 big blended particle quads a frame, overlapping; test 45: GPU 80 ms a frame) is such
// draws; with the cheaper programs (tev_program) theirs is 12 instructions in all.
bool alpha_test_unseen() noexcept {
  const GXState& s = g_gxState;
  const AlphaCompare& c = s.alphaCompare;
  const bool greaterZero =
      c.op == GX_AOP_AND && ((c.comp0 == GX_GREATER && (c.ref0 & 0xFF) == 0 && c.comp1 == GX_ALWAYS) ||
                             (c.comp1 == GX_GREATER && (c.ref1 & 0xFF) == 0 && c.comp0 == GX_ALWAYS));
  return greaterZero && !s.depthUpdate && s.blendMode == GX_BM_BLEND && s.blendFacSrc == GX_BL_SRCALPHA &&
         (s.blendFacDst == GX_BL_INVSRCALPHA || s.blendFacDst == GX_BL_ONE) && dst_alpha_mode() == DstAlpha::None;
}

// The alpha pass of a draw whose GXSetDstAlpha constant takes a draw of its own (DstAlpha::Second):
// the same triangles where the draw itself drew (its depth test; LEQUAL where it wrote the depth,
// which it then passes again), writing the alpha alone, unblended: the program's constant.
vita_gl::RenderState alpha_pass_state(const vita_gl::RenderState& drawn) noexcept {
  vita_gl::RenderState state = drawn;
  state.blend = false;
  state.blendEquation = kGlFuncAdd;
  state.blendSrc = kGlOne;
  state.blendDst = kGlZero;
  state.alphaBlendOwn = false;
  state.alphaBlendSrc = kGlOne;
  state.alphaBlendDst = kGlZero;
  state.alphaFunc = kGlAlways; // the program tests TEV's alpha
  state.colorWrite = false;
  state.alphaWrite = true;
  if (drawn.depthWrite) {
    state.depthTest = true;
    state.depthFunc = gl_compare(GX_LEQUAL);
  }
  state.depthWrite = false;
  return state;
}

// Blending that writes the source as it is (ONE and ZERO, the alpha's too) is no blending.
void drop_plain_blend(vita_gl::RenderState& state) noexcept {
  const bool plainAlpha = !state.alphaBlendOwn || (state.alphaBlendSrc == kGlOne && state.alphaBlendDst == kGlZero);
  if (state.blend && state.blendEquation == kGlFuncAdd && state.blendSrc == kGlOne && state.blendDst == kGlZero &&
      plainAlpha) {
    state.blend = false;
    state.alphaBlendOwn = false;
    state.alphaBlendSrc = kGlOne;
    state.alphaBlendDst = kGlZero;
  }
}

// GX's blending, alpha test, depth, colour mask and culling for the fixed-function draw.
vita_gl::RenderState render_state() noexcept {
  vita_gl::RenderState state;
  // An EFB without alpha reads its alpha as one (efb_alpha): the factors reading it are constants.
  const bool hasAlpha = efb_alpha();
  const auto factor = [hasAlpha](GXBlendFactor f) {
    if (!hasAlpha && f == GX_BL_DSTALPHA) {
      return GX_BL_ONE;
    }
    if (!hasAlpha && f == GX_BL_INVDSTALPHA) {
      return GX_BL_ZERO;
    }
    return f;
  };
  switch (g_gxState.blendMode) {
  case GX_BM_BLEND:
    state.blend = true;
    state.blendSrc = gl_blend_factor(factor(g_gxState.blendFacSrc), false);
    state.blendDst = gl_blend_factor(factor(g_gxState.blendFacDst), true);
    break;
  case GX_BM_SUBTRACT:
    state.blend = true;
    state.blendEquation = kGlFuncReverseSubtract;
    state.blendSrc = kGlOne;
    state.blendDst = kGlOne;
    break;
  case GX_BM_LOGIC:
    // The logic ops the WebGPU path draws: clear, and no-op (keep the destination); the rest copy.
    if (g_gxState.blendOp == GX_LO_CLEAR || g_gxState.blendOp == GX_LO_NOOP) {
      state.blend = true;
      state.blendSrc = kGlZero;
      state.blendDst = g_gxState.blendOp == GX_LO_NOOP ? kGlOne : kGlZero;
    }
    break;
  default:
    break;
  }

  // GL's alpha test takes one comparison, GX's two joined by an operator: the one that is not
  // ALWAYS under AND (the usual cut-out), none when either passes under OR, else the first.
  const AlphaCompare& alpha = g_gxState.alphaCompare;
  GXCompare compare = alpha.comp0;
  u32 ref = alpha.ref0;
  if (alpha.op == GX_AOP_AND && alpha.comp0 == GX_ALWAYS) {
    compare = alpha.comp1;
    ref = alpha.ref1;
  } else if (alpha.op == GX_AOP_OR && (alpha.comp0 == GX_ALWAYS || alpha.comp1 == GX_ALWAYS)) {
    compare = GX_ALWAYS;
  }
  state.alphaFunc = gl_compare(compare);
  state.alphaRef = static_cast<float>(ref & 0xFF) / 255.f;

  // GX writes depth with its test off when asked to (the test then always passes); GL does not
  // with GL_DEPTH_TEST off, so that case keeps the test on with ALWAYS.
  state.depthTest = g_gxState.depthCompare || g_gxState.depthUpdate;
  state.depthFunc = g_gxState.depthCompare ? gl_compare(g_gxState.depthFunc) : kGlAlways;
  state.depthWrite = g_gxState.depthUpdate;
  state.colorWrite = g_gxState.colorUpdate;
  state.alphaWrite = g_gxState.alphaUpdate;

  switch (g_gxState.cullMode) {
  case GX_CULL_FRONT:
    state.cullFace = kGlFront;
    break;
  case GX_CULL_BACK:
    state.cullFace = kGlBack;
    break;
  case GX_CULL_ALL:
    state.cullFace = kGlFrontAndBack;
    break;
  default:
    state.cullFace = 0;
    break;
  }

  if (dst_alpha_mode() == DstAlpha::Zero) {
    // GXSetDstAlpha's zero: the alpha blended to it, the colour as GX blends it (or as it is).
    if (!state.blend) {
      state.blend = true;
      state.blendEquation = kGlFuncAdd;
      state.blendSrc = kGlOne;
      state.blendDst = kGlZero;
    }
    state.alphaBlendOwn = true;
    state.alphaBlendSrc = kGlZero;
    state.alphaBlendDst = kGlZero;
  }
  return state;
}

// A texture Aurora cached before the Vita path first drew with it (made for a WebGPU draw, with no
// Vita copy) gets its copy now, from the source the game is drawing with. Not for palette
// formats (their colours come from a TLUT) or render targets.
void add_missing_copy(gfx::TextureRef& ref, const GXTexObj_& obj) noexcept {
  const u32 format = obj.format();
  if (ref.attachmentTextureView || !obj.has_data() || format == GX_TF_C4 || format == GX_TF_C8 ||
      format == GX_TF_C14X2 || obj.width() != ref.size.width || obj.height() != ref.size.height) {
    return;
  }
  const size_t bytes = texture::texture_source_size(format, obj.width(), obj.height(), obj.mip_count());
  ref.vitaTexture = gfx::make_vita_texture(obj.width(), obj.height(), format,
                                           {static_cast<const u8*>(obj.data), bytes}, obj.mip_count());
  ++sStats.lateCopies;
}

// TEV's final alpha, worked out on the CPU where it does not come from a texture: the fixed-function
// draw's own alpha is the vertex colour's times the textures', which on most of the game's
// surfaces is not what TEV computes (an opaque surface is often drawn blended with an alpha of
// one from a constant, over textures whose alpha holds something else).
struct TevAlpha {
  float value = 0.f;
  bool known = true;    // a constant, worked out
  bool texture = false; // reads a texture's alpha
};

TevAlpha konst_alpha(const TevStage& stage) noexcept {
  const u32 sel = stage.kaSel;
  if (sel <= GX_TEV_KASEL_1_8) {
    return {static_cast<float>(8 - sel) / 8.f};
  }
  if (sel >= GX_TEV_KASEL_K0_R && sel <= GX_TEV_KASEL_K3_A) {
    const u32 component = (sel - GX_TEV_KASEL_K0_R) / 4;
    const u32 reg = (sel - GX_TEV_KASEL_K0_R) % 4;
    return {g_gxState.kcolors[reg][component]};
  }
  return {.known = false};
}

// The rasterised alpha: a constant when the stage's channel is unlit and takes its material
// alpha from the register.
TevAlpha raster_alpha(const TevStage& stage) noexcept {
  switch (stage.channelId) {
  case GX_COLOR0:
  case GX_COLOR1:
  case GX_ALPHA0:
  case GX_ALPHA1:
  case GX_COLOR0A0:
  case GX_COLOR1A1:
    break;
  case GX_COLOR_ZERO:
  case GX_COLOR_NULL:
    return {0.f};
  default:
    return {.known = false};
  }
  if (g_gxState.tevSwapTable[stage.tevSwapRas].alpha != GX_CH_ALPHA) {
    return {.known = false};
  }
  const u32 channel = GX_ALPHA0 + color_channel(stage.channelId);
  const ColorChannelConfig& config = g_gxState.colorChannelConfig[channel];
  if (config.lightingEnabled || config.matSrc != GX_SRC_REG) {
    return {.known = false};
  }
  return {g_gxState.colorChannelState[channel].matColor[3]};
}

TevAlpha tev_alpha() noexcept {
  std::array<TevAlpha, MaxTevRegs> regs;
  for (u32 i = 0; i < MaxTevRegs; ++i) {
    regs[i] = {g_gxState.colorRegs[i][3]};
  }
  TevAlpha last = regs[GX_TEVPREV];
  for (u32 s = 0; s < g_gxState.numTevStages && s < MaxTevStages; ++s) {
    const TevStage& stage = g_gxState.tevStages[s];
    const auto input = [&](GXTevAlphaArg arg) -> TevAlpha {
      switch (arg) {
      case GX_CA_APREV:
      case GX_CA_A0:
      case GX_CA_A1:
      case GX_CA_A2:
        return regs[arg - GX_CA_APREV];
      case GX_CA_TEXA:
        return {.known = false, .texture = true};
      case GX_CA_RASA:
        return raster_alpha(stage);
      case GX_CA_KONST:
        return konst_alpha(stage);
      default:
        return {0.f};
      }
    };
    const TevAlpha a = input(stage.alphaPass.a);
    const TevAlpha b = input(stage.alphaPass.b);
    const TevAlpha c = input(stage.alphaPass.c);
    const TevAlpha d = input(stage.alphaPass.d);
    const TevOp& op = stage.alphaOp;
    TevAlpha out;
    out.texture = a.texture || b.texture || c.texture || d.texture;
    // The compare ops are not worked out.
    out.known = a.known && b.known && c.known && d.known && op.op <= GX_TEV_SUB;
    if (out.known) {
      const float cc = std::clamp(c.value, 0.f, 1.f);
      const float lerp = a.value * (1.f - cc) + b.value * cc;
      float value = op.op == GX_TEV_SUB ? d.value - lerp : d.value + lerp;
      value += op.bias == GX_TB_ADDHALF ? 0.5f : op.bias == GX_TB_SUBHALF ? -0.5f : 0.f;
      constexpr float kScale[] = {1.f, 2.f, 4.f, 0.5f};
      value *= kScale[op.scale & 3];
      out.value = op.clamp ? std::clamp(value, 0.f, 1.f) : value;
    }
    regs[op.outReg & 3] = out;
    last = out;
  }
  return last;
}

bool alpha_compare(GXCompare compare, u32 alpha, u32 ref) noexcept {
  switch (compare) {
  case GX_NEVER:
    return false;
  case GX_LESS:
    return alpha < ref;
  case GX_EQUAL:
    return alpha == ref;
  case GX_LEQUAL:
    return alpha <= ref;
  case GX_GREATER:
    return alpha > ref;
  case GX_NEQUAL:
    return alpha != ref;
  case GX_GEQUAL:
    return alpha >= ref;
  default:
    return true;
  }
}

// With TEV's alpha a known constant, the alpha test and blending need not read the draw's alpha:
// the test passes or fails for the whole draw, and blending by a source alpha of one or zero is a
// fixed blend. False: the draw fails the alpha test everywhere and draws nothing.
bool fold_constant_alpha(float alpha, vita_gl::RenderState& state) noexcept {
  const u32 alpha8 = static_cast<u32>(std::lround(std::clamp(alpha, 0.f, 1.f) * 255.f));
  const AlphaCompare& compare = g_gxState.alphaCompare;
  const bool pass0 = alpha_compare(compare.comp0, alpha8, compare.ref0 & 0xFF);
  const bool pass1 = alpha_compare(compare.comp1, alpha8, compare.ref1 & 0xFF);
  bool pass = true;
  switch (compare.op) {
  case GX_AOP_AND:
    pass = pass0 && pass1;
    break;
  case GX_AOP_OR:
    pass = pass0 || pass1;
    break;
  case GX_AOP_XOR:
    pass = pass0 != pass1;
    break;
  case GX_AOP_XNOR:
    pass = pass0 == pass1;
    break;
  default:
    break;
  }
  if (!pass) {
    return false;
  }
  state.alphaFunc = kGlAlways;
  if (state.blend && (alpha8 == 255 || alpha8 == 0)) {
    const auto fold = [alpha8](u16 factor) -> u16 {
      if (factor == kGlSrcAlpha) {
        return alpha8 == 255 ? kGlOne : kGlZero;
      }
      if (factor == kGlOneMinusSrcAlpha) {
        return alpha8 == 255 ? kGlZero : kGlOne;
      }
      return factor;
    };
    state.blendSrc = fold(state.blendSrc);
    state.blendDst = fold(state.blendDst);
  }
  return true;
}

// A 1x1 transparent black texture: an EFB copy's stand-in (current_material).
const std::shared_ptr<vita_gl::Texture>& copy_stand_in() noexcept {
  static const std::shared_ptr<vita_gl::Texture> sTexture =
      vita_gl::make_texture(1, 1, vita_gl::TexelFormat::RGBA8, std::vector<uint8_t>(4, 0));
  return sTexture;
}

// Each EFB copy destination's Vita texture (record_copy), filled on the render worker at every
// copy to it; the copies' order among the draws keeps each draw sampling the copy made before it.
// A destination goes with its memory (forget_copy); one no longer a copy (cleared), at log_stats, and
// one idle there when render targets run short (let_idle_copies_go).
absl::flat_hash_map<const void*, std::shared_ptr<vita_gl::Texture>> sCopyTextures;

// The destinations whose last copy was a depth one, which isn't made (record_copy). What a colour copy
// left there before is no longer the memory's: a fog volume (Magmoor's lava) copies its two depths into
// the buffer the charged shot's warp, the scan window and the heat haze copy the screen into, and till
// 0.46.0 test 143 read their pictures as its depths, a haze at full strength wherever they were white:
// a yellow patch in blocks after a charged shot, orange lines in RinMaru's pictures.
absl::flat_hash_set<const void*> sDepthCopies;

const std::shared_ptr<vita_gl::Texture>& copy_texture(const void* dest) noexcept {
  const auto it = sCopyTextures.find(dest);
  if (it == sCopyTextures.end() || sDepthCopies.contains(dest)) {
    ++sStats.copyStandIns;
    return copy_stand_in();
  }
  ++sStats.copyTextures;
  return it->second;
}

// Each copy destination's copies recorded so far (record_copy): its palette conversion is made
// again only after another (copy_texture_for).
absl::flat_hash_map<const void*, u32> sCopyVersions;

// A palette GX loaded (a TLUT) as a Vita texture: one row of its entries in RGBA8, made once for each
// palette's data and version.
struct PaletteKey {
  const void* data;
  u32 tlutObjId;
  u32 version;
  u16 entries;
  GXTlutFmt format;
  bool operator==(const PaletteKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const PaletteKey& key) {
    return H::combine(std::move(h), key.data, key.tlutObjId, key.version, key.entries, key.format);
  }
};
absl::flat_hash_map<PaletteKey, std::shared_ptr<vita_gl::Texture>> sPalettes;

std::shared_ptr<vita_gl::Texture> palette_texture(const GXTlutObj_& tlut) noexcept {
  const PaletteKey key{tlut.data, tlut.tlutObjId, tlut.tlutDataVersion, tlut.numEntries, tlut.format};
  if (const auto it = sPalettes.find(key); it != sPalettes.end()) {
    return it->second;
  }
  const size_t entryBytes = size_t{tlut.numEntries} * 4;
  const gfx::ConvertedTexture rgba =
      gfx::convert_tlut(gfx::tlut_texture_format(tlut.format), tlut.numEntries,
                        {static_cast<const u8*>(tlut.data), texture::tlut_source_size(tlut.numEntries)});
  if (rgba.data.size() < entryBytes) {
    return {};
  }
  // A few are in use at a time (the thermal visor's); one changing every frame does not pile up.
  if (sPalettes.size() >= 32) {
    sPalettes.clear();
  }
  auto palette = vita_gl::make_texture(tlut.numEntries, 1, vita_gl::TexelFormat::RGBA8,
                                       std::vector<uint8_t>(rgba.data.data(), rgba.data.data() + entryBytes));
  sPalettes.emplace(key, palette);
  return palette;
}

// A copy read as a palette texture (C4 or C8: the thermal visor's hot pass reads its intensity copy
// through the thermal palette) is converted through the palette on the GPU into a texture of its
// own (vita_gl's palette_on_gpu), as Aurora's WebGPU path does (texture.cpp,
// resolve_dynamic_palette_texture): recorded here, ahead of the draw sampling it, once after each
// copy into it or another palette. Any other copy is sampled as it is (copy_texture).
struct PaletteCopy {
  std::shared_ptr<vita_gl::Texture> texture;
  std::shared_ptr<vita_gl::Texture> palette; // the one it was last converted through
  u32 version = 0;                           // and its source's copies then (sCopyVersions)
};
absl::flat_hash_map<std::pair<const void*, u32>, PaletteCopy> sPaletteCopies; // by destination and format

std::shared_ptr<vita_gl::Texture> copy_texture_for(const GXTexObj_& obj) noexcept {
  const std::shared_ptr<vita_gl::Texture>& source = copy_texture(obj.data);
  const u32 format = obj.format();
  if ((format != GX_TF_C4 && format != GX_TF_C8) || obj.tlut >= g_gxState.loadedTluts.size() ||
      source == copy_stand_in()) {
    return source;
  }
  const GXTlutObj_& tlut = g_gxState.loadedTluts[obj.tlut];
  if (tlut.data == nullptr || tlut.numEntries == 0) {
    return source;
  }
  std::shared_ptr<vita_gl::Texture> palette = palette_texture(tlut);
  if (!palette) {
    return source;
  }
  PaletteCopy& copy = sPaletteCopies[{obj.data, format}];
  if (!copy.texture) {
    copy.texture = vita_gl::make_copy_texture();
  }
  const u32 version = sCopyVersions[obj.data];
  if (copy.palette != palette || copy.version != version) {
    vita_gl::Draw draw;
    draw.copyTo = vita_gl::keep(copy.texture);
    draw.copyKind = format == GX_TF_C4 ? vita_gl::CopyKind::Palette4 : vita_gl::CopyKind::Palette8;
    // The copy and its palette as the conversion's textures (vita_gl.cpp, palette_on_gpu): a copy
    // has no program (0.46.0 test 45; they were units 0 and 1).
    draw.program.textures[0] = vita_gl::keep(source);
    draw.program.textures[1] = vita_gl::keep(palette);
    vita_gl::record(std::move(draw));
    copy.palette = std::move(palette);
    copy.version = version;
    ++sStats.paletteCopies;
  }
  return copy.texture;
}

vita_gl::Sampler sampler_for(const GXTexObj_& obj) noexcept {
  const auto wrap = [](GXTexWrapMode mode) -> u16 {
    switch (mode) {
    case GX_CLAMP:
      return kGlClampToEdge;
    case GX_MIRROR:
      return kGlMirroredRepeat;
    default:
      return kGlRepeat;
    }
  };
  // GX's min filter as it is, mipmapped ones too: a CMPR texture's Vita copy has its levels (down
  // to 4x4), and a copy with its first level alone samples that (vita_gl.cpp, Texture::min_filter).
  const auto minFilter = [](GXTexFilter filter) -> u16 {
    switch (filter) {
    case GX_NEAR:
      return kGlNearest;
    case GX_NEAR_MIP_NEAR:
      return kGlNearestMipmapNearest;
    case GX_LIN_MIP_NEAR:
      return kGlLinearMipmapNearest;
    case GX_NEAR_MIP_LIN:
      return kGlNearestMipmapLinear;
    case GX_LIN_MIP_LIN:
      return kGlLinearMipmapLinear;
    default:
      return kGlLinear;
    }
  };
  return {
      .wrapS = wrap(obj.wrap_s()),
      .wrapT = wrap(obj.wrap_t()),
      .minFilter = minFilter(obj.min_filter()),
      .magFilter = obj.mag_filter() == GX_LINEAR ? kGlLinear : kGlNearest,
  };
}
// The draw's textures as units, through Aurora's texture cache as the WebGPU draw would resolve
// them. texAttrs gets the attributes their coordinates come from. Returns how many units there
// are, or -1 when a texture has no Vita copy (an EFB copy, a dynamic texture): drawn without it,
// a full-screen pass over a copy of the screen would cover the screen in its vertex colour.
// With a program layout (vita_tev.hpp), the mesh's coordinate sets are the layout's and the units
// take theirs from it; without, each unit has its own set, in unit order. The layout's textures are
// resolved with the units', for the program.
int resolve_units(vita_gl::TexUnit units[kTexUnits], const TcgConfig* tcgs[kTexUnits], TexAttrs& texAttrs,
                  const TevLayout& layout) noexcept {
  UnitChoice choices[kTexUnits];
  const int chosen = choose_units(choices);
  texAttrs = kNoTexAttrs;
  if (layout.supported) {
    // The slots past the mesh's sets are made from the position or the normal (tev_layout).
    for (int c = 0; c < std::min(layout.coordCount, kTexCoords); ++c) {
      // A set made from the position or the normal has no coordinates of its own in the mesh, nor
      // an emboss one (whose src GX_TG_TEX0 it does not read).
      const TcgConfig& tcg = g_gxState.tcgs[layout.coords[c]];
      texAttrs[c] = !emboss_texgen(tcg) && tcg.src >= GX_TG_TEX0 && tcg.src <= GX_TG_TEX7
                        ? static_cast<u8>(GX_VA_TEX0 + (tcg.src - GX_TG_TEX0))
                        : kNoTexAttr;
    }
  }
  int unitCount = 0;
  if (chosen != 0 || (layout.supported && layout.samplerCount != 0)) {
    static ShaderInfo sSampled;
    sSampled.sampledTextures.reset();
    for (int i = 0; i < chosen; ++i) {
      sSampled.sampledTextures.set(choices[i].map);
    }
    if (layout.supported) {
      for (int m = 0; m < layout.samplerCount; ++m) {
        sSampled.sampledTextures.set(layout.maps[m]);
      }
    }
    {
      const gfx::VitaCopyScope copies;
      resolve_sampled_textures(sSampled);
    }
    for (int i = 0; i < chosen; ++i) {
      const gfx::TextureBind& bind = g_gxState.textures[choices[i].map];
      if (bind.ref && !bind.ref->vitaTexture) {
        add_missing_copy(*bind.ref, g_gxState.loadedTextures[choices[i].map]);
      }
      vita_gl::TexUnit& unit = units[unitCount];
      if (bind.ref && bind.ref->vitaTexture) {
        unit.texture = bind.ref->vitaTexture;
      } else if (const GXTexObj_& obj = g_gxState.loadedTextures[choices[i].map];
                 g_gxState.copyTextures.contains(obj.data)) {
        // An EFB copy's destination: the copy's own texture (record_copy), as for a program.
        unit.texture = copy_texture_for(obj);
      } else {
        ++sStats.unitsWithoutCopy;
        return -1;
      }
      unit.sampler = sampler_for(bind.texObj);
      // The first unit takes the vertex colour, so it always modulates; a later one adds when its
      // stage does.
      unit.envMode = unitCount > 0 && choices[i].additive ? kGlAdd : kGlModulate;
      tcgs[unitCount] = choices[i].tcg;
      int coord = unitCount;
      if (layout.supported) {
        // The layout holds every coordinate generator a stage samples with, the units' among them.
        coord = static_cast<int>(std::find(layout.coords.begin(), layout.coords.begin() + layout.coordCount,
                                           choices[i].coord) -
                                 layout.coords.begin());
      } else {
        texAttrs[coord] = static_cast<u8>(GX_VA_TEX0 + (choices[i].tcg->src - GX_TG_TEX0));
      }
      unit.coord = static_cast<u8>(coord);
      ++unitCount;
    }
  }
  return unitCount;
}

// Whether a program's draw reads a depth copy: a fog volume's last passes, the only ones the game has.
// With black for the depths (copy_texture) both read the same place of the fog's ramp and the pass adds
// nothing, over most of the screen: left out instead (current_material).
bool reads_depth_copy(const TevLayout& layout) noexcept {
  if (!layout.supported || sDepthCopies.empty()) {
    return false;
  }
  return std::any_of(layout.maps.begin(), layout.maps.begin() + layout.samplerCount, [](GXTexMapID map) {
    return sDepthCopies.contains(g_gxState.loadedTextures[map].data);
  });
}

// What the GX state decides for a draw apart from its matrices and constants: its texture units
// (textures, samplers, combine), the attributes their coordinates come from, and the
// fixed-function state. Working it out is most of a call's cost, so it is kept: for the next
// draws while no register it reads changes (the Vita's own dirty bits, DirtyBits), and in a cache
// by a hash of that state for when a material comes back.
// 0.46.0 test 81: what a set's search reads (hash, valid, used) at the front, the entry on a 32-byte
// line (the Cortex-A9's): one line a way, where `used` at the end made two, some of 1.8 MiB gone
// cold since the last frame.
struct alignas(32) Material {
  u64 hash = 0;
  bool valid = false;
  u32 used = 0;       // sMaterialClock at its last use, for the set's replacement
  u32 window = 0;     // the stats window it was last used in (log_stats frees the idle ones)
  int unitCount = 0;  // -1: a texture without a Vita copy (resolve_units), or left out
  bool leftOut = false;      // it adds nothing: no draw here, nor on Aurora's own path (reads_depth_copy)
  bool alphaMatters = false; // its alpha test or blending reads the fragment's alpha
  TexAttrs texAttrs = kNoTexAttrs;
  vita_gl::TexUnit units[kTexUnits];
  const TcgConfig* tcgs[kTexUnits] = {};
  vita_gl::RenderState state; // before TEV's constant alpha is folded in (record_draw)
  // Its generated program (vita_tev.hpp; null: fixed-function only), with the textures it samples,
  // its coordinate generators (the mesh's sets in order) and its state (the program alpha-tests);
  // the program's family, for a stand-in while it is not linked (tev_stand_in).
  const TevProgram* program = nullptr;
  u64 programFamily = 0;
  std::shared_ptr<vita_gl::Texture> programTextures[kSamplers];
  vita_gl::Sampler programSamplers[kSamplers] = {};
  int coordCount = 0;
  const TcgConfig* coordTcgs[kProgramCoords] = {};
  // GX's coordinate generators and textures by the program's slots (its indirect constants).
  u8 coordIds[kProgramCoords] = {};
  u8 mapIds[kSamplers] = {};
  vita_gl::RenderState programState;
  // GXSetDstAlpha's constant written by an alpha pass after each draw (DstAlpha::Second): the
  // program returning it, its family, and the pass's state (alpha_pass_state). Null: none.
  const TevProgram* alphaProgram = nullptr;
  u64 alphaFamily = 0;
  vita_gl::RenderState alphaState;
};
// Sets of four, the least recently used of a set replaced: the frigate's heavy rooms keep about a
// thousand materials alive, which in 1024 direct-mapped slots evicted each other (some 210 worked
// out again a frame).
constexpr size_t kMaterialSets = 1024;
constexpr size_t kMaterialWays = 4;
std::array<Material, kMaterialSets * kMaterialWays> sMaterials;
u32 sMaterialClock = 0;
u32 sWindow = 0;
// The material of the last draw, and the texture bind generation it was resolved under.
Material* sLastMaterial = nullptr;
u64 sLastGeneration = 0;

// A Material's key is a hash of the GX state it reads, in two parts kept between draws and worked
// out again only when their registers were written (the Vita's dirty bits, DirtyBits): hashing
// all of it, some 1.2 KiB, for each draw that wrote any took 10 us a draw.
// - The pipeline part (DirtyPipeline): the TEV stages, blending, depth, culling, the colour mask
//   and the alpha compare, the swap tables and channels, the fog's type, and the texture coordinate
//   generators the stages name. Every register it reads sets DirtyPipeline (regs.cpp), as the
//   last-draw shortcut in current_material already relies on.
// - The texture part (DirtyTextures, or the pipeline part's maps changed, or the bind generation
//   moved): the textures the stages name, with their palettes, and whether one is an EFB copy.
// The game leaves slots and generators no stage reads holding whatever it set last, so they are
// left out, as are the matrices and the colour constants (read for every draw). The descriptor's
// entries for the generators' sources (a descriptor write sets no dirty bit) are read for every
// draw, four bits each.
struct PipelineKey {
  u64 hash = 0;
  u32 usedMaps = 0;
  u32 texSources = 0; // the TEXn attributes the used generators read, by bit
};

PipelineKey pipeline_key() noexcept {
  const GXState& s = g_gxState;
  const AlphaCompare& alpha = s.alphaCompare;
  // The EFB's alpha and GXSetDstAlpha's way into it (render_state, the program's constant alpha);
  // the constant itself is a draw's (tev_constants).
  const u32 fixed[] = {
      s.numTevStages,  static_cast<u32>(s.blendMode),   static_cast<u32>(s.blendFacSrc),
      static_cast<u32>(s.blendFacDst),  static_cast<u32>(s.blendOp), static_cast<u32>(s.depthFunc),
      s.depthCompare,  s.depthUpdate,   s.colorUpdate,  s.alphaUpdate, static_cast<u32>(s.cullMode),
      static_cast<u32>(alpha.comp0),    alpha.ref0,     static_cast<u32>(alpha.op),
      static_cast<u32>(alpha.comp1),    alpha.ref1,     static_cast<u32>(s.fog.type),
      efb_alpha() ? 1u : 0u,            static_cast<u32>(dst_alpha_mode()),
  };
  u64 h = XXH3_64bits(fixed, sizeof(fixed));
  const u32 stages = std::min<u32>(s.numTevStages, MaxTevStages);
  h = XXH3_64bits_withSeed(s.tevStages.data(), stages * sizeof(TevStage), h);
  // What a generated program reads besides the stages: the swap tables, the channels' setup and
  // whether indirect stages are on.
  h = XXH3_64bits_withSeed(s.tevSwapTable.data(), sizeof(s.tevSwapTable), h);
  h = XXH3_64bits_withSeed(s.colorChannelConfig.data(), sizeof(s.colorChannelConfig), h);
  h = XXH3_64bits_withSeed(&s.numIndStages, sizeof(s.numIndStages), h);
  const u32 indStages = std::min<u32>(s.numIndStages, MaxIndStages);
  h = XXH3_64bits_withSeed(s.indStages.data(), indStages * sizeof(IndStage), h);
  u32 usedMaps = 0;
  u32 usedCoords = 0;
  for (u32 i = 0; i < stages; ++i) {
    const TevStage& stage = s.tevStages[i];
    usedMaps |= stage.texMapId < MaxTextures ? 1u << stage.texMapId : 0;
    usedCoords |= stage.texCoordId < MaxTexCoord ? 1u << stage.texCoordId : 0;
  }
  // The indirect stages' textures and coordinates (their scales and the stages reading them are
  // in the hash above).
  for (u32 i = 0; i < indStages; ++i) {
    const IndStage& ind = s.indStages[i];
    usedMaps |= ind.texMapId < MaxTextures ? 1u << ind.texMapId : 0;
    usedCoords |= ind.texCoordId < MaxTexCoord ? 1u << ind.texCoordId : 0;
  }
  // An emboss coordinate's source too, read or not (vita_tev.hpp, emboss_texgen).
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    if ((usedCoords & (1u << i)) != 0 && emboss_texgen(s.tcgs[i]) && s.tcgs[i].embossSrc < MaxTexCoord) {
      usedCoords |= 1u << s.tcgs[i].embossSrc;
    }
  }
  PipelineKey key;
  key.usedMaps = usedMaps;
  TcgConfig coords[MaxTexCoord]{};
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    if ((usedCoords & (1u << i)) == 0) {
      continue;
    }
    coords[i] = s.tcgs[i];
    const GXTexGenSrc src = s.tcgs[i].src;
    if (!emboss_texgen(s.tcgs[i]) && src >= GX_TG_TEX0 && src <= GX_TG_TEX7) {
      key.texSources |= 1u << (src - GX_TG_TEX0);
    }
  }
  key.hash = XXH3_64bits_withSeed(coords, sizeof(coords), h);
  // How many lights each lit channel part sums: the program's (its lights are read for each draw).
  u32 lights[4];
  for (int part = 0; part < 4; ++part) {
    lights[part] = s.colorChannelConfig[part].lightingEnabled
                       ? static_cast<u32>(s.colorChannelState[part].lightMask.count())
                       : 0;
  }
  key.hash = XXH3_64bits_withSeed(lights, sizeof(lights), key.hash);
  return key;
}

// The texture part of the key (PipelineKey's comment), for the maps the stages name.
u64 texture_key(u32 usedMaps, bool& readsCopy) noexcept {
  const GXState& s = g_gxState;
  // A texture by what identifies its contents and sampling, a palette texture's palette, and how
  // often its replacement made it resolve again: a material drawn while a replacement (a prompt's
  // icon) was still loading took the game's texture, and kept it (the bind generation, which the
  // replacement moves too, is in the key only for an EFB copy's slot).
  // 0.46.0 test 81: the used maps' words alone, each led by its slot, where every slot's were hashed
  // (416 bytes, the unused ones zero: XXH3's long path, for most draws that changed a texture). The
  // same maps make the same words, so a material is named as before; the key is held in memory only
  // (sMaterials), never written anywhere.
  u32 words[MaxTextures * 14];
  u32 n = 0;
  // Aurora's bind generation moves at every EFB copy (several a frame), and a static texture is
  // already named by its identity above; only a slot holding a copy's destination resolves to
  // something new when it moves (the key takes the generation in then: material_hash).
  readsCopy = false;
  for (u32 i = 0; i < MaxTextures; ++i) {
    if ((usedMaps & (1u << i)) == 0) {
      continue;
    }
    const GXTexObj_& obj = s.loadedTextures[i];
    const u32 format = obj.format();
    const bool palette = format == GX_TF_C4 || format == GX_TF_C8 || format == GX_TF_C14X2;
    const GXTlutObj_* tlut =
        palette && static_cast<size_t>(obj.tlut) < s.loadedTluts.size() ? &s.loadedTluts[obj.tlut] : nullptr;
    u32* const w = &words[n];
    w[0] = i;
    w[1] = static_cast<u32>(reinterpret_cast<uintptr_t>(obj.data));
    w[2] = obj.texObjId;
    w[3] = obj.texDataVersion;
    w[4] = obj.mode0;
    w[5] = obj.mode1;
    w[6] = obj.image0;
    w[7] = obj.mWidth;
    w[8] = obj.mHeight;
    w[9] = obj.mFormat;
    w[10] = obj.flags;
    w[11] = tlut != nullptr ? tlut->tlutObjId : 0;
    w[12] = tlut != nullptr ? tlut->tlutDataVersion : 0;
    w[13] = texture::replacement_version(obj.texObjId);
    n += 14;
    readsCopy = readsCopy || s.copyTextures.contains(obj.data);
  }
  return XXH3_64bits(words, n * sizeof(u32));
}

// The key's parts as the last draw that worked them out left them.
struct KeyParts {
  bool valid = false;
  PipelineKey pipeline;
  u64 textures = 0;
  bool readsCopy = false;
  u64 generation = 0;
};
KeyParts sKeyParts;

// The current material's key, its parts worked out again where their registers changed.
u64 material_hash(u8 changed, u64 generation, bool& readsCopy) noexcept {
  KeyParts& parts = sKeyParts;
  const bool pipelineChanged = !parts.valid || (changed & DirtyPipeline) != 0;
  if (pipelineChanged) {
    parts.pipeline = pipeline_key();
    ++sStats.keyPipelines;
  }
  if (pipelineChanged || (changed & DirtyTextures) != 0 || generation != parts.generation) {
    parts.textures = texture_key(parts.pipeline.usedMaps, parts.readsCopy);
    parts.generation = generation;
    ++sStats.keyTextures;
  }
  parts.valid = true;
  u32 sources = 0;
  for (u32 i = 0; i < 8; ++i) {
    if ((parts.pipeline.texSources & (1u << i)) != 0) {
      sources |= (static_cast<u32>(g_gxState.vtxDesc[GX_VA_TEX0 + i]) + 1) << (4 * i);
    }
  }
  readsCopy = parts.readsCopy;
  const u64 words[] = {parts.pipeline.hash, parts.textures, sources, readsCopy ? generation : 0};
  return XXH3_64bits(words, sizeof(words));
}

// The first materials a program cannot draw, for the log: each stage's coordinate generator (GX's
// GXTexGenType and GXTexGenSrc numbers; an emboss one's source set) and texture.
void log_unsupported_layout() noexcept {
  static int sLogged = 0;
  if (sLogged >= 6) {
    return;
  }
  ++sLogged;
  const GXState& s = g_gxState;
  std::string stages;
  for (u32 i = 0; i < std::min<u32>(s.numTevStages, MaxTevStages); ++i) {
    const TevStage& stage = s.tevStages[i];
    if (stage.texCoordId >= MaxTexCoord) {
      stages += fmt::format(" {}: none;", i);
      continue;
    }
    const TcgConfig& tcg = s.tcgs[stage.texCoordId];
    stages += fmt::format(" {}: set {} (type {}, src {}{}) map {};", i, static_cast<int>(stage.texCoordId),
                          static_cast<int>(tcg.type), static_cast<int>(tcg.src),
                          emboss_texgen(tcg) ? fmt::format(", from set {}", tcg.embossSrc) : std::string{},
                          static_cast<int>(stage.texMapId));
  }
  Log.info("a material no program can draw, drawn fixed-function ({} stages, {} indirect, {} generators):{}",
           static_cast<int>(s.numTevStages), static_cast<int>(s.numIndStages), static_cast<int>(s.numTexGens), stages);
}

// The Material for the current GX state: the last draw's while none of the registers it reads has
// been written since, else from the cache, else worked out.
const Material& current_material() noexcept {
  const u8 changed = g_gxState.dirty.vita & (DirtyPipeline | DirtyTextures);
  g_gxState.dirty.vita = 0;
  const u64 generation = texture::current_bind_generation();
  if (sLastMaterial != nullptr && changed == 0 && generation == sLastGeneration) {
    ++sStats.materialReused;
    sLastMaterial->window = sWindow;
    sLastMaterial->used = ++sMaterialClock;
    return *sLastMaterial;
  }
  sLastGeneration = generation;
  bool readsCopy = false;
  const u64 hash = material_hash(changed, generation, readsCopy);
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kMaterialKey);
  // Its set: the entry holding it, else an empty one, else the least recently used.
  Material* const set = &sMaterials[(hash % kMaterialSets) * kMaterialWays];
  Material* found = nullptr;
  Material* victim = &set[0];
  for (size_t way = 0; way < kMaterialWays; ++way) {
    Material& entry = set[way];
    if (entry.valid && entry.hash == hash) {
      found = &entry;
      break;
    }
    if (victim->valid && (!entry.valid || entry.used < victim->used)) {
      victim = &entry;
    }
  }
  Material& material = found != nullptr ? *found : *victim;
  material.window = sWindow;
  material.used = ++sMaterialClock;
  sLastMaterial = &material;
  if (found != nullptr) {
    ++sStats.materialHits;
    return material;
  }
  ZoneScopedN("vita: work out a material");
  vita_gl::hitch::Scope hitchScope{vita_gl::hitch::kMaterial};
  ++sStats.materialMisses;
  sStats.materialMissesCopy += readsCopy ? 1 : 0;
  sStats.materialEvictions += material.valid ? 1 : 0;
  material = {};
  material.hash = hash;
  material.valid = true;
  material.window = sWindow;
  material.used = sMaterialClock;
  // GX's "alpha > 0" left out where it changes nothing (alpha_test_unseen): the material is worked
  // out from the state without it (its state, its program, and the record the warm-up keeps), the
  // state's own put back after. Its key (pipeline_key) reads the state as GX holds it.
  const bool testUnseen = alpha_test_unseen();
  struct CompareScope {
    AlphaCompare saved;
    bool swapped;
    ~CompareScope() {
      if (swapped) {
        g_gxState.alphaCompare = saved;
      }
    }
  } compareScope{g_gxState.alphaCompare, testUnseen};
  if (testUnseen) {
    AlphaCompare& compare = g_gxState.alphaCompare;
    compare.comp0 = GX_ALWAYS;
    compare.ref0 = 0;
    compare.op = GX_AOP_AND;
    compare.comp1 = GX_ALWAYS;
    compare.ref1 = 0;
    ++sStats.alphaTestsLeftOut;
  }
  const TevLayout layout = tev_enabled() ? tev_layout() : TevLayout{};
  sStats.indirectMaterials += layout.indirect ? 1 : 0;
  sStats.indirectUnsupported += layout.indirect && !layout.supported ? 1 : 0;
  if (!layout.supported && tev_enabled()) {
    ++sStats.layoutUnsupported;
    log_unsupported_layout();
  }
  if (reads_depth_copy(layout)) {
    ++sStats.depthReads;
    material.unitCount = -1;
    material.leftOut = true;
    return material;
  }
  material.unitCount = resolve_units(material.units, material.tcgs, material.texAttrs, layout);
  if (material.unitCount < 0) {
    sStats.indirectWithoutCopy += layout.indirect && layout.supported ? 1 : 0;
    return material;
  }
  material.state = render_state();
  const AlphaCompare& compare = g_gxState.alphaCompare;
  const auto readsAlpha = [](u16 factor) { return factor == kGlSrcAlpha || factor == kGlOneMinusSrcAlpha; };
  material.alphaMatters = compare.comp0 != GX_ALWAYS || compare.comp1 != GX_ALWAYS ||
                          (material.state.blend && (readsAlpha(material.state.blendSrc) ||
                                                    readsAlpha(material.state.blendDst)));
  if (layout.supported) {
    // Every texture the stages sample needs its Vita copy (resolve_units resolved them all).
    bool copies = true;
    for (int m = 0; m < layout.samplerCount; ++m) {
      const gfx::TextureBind& bind = g_gxState.textures[layout.maps[m]];
      if (bind.ref && !bind.ref->vitaTexture) {
        add_missing_copy(*bind.ref, g_gxState.loadedTextures[layout.maps[m]]);
      }
      if (!bind.ref || !bind.ref->vitaTexture) {
        // An EFB copy's texture (a reflection, the morph ball's shadow, the pause screen's blurred
        // backdrop) has no Vita copy of Aurora's: its own, filled from the screen (record_copy),
        // or for a depth copy transparent black, which adds nothing and fails an alpha test.
        if (g_gxState.copyTextures.contains(g_gxState.loadedTextures[layout.maps[m]].data)) {
          material.programTextures[m] = copy_texture_for(g_gxState.loadedTextures[layout.maps[m]]);
          material.programSamplers[m] = sampler_for(bind.texObj);
          continue;
        }
        copies = false;
        break;
      }
      material.programTextures[m] = bind.ref->vitaTexture;
      material.programSamplers[m] = sampler_for(bind.texObj);
    }
    if (copies) {
      // GXSetDstAlpha's constant other than zero comes from the program (dst_alpha_mode); the
      // fixed-function draw meanwhile writes its own alpha.
      const DstAlpha dstAlpha = dst_alpha_mode();
      const bool constantAlpha = dstAlpha == DstAlpha::Replace;
      material.program = tev_program(layout, constantAlpha, &material.programFamily);
      if (dstAlpha == DstAlpha::Second) {
        // The constant written by an alpha pass after each draw (record_draw).
        material.alphaProgram = tev_program(layout, true, &material.alphaFamily);
        material.alphaState = alpha_pass_state(material.state);
      }
      material.coordCount = layout.coordCount;
      for (int c = 0; c < layout.coordCount; ++c) {
        material.coordTcgs[c] = &g_gxState.tcgs[layout.coords[c]];
        material.coordIds[c] = static_cast<u8>(layout.coords[c]);
      }
      for (int m = 0; m < layout.samplerCount; ++m) {
        material.mapIds[m] = static_cast<u8>(layout.maps[m]);
      }
      material.programState = material.state;
      material.programState.alphaFunc = kGlAlways;
      vita_gl::RenderState& state = material.programState;
      if (constantAlpha && state.blend) {
        // The program's alpha is the constant: written as it is, by ONE and ZERO.
        state.alphaBlendOwn = true;
        state.alphaBlendSrc = kGlOne;
        state.alphaBlendDst = kGlZero;
      }
      drop_plain_blend(state);
    } else {
      sStats.indirectWithoutCopy += layout.indirect ? 1 : 0;
      for (auto& texture : material.programTextures) {
        texture.reset();
      }
    }
  }
  return material;
}

// Where GX's logical framebuffer is drawn on the screen (vita_gl::fit_to_screen: all of it, or a
// 4:3 one pillarboxed), worked out again only when its size changes.
const vita_gl::ScreenFit& framebuffer_fit(u32 fbWidth, u32 fbHeight) noexcept {
  static u32 sSize[2] = {};
  static vita_gl::ScreenFit sFit;
  if (sSize[0] != fbWidth || sSize[1] != fbHeight) {
    sFit = vita_gl::fit_to_screen(fbWidth, fbHeight);
    sSize[0] = fbWidth;
    sSize[1] = fbHeight;
  }
  return sFit;
}

// A rectangle of GX's logical framebuffer (the viewport's and scissor's, an EFB copy's source;
// origin top left) on the Vita's screen, as GL takes it (origin bottom left), where the framebuffer
// is drawn (framebuffer_fit). `clamp` keeps it on the framebuffer's place (a scissor's or a clear's,
// so nothing reaches the bars beside a 4:3 one; a viewport may reach past it).
vita_gl::ScreenRect screen_rect(float left, float top, float width, float height, bool clamp) noexcept {
  const auto [fbWidth, fbHeight] = logical_fb_size();
  // The last one of each kind (a viewport's; a scissor's or a clear's), by what it was worked out
  // from: every draw asks for both, they change seldom between draws, and each is four std::lround
  // calls (library calls here).
  struct Memo {
    float in[4];
    u32 fb[2];
    vita_gl::ScreenRect out;
    bool valid = false;
  };
  static Memo sMemo[2];
  Memo& memo = sMemo[clamp ? 1 : 0];
  if (memo.valid && memo.in[0] == left && memo.in[1] == top && memo.in[2] == width && memo.in[3] == height &&
      memo.fb[0] == fbWidth && memo.fb[1] == fbHeight) {
    return memo.out;
  }
  memo.valid = false;
  const vita_gl::ScreenFit& fit = framebuffer_fit(fbWidth, fbHeight);
  const float sx = fbWidth != 0 ? fit.width / static_cast<float>(fbWidth) : 1.f;
  const float sy = fbHeight != 0 ? fit.height / static_cast<float>(fbHeight) : 1.f;
  long x0 = std::lround(fit.left + left * sx);
  long x1 = std::lround(fit.left + (left + width) * sx);
  long y0 = std::lround(fit.top + top * sy);
  long y1 = std::lround(fit.top + (top + height) * sy);
  if (clamp) {
    const long fitX0 = std::lround(fit.left);
    const long fitX1 = std::lround(fit.left + fit.width);
    const long fitY0 = std::lround(fit.top);
    const long fitY1 = std::lround(fit.top + fit.height);
    x0 = std::clamp<long>(x0, fitX0, fitX1);
    x1 = std::clamp<long>(x1, x0, fitX1);
    y0 = std::clamp<long>(y0, fitY0, fitY1);
    y1 = std::clamp<long>(y1, y0, fitY1);
  }
  const vita_gl::ScreenRect rect{static_cast<int16_t>(x0), static_cast<int16_t>(vita_gl::kScreenHeight - y1),
                                 static_cast<int16_t>(x1 - x0), static_cast<int16_t>(y1 - y0)};
  memo = {.in = {left, top, width, height}, .fb = {fbWidth, fbHeight}, .out = rect, .valid = true};
  return rect;
}

// GX's line width or point size (sixths of a pixel of its framebuffer) in the screen's whole pixels,
// as GXM takes them (1 to 16).
u8 screen_width(u8 sixths) noexcept {
  const auto [fbWidth, fbHeight] = logical_fb_size();
  const float scale = fbWidth != 0 ? framebuffer_fit(fbWidth, fbHeight).width / static_cast<float>(fbWidth) : 1.f;
  return static_cast<u8>(std::clamp<long>(std::lround(static_cast<float>(sixths) / 6.f * scale), 1, 16));
}

// A line draw's width on the Vita: one pixel, whatever GX's line width (counted when it asks for
// more). GXM's lines drawn wider hang the GPU now and then: the five GPU crashes since GX's widths
// came in (4126db4, then 748e22a) all followed hundreds of wide lines a frame (Tallon Overworld's
// rain, the map's outlines), and none came in the four days between, when lines were a pixel wide
// (VITA_PHASE2.md, "The map's GPU crash").
u8 line_width() noexcept {
  if (screen_width(g_gxState.lineWidth) > 1) {
    ++sStats.immediateLinesNarrowed;
  }
  return 1;
}

// Records a draw of `mesh`, or with none of `frameMesh` (the frame's own), with GX's current
// matrices and the material's units and state, TEV's alpha folded in where it is a constant (its
// inputs are constants that change between draws). A line or point mesh is drawn `width` pixels
// wide (a line's line_width, points' screen_width).
void record_draw(const std::shared_ptr<vita_gl::Mesh>& mesh, const Material& material,
                 const vita_gl::FrameMesh& frameMesh = {}, u8 width = 1) noexcept {
  // For the FIFO thread's timing: since the triangles, the mesh made of them (the caller's
  // argument; none for a mesh of the frame's own); from here to the return, the draw's recording,
  // its program's rows apart.
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kMesh);
  struct Recorded {
    ~Recorded() { vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRecord); }
  } recorded;
  vita_gl::RenderState state = material.state;
  if (material.alphaMatters) {
    const TevAlpha alpha = tev_alpha();
    if (alpha.known) {
      ++sStats.alphaConstant;
      if (!fold_constant_alpha(alpha.value, state)) {
        ++sStats.alphaRejected;
        return; // its alpha test fails everywhere: nothing to draw
      }
    } else if (alpha.texture) {
      ++sStats.alphaTexture;
    }
  }
  drop_plain_blend(state);
  vita_gl::Draw draw{.mesh = vita_gl::keep(mesh), .frameMesh = frameMesh};
  draw.width = width;
  // GX's position matrix and its projection: its program's vertex rows are made from them (below),
  // and its fixed-function part, where it has one, takes them as they are.
  float modelView[12];
  const Mat3x4<float>& mv = g_gxState.pnMtx[g_gxState.currentPnMtx].pos;
  std::memcpy(modelView, &mv, sizeof(modelView));
  // GX's clip depth runs from -w (near) to 0; GL's from -w to w: row 2 becomes 2 * row 2 + row 3.
  // Then the viewport's depth range (GXSetViewport's near and far, the window depth at the near
  // and far planes), folded in as glDepthRange would apply it: depth n + (f - n) * d for the
  // [0, 1] depth d, so clip z becomes (f - n) * z + (f + n - 1) * w. The game layers with it: the
  // HUD into the nearest depths, the sky and the planet into the farthest.
  float projection[16];
  const Mat4x4<float>& proj = g_gxState.proj;
  const float n = g_gxState.renderViewport.znear;
  const float f = g_gxState.renderViewport.zfar;
  for (int c = 0; c < 4; ++c) {
    projection[c] = proj.m0[c];
    projection[4 + c] = proj.m1[c];
    projection[8 + c] = (f - n) * (2.f * proj.m2[c] + proj.m3[c]) + (f + n - 1.f) * proj.m3[c];
    projection[12 + c] = proj.m3[c];
  }
  sStats.depthRanged += n != 0.f || f != 1.f ? 1 : 0;
  // GX's viewport and scissor: the game draws its reflection and shadows into a corner, then
  // copies it into a texture and clears it (record_copy_clear).
  const gfx::Viewport& vp = g_gxState.logicalViewport;
  draw.viewport = screen_rect(vp.left, vp.top, vp.width, vp.height, false);
  const gfx::ClipRect& sc = g_gxState.logicalScissor;
  draw.scissor = screen_rect(static_cast<float>(sc.x), static_cast<float>(sc.y), static_cast<float>(sc.width),
                             static_cast<float>(sc.height), true);
  sStats.cornered += draw.viewport == vita_gl::ScreenRect{} ? 0 : 1;
  // Its own program, or while that is on its way another light count's of its material, linked
  // (tev_stand_in): the rows below are made for the one drawn with.
  const TevProgram* drawn = material.program;
  if (drawn != nullptr && !vita_gl::program_ready(drawn->program.get())) {
    if (const TevProgram* standIn = tev_stand_in(material.programFamily, *drawn)) {
      draw.program.wanted = vita_gl::keep(drawn->program);
      drawn = standIn;
      ++sStats.standIns;
    }
  }
  // Its fixed-function part (0.46.0 test 45), only where it may be drawn so: without a program, or
  // with one not linked (a linked one stays so till this frame is drawn). A draw with a linked one, nearly every
  // draw, has none: its units' matrices are not worked out, nor its textures kept for them.
  if (drawn == nullptr || !vita_gl::program_ready(drawn->program.get())) {
    vita_gl::DrawFixed& fixed = *vita_gl::record_fixed(draw.fixed);
    std::memcpy(fixed.modelView, modelView, sizeof(modelView));
    std::memcpy(fixed.projection, projection, sizeof(projection));
    for (int unit = 0; unit < vita_gl::kTexUnits; ++unit) {
      vita_gl::DrawUnit& to = fixed.units[unit];
      if (unit >= material.unitCount) {
        to = {};
        continue;
      }
      const vita_gl::TexUnit& from = material.units[unit];
      to.texture = vita_gl::keep(from.texture);
      to.sampler = from.sampler;
      to.envMode = from.envMode;
      to.coord = from.coord;
      // Texture matrices animate (scrolling, pulsing): read for every draw.
      tex_matrix(*material.tcgs[unit], to.matrix);
    }
    fixed.state = state;
    ++sStats.fixedParts;
  }
  for (int unit = 0; unit < material.unitCount; ++unit) {
    sStats.additiveUnits += material.units[unit].envMode == kGlAdd ? 1 : 0;
  }
  // A program's inputs for this draw (its own, a stand-in's, or the alpha pass's): its textures, its
  // rows and constants among the frame's rows, and the state it draws with.
  const auto fill_inputs = [&](vita_gl::ProgramInputs& inputs, const TevProgram& program,
                               const vita_gl::RenderState& programState) {
    inputs.program = vita_gl::keep(program.program);
    for (int m = 0; m < kSamplers; ++m) {
      inputs.textures[m] = vita_gl::keep(material.programTextures[m]);
      inputs.samplers[m] = material.programSamplers[m];
    }
    // The projection times the position matrix (a 3x4 with (0, 0, 0, 1) below), here on the FIFO
    // thread: the render worker is the busier one.
    float vertex[vita_gl::kProgramVertexConstants][4];
    for (int r = 0; r < 4; ++r) {
      const float* p = &projection[4 * r];
      for (int c = 0; c < 4; ++c) {
        vertex[r][c] = p[0] * modelView[c] + p[1] * modelView[4 + c] + p[2] * modelView[8 + c] + (c == 3 ? p[3] : 0.f);
      }
    }
    const int row = tev_vertex_rows(program, material.coordTcgs, material.coordCount, vertex);
    float constants[vita_gl::kProgramConstants][4];
    tev_constants(program, material.coordIds, material.mapIds, constants);
    // Never more than the program declares (the generators' types made both counts).
    inputs.vertexCount = static_cast<u8>(std::min(row, program.vertexCount));
    inputs.constantCount = static_cast<u8>(program.constantCount);
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRows);
    // Into the frame's rows, unless they repeat this program's last ones there: the draw then points
    // at those, and the render worker sends nothing.
    const u32 serial = vita_gl::recording_serial();
    const bool earlier = program.recordedIn == serial;
    program.recordedIn = serial;
    const auto place = [earlier](const float (*rows)[4], int count, u32& at) {
      if (count == 0) {
        return;
      }
      if (earlier && std::memcmp(vita_gl::recorded_constants(at), rows, sizeof(float[4]) * count) == 0) {
        ++sStats.constantsShared;
        return;
      }
      at = vita_gl::record_constants(rows, count);
      ++sStats.constantsRecorded;
    };
    place(vertex, inputs.vertexCount, program.vertexAt);
    place(constants, inputs.constantCount, program.constantsAt);
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRowsPlace);
    inputs.vertexAt = program.vertexAt;
    inputs.constantsAt = program.constantsAt;
    inputs.state = programState;
  };
  if (drawn != nullptr) {
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRecord);
    fill_inputs(draw.program, *drawn, material.programState);
    ++sStats.withProgram;
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRows);
  }
  sStats.blended += state.blend ? 1 : 0;
  sStats.alphaTested += state.alphaFunc != kGlAlways ? 1 : 0;
  sStats.culled += state.cullFace != 0 ? 1 : 0;
  const vita_gl::ScreenRect viewport = draw.viewport;
  const vita_gl::ScreenRect scissor = draw.scissor;
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRecord);
  vita_gl::record(std::move(draw));
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kRecordPush);
  ++sStats.recorded;
  ++sStats.drawsByUnits[material.unitCount];
  if (material.alphaProgram != nullptr) {
    // The alpha pass (DstAlpha::Second): GXSetDstAlpha's constant into the alpha alone, where the
    // draw drew (alpha_pass_state). Its program is built at its first such draw, which is left out
    // meanwhile (it has no fixed-function part): the draw's own blended alpha stays till then.
    vita_gl::Draw pass{.mesh = vita_gl::keep(mesh), .frameMesh = frameMesh};
    pass.width = width;
    pass.viewport = viewport;
    pass.scissor = scissor;
    fill_inputs(pass.program, *material.alphaProgram, material.alphaState);
    vita_gl::record(std::move(pass));
    ++sStats.alphaPasses;
  }
}

// A skinned call's vertices to pose and write (skinned_from_template): its template, the position
// and normal arrays as they were at the call, and where the vertices go. The FIFO processor fills
// one itself, or the core 0 helper does (0.46.0 test 4).
struct SkinnedFill {
  const SkinnedTemplate* t = nullptr;
  bool byIndex = false; // the template's unique vertices (a program's draw), else every corner
  vita_gl::Vertex* out = nullptr;
  vita_gl::PosedPart* posedOut = nullptr; // instead of `out`: the posed parts alone (test 58)
  bool copySource = false; // the template's vertices copied to `out` first (the frame's own)
  u32 count = 0;
  const u8* base = nullptr;
  u32 baseIndex = 0;
  u32 stride = 0;
  bool le = false;
  GXCompType posType{};
  float posScale = 1.f;
  u32 cnt = 3;
  bool normals = false;
  bool allNormalsInside = false;
  const u8* nrmBase = nullptr;
  u32 nrmBaseIndex = 0;
  u32 nrmStride = 0;
  u32 nrmSize = 0;
  bool nrmLe = false;
  GXCompType nrmType{};
  float nrmScale = 1.f;
  u32 nrmStep = 0;
};

// Each distinct pair posed once (into `posed`, grown only: each pair is written here).
void pose_skinned(const SkinnedFill& f, std::vector<PosedVertex>& posed) noexcept {
  const SkinnedTemplate& t = *f.t;
  if (posed.size() < t.distinct.size()) {
    posed.resize(t.distinct.size());
  }
  // The arrays' entries a few pairs on asked for ahead (0.46.0 test 55; the comment at kReadAhead).
  constexpr size_t kPoseAhead = 8;
  const size_t distinct = t.distinct.size();
  for (size_t d = 0; d < distinct; ++d) {
    if (d + kPoseAhead < distinct) {
      const VertexIndices& a = t.distinct[d + kPoseAhead];
      prefetch_at(reinterpret_cast<uintptr_t>(f.base) + static_cast<uintptr_t>((u64{a.pos} + f.baseIndex) * f.stride));
      if (f.normals && a.nrm != UINT32_MAX) {
        prefetch_at(reinterpret_cast<uintptr_t>(f.nrmBase) +
                    static_cast<uintptr_t>((u64{a.nrm} + f.nrmBaseIndex) * f.nrmStride));
      }
    }
    const VertexIndices& v = t.distinct[d];
    PosedVertex& p = posed[d];
    read_components(f.base + (u64{v.pos} + f.baseIndex) * f.stride, f.posType, f.posScale, f.le, f.cnt, p.pos);
    p.hasNormal = false;
    if (f.normals && v.nrm != UINT32_MAX) {
      const u64 nrmOffset = (u64{v.nrm} + f.nrmBaseIndex) * f.nrmStride;
      if (f.allNormalsInside || nrmOffset + 3 * f.nrmStep <= f.nrmSize) {
        float n[3];
        read_components(f.nrmBase + nrmOffset, f.nrmType, f.nrmScale, f.nrmLe, 3, n);
        pack_normal(n, p.normal);
        p.hasNormal = true;
      }
    }
  }
}

// Then copied to the vertices that read them. Since 0.46.0 test 55 each vertex is copied from the
// template and posed in one pass (the copy of them all first, a call's 45 KiB in the ending, more
// than the first cache holds, had the posing read every line back); since test 56 a frame's vertex
// (`copySource`, the frame's own) is made in a local and stored whole (the comment at kReadAhead).
// Without `copySource`, `out` is the caller's own copy of the template, posed where it is.
void write_skinned(const SkinnedFill& f, const std::vector<PosedVertex>& posed) noexcept {
  const SkinnedTemplate& t = *f.t;
  const std::vector<vita_gl::Vertex>& source = f.byIndex ? t.unique : t.vertices;
  const std::vector<u32>& slots = f.byIndex ? t.uniqueSlots : t.slots;
  const auto pose = [&f](vita_gl::Vertex& v, const PosedVertex& p) {
    for (u32 c = 0; c < f.cnt; ++c) {
      v.pos[c] = p.pos[c];
    }
    if (p.hasNormal) {
      std::memcpy(v.normal, p.normal, sizeof(p.normal));
    }
  };
  if (f.posedOut != nullptr) {
    // 0.46.0 test 58: the posed parts alone, the rest the template's on the GPU. A part the arrays do
    // not give (a two-component position's z, a normal outside its array or not indexed) keeps the
    // template's, as the whole vertex's copy kept it.
    for (u32 i = 0; i < f.count; ++i) {
      const PosedVertex& p = posed[slots[i]];
      vita_gl::PosedPart part;
      if (f.cnt != 3 || !p.hasNormal) {
        const vita_gl::Vertex& from = source[i];
        std::memcpy(part.pos, from.pos, sizeof(part.pos));
        std::memcpy(part.normal, from.normal, sizeof(part.normal));
      }
      for (u32 c = 0; c < f.cnt; ++c) {
        part.pos[c] = p.pos[c];
      }
      if (p.hasNormal) {
        std::memcpy(part.normal, p.normal, sizeof(part.normal));
      }
      part.pad = 0;
      f.posedOut[i] = part;
    }
    return;
  }
  if (!f.copySource) {
    for (u32 i = 0; i < f.count; ++i) {
      pose(f.out[i], posed[slots[i]]);
    }
    return;
  }
  const vita_gl::Vertex* const from = source.data();
  for (u32 i = 0; i < f.count; ++i) {
    prefetch_vertex(from, i + kReadAhead);
    vita_gl::Vertex v = from[i];
    pose(v, posed[slots[i]]);
    f.out[i] = v;
  }
}

// The fills the core 0 helper has (a ring: a frame sends a few dozen), each kept till its job has
// run; the frame's last job (the helper runs them in order: when it has run, all have); whether the
// helper refused one (no helper: the FIFO processor fills them itself from then on). FIFO thread.
constexpr size_t kHelperFills = 256;
std::array<SkinnedFill, kHelperFills> sHelperFills;
std::array<u32, kHelperFills> sHelperFillJobs{};
size_t sNextHelperFill = 0;
u32 sLastHelperJob = 0;
bool sNoHelper = false;
// The helper's jobs' posed pairs (sPosed is the FIFO processor's own path's). Two: since 0.46.0
// test 12 the FIFO processor runs jobs the helper has not taken while it waits for them
// (side_jobs::wait_helper), so two fills may run at once, each with one of these.
std::vector<PosedVertex> sHelperPosed[2];
std::atomic<bool> sHelperPosedTaken{false};

void run_helper_fill(void* data) {
  const SkinnedFill& f = *static_cast<const SkinnedFill*>(data);
  // The first if it is free; else the other thread has it, and the second is free (two threads).
  const bool second = sHelperPosedTaken.exchange(true, std::memory_order_acquire);
  std::vector<PosedVertex>& posed = sHelperPosed[second ? 1 : 0];
  pose_skinned(f, posed);
  write_skinned(f, posed);
  vita_gl::finish_vertex_writes();
  if (!second) {
    sHelperPosedTaken.store(false, std::memory_order_release);
  }
}

// The fill sent to the helper (false: none, the caller fills it).
bool fill_on_helper(const SkinnedFill& fill, SkinnedTemplate& t) noexcept {
  if (sNoHelper) {
    return false;
  }
  const size_t slot = sNextHelperFill;
  if (sHelperFillJobs[slot] != 0) {
    side_jobs::wait_helper(sHelperFillJobs[slot]);
  }
  sHelperFills[slot] = fill;
  const u32 job = side_jobs::submit_helper(&run_helper_fill, &sHelperFills[slot]);
  if (job == 0) {
    sNoHelper = true;
    return false;
  }
  sHelperFillJobs[slot] = job;
  sNextHelperFill = (slot + 1) % kHelperFills;
  t.helperJob = job;
  sLastHelperJob = job;
  ++sStats.skinnedOnHelper;
  return true;
}

// A template the helper may still be reading, before it changes or goes.
void wait_for_template(SkinnedTemplate& t) noexcept {
  if (t.helperJob != 0) {
    side_jobs::wait_helper(t.helperJob);
    t.helperJob = 0;
  }
}

// The frame's vertices, the helper's writes into them finished first when these would move them.
vita_gl::Vertex* frame_vertices_safe(u32 count, u32& at) noexcept {
  if (sLastHelperJob != 0 && count > vita_gl::frame_vertex_room()) {
    ++sStats.helperRoomWaits;
    finish_helper_jobs();
  }
  return vita_gl::frame_vertices(count, at);
}

// A GXSetDrawSync token the helper publishes, after the calls handed to it before (defer_draw_sync).
void publish_draw_sync(void* data) {
  gx::set_draw_sync_token(static_cast<u16>(reinterpret_cast<uintptr_t>(data)));
}

// 0.46.0 test 7. A program's immediate draw of kHelperImmediateMin vertices or more whose attributes
// all sit in the list (decode_direct's) is decoded on the core 0 helper. Phendrana's snow is ~27,500
// vertices a frame in ~63 draws, about 13 ms of the FIFO processor's 51 to 67 there (test 6). Its
// bytes are copied first: the FIFO's buffer is the game's again once the FIFO processor is past it
// (a drain empties it). The draw is recorded at once, as a skinned call's is; the decode is the same
// function, so the vertices are too.
constexpr u32 kHelperImmediateMin = 32;
struct ImmediateFill {
  const u8* src = nullptr;
  vita_gl::Vertex* out = nullptr;
  vita_gl::CompactVertex* compactOut = nullptr; // instead of `out`: compact vertices (test 58)
  u32 count = 0;
  u32 stride = 0;
  u32 nsteps = 0;
  u8 grey = 255;
  DirectStep steps[GX_VA_TEX7 + 1];
  CompactPlan compact; // compactOut's plan
};
constexpr size_t kImmediateFills = 256;
std::array<ImmediateFill, kImmediateFills> sImmediateFills;
std::array<u32, kImmediateFills> sImmediateFillJobs{};
size_t sNextImmediateFill = 0;
// The copies' room, taken in order; all of it free again whenever the helper has run every job
// (finish_helper_jobs), the frame's end among those times. FIFO thread.
std::vector<u8> sStage;
size_t sStageUsed = 0;

void run_immediate_fill(void* data) {
  const ImmediateFill& f = *static_cast<const ImmediateFill*>(data);
  if (f.compactOut != nullptr) {
    decode_compact(f.src, f.compact, f.count, f.compactOut);
  } else {
    decode_direct(f.src, f.steps, f.nsteps, f.stride, f.count, f.grey, f.out);
  }
  vita_gl::finish_vertex_writes();
}

// Room for `size` bytes the helper will read: when it has run out, what is there is read first.
u8* stage_bytes(size_t size) noexcept {
  if (sStageUsed + size > sStage.size()) {
    if (sLastHelperJob != 0) {
      ++sStats.helperStageWaits;
    }
    finish_helper_jobs(); // every copy read: the room is free from its start
    if (size > sStage.size()) {
      sStage.resize(std::max(size, std::max<size_t>(sStage.size() * 2, size_t{1} << 20)));
    }
  }
  u8* at = sStage.data() + sStageUsed;
  sStageUsed += size;
  return at;
}

// `count` vertices from `vtx` decoded into `out` on the helper, when the draw is one for it (false:
// the caller decodes them, as before).
bool decode_on_helper(const u8* vtx, const u8* end, GXVtxFmt fmt, u32 count, const TexAttrs& texAttrs,
                      vita_gl::Vertex* out) noexcept {
  if (sNoHelper || count < kHelperImmediateMin) {
    return false;
  }
  DecodePlan plan;
  u32 steps = 0;
  if (!plan_vertices(g_gxState.vtxFmts[fmt], texAttrs, plan, steps) || steps == 0) {
    return false;
  }
  DirectStep direct[GX_VA_TEX7 + 1];
  u32 stride = 0;
  if (!plan_direct(plan.data(), steps, direct, stride) || vtx > end ||
      static_cast<u64>(count) * stride > static_cast<u64>(end - vtx)) {
    return false; // decode_vertices takes it (and fails it as before when it reads past the list)
  }
  const size_t bytes = static_cast<size_t>(count) * stride;
  const size_t slot = sNextImmediateFill;
  if (sImmediateFillJobs[slot] != 0) {
    side_jobs::wait_helper(sImmediateFillJobs[slot]);
    sImmediateFillJobs[slot] = 0;
  }
  u8* staged = stage_bytes(bytes);
  std::memcpy(staged, vtx, bytes);
  ImmediateFill& f = sImmediateFills[slot];
  f.src = staged;
  f.out = out;
  f.compactOut = nullptr;
  f.count = count;
  f.stride = stride;
  f.nsteps = steps;
  f.grey = grey_for(texAttrs);
  std::copy(direct, direct + steps, f.steps);
  const u32 job = side_jobs::submit_helper(&run_immediate_fill, &f);
  if (job == 0) {
    sNoHelper = true;
    return false;
  }
  sImmediateFillJobs[slot] = job;
  sNextImmediateFill = (slot + 1) % kImmediateFills;
  sLastHelperJob = job;
  ++sStats.immediateOnHelper;
  sStats.immediateVerticesOnHelper += count;
  return true;
}

// The same for compact vertices (test 58), their plan made (compact_plan: the bytes are in the list).
bool compact_on_helper(const u8* vtx, const CompactPlan& cp, u32 count, vita_gl::CompactVertex* out) noexcept {
  if (sNoHelper || count < kHelperImmediateMin) {
    return false;
  }
  const size_t bytes = static_cast<size_t>(count) * cp.stride;
  const size_t slot = sNextImmediateFill;
  if (sImmediateFillJobs[slot] != 0) {
    side_jobs::wait_helper(sImmediateFillJobs[slot]);
    sImmediateFillJobs[slot] = 0;
  }
  u8* staged = stage_bytes(bytes);
  std::memcpy(staged, vtx, bytes);
  ImmediateFill& f = sImmediateFills[slot];
  f.src = staged;
  f.out = nullptr;
  f.compactOut = out;
  f.count = count;
  f.compact = cp;
  const u32 job = side_jobs::submit_helper(&run_immediate_fill, &f);
  if (job == 0) {
    sNoHelper = true;
    return false;
  }
  sImmediateFillJobs[slot] = job;
  sNextImmediateFill = (slot + 1) % kImmediateFills;
  sLastHelperJob = job;
  ++sStats.immediateOnHelper;
  sStats.immediateVerticesOnHelper += count;
  return true;
}

// A skinned template's unique vertices for a program's draw and its corners' order of them
// (SkinnedTemplate::unique): corners alike in their distinct pair, coordinates and vertex colour
// share one, the order padded for vitaGL's pool (vita_gl::pad_triangle_indices). No order when
// there are more than 16-bit indices take.
void make_unique_vertices(SkinnedTemplate& t) {
  t.unique.clear();
  t.uniqueSlots.clear();
  t.order.reset();
  struct Key {
    u32 slot;
    float uv[kTexCoords][2];
    u8 raw[4];
  };
  static_assert(sizeof(Key) == 40); // no padding: its bytes are hashed and compared
  const auto same = [&t](u32 index, const Key& key) {
    const vita_gl::Vertex& v = t.unique[index];
    return t.uniqueSlots[index] == key.slot && std::memcmp(v.uv, key.uv, sizeof(key.uv)) == 0 &&
           std::memcmp(v.raw, key.raw, sizeof(key.raw)) == 0;
  };
  auto order = std::make_shared<std::vector<u16>>();
  order->reserve(t.vertices.size());
  std::unordered_map<u64, u32> seen;
  seen.reserve(t.vertices.size());
  for (size_t i = 0; i < t.vertices.size(); ++i) {
    Key key{};
    key.slot = t.slots[i];
    std::memcpy(key.uv, t.vertices[i].uv, sizeof(key.uv));
    std::memcpy(key.raw, t.vertices[i].raw, sizeof(key.raw));
    const auto [it, added] = seen.try_emplace(XXH3_64bits(&key, sizeof(key)), static_cast<u32>(t.unique.size()));
    u32 index = it->second;
    if (added || !same(index, key)) {
      // A vertex of its own (on a hash's collision, one outside the map).
      if (t.unique.size() > UINT16_MAX) {
        t.unique.clear();
        t.uniqueSlots.clear();
        return;
      }
      index = static_cast<u32>(t.unique.size());
      t.unique.push_back(t.vertices[i]);
      t.uniqueSlots.push_back(t.slots[i]);
    }
    order->push_back(static_cast<u16>(index));
  }
  vita_gl::pad_triangle_indices(*order);
  t.order = std::move(order);
}

// A skinned list call's triangles from its template (SkinnedTemplate), made at its first call
// under this state: for a program's draw (`program`) posed into the frame's own vertices
// (`frameMesh`), the template's unique vertices with its order into them as the indices (every
// corner, in order, when there are more than 16-bit indices take); else every corner, into `out`.
// Since 0.46.0 test 58 a program's draw by index takes only the posed parts into the frame, the
// rest from the template's unique vertices on the GPU: `unpaired`, the draw's Mesh.
// False when the list cannot have one (positions not indexed, or more than one vertex format) or a
// position index falls outside the array as it is now: it is then decoded whole.
bool skinned_from_template(const void* key, const resident::Entry& entry, u32 size, const TexAttrs& texAttrs,
                           bool program, vita_gl::FrameMesh& frameMesh, std::vector<vita_gl::Vertex>& out,
                           std::shared_ptr<vita_gl::Mesh>& unpaired) noexcept {
  const GXAttrType posType = g_gxState.vtxDesc[GX_VA_POS];
  if (posType != GX_INDEX8 && posType != GX_INDEX16) {
    return false;
  }
  // The list's template for the state it is called in now (one made or not usable alike: fmtMask
  // set), else a new one: in a slot never used, else in the next in turn (test 59).
  SkinnedList& list = sSkinned[key];
  SkinnedTemplate* found = nullptr;
  for (const std::unique_ptr<SkinnedTemplate>& variant : list.variants) {
    if (variant != nullptr && (!variant->vertices.empty() || variant->state.fmtMask != 0) &&
        variant->state.matches_current(texAttrs, true)) {
      found = variant.get();
      break;
    }
  }
  const bool made = found == nullptr;
  if (made) {
    std::unique_ptr<SkinnedTemplate>* slot = nullptr;
    for (std::unique_ptr<SkinnedTemplate>& variant : list.variants) {
      if (variant == nullptr) {
        slot = &variant;
        break;
      }
    }
    if (slot == nullptr) {
      slot = &list.variants[list.next];
      list.next = (list.next + 1) % kVariantsPerList;
    }
    if (*slot == nullptr) {
      *slot = std::make_unique<SkinnedTemplate>();
    }
    found = slot->get();
  }
  SkinnedTemplate& t = *found;
  if (made) {
    wait_for_template(t); // the core 0 helper may still read it
    ++sStats.skinnedTemplates;
    DecodeState& state = t.state;
    state.fmtMask = 0;
    sLastFail = Fail::None;
    t.indices.clear();
    t.vertices = decode_list(*entry.bytes, size, texAttrs, state.fmtMask, &t.indices);
    state.capture(texAttrs);
    const bool usable =
        !t.vertices.empty() && std::has_single_bit(state.fmtMask) && t.indices.size() == t.vertices.size() &&
        std::none_of(t.indices.begin(), t.indices.end(), [](const VertexIndices& v) { return v.pos == UINT32_MAX; });
    if (!usable) {
      // Kept as not usable (fmtMask set, no vertices), so the next calls decode whole at once.
      state.fmtMask = state.fmtMask != 0 ? state.fmtMask : 1;
      state.layout = layout_hash(state.fmtMask);
      t.vertices.clear();
      t.indices.clear();
      t.distinct.clear();
      t.slots.clear();
      t.unique.clear();
      t.uniqueSlots.clear();
      t.order.reset();
      t.unpaired.reset();
      return false;
    }
    t.fmt = static_cast<GXVtxFmt>(std::countr_zero(state.fmtMask));
    // Each vertex's distinct index pair, in the order first met.
    t.distinct.clear();
    t.slots.clear();
    t.maxPos = 0;
    t.maxNrm = 0;
    t.anyNormal = false;
    std::unordered_map<u64, u32> seen;
    seen.reserve(t.indices.size());
    t.slots.reserve(t.indices.size());
    for (const VertexIndices& v : t.indices) {
      const auto [it, added] = seen.try_emplace((u64{v.pos} << 32) | v.nrm, static_cast<u32>(t.distinct.size()));
      if (added) {
        t.distinct.push_back(v);
        t.maxPos = std::max(t.maxPos, v.pos);
        if (v.nrm != UINT32_MAX) {
          t.maxNrm = std::max(t.maxNrm, v.nrm);
          t.anyNormal = true;
        }
      }
      t.slots.push_back(it->second);
    }
    t.indices.clear();
    t.indices.shrink_to_fit();
    make_unique_vertices(t);
    t.unpaired.reset();
    t.calls = 0;
  }
  if (t.vertices.empty()) {
    return false;
  }
  // The unique vertices on the GPU, for a program's draws (test 58), at the template's second call
  // (test 59): none without them (more than 16-bit indices take: every corner then, as before).
  if (++t.calls == 2 && t.unpaired == nullptr && t.order != nullptr && !t.unique.empty()) {
    t.unpaired = vita_gl::make_mesh(std::vector<vita_gl::Vertex>(t.unique), vita_gl::MeshKind::Skinned);
  }
  const VtxAttrFmt& posFmt = g_gxState.vtxFmts[t.fmt].attrs[GX_VA_POS];
  const AttrArray& array = g_gxState.arrays[GX_VA_POS];
  const u32 cnt = std::min<u32>(comp_cnt_count(GX_VA_POS, posFmt.cnt), 3);
  const u32 step = comp_type_size(GX_VA_POS, posFmt.type);
  if (array.data == nullptr) {
    return false;
  }
  // Every position the template reads inside the array as it is now: the largest index's is.
  if ((u64{t.maxPos} + array.baseIndex) * array.stride + cnt * step > array.size) {
    return false;
  }
  const auto* base = static_cast<const u8*>(array.data);
  const float posScale = component_scale(posFmt.frac);
  // The normals too, where the descriptor indexes them (a direct one stays the template's); one
  // outside its array keeps the template's.
  const GXAttrType nrmType = g_gxState.vtxDesc[GX_VA_NRM];
  const VtxAttrFmt& nrmFmt = g_gxState.vtxFmts[t.fmt].attrs[GX_VA_NRM];
  const AttrArray& nrmArray = g_gxState.arrays[GX_VA_NRM];
  const bool normals = (nrmType == GX_INDEX8 || nrmType == GX_INDEX16) && nrmArray.data != nullptr && t.anyNormal;
  const u32 nrmStep = comp_type_size(GX_VA_NRM, nrmFmt.type);
  const auto* nrmBase = static_cast<const u8*>(nrmArray.data);
  const float nrmScale = component_scale(nrmFmt.frac);
  const bool allNormalsInside =
      normals && (u64{t.maxNrm} + nrmArray.baseIndex) * nrmArray.stride + 3 * nrmStep <= nrmArray.size;
  // The arrays as they are now, and where the vertices go (pose_skinned, write_skinned).
  SkinnedFill fill;
  fill.t = &t;
  fill.base = base;
  fill.baseIndex = array.baseIndex;
  fill.stride = array.stride;
  fill.le = array.le;
  fill.posType = posFmt.type;
  fill.posScale = posScale;
  fill.cnt = cnt;
  fill.normals = normals;
  fill.allNormalsInside = allNormalsInside;
  fill.nrmBase = nrmBase;
  fill.nrmBaseIndex = nrmArray.baseIndex;
  fill.nrmStride = nrmArray.stride;
  fill.nrmSize = nrmArray.size;
  fill.nrmLe = nrmArray.le;
  fill.nrmType = nrmFmt.type;
  fill.nrmScale = nrmScale;
  fill.nrmStep = nrmStep;
  // A program's draw takes the unique vertices, every corner otherwise (the face's shading).
  const bool byIndex = program && t.order != nullptr;
  fill.byIndex = byIndex;
  const std::vector<vita_gl::Vertex>& source = byIndex ? t.unique : t.vertices;
  const auto count = static_cast<u32>(source.size());
  fill.count = count;
  sStats.skinnedIndexed += byIndex ? 1 : 0;
  sStats.skinnedCorners += t.vertices.size();
  sStats.skinnedVertices += count;
  if (program) {
    if (byIndex && t.unpaired != nullptr) {
      // 0.46.0 test 58: the posed part alone into the frame (16 bytes a vertex where the whole one was
      // 56, the template's copy read for each), the rest the template's on the GPU (`unpaired`).
      fill.posedOut = reinterpret_cast<vita_gl::PosedPart*>(
          frame_vertices_safe(vita_gl::frame_slots(count, sizeof(vita_gl::PosedPart)), frameMesh.vertexAt));
      frameMesh.layout = vita_gl::VertexLayout::Posed;
      unpaired = t.unpaired;
    } else {
      fill.out = frame_vertices_safe(count, frameMesh.vertexAt);
      fill.copySource = true;
    }
    frameMesh.vertexCount = count;
    if (byIndex) {
      frameMesh.indexCount = static_cast<u32>(t.order->size());
      frameMesh.indexAt = vita_gl::frame_indices(t.order->data(), frameMesh.indexCount);
    }
    // 0.46.0 test 4: posed and written on the core 0 helper while this thread goes on. The frame's
    // end waits for it (finish_helper_jobs), as does anything that would move the frame's vertices
    // first (frame_vertices_safe) or change the template (wait_for_template).
    if (fill_on_helper(fill, t)) {
      vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kSkinnedCopy);
      return true;
    }
  } else {
    out = source;
    fill.out = out.data();
  }
  pose_skinned(fill, sPosed);
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kSkinned);
  write_skinned(fill, sPosed);
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kSkinnedCopy);
  return true;
}

// 0.46.0 test 86. Immediate draws back to back: the second's command right after the first's in the
// FIFO, nothing between them, so the same state: material, program, its rows, viewport, scissor. The
// water's and the lava's strips and fans (CFluidPlaneRender) are such runs, some 600 draws a frame in
// Phendrana's Shorelines and 100 to 300 in the rooms with a pool or lava, each through the whole of
// draw_immediate and record_draw (the material, its plans worked out twice, the rows worked out and
// compared), about 20 us of the FIFO thread's (the FIFO thread the one that set the Shorelines' frame
// rate in test 85), for merge_into_last to join it to the draw before all the same. Such a draw is
// added to that draw here: its vertices decoded right after the run's (as its first were), its
// triangles' indices (the run's numbering) after the draw's. The draws are the ones merge_into_last
// made of them, and a compact run's (which it leaves apart: a compact mesh's place counts Vertex
// slots) one draw too. Where the frame's indices go on in another chunk, the draw is the run's own
// but for its indices, its vertices still numbered from the run's first. A draw of
// kHelperImmediateMin vertices or more goes on to the core 0 helper as before.
struct ImmediateRun {
  u32 serial = 0;     // its frame's (vita_gl::recording_serial); 0: none
  u32 command = 0;    // g_commandSerial at its last draw
  u32 draws = 0;      // the frame's draws then, its draw the last
  GXVtxFmt fmt{};
  bool compact = false;
  u32 baseAt = 0;     // its draw's place among the frame's vertices
  u32 count = 0;      // its draw's vertices (compact ones in a compact run)
  u32 slots = 0;      // a compact run's Vertex slots
  u8* base = nullptr; // its first vertex
  u32 stride = 0;     // a vertex's bytes in the FIFO
  CompactPlan cp;     // a compact run's decode (decode_compact)
  DirectStep steps[GX_VA_TEX7 + 1]; // a whole run's (decode_direct)
  u32 nsteps = 0;
  u8 grey = 255;
};
ImmediateRun sRun;
std::vector<u16> sRunIndices;

// The draw just recorded (its mesh `mesh`, `count` vertices of `bytes` in the FIFO) as the start of
// a run, where the next draw may join it: its frame's last draw is it (or the one merge_into_last
// joined it to), drawn with its own program, linked, no fixed-function part or alpha pass.
void start_run(GXVtxFmt fmt, const TexAttrs& texAttrs, const Material& material, const vita_gl::FrameMesh& mesh,
               const CompactPlan* cp, u32 count, size_t bytes) noexcept {
  ImmediateRun& r = sRun;
  r.serial = 0;
  if (mesh.vertexCount == 0 || mesh.indexCount == 0 || material.alphaProgram != nullptr) {
    return;
  }
  const vita_gl::Draw* const last = vita_gl::last_recorded_draw();
  if (last == nullptr || last->mesh != nullptr || last->clear || last->copyTo != nullptr ||
      last->fixed != vita_gl::kNoFixed || last->program.program == nullptr || last->program.wanted != nullptr) {
    return;
  }
  const vita_gl::FrameMesh& lm = last->frameMesh;
  if (lm.kind != vita_gl::MeshKind::Immediate || lm.primitive != vita_gl::MeshPrimitive::Triangles ||
      lm.layout != mesh.layout || lm.indexCount == 0) {
    return;
  }
  if (mesh.layout == vita_gl::VertexLayout::Compact) {
    // Never joined by merge_into_last: the draw is this one.
    if (cp == nullptr || lm.vertexAt != mesh.vertexAt || lm.vertexCount != mesh.vertexCount ||
        lm.uvSets != mesh.uvSets) {
      return;
    }
    r.cp = *cp;
    r.stride = cp->stride;
    r.slots = vita_gl::frame_slots(mesh.vertexCount, sizeof(vita_gl::CompactVertex));
  } else if (mesh.layout == vita_gl::VertexLayout::Full) {
    // This one, or the one it was joined to: its vertices end with these (one chunk's places).
    if (lm.vertexAt + lm.vertexCount != mesh.vertexAt + mesh.vertexCount) {
      return;
    }
    DecodePlan plan;
    u32 steps = 0;
    if (!plan_vertices(g_gxState.vtxFmts[fmt], texAttrs, plan, steps) || steps == 0 ||
        !plan_direct(plan.data(), steps, r.steps, r.stride)) {
      return;
    }
    r.nsteps = steps;
    r.grey = grey_for(texAttrs);
  } else {
    return;
  }
  if (r.stride == 0 || bytes != static_cast<size_t>(count) * r.stride) {
    return;
  }
  r.compact = mesh.layout == vita_gl::VertexLayout::Compact;
  r.fmt = fmt;
  r.baseAt = lm.vertexAt;
  r.count = lm.vertexCount;
  r.base = reinterpret_cast<u8*>(vita_gl::frame_vertex_at(lm.vertexAt));
  r.draws = vita_gl::recorded_draw_count();
  r.command = g_commandSerial;
  r.serial = vita_gl::recording_serial();
}

// The draw added to the run's (true), or nothing done (false: draw_immediate draws it as before).
bool join_run(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, std::span<const u8> vertices) noexcept {
  ImmediateRun& r = sRun;
  if (r.serial == 0 || g_commandSerial != r.command + 1 || r.serial != vita_gl::recording_serial() ||
      fmt != r.fmt || vita_gl::recorded_draw_count() != r.draws || vtxCount >= kHelperImmediateMin ||
      prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS ||
      vertices.size() != static_cast<size_t>(vtxCount) * r.stride || r.count + vtxCount > 0x10000) {
    return false;
  }
  vita_gl::Draw* const last = vita_gl::last_recorded_draw();
  if (last == nullptr || last->mesh != nullptr || last->frameMesh.vertexAt != r.baseAt ||
      last->frameMesh.vertexCount != r.count || last->frameMesh.indexCount == 0) {
    return false;
  }
  const std::shared_ptr<const std::vector<u16>> pattern = triangle_indices(prim, vtxCount);
  if (pattern == nullptr) {
    return false;
  }
  // Room right after the run's vertices, in its chunk: a compact run's last slot may have it.
  u32 extra = vtxCount;
  if (r.compact) {
    const u32 needed = vita_gl::frame_slots(r.count + vtxCount, sizeof(vita_gl::CompactVertex));
    extra = needed > r.slots ? needed - r.slots : 0;
  }
  if (extra != 0) {
    u32 at = 0;
    frame_vertices_safe(extra, at);
    if (at != r.baseAt + (r.compact ? r.slots : r.count)) {
      vita_gl::trim_frame_vertices(at);
      return false;
    }
  }
  // Its triangles in the run's numbering.
  const std::vector<u16>& order = *pattern;
  sRunIndices.resize(order.size());
  for (size_t i = 0; i < order.size(); ++i) {
    sRunIndices[i] = static_cast<u16>(order[i] + r.count);
  }
  const u32 indexCount = static_cast<u32>(sRunIndices.size());
  const u32 indexAt = vita_gl::frame_indices(sRunIndices.data(), indexCount);
  // Its vertices, as the run's first were decoded.
  if (r.compact) {
    decode_compact(vertices.data(), r.cp, vtxCount, reinterpret_cast<vita_gl::CompactVertex*>(r.base) + r.count);
  } else {
    decode_direct(vertices.data(), r.steps, r.nsteps, r.stride, vtxCount, r.grey,
                  reinterpret_cast<vita_gl::Vertex*>(r.base) + r.count);
  }
  r.count += vtxCount;
  if (r.compact) {
    r.slots += extra;
  }
  vita_gl::FrameMesh& mesh = last->frameMesh;
  if (indexAt == mesh.indexAt + mesh.indexCount) {
    mesh.indexCount += indexCount;
    mesh.vertexCount = r.count;
    vita_gl::count_joined_draw();
  } else {
    // The frame's indices went on in another chunk: the run's draw but for its indices.
    vita_gl::Draw draw = *last;
    draw.frameMesh.vertexCount = r.count;
    draw.frameMesh.indexAt = indexAt;
    draw.frameMesh.indexCount = indexCount;
    vita_gl::record(std::move(draw));
    r.draws = vita_gl::recorded_draw_count();
    ++sStats.immediateJoinedApart;
  }
  r.command = g_commandSerial;
  ++sStats.immediate;
  ++sStats.immediateJoined;
  sStats.immediateJoinedVertices += vtxCount;
  if (r.compact) {
    ++sStats.immediateCompact;
    sStats.immediateCompactVertices += vtxCount;
  }
  return true;
}
} // namespace

u32 g_commandSerial = 0;

bool draw_resident(const void* key, const resident::Entry& entry, u32 size) noexcept {
  ZoneScopedSparse;
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kDispatch);
  ++sStats.calls;
  const Material& material = current_material();
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kMaterial);
  if (material.unitCount < 0) {
    return material.leftOut;
  }
  const TexAttrs& texAttrs = material.texAttrs;
  // Positions made at run time (CPU skinning) change under the same list, so such a call is
  // decoded each time, into a mesh for this frame alone. The retail models' own arrays are
  // retained (port_retail_resident), whatever their byte order; a workspace the game rewrites
  // each frame is not.
  if (!position_array_resident(g_gxState.arrays[GX_VA_POS].data)) {
    ZoneScopedN("vita: skinned list call");
    const bool program = material.program != nullptr;
    vita_gl::FrameMesh frameMesh{.kind = vita_gl::MeshKind::Skinned};
    std::vector<vita_gl::Vertex> triangles;
    std::shared_ptr<vita_gl::Mesh> unpaired;
    if (skinned_from_template(key, entry, size, texAttrs, program, frameMesh, triangles, unpaired)) {
      ++sStats.skinnedFromTemplate;
    } else {
      u8 fmtMask = 0;
      sLastFail = Fail::None;
      triangles = decode_list(*entry.bytes, size, texAttrs, fmtMask);
      ++sStats.perCall;
    }
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kSkinned);
    if (frameMesh.vertexCount != 0) {
      // A posed draw (VertexLayout::Posed) carries its template's unique vertices as its Mesh.
      record_draw(unpaired, material, frameMesh);
      sStats.skinnedPosed += frameMesh.layout == vita_gl::VertexLayout::Posed ? 1 : 0;
      return true;
    }
    if (triangles.empty()) {
      ++sStats.perCallFailed;
      return false;
    }
    record_draw(vita_gl::make_mesh(std::move(triangles), vita_gl::MeshKind::Skinned, program), material);
    return true;
  }
  const Cached& cached = lookup(key, entry, size, texAttrs);
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kLookup);
  if (!cached.mesh) {
    return false;
  }
  record_draw(cached.mesh, material);
  return true;
}

bool draw_immediate(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, std::span<const u8> vertices) noexcept {
  ZoneScopedSparse;
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kDispatch);
  // 0.46.0 test 86: right after the last immediate draw, nothing between them: added to its draw.
  if (join_run(prim, fmt, vtxCount, vertices)) {
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kJoin);
    return true;
  }
  const Material& material = current_material();
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kMaterial);
  if (material.unitCount < 0) {
    return material.leftOut;
  }
  const TexAttrs& texAttrs = material.texAttrs;
  // A program's draw but a line strip's or points': its vertices decoded into the frame's own
  // (vita_gl::frame_vertices), none copied to each triangle's corners: triangles drawn by index
  // (triangle_indices, copied there too), GX's lines as they are (the rain: 64 draws and 10,000
  // vertices a frame in Tallon Overworld's rooms with it), a pixel wide (line_width).
  if (material.program != nullptr && prim != GX_LINESTRIP && prim != GX_POINTS) {
    const bool lines = prim == GX_LINES;
    std::shared_ptr<const std::vector<u16>> indices;
    if (!lines) {
      indices = triangle_indices(prim, vtxCount);
    }
    const u32 count = lines ? vtxCount & ~1u : indices != nullptr ? vtxCount : 0;
    vita_gl::FrameMesh mesh{.kind = vita_gl::MeshKind::Immediate,
                            .primitive = lines ? vita_gl::MeshPrimitive::Lines : vita_gl::MeshPrimitive::Triangles};
    CompactPlan cp;
    bool compact = false;
    if (count != 0) {
      const u8* vtx = vertices.data();
      const u8* const end = vertices.data() + vertices.size();
      sLastFail = Fail::None;
      if (compact_plan(fmt, texAttrs, material.program, material.alphaProgram, count, vtx, end, cp)) {
        compact = true;
        // 0.46.0 test 58: compact vertices (vita_gl::CompactVertex), 24 bytes where a whole one is 56.
        auto* out = reinterpret_cast<vita_gl::CompactVertex*>(
            frame_vertices_safe(vita_gl::frame_slots(count, sizeof(vita_gl::CompactVertex)), mesh.vertexAt));
        if (!compact_on_helper(vtx, cp, count, out)) {
          decode_compact(vtx, cp, count, out);
        }
        mesh.layout = vita_gl::VertexLayout::Compact;
        mesh.uvSets = cp.uvSets;
        mesh.vertexCount = count;
        ++sStats.immediateCompact;
        sStats.immediateCompactVertices += count;
      } else {
        vita_gl::Vertex* out = frame_vertices_safe(count, mesh.vertexAt);
        if (decode_on_helper(vtx, end, fmt, count, texAttrs, out) || decode_vertices(vtx, end, fmt, count, texAttrs, out)) {
          mesh.vertexCount = count;
        } else {
          vita_gl::trim_frame_vertices(mesh.vertexAt);
        }
      }
      if (mesh.vertexCount != 0 && indices != nullptr) {
        mesh.indexCount = static_cast<u32>(indices->size());
        mesh.indexAt = vita_gl::frame_indices(indices->data(), mesh.indexCount);
      }
    }
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kImmediate);
    if (mesh.vertexCount == 0) {
      ++sStats.immediateFailed;
      return false;
    }
    ++(lines ? sStats.immediateLines : sStats.immediate);
    record_draw(nullptr, material, mesh, lines ? line_width() : 1);
    if (!lines) {
      // The start of a run the next draws may join (join_run).
      start_run(fmt, texAttrs, material, mesh, compact ? &cp : nullptr, count, vertices.size());
    }
    return true;
  }
  // The vertices in the FIFO thread's room for them (no allocation a draw); the mesh's own copy is
  // made at its size, a program's line strip's in the frame's own vertices.
  std::vector<vita_gl::Vertex>& prims = sPrims;
  const u8* vtx = vertices.data();
  sLastFail = Fail::None;
  if (!decode_vertices(vtx, vertices.data() + vertices.size(), fmt, vtxCount, texAttrs, prims)) {
    ++sStats.immediateFailed;
    return false;
  }
  if (prim == GX_POINTS) {
    // As GL's points, GX's point size wide, drawn fixed-function: vitaGL's point size reaches only
    // its own programs (a generated one would have to write the size). The game draws none.
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kImmediate);
    if (prims.empty()) {
      ++sStats.immediateFailed;
      return false;
    }
    ++sStats.immediatePoints;
    Material fixedFunction = material;
    fixedFunction.program = nullptr;
    record_draw(vita_gl::make_mesh(std::vector<vita_gl::Vertex>(prims.begin(), prims.end()),
                                   vita_gl::MeshKind::Immediate, false, vita_gl::MeshPrimitive::Points),
                fixedFunction, {}, screen_width(g_gxState.pointSize));
    return true;
  }
  if (prim == GX_LINES || prim == GX_LINESTRIP) {
    // As GL's lines, two vertices each (the map's outlines, the rain's splashes, among others), a
    // pixel wide (line_width). GX's line texture offsets are not applied.
    const size_t step = prim == GX_LINES ? 2 : 1;
    const auto count =
        static_cast<u32>(prims.size() < 2 ? 0 : prim == GX_LINES ? prims.size() / 2 * 2 : (prims.size() - 1) * 2);
    vita_gl::FrameMesh mesh{.kind = vita_gl::MeshKind::Immediate, .primitive = vita_gl::MeshPrimitive::Lines};
    std::vector<vita_gl::Vertex> lines;
    vita_gl::Vertex* out;
    if (count != 0 && material.program != nullptr) {
      out = frame_vertices_safe(count, mesh.vertexAt);
      mesh.vertexCount = count;
    } else {
      lines.resize(count);
      out = lines.data();
    }
    for (size_t i = 0, o = 0; i + 1 < prims.size(); i += step, o += 2) {
      out[o] = prims[i];
      out[o + 1] = prims[i + 1];
    }
    vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kImmediate);
    if (count == 0) {
      ++sStats.immediateFailed;
      return false;
    }
    ++sStats.immediateLines;
    const u8 width = line_width();
    if (mesh.vertexCount != 0) {
      record_draw(nullptr, material, mesh, width);
    } else {
      record_draw(vita_gl::make_mesh(std::move(lines), vita_gl::MeshKind::Immediate, false, vita_gl::MeshPrimitive::Lines),
                  material, {}, width);
    }
    return true;
  }
  std::vector<vita_gl::Vertex> triangles;
  triangulate(prim, prims, texAttrs[0] != kNoTexAttr, triangles);
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kImmediate);
  if (triangles.empty()) {
    ++sStats.immediateFailed;
    return false;
  }
  ++sStats.immediate;
  record_draw(vita_gl::make_mesh(std::move(triangles), vita_gl::MeshKind::Immediate, material.program != nullptr),
              material);
  return true;
}

bool draw_indexed(GXVtxFmt fmt, u16 vtxCount, std::span<const u8> vertices, std::span<const u8> indices) noexcept {
  ZoneScopedSparse;
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kDispatch);
  const Material& material = current_material();
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kMaterial);
  if (material.unitCount < 0) {
    return material.leftOut;
  }
  const TexAttrs& texAttrs = material.texAttrs;
  std::vector<vita_gl::Vertex>& prims = sPrims; // as draw_immediate's
  const u8* vtx = vertices.data();
  sLastFail = Fail::None;
  if (!decode_vertices(vtx, vertices.data() + vertices.size(), fmt, vtxCount, texAttrs, prims)) {
    ++sStats.immediateFailed;
    return false;
  }
  // GXBeginIndexed's indices are 16-bit, in the host's byte order, three to a triangle.
  const bool textured = texAttrs[0] != kNoTexAttr;
  const size_t indexCount = indices.size() / sizeof(u16);
  std::vector<vita_gl::Vertex> triangles;
  triangles.reserve(indexCount);
  for (size_t i = 0; i + 2 < indexCount; i += 3) {
    u16 idx[3];
    std::memcpy(idx, indices.data() + i * sizeof(u16), sizeof(idx));
    if (idx[0] >= prims.size() || idx[1] >= prims.size() || idx[2] >= prims.size()) {
      ++sStats.immediateFailed;
      return false;
    }
    append_triangle(triangles, prims[idx[0]], prims[idx[1]], prims[idx[2]], textured);
  }
  vita_gl::fifo_clock::mark(vita_gl::fifo_clock::kImmediate);
  if (triangles.empty()) {
    return false;
  }
  ++sStats.immediate;
  record_draw(vita_gl::make_mesh(std::move(triangles), vita_gl::MeshKind::Indexed, material.program != nullptr),
              material);
  return true;
}

void retained() noexcept { sPosAnswerKnown = false; }

void warm_up_step() noexcept { tev_warm_up_step(); }

// EFB copies, made on the GPU (vita_gl's copy_on_gpu, milestone 5): the screen as the draws
// before left it, drawn through a colour matrix by format into the destination's texture, where
// GX copies it into memory. (Read back on the CPU before, each took 7 to 22 ms: glReadPixels ends
// vitaGL's scene and waits for the GPU.) Alpha copies (GX_CTF_A8: the morph ball shadow's IDs, the
// Phazon Suit's mask, the fog volumes) read the alpha GXSetDstAlpha's constant wrote
// (dst_alpha_mode). Not made, their materials keeping the black stand-in: depth copies. A copy
// repeating the last one into its destination this frame (the same rectangle and format) with
// nothing drawn since is left to it: it would copy the same. (Once any repeat was: the thermal
// visor's hot pass copies what its cold pass copied, with the hot objects drawn between.) Each
// copy after a draw ends the display's scene, with the depth stored and loaded around it (copies
// in a row share one end), and the display's render target keeps 8 scenes a frame (GXM's most:
// vitaGL's MAX_SCENES_PER_FRAME), past which a scene waits for the GPU to finish one before it.
// A frame made seven at most till 0.46.0 test 52, and dropped the rest: in third person the Phazon
// Suit's aura takes six (the scene, and five of the alpha's blur into its mask) and the sun's
// shadows two or three more, so its last two, the mask's own among them, were dropped (test 52's
// log: 600 a window of 300 frames), and the aura was drawn with an earlier frame's mask, where
// Samus had been. Since test 53 a frame makes twelve: one waiting at the GPU beats a wrong picture,
// and a frame wanting more (indirect particles copy each one) still has a bound.
constexpr size_t kCopiesPerFrame = 12;

// This frame's copies (record_copy), to tell a repeat (`draws`: the frame's draws recorded once it
// was); the frame by its serial.
struct FrameCopy {
  const void* dest;
  gfx::ClipRect src;
  GXTexFmt fmt;
  bool half;
  u32 draws;
};
std::vector<FrameCopy> sFrameCopies;
u32 sFrameCopiesSerial = 0;
// The GPU self-test's copies (set_selftest_copies): made whatever the frame's count (sixteen in a row
// at a frame's start, each scene past GXM's eight waiting for the GPU: once, when it is asked for),
// and kept out of sFrameCopies, so the frame's own copies after them keep all of theirs.
bool sSelfTestCopies = false;

void record_copy() noexcept {
  ++sStats.copies;
  const GXTexFmt fmt = g_gxState.texCopyFmt;
  const void* dest = g_gxState.texCopyDest;
  if ((fmt & _GX_TF_ZTF) != 0) {
    ++sStats.depthCopies;
    sDepthCopies.insert(dest);
    return;
  }
  sDepthCopies.erase(dest);
  vita_gl::CopyKind kind;
  switch (fmt) {
  case GX_TF_I4:
  case GX_TF_I8:
    kind = vita_gl::CopyKind::Intensity;
    break;
  case GX_TF_IA4:
  case GX_TF_IA8:
    kind = vita_gl::CopyKind::IntensityAlpha;
    break;
  case GX_CTF_R4:
  case GX_CTF_R8:
    kind = vita_gl::CopyKind::Red;
    break;
  case GX_CTF_RA4:
  case GX_CTF_RA8:
    kind = vita_gl::CopyKind::RedAlpha;
    break;
  case GX_CTF_G8:
    kind = vita_gl::CopyKind::Green;
    break;
  case GX_CTF_B8:
    kind = vita_gl::CopyKind::Blue;
    break;
  case GX_CTF_A8:
    kind = vita_gl::CopyKind::Alpha;
    break;
  case GX_TF_RGB5A3:
  case GX_TF_RGBA8:
  case GX_CTF_YUVA8:
    kind = vita_gl::CopyKind::Rgba;
    break;
  default:
    // RGB565 and the two-channel formats: the colour, opaque.
    kind = vita_gl::CopyKind::Rgb;
    break;
  }
  sStats.alphaCopies += kind == vita_gl::CopyKind::Alpha ? 1 : 0;
  const gfx::ClipRect& src = g_gxState.texCopySrc;
  // Halved where the destination is (GX's box filter: the blur's half-size copy); else the
  // screen's pixels, sampled at the same coordinates whatever its size.
  const bool half = static_cast<s64>(g_gxState.texCopyDstWidth) * 3 < static_cast<s64>(src.width) * 2;
  if (vita_gl::recording_serial() != sFrameCopiesSerial) {
    sFrameCopies.clear();
    sFrameCopiesSerial = vita_gl::recording_serial();
  }
  if (!sSelfTestCopies) {
    const auto last = std::find_if(sFrameCopies.rbegin(), sFrameCopies.rend(),
                                   [dest](const FrameCopy& copy) { return copy.dest == dest; });
    if (last != sFrameCopies.rend() && last->src == src && last->fmt == fmt && last->half == half &&
        last->draws == vita_gl::recorded_draw_count()) {
      ++sStats.copiesRepeated;
      return;
    }
    if (sFrameCopies.size() >= kCopiesPerFrame) {
      ++sStats.copiesOverLimit;
      return;
    }
  }
  std::shared_ptr<vita_gl::Texture>& texture = sCopyTextures[dest];
  if (texture == nullptr) {
    texture = vita_gl::make_copy_texture();
  }
  ++sCopyVersions[dest];
  vita_gl::Draw draw;
  draw.copyTo = vita_gl::keep(texture);
  draw.copyKind = kind;
  draw.copyHalf = half;
  // The EFB's alpha is GX's only with an alpha pixel format (the game's has none, so reads one).
  draw.copyAlpha = g_gxState.pixelFmt == GX_PF_RGBA6_Z24;
  draw.scissor = screen_rect(static_cast<float>(src.x), static_cast<float>(src.y), static_cast<float>(src.width),
                             static_cast<float>(src.height), true);
  vita_gl::record(std::move(draw));
  if (!sSelfTestCopies) {
    sFrameCopies.push_back({dest, src, fmt, half, vita_gl::recorded_draw_count()});
  }
}

void set_selftest_copies(bool on) noexcept { sSelfTestCopies = on; }

void record_selftest_reads(const void* const* dests, vita_gl::ReadBack* into, size_t count) noexcept {
  for (size_t i = 0; i < count; ++i) {
    const auto it = sCopyTextures.find(dests[i]);
    if (it == sCopyTextures.end() || it->second == nullptr) {
      into[i].width = 0;
      into[i].height = 0;
      into[i].done.store(true, std::memory_order_release);
      continue;
    }
    vita_gl::record_read_back(vita_gl::keep(it->second), &into[i]);
  }
}

void forget_copy(const void* dest) noexcept {
  sStats.copiesForgotten += sCopyTextures.erase(dest) != 0 ? 1 : 0;
  sCopyVersions.erase(dest);
  sDepthCopies.erase(dest);
  absl::erase_if(sPaletteCopies, [dest](const auto& entry) { return entry.first.first == dest; });
  // Another texture at the address, copied into this same frame, is no repeat (record_copy).
  std::erase_if(sFrameCopies, [dest](const FrameCopy& copy) { return copy.dest == dest; });
}

void release_copies(const void* const* dests, size_t count) noexcept {
  for (size_t i = 0; i < count; ++i) {
    evict_copy_texture(dests[i]);
    forget_copy(dests[i]);
  }
}

// A net under forget_copy (log_stats, once a window): a copy into memory whose owner frees it without a
// word stays a destination for good, its surfaces with it. Past kShortTargets render targets, those
// nothing has copied into or drawn since the last window let theirs go; one drawn after all reads black
// till its next copy, as before its first. How many went, for the log: any at all names a leak to look
// for.
constexpr int kShortTargets = 34;
u32 let_idle_copies_go() noexcept {
  static absl::flat_hash_map<const void*, u32> sLastVersions; // sCopyVersions at the last window
  u32 idle = 0;
  if (vita_gl::render_targets_held() > kShortTargets) {
    absl::erase_if(sCopyTextures, [&idle](const auto& entry) {
      const auto last = sLastVersions.find(entry.first);
      const auto now = sCopyVersions.find(entry.first);
      const bool copied = last == sLastVersions.end() || now == sCopyVersions.end() || last->second != now->second;
      // A material drawn this window holds its texture, as does a frame still to be drawn.
      if (copied || entry.second.use_count() > 1) {
        return false;
      }
      ++idle;
      return true;
    });
  }
  sLastVersions = sCopyVersions;
  return idle;
}

// A copy's clear of the colour alone or the alpha alone, as a quad over the rectangle drawn with
// that mask (and at the clear's depth, where GX clears depth too): vitaGL's glClear writes all four
// channels whatever glColorMask says (its clear program is patched once, with no mask). The Phazon
// Suit's effect clears the alpha of the whole screen with the colour masked off (CopyTex), and as a
// glClear that blacked out everything drawn before it: the cutscenes showing Samus, the pause
// screen behind her model.
void record_masked_clear(const vita_gl::ScreenRect& rect) noexcept {
  constexpr float kCorners[6][2] = {{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}};
  vita_gl::FrameMesh mesh{.vertexCount = 6, .kind = vita_gl::MeshKind::Other};
  vita_gl::Vertex* out = frame_vertices_safe(mesh.vertexCount, mesh.vertexAt);
  // Clip space as it is (identity matrices below): GL's depth -1 to 1 for the clear's 0 to 1.
  const float z = 2.f * static_cast<float>(g_gxState.clearDepth) / 16777215.f - 1.f;
  u8 rgba[4];
  for (int c = 0; c < 4; ++c) {
    rgba[c] = static_cast<u8>(std::lround(std::clamp(g_gxState.clearColor[c], 0.f, 1.f) * 255.f));
  }
  for (int i = 0; i < 6; ++i) {
    // Made whole, then stored (the frame's vertices may be the GPU's memory: kReadAhead's comment).
    vita_gl::Vertex v{};
    v.pos[0] = kCorners[i][0];
    v.pos[1] = kCorners[i][1];
    v.pos[2] = z;
    std::memcpy(v.color, rgba, sizeof(rgba));
    std::memcpy(v.raw, rgba, sizeof(rgba));
    v.shade = 255;
    out[i] = v;
  }
  // Drawn fixed-function: its part (identity matrices, no texture) among the frame's.
  vita_gl::Draw draw{.frameMesh = mesh};
  vita_gl::DrawFixed& fixed = *vita_gl::record_fixed(draw.fixed);
  constexpr float kRows[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
  std::memcpy(fixed.modelView, kRows, sizeof(fixed.modelView));
  std::memcpy(fixed.projection, kRows, sizeof(fixed.projection));
  for (vita_gl::DrawUnit& unit : fixed.units) {
    unit = {};
  }
  draw.scissor = rect; // the viewport stays the whole screen
  const bool depth = g_gxState.depthUpdate;
  fixed.state = {.depthTest = depth,
                 .depthFunc = kGlAlways,
                 .depthWrite = depth,
                 .colorWrite = g_gxState.colorUpdate,
                 .alphaWrite = g_gxState.alphaUpdate};
  vita_gl::record(std::move(draw));
  ++sStats.maskedClears;
}

void record_copy_clear() noexcept {
  const gfx::ClipRect& src = g_gxState.texCopySrc;
  vita_gl::Draw draw;
  draw.clear = true;
  draw.scissor = screen_rect(static_cast<float>(src.x), static_cast<float>(src.y), static_cast<float>(src.width),
                             static_cast<float>(src.height), true);
  if (g_gxState.colorUpdate != g_gxState.alphaUpdate) {
    record_masked_clear(draw.scissor);
    ++sStats.copyClears;
    return;
  }
  draw.clearColor = g_gxState.colorUpdate;
  draw.clearAlpha = g_gxState.alphaUpdate;
  draw.clearDepth = g_gxState.depthUpdate;
  for (int c = 0; c < 4; ++c) {
    draw.clearRgba[c] = g_gxState.clearColor[c];
  }
  draw.clearZ = static_cast<float>(g_gxState.clearDepth) / 16777215.f;
  vita_gl::record(std::move(draw));
  ++sStats.copyClears;
}

void release(const void* key) noexcept {
  sPosAnswerKnown = false;
  sCache.erase(key);
  if (const auto it = sSkinned.find(key); it != sSkinned.end()) {
    for (const std::unique_ptr<SkinnedTemplate>& variant : it->second.variants) {
      if (variant != nullptr) {
        wait_for_template(*variant); // the core 0 helper may still read it
      }
    }
    sSkinned.erase(it);
  }
}

void finish_helper_jobs() noexcept {
  if (sLastHelperJob != 0) {
    if (!side_jobs::done_helper(sLastHelperJob)) {
      const auto start = std::chrono::steady_clock::now();
      side_jobs::wait_helper(sLastHelperJob);
      ++sStats.helperFrameWaits;
      sStats.helperWaitUs += static_cast<u64>(
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    }
    sLastHelperJob = 0;
  }
  sStageUsed = 0; // every copy the helper had is read
}

// 0.46.0 test 5. A skinned model's vertices come from the game's ring (CSkinnedModel::
// AllocateStorage), let go once GXReadDrawSync shows the token set after its draw
// (TickAllocations); a ring with nothing left in it starts again at its first byte, so the next
// model is skinned into the same memory at once. The FIFO processor read the positions before it
// came to the token; since test 4 the helper reads them later, and read the next model's: the
// doors flickered, and a white shape came and went. The token is now published by the helper,
// after the calls handed to it before it (it runs its jobs in order), while there are any; the FIFO
// processor goes on.
bool defer_draw_sync(u16 token) noexcept {
  if (sLastHelperJob == 0) {
    return false;
  }
  if (side_jobs::done_helper(sLastHelperJob)) {
    sLastHelperJob = 0;
    sStageUsed = 0;
    return false;
  }
  // Ordered: after every call before it, wherever each ran (the FIFO processor runs some itself).
  const u32 job = side_jobs::submit_helper(&publish_draw_sync,
                                           reinterpret_cast<void*>(static_cast<uintptr_t>(token)), true);
  if (job == 0) {
    finish_helper_jobs();
    return false;
  }
  sLastHelperJob = job;
  ++sStats.helperTokens;
  return true;
}

// GXDrawDone's callers free what the draws before it read (CFrameDelayedKiller): the helper's reads
// are finished first.
void finish_helper_jobs_for_draw_done() noexcept {
  if (sLastHelperJob != 0) {
    ++sStats.helperDrawDones;
    finish_helper_jobs();
  }
}

// A material keeps its textures alive, and one unused lasts till its window ends (log_stats) or its
// set replaces it: on a screen making a new palette texture each frame (the death screen) the
// materials kept some 20 s of them, past the GPU's memory and then the heap's. A material holding a
// texture that Aurora's caches let go and no frame in flight draws (only this material holds it)
// goes now. Only this thread hands out a material's textures, so a count of the materials' own
// references is final. Materials share textures (one picture drawn with several blends or fades),
// each counting against the others: the count is over all of them, or the continue screen's new
// palette textures, each in several materials, were never let go (some 160 of them, 90 MiB).
void drop_lone_textures() noexcept {
  absl::flat_hash_map<const vita_gl::Texture*, long> held;
  const auto each_texture = [](const Material& material, const auto& visit) {
    for (const vita_gl::TexUnit& unit : material.units) {
      if (unit.texture != nullptr) {
        visit(unit.texture);
      }
    }
    for (const auto& texture : material.programTextures) {
      if (texture != nullptr) {
        visit(texture);
      }
    }
  };
  for (const Material& material : sMaterials) {
    if (material.valid) {
      each_texture(material, [&](const std::shared_ptr<vita_gl::Texture>& texture) { ++held[texture.get()]; });
    }
  }
  for (Material& material : sMaterials) {
    if (!material.valid) {
      continue;
    }
    bool lone = false;
    each_texture(material, [&](const std::shared_ptr<vita_gl::Texture>& texture) {
      lone |= texture.use_count() <= held[texture.get()];
    });
    if (lone) {
      if (sLastMaterial == &material) {
        sLastMaterial = nullptr;
      }
      // Its references leave the count with it, so it stays exact for the materials after it.
      each_texture(material, [&](const std::shared_ptr<vita_gl::Texture>& texture) { --held[texture.get()]; });
      material = {};
      ++sStats.loneTextures;
    }
  }
}

void log_stats() noexcept {
  const Stats& s = sStats;
  // Materials no draw used this window go, with the textures they hold.
  u32 materials = 0;
  for (Material& material : sMaterials) {
    if (material.valid && material.window != sWindow) {
      material = {};
    }
    materials += material.valid ? 1 : 0;
  }
  ++sWindow;
  sLastMaterial = nullptr;
  // The textures the materials hold, distinct, and of them those nothing but materials holds.
  absl::flat_hash_map<const vita_gl::Texture*, std::pair<long, uint64_t>> heldTextures;
  for (const Material& material : sMaterials) {
    if (!material.valid) {
      continue;
    }
    const auto note = [&heldTextures](const std::shared_ptr<vita_gl::Texture>& texture) {
      if (texture != nullptr) {
        auto& [count, useCount] = heldTextures[texture.get()];
        ++count;
        useCount = static_cast<uint64_t>(texture.use_count());
      }
    };
    for (const vita_gl::TexUnit& unit : material.units) {
      note(unit.texture);
    }
    for (const auto& texture : material.programTextures) {
      note(texture);
    }
  }
  uint64_t heldBytes = 0;
  uint64_t onlyHeldBytes = 0;
  u32 onlyHeld = 0;
  for (const auto& [texture, counts] : heldTextures) {
    const uint64_t bytes = vita_gl::texture_bytes(*texture);
    heldBytes += bytes;
    if (counts.second <= static_cast<uint64_t>(counts.first)) {
      ++onlyHeld;
      onlyHeldBytes += bytes;
    }
  }
  // Copy destinations Aurora no longer has as copies (a texture loaded there since) go; a material
  // still holding one keeps its texture till the material goes.
  absl::erase_if(sCopyTextures, [](const auto& entry) { return !g_gxState.copyTextures.contains(entry.first); });
  absl::erase_if(sCopyVersions, [](const auto& entry) { return !g_gxState.copyTextures.contains(entry.first); });
  absl::erase_if(sDepthCopies, [](const void* dest) { return !g_gxState.copyTextures.contains(dest); });
  const u32 idleCopies = let_idle_copies_go();
  absl::erase_if(sPaletteCopies, [](const auto& entry) { return !sCopyTextures.contains(entry.first.first); });
  Log.info("materials: {} draws kept the last draw's, {} found theirs cached, {} worked one out ({} sampling an EFB "
           "copy, {} replacing another, {} freed holding a texture nothing else held); key parts worked out: "
           "pipeline {}, textures {}; {} cached of {} ({} KiB), holding {} textures ({:.1f} MiB; held by "
           "materials alone {}, {:.1f} MiB); "
           "skinned calls: {} from their template ({} drawn by index, {} of them posed in parts; {} corners as {} "
           "vertices), {} decoded whole, {} templates made; immediate draws in compact vertices: {} ({} vertices); "
           "{} draws with a generated "
           "program ({} generated; {} of the draws with another light count's while theirs was on its way), their "
           "constant arrays {} recorded, {} repeating the last; {} draws with a fixed-function part; {} materials "
           "worked out with their alpha test left out, {} alpha passes drawn for GXSetDstAlpha's constant",
           s.materialReused, s.materialHits, s.materialMisses, s.materialMissesCopy, s.materialEvictions, s.loneTextures,
           s.keyPipelines, s.keyTextures, materials,
           sMaterials.size(), sizeof(sMaterials) / 1024, heldTextures.size(), heldBytes / 1048576.0, onlyHeld,
           onlyHeldBytes / 1048576.0, s.skinnedFromTemplate, s.skinnedIndexed, s.skinnedPosed, s.skinnedCorners,
           s.skinnedVertices, s.perCall, s.skinnedTemplates, s.immediateCompact, s.immediateCompactVertices,
           s.withProgram, tev_program_count(), s.standIns, s.constantsRecorded,
           s.constantsShared, s.fixedParts, s.alphaTestsLeftOut, s.alphaPasses);
  // 0.46.0 test 4: the skinned calls posed on the core 0 helper, and the FIFO processor's waits for it.
  Log.info("core 0 helper: {} skinned calls posed there, {} immediate draws decoded there ({} vertices); waited "
           "for at {} frame ends ({:.1f} ms in all), {} times for the frame's vertices to grow, {} at a draw done, "
           "{} for the copies' room; {} draw sync tokens published by it",
           s.skinnedOnHelper, s.immediateOnHelper, s.immediateVerticesOnHelper, s.helperFrameWaits,
           static_cast<double>(s.helperWaitUs) / 1000.0, s.helperRoomWaits, s.helperDrawDones, s.helperStageWaits,
           s.helperTokens);
  Log.info("indirect textures: {} materials worked out read an indirect stage, {} of them left fixed-function "
           "({} a layout a program cannot draw, {} a texture without a Vita copy); programs: {} indirect of {}; "
           "{} materials worked out in all with a layout a program cannot draw",
           s.indirectMaterials, s.indirectUnsupported + s.indirectWithoutCopy, s.indirectUnsupported,
           s.indirectWithoutCopy, tev_indirect_program_count(), tev_program_count(), s.layoutUnsupported);
  Log.info("immediate draws: {} drawn, {} lines ({} of them GX's wider than a pixel, drawn a pixel wide), {} "
           "points, {} not decodable; list calls with positions made each frame: {} decoded and drawn, {} not "
           "decodable; {} of the draws added to the draw before them as they came, nothing between them in "
           "the FIFO ({} vertices; {} of them a draw of their own for their indices in another chunk)",
           s.immediate, s.immediateLines, s.immediateLinesNarrowed, s.immediatePoints, s.immediateFailed, s.perCall,
           s.perCallFailed, s.immediateJoined, s.immediateJoinedVertices, s.immediateJoinedApart);
  Log.info("lists: {} calls, {} recorded; decoded {}, not drawable {} "
           "(matrix index {}, array {}, command {}, empty {}); decoded again for changed textures {}, vertex layout "
           "{}, array {}; {} cached",
           s.calls, s.recorded, s.decoded,
           s.failMatrixIndex + s.failArray + s.failCommand + s.failEmpty, s.failMatrixIndex, s.failArray,
           s.failCommand, s.failEmpty, s.redecodeTex, s.redecodeFmt, s.redecodeArray, sCache.size());
  Log.info("textures: draws with none {}, one {}, two {}; {} draws left out for a texture without a Vita copy, {} "
           "materials with an EFB copy's texture ({} with black: a copy not made), {} copies made "
           "late; "
           "{} second units added; state: {} blended, {} alpha-tested, {} culled, {} with a depth range, {} with a "
           "smaller viewport; EFB copies: {} ({} of alpha; not made: {} depth, {} repeating the last, {} past a "
           "frame's {}; {} destinations, {} let go with their memory, {} idle ones as render targets ran short; "
           "{} converted through a palette), {} clears ({} of the colour or the alpha "
           "alone); TEV alpha: {} constant ({} rejected), {} from a texture; {} materials left out for reading a "
           "depth copy",
           s.drawsByUnits[0], s.drawsByUnits[1], s.drawsByUnits[2], s.unitsWithoutCopy, s.copyTextures,
           s.copyStandIns, s.lateCopies, s.additiveUnits, s.blended, s.alphaTested, s.culled, s.depthRanged,
           s.cornered, s.copies, s.alphaCopies, s.depthCopies, s.copiesRepeated, s.copiesOverLimit, kCopiesPerFrame,
           sCopyTextures.size(), s.copiesForgotten, idleCopies, s.paletteCopies, s.copyClears, s.maskedClears,
           s.alphaConstant, s.alphaRejected, s.alphaTexture, s.depthReads);
  {
    const DecodeStats& d = sDecodeStats;
    if (d.lists + d.fellBack != 0) {
      Log.info("[decode] {} lists decoded ({} given to decode_list, {} into nothing): {:.1f} ms, {:.3f} ms a "
               "list; {} primitives, {} vertices, {} triangle corners; indexed normals {} packed, {} taken "
               "again; parts of {} sampled lists ({} primitives, {:.1f} ms): vertices {:.1f} ms, triangles "
               "{:.1f} ms; self-check: {} lists, {} differed, {:.3f} ms a list against decode_list's {:.3f}",
               d.lists, d.fellBack, d.failed, static_cast<double>(d.us) / 1000.0,
               d.lists != 0 ? static_cast<double>(d.us) / 1000.0 / d.lists : 0.0, d.prims, d.vertices, d.corners,
               d.normalPacks, d.normalsTaken, d.sampled, d.sampledPrims, static_cast<double>(d.sampledUs) / 1000.0,
               static_cast<double>(d.sampledDecodeUs) / 1000.0, static_cast<double>(d.sampledEmitUs) / 1000.0,
               d.checked, d.differed, d.checked != 0 ? static_cast<double>(d.checkedFastUs) / 1000.0 / d.checked : 0.0,
               d.checked != 0 ? static_cast<double>(d.checkedOldUs) / 1000.0 / d.checked : 0.0);
    }
    sDecodeStats = {};
  }
  tev_log_warm_up();
  add_window(sLostBase, sStats);
  sStats = {};
}

void publish_probe_totals() noexcept {
  LostTotals t = sLostBase;
  add_window(t, sStats);
  std::lock_guard lock{sLostMutex};
  sLostPublished = t;
}

void probe_totals(AuroraProbeTotals& out) noexcept {
  std::lock_guard lock{sLostMutex};
  const LostTotals& t = sLostPublished;
  out.immediateDraws = t.immediate;
  out.lines = t.lines;
  out.linesNarrowed = t.linesNarrowed;
  out.points = t.points;
  out.immediateUndecodable = t.immediateFailed;
  out.listsUndrawable = t.listsFailed;
  out.callsUndecodable = t.callsFailed;
  out.noTevMaterials = t.layoutUnsupported;
  out.indirectMaterials = t.indirectMaterials;
  out.indirectFixed = t.indirectFixed;
  out.texturesWithoutCopy = t.unitsWithoutCopy;
  out.copyBlack = t.copyStandIns;
  out.copiesAsked = t.copies;
  out.copiesOverLimit = t.copiesOverLimit;
  out.depthCopies = t.depthCopies;
  out.alphaRejected = t.alphaRejected;
}
} // namespace aurora::gx::vita
