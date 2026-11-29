#include "MetroidPrime/CMapArea.hpp"

#include "MetroidPrime/CMemoryDrawEnum.hpp"

#include "Kyoto/Basics/CBasics.hpp"
#include "MetroidPrime/CMappableObject.hpp"
#include "MetroidPrime/CWorld.hpp"
#include "MetroidPrime/Tweaks/CTweakAutoMapper.hpp"

#include "Kyoto/Alloc/CMemory.hpp"
#include "Kyoto/CFrameDelayedKiller.hpp"
#include "Kyoto/CResFactory.hpp"
#include "Kyoto/Graphics/CGX.hpp"
#include "Kyoto/Graphics/CGraphics.hpp"
#include "Kyoto/Math/CVector3f.hpp"
#include "Kyoto/Streams/CInputStream.hpp"
#if UINTPTR_MAX > UINT32_MAX
#include "Kyoto/Streams/CMemoryInStream.hpp"
#endif

#include <dolphin/gx/GXEnum.h>
#include <dolphin/os.h>

#include <stdint.h>

#ifdef TARGET_PC
#include "port_apclient.h"

#include <dolphin/gx/GXPortVertexBytes.h>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>
#endif



CMapArea::CMapArea(CInputStream& in, uint size)
: x0_magic(in.ReadLong())
, x4_version(in.ReadLong())
, x8_(in.ReadLong())
, xc_visibilityMode(static_cast<EVisMode>(in.ReadLong()))
, x10_box(in)
, x28_mappableObjCount(in.ReadLong())
, x2c_vertexCount(in.ReadLong())
, x30_surfaceCount(in.ReadLong()) {
  x34_size = size - 52;
  x44_buf = rs_new uchar[x34_size];
  in.Get(x44_buf.get(), x34_size);
  PostConstruct();

  DCFlushRange(x3c_vertexStart, x2c_vertexCount * 0xc);
  CMemoryDrawEnum::AddWorldMemory(x34_size + sizeof(*this));
}

CMapArea::~CMapArea() {
  CMemoryDrawEnum::SubtractWorldMemory(x34_size + sizeof(*this));
#ifdef TARGET_PC
  CFrameDelayedKiller::ScheduleHostDeletion(CFrameDelayedKiller::kWhichFrame_NextFrame,
                                             x44_buf.release());
#else
  CFrameDelayedKiller::ScheduleDeletion(CFrameDelayedKiller::kWhichFrame_NextFrame, x44_buf.release());
#endif
}

void CMapArea::PostConstruct() {
  uchar* moStart = x44_buf.get();;
  x38_moStart = reinterpret_cast< CMappableObject* >(x44_buf.get());
  moStart += x28_mappableObjCount * sizeof(CMappableObject);
  x3c_vertexStart = reinterpret_cast< CVector3f* >(moStart);
  moStart += x2c_vertexCount * sizeof(CVector3f);
#if UINTPTR_MAX == UINT32_MAX
  x40_surfaceStart = reinterpret_cast< CMapAreaSurface* >(moStart);
#endif

  for (int i = 0; i < x28_mappableObjCount; ++i) {
    x38_moStart[i].PostConstruct(x44_buf.get());
  }
  float* floatStart = reinterpret_cast< float* >(x3c_vertexStart);
  for (int i = 0; i < x2c_vertexCount * 3; ++i) {
    floatStart[i] = CBasics::SwapBytes(floatStart[i]);
  }
#if UINTPTR_MAX > UINT32_MAX
  // Each serialized surface has six floats and two 32-bit offsets, regardless
  // of the host pointer size. Keep the resolved pointers in native records.
  CMemoryInStream surfaces(moStart, x30_surfaceCount * 32);
  mNativeSurfaces.reserve(x30_surfaceCount);
  for (int i = 0; i < x30_surfaceCount; ++i) {
    mNativeSurfaces.push_back(CMapAreaSurface(surfaces, x44_buf.get()));
  }
  x40_surfaceStart = mNativeSurfaces.data();
#else
  for (int i = 0; i < x30_surfaceCount; ++i) {
    x40_surfaceStart[i].PostConstruct(x44_buf.get());
  }
#endif
}

bool CMapArea::GetIsVisibleToAutoMapper(bool worldVis, bool areaVis) const {
  switch (xc_visibilityMode) {
  case kVM_Always:
    return true;
  case kVM_MapStationOrVisit:
    return worldVis || areaVis;
  case kVM_Visit:
    return areaVis;
  case kVM_Never:
    return false;
  default:
    return true;
  }
}

CVector3f CMapArea::GetAreaCenterPoint() const { return x10_box.GetCenterPoint(); }

#if UINTPTR_MAX > UINT32_MAX
CMapArea::CMapAreaSurface::CMapAreaSurface(CInputStream& in, const void* buf)
: x0_normal(in)
, xc_centroid(in)
, x18_surfOffset(reinterpret_cast< const int* >(static_cast< const uchar* >(buf) + in.ReadLong()))
, x1c_outlineOffset(reinterpret_cast< const int* >(static_cast< const uchar* >(buf) + in.ReadLong())) {}
#else
void CMapArea::CMapAreaSurface::PostConstruct(const void* buf) {
#if TARGET_LITTLE_ENDIAN
  x0_normal = CVector3f(CBasics::SwapBytes(x0_normal.GetX()), CBasics::SwapBytes(x0_normal.GetY()),
                        CBasics::SwapBytes(x0_normal.GetZ()));
  xc_centroid = CVector3f(CBasics::SwapBytes(xc_centroid.GetX()),
                          CBasics::SwapBytes(xc_centroid.GetY()),
                          CBasics::SwapBytes(xc_centroid.GetZ()));
  x18_surfOffset = reinterpret_cast< const int* >(
      static_cast< const uchar* >(buf) +
      CBasics::SwapBytes(static_cast< uint >(reinterpret_cast< uintptr_t >(x18_surfOffset))));
  x1c_outlineOffset = reinterpret_cast< const int* >(
      static_cast< const uchar* >(buf) +
      CBasics::SwapBytes(static_cast< uint >(reinterpret_cast< uintptr_t >(x1c_outlineOffset))));
#else
  x18_surfOffset = reinterpret_cast< const int* >(static_cast< const uchar* >(buf) +
                                                  reinterpret_cast< uintptr_t >(x18_surfOffset));
  x1c_outlineOffset = reinterpret_cast< const int* >(
      static_cast< const uchar* >(buf) + reinterpret_cast< uintptr_t >(x1c_outlineOffset));
#endif

  int numSurfaces = CBasics::SwapBytes(*x18_surfOffset);
  const int* surfOffset = x18_surfOffset + 1;
  for (int i = 0; i < numSurfaces; ++i) {
    int numVertices = CBasics::SwapBytes(*++surfOffset);
    surfOffset++; // skip primitive type
    surfOffset += ((numVertices + 3) & ~3) / 4;
  }

  int numOutlines = CBasics::SwapBytes(*x1c_outlineOffset);
  const int* outlineOffset = x1c_outlineOffset + 1;
  for (int i = 0; i < numOutlines; ++i) {
    int numVertices = CBasics::SwapBytes(*outlineOffset++);
    outlineOffset += ((numVertices + 3) & ~3) / 4;
  }
}
#endif

struct Surface {
  GXPrimitive primitive;
  int numVertices;
};

#ifdef TARGET_PC
void CMapArea::CMapAreaSurface::PortForEachTriangle(void (*fn)(void* ctx, int a, int b, int c),
                                                    void* ctx) const {
  const int numSurfaces = CBasics::SwapBytes(*x18_surfOffset);
  const int* surface = &x18_surfOffset[1];
  for (int i = 0; i < numSurfaces; ++i) {
    const uint primType = CBasics::SwapBytes(static_cast< uint >(*surface++));
    const int numVertices = CBasics::SwapBytes(*surface++);
    const uchar* d = reinterpret_cast< const uchar* >(surface);
    surface += ((numVertices + 3) & ~3) / 4;
    for (int v = 2; v < numVertices; ++v) {
      switch (primType) {
      case GX_TRIANGLES:
        if (v % 3 == 2) {
          fn(ctx, d[v - 2], d[v - 1], d[v]);
        }
        break;
      case GX_TRIANGLESTRIP:
        fn(ctx, d[v - 2], d[v - 1], d[v]);
        break;
      case GX_TRIANGLEFAN:
        fn(ctx, d[0], d[v - 1], d[v]);
        break;
      default:
        break;
      }
    }
  }
}

namespace {
// 0.42.0 test 24: a surface's fills sent as one GX_TRIANGLES primitive and its outlines as one
// GX_LINES, not a primitive each (the minimap's surfaces were ~460 of a frame's ~710 draws on
// Aurora's FIFO thread in test 23, ~5 vertices each, every room; the map screen's ~4,300). The
// triangles are the ones Aurora makes of each primitive and in its order (gx/vita_draw.cpp,
// triangle_order: a strip's odd ones turned, a fan's about its first vertex, a quad's two), and
// the lines a strip's segments, which it draws a strip as: what is drawn is the same. A surface
// with a fill of another kind (lines, points) is sent as it was.
std::vector< uchar > sPortFills;
std::vector< uchar > sPortOutlines;

bool PortFillTriangles(const int* surfOffset, std::vector< uchar >& out) {
  out.clear();
  const int numSurfaces = CBasics::SwapBytes(*surfOffset);
  const int* surface = &surfOffset[1];
  for (int i = 0; i < numSurfaces; ++i) {
    const uint primType = CBasics::SwapBytes(static_cast< uint >(*surface++));
    const int numVertices = CBasics::SwapBytes(*surface++);
    const uchar* d = reinterpret_cast< const uchar* >(surface);
    surface += ((numVertices + 3) & ~3) / 4;
    switch (primType) {
    case GX_TRIANGLES:
      for (int v = 0; v + 2 < numVertices; v += 3) {
        out.insert(out.end(), {d[v], d[v + 1], d[v + 2]});
      }
      break;
    case GX_TRIANGLESTRIP:
      for (int v = 0; v + 2 < numVertices; ++v) {
        if ((v & 1) == 0) {
          out.insert(out.end(), {d[v], d[v + 1], d[v + 2]});
        } else {
          out.insert(out.end(), {d[v + 1], d[v], d[v + 2]});
        }
      }
      break;
    case GX_TRIANGLEFAN:
      for (int v = 1; v + 1 < numVertices; ++v) {
        out.insert(out.end(), {d[0], d[v], d[v + 1]});
      }
      break;
    case GX_QUADS:
      for (int v = 0; v + 3 < numVertices; v += 4) {
        out.insert(out.end(), {d[v], d[v + 1], d[v + 2], d[v], d[v + 2], d[v + 3]});
      }
      break;
    default:
      return false;
    }
  }
  return true;
}

void PortOutlineSegments(const int* outlineOffset, std::vector< uchar >& out) {
  out.clear();
  const int numOutlines = CBasics::SwapBytes(*outlineOffset);
  const int* outline = &outlineOffset[1];
  for (int i = 0; i < numOutlines; ++i) {
    const int numVertices = CBasics::SwapBytes(*outline++);
    const uchar* d = reinterpret_cast< const uchar* >(outline);
    outline += ((numVertices + 3) & ~3) / 4;
    for (int v = 0; v + 1 < numVertices; ++v) {
      out.insert(out.end(), {d[v], d[v + 1]});
    }
  }
}

// 0.46.0 test 80: the area's positions the surfaces draw with (the last array sent; a draw without
// one is of the same area, CMapWorld::DrawAreas, CMapUniverse::Draw).
const CVector3f* sPortMapVerts = nullptr;
uint sPortMapVertCount = 0;

// 0.46.0 test 81: the area's positions as GX's array, for a draw by index. With direct positions
// (PortDirectPositions) Draw sends none (some 650 array loads a frame on an explored map's screen,
// one each time a door's array had been set between two surfaces), so a draw by index sets it here.
void PortSetPositionsArray() {
  if (sPortMapVerts != nullptr) {
    CGX::SetArrayNative(GX_VA_POS, sPortMapVerts, sPortMapVertCount * sizeof(CVector3f), sizeof(CVector3f));
  }
}

// 0.46.0 test 84: a direct draw's positions gathered as GXPosition3f32 writes them (each float's bits
// big-endian), for one write a primitive.
std::vector< uint > sPortStage;

uint PortBigEndianBits(const float value) {
  uint bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return __builtin_bswap32(bits);
}

// The indices as primitives of `per` vertices, in GX's draws of at most 65,535 vertices: as indices
// into the area's array, or (test 80, PortDirectPositions) as the positions they index.
void PortDrawIndexed(GXPrimitive primitive, const uchar* indices, const size_t total, size_t per) {
  const bool direct = CMapArea::CMapAreaSurface::PortDirectPositions() && sPortMapVerts != nullptr &&
                      sPortMapVertCount != 0;
  CMapArea::CMapAreaSurface::PortSetPositionsDesc(direct);
  if (!direct) {
    PortSetPositionsArray();
  }
  const size_t most = 65535 / per * per;
  for (size_t at = 0; at < total;) {
    const size_t count = std::min(total - at, most);
    CGX::Begin(primitive, GX_VTXFMT0, static_cast< ushort >(count));
    if (direct) {
      // Test 84: the bytes the GXPosition3f32 calls wrote, a component at a time (three calls a
      // vertex, some 5,700 vertices a frame on Phendrana Shorelines' minimap), in one write.
      if (sPortStage.size() < count * 3) {
        sPortStage.resize(count * 3);
      }
      uint* out = sPortStage.data();
      for (size_t k = 0; k < count; ++k) {
        // An index past the array (none in the game's maps) takes its first position.
        const uint index = indices[at + k];
        const CVector3f& p = sPortMapVerts[index < sPortMapVertCount ? index : 0];
        out[0] = PortBigEndianBits(p.GetX());
        out[1] = PortBigEndianBits(p.GetY());
        out[2] = PortBigEndianBits(p.GetZ());
        out += 3;
      }
      GXPortWriteVertexBytes(sPortStage.data(), static_cast< u32 >(count * 3 * sizeof(uint)));
    } else {
      for (size_t k = 0; k < count; ++k) {
        GXPosition1x8(indices[at + k]);
      }
    }
    CGX::End();
    at += count;
  }
}
} // namespace

// 0.46.0 test 80: on the PS Vita the map's surfaces, doors and the universe's hexes send their
// positions in the draw commands. Aurora's FIFO processor decodes an all-direct immediate draw
// through its compact path (one plan, 24-byte vertices); an indexed one took its general path (the
// vertex plan made three times, 56-byte vertices), some 14 us a draw: an explored map's screen made
// 3,126 such draws a frame and held the FIFO processor at 84 ms (15 FPS, test 78's probe). The same
// positions, primitives and order: what is drawn is the same.
bool CMapArea::CMapAreaSurface::PortDirectPositions() {
#if defined(__vita__)
  return true;
#else
  return false;
#endif
}

void CMapArea::CMapAreaSurface::PortSetPositionsDesc(bool direct) {
  static const GXVtxDescList kDirect[2] = {
      {GX_VA_POS, GX_DIRECT},
      {GX_VA_NULL, GX_NONE},
  };
  static const GXVtxDescList kIndexed[2] = {
      {GX_VA_POS, GX_INDEX8},
      {GX_VA_NULL, GX_NONE},
  };
  CGX::SetVtxDescv(direct ? kDirect : kIndexed);
}

void CMapArea::PortDrawSurface(const int idx, const CVector3f* verts, const CColor& surfColor,
                               const CColor& lineColor, const float lineWidth) const {
  if (xPort_spans.size() != static_cast< size_t >(x30_surfaceCount)) {
    // The area's first such draw: every surface's lists at once, from the area's data, which they
    // last as long as (CMapArea owns both).
    xPort_spans.clear();
    xPort_indices.clear();
    xPort_spans.reserve(x30_surfaceCount);
    std::vector< uchar > fills;
    std::vector< uchar > outlines;
    for (int i = 0; i < x30_surfaceCount; ++i) {
      const CMapAreaSurface& surface = x40_surfaceStart[i];
      SPortSpan span;
      span.fillsOk = PortFillTriangles(surface.x18_surfOffset, fills);
      PortOutlineSegments(surface.x1c_outlineOffset, outlines);
      span.fillsAt = static_cast< uint >(xPort_indices.size());
      span.fillCount = span.fillsOk ? static_cast< uint >(fills.size()) : 0;
      if (span.fillsOk) {
        xPort_indices.insert(xPort_indices.end(), fills.begin(), fills.end());
      }
      span.outlinesAt = static_cast< uint >(xPort_indices.size());
      span.outlineCount = static_cast< uint >(outlines.size());
      xPort_indices.insert(xPort_indices.end(), outlines.begin(), outlines.end());
      xPort_spans.push_back(span);
    }
    xPort_indices.shrink_to_fit();
  }
  const SPortSpan& span = xPort_spans[idx];
  const uchar* base = xPort_indices.data();
  const CMapAreaSurface::PortLists lists = {base + span.fillsAt, span.fillCount, span.fillsOk,
                                            base + span.outlinesAt, span.outlineCount};
  x40_surfaceStart[idx].PortDraw(verts, GetVertexCount(), surfColor, lineColor, lineWidth, &lists);
}
#endif

#ifdef TARGET_PC
void CMapArea::CMapAreaSurface::Draw(const CVector3f* verts, uint vertexCount, const CColor& surfColor,
                                     const CColor& lineColor, float lineWidth) const {
  PortDraw(verts, vertexCount, surfColor, lineColor, lineWidth, nullptr);
}

// Draw's body, with the surface's index lists given (0.46.0 test 84, CMapArea::PortDrawSurface) or
// made here as Draw made them (null).
void CMapArea::CMapAreaSurface::PortDraw(const CVector3f* verts, uint vertexCount, const CColor& surfColor,
                                         const CColor& lineColor, float lineWidth,
                                         const PortLists* lists) const {
#else
void CMapArea::CMapAreaSurface::Draw(const CVector3f* verts, uint vertexCount, const CColor& surfColor,
                                     const CColor& lineColor, float lineWidth) const {
#endif
  bool hasSurfAlpha = surfColor.GetAlpha() > 0.0f;
  bool hasLineAlpha = lineColor.GetAlpha() > 0.0f;
  int numSurfaces = CBasics::SwapBytes(*x18_surfOffset);
  int numOutlines = CBasics::SwapBytes(*x1c_outlineOffset);
  if (verts) {
#ifdef TARGET_PC
    sPortMapVerts = verts;
    sPortMapVertCount = vertexCount;
    // Test 81: no array for direct positions (PortSetPositionsArray sets it for a draw by index).
    if (!PortDirectPositions())
#endif
    {
      // Map vertices are byte-swapped to host order at load, so they are native.
      CGX::SetArrayNative(GX_VA_POS, verts, vertexCount * sizeof(CVector3f), sizeof(CVector3f));
    }
  }
  if (hasSurfAlpha) {
    CGX::SetTevKColor(GX_KCOLOR0, surfColor.GetGXColor());
#ifdef TARGET_PC
    // Test 84: the lists kept (lists), or made now.
    const bool fillsOk = lists != nullptr ? lists->fillsOk : PortFillTriangles(x18_surfOffset, sPortFills);
    if (fillsOk) {
      if (lists != nullptr) {
        PortDrawIndexed(GX_TRIANGLES, lists->fills, lists->fillCount, 3);
      } else {
        PortDrawIndexed(GX_TRIANGLES, sPortFills.data(), sPortFills.size(), 3);
      }
      numSurfaces = 0; // sent
    } else {
      // Sent as it was, by index (the descriptor test 80's direct draws may have changed, and the
      // array test 81's leave out).
      PortSetPositionsDesc(false);
      PortSetPositionsArray();
    }
#endif
    const int* surface = &x18_surfOffset[1];
    for (int i = 0; i < numSurfaces; ++i) {
      uint primitive = *surface++;
      primitive = CBasics::SwapBytes(primitive);
      GXPrimitive primType = static_cast< GXPrimitive >(primitive);
      int numVertices = *surface++;
      numVertices = CBasics::SwapBytes(numVertices);
      const uchar* data = reinterpret_cast< const uchar* >(surface);
      surface += ((numVertices + 3) & ~3) / 4;

      CGX::Begin(primType, GX_VTXFMT0, numVertices);
      for (int v = 0; v < numVertices; ++v) {
        GXPosition1x8(data[v]);
      }
      CGX::End();
    }
  }
  if (hasLineAlpha) {
    bool thickLine = lineWidth > 1.f;
#ifdef TARGET_PC
    const uchar* outlines;
    size_t outlineCount;
    if (lists != nullptr) {
      outlines = lists->outlines;
      outlineCount = lists->outlineCount;
    } else {
      PortOutlineSegments(x1c_outlineOffset, sPortOutlines);
      outlines = sPortOutlines.data();
      outlineCount = sPortOutlines.size();
    }
#endif
#if defined(__vita__)
    // 0.46.0 test 80: Aurora draws every line a pixel wide on the Vita (gx/vita_draw.cpp's
    // line_width), so a thick outline's two passes (widths w and w - 1, each at half alpha) cover the
    // same pixels, and blended twice at alpha p they come to one blend at 1 - (1 - p)^2: the map
    // writes no depth, and its test is the same for both (CInGameGuiManager's GEqual without update,
    // the only place the map is drawn). One pass at that alpha, with the line width the second pass
    // left: a third of the map screen's draws (the universe's hexes take the same path).
    if (thickLine) {
      CGraphics::SetLineWidth(lineWidth - 1.f, kTO_One);
      GXColor color = lineColor.WithAlphaModulatedBy(0.5f).GetGXColor();
      const float p = color.a / 255.f;
      color.a = static_cast< u8 >((1.f - (1.f - p) * (1.f - p)) * 255.f + 0.5f);
      CGX::SetTevKColor(GX_KCOLOR0, color);
      PortDrawIndexed(GX_LINES, outlines, outlineCount, 2);
      return;
    }
#endif
    for (int j = 0; j < (thickLine ? 1 : 0) + 1; ++j) {
      const int* outline = &x1c_outlineOffset[1];

      if (thickLine) {
        CGraphics::SetLineWidth(lineWidth - j, kTO_One);
      }
      CGX::SetTevKColor(GX_KCOLOR0,
                        lineColor.WithAlphaModulatedBy(thickLine ? 0.5f : 1.0f).GetGXColor());

#ifdef TARGET_PC
      PortDrawIndexed(GX_LINES, outlines, outlineCount, 2);
      continue;
#endif
      for (int i = 0; i < numOutlines; ++i) {
        int numVertices = CBasics::SwapBytes(*outline++);
        const uchar* data = reinterpret_cast< const uchar* >(outline);
        outline += ((numVertices + 3) & ~3) / 4;

        CGX::Begin(GX_LINESTRIP, GX_VTXFMT0, numVertices);
        for (int v = 0; v < numVertices; ++v) {
          GXPosition1x8(data[v]);
        }
        CGX::End();
      }
    }
  }
}

void CMapArea::CMapAreaSurface::SetupGXMaterial() {
  const GXVtxDescList list[2] = {
      {GX_VA_POS, GX_INDEX8},
      {GX_VA_NULL, GX_NONE},
  };
  CGX::SetVtxDescv(list);
  CGX::SetNumChans(1);
  CGX::SetNumTexGens(0);
  CGX::SetNumTevStages(1);
  CGX::SetChanCtrl(CGX::Channel0, false, GX_SRC_REG, GX_SRC_VTX, GX_LIGHT_NULL, GX_DF_NONE,
                   GX_AF_NONE);
  CGX::SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
  CGX::SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
  CGX::SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K0);
  CGX::SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_K0_A);
}

static const CVector3f MinesPostTransforms[3] = {
  CVector3f(0.f, 0.f, 200.f),
  CVector3f(0.f, 0.f, 0.f),
  CVector3f(0.f, 0.f, -200.f),
};

static const uchar MinesPostTransformIndices[42] = {
  0, // 00 Transport to Tallon Overworld South
  0, // 01 Quarry Access
  0, // 02 Main Quarry
  0, // 03 Waste Disposal
  0, // 04 Save Station Mines A
  0, // 05 Security Access A
  0, // 06 Ore Processing
  0, // 07 Mine Security Station
  0, // 08 Research Access
  0, // 09 Storage Depot B
  0, // 10 Elevator Access A
  0, // 11 Security Access B
  0, // 12 Storage Depot A
  0, // 13 Elite Research
  0, // 14 Elevator A
  1, // 15 Elite Control Access
  1, // 16 Elite Control
  1, // 17 Maintenance Tunnel
  1, // 18 Ventilation Shaft
  2, // 19 Phazon Processing Center
  1, // 20 Omega Research
  2, // 21 Transport Access
  2, // 22 Processing Center Access
  1, // 23 Map Station Mines
  1, // 24 Dynamo Access
  2, // 25 Transport to Magmoor Caverns South
  2, // 26 Elite Quarters
  1, // 27 Central Dynamo
  2, // 28 Elite Quarters Access
  1, // 29 Quarantine Access A
  1, // 30 Save Station Mines B
  2, // 31 Metroid Quarantine B
  1, // 32 Metroid Quarantine A
  2, // 33 Quarantine Access B
  2, // 34 Save Station Mines C
  1, // 35 Elevator Access B
  2, // 36 Fungal Hall B
  1, // 37 Elevator B
  2, // 38 Missile Station Mines
  2, // 39 Phazon Mining Tunnel
  2, // 40 Fungal Hall Access
  2, // 41 Fungal Hall A
};

CTransform4f CMapArea::GetAreaPostTransform(const IWorld& world, int aid) {
  if (world.IGetWorldAssetId() == 0xB1AC4D65) // Phazon Mines
  {
    return CTransform4f::Translate(MinesPostTransforms[MinesPostTransformIndices[aid]]) *
           world.IGetAreaAlways(aid)->IGetTM();
  } else {
    return world.IGetAreaAlways(aid)->IGetTM();
  }
}

const CVector3f& CMapArea::GetAreaPostTranslate(const IWorld& world, int aid) {
  if (world.IGetWorldAssetId() == 0xB1AC4D65) // Phazon Mines
  {
    return MinesPostTransforms[MinesPostTransformIndices[aid]];
  } else {
    return CVector3f::Zero();
  }
}
#ifdef TARGET_PC
// A randomized game's door types (Archipelago's door colours) on the map. A
// vertical door's icon keeps its side: only the three beam doors have those.
void CMapArea::PortSetDoorTypes(uint mapa) {
  std::vector< std::pair< uint32_t, int > > doors;
  if (!PortAp::MapDoors(mapa, doors))
    return;
  static const CMappableObject::EMappableObjectType kSided[3][3] = {
      {CMappableObject::kMOT_IceDoorCeiling, CMappableObject::kMOT_IceDoorFloor,
       CMappableObject::kMOT_IceDoorFloor2},
      {CMappableObject::kMOT_WaveDoorCeiling, CMappableObject::kMOT_WaveDoorFloor,
       CMappableObject::kMOT_WaveDoorFloor2},
      {CMappableObject::kMOT_PlasmaDoorCeiling, CMappableObject::kMOT_PlasmaDoorFloor,
       CMappableObject::kMOT_PlasmaDoorFloor2},
  };
  for (int i = 0; i < x28_mappableObjCount; ++i) {
    CMappableObject& object = x38_moStart[i];
    const int old = object.GetType();
    if (old > CMappableObject::kMOT_PlasmaDoorFloor2)
      continue;
    for (size_t k = 0; k < doors.size(); ++k) {
      if ((doors[k].first & 0x03FFFFFF) != (uint(object.GetObjId().Value()) & 0x03FFFFFF))
        continue;
      int side = -1;
      for (int beam = 0; beam < 3; ++beam)
        for (int s = 0; s < 3; ++s)
          if (kSided[beam][s] == old)
            side = s;
      const int type = doors[k].second;
      if (side >= 0 && type >= CMappableObject::kMOT_IceDoor)
        object.PortSetType(kSided[type - CMappableObject::kMOT_IceDoor][side]);
      else
        object.PortSetType(CMappableObject::EMappableObjectType(type));
      break;
    }
  }
}
#endif

static CAssetId gHackAssetId = kInvalidAssetId;

const CFactoryFnReturn FMapAreaFactory(const SObjectTag& objTag, CInputStream& in,
                                 const CVParamTransfer&) {
  gHackAssetId = objTag.GetId();
#ifdef TARGET_PC
  CMapArea* area = rs_new CMapArea(in, gpResourceFactory->ResourceSize(objTag));
  area->PortSetDoorTypes(objTag.GetId());
  return CFactoryFnReturn(area);
#else
  return CFactoryFnReturn(rs_new CMapArea(in, gpResourceFactory->ResourceSize(objTag)));
#endif
}
