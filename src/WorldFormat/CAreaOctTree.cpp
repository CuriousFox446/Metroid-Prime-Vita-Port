#include "WorldFormat/CAreaOctTree.hpp"
#include "Kyoto/Basics/CBasics.hpp"
#include "Kyoto/Math/CAABox.hpp"
#include "Kyoto/Streams/CMemoryInStream.hpp"
#if TARGET_LITTLE_ENDIAN
#include "rstl/auto_ptr.hpp"
#include <string.h>
#endif
#ifdef TARGET_PC
#include "port_log.h"
#include <math.h>
#endif

static CAABox BoxFromIndex(int index, const CVector3f& a, const CVector3f& b, const CVector3f& c) {
  switch (index) {
  case 0:
    return CAABox(a, b);
  case 1:
    return CAABox(CVector3f(b.GetX(), a.GetY(), a.GetZ()), CVector3f(c.GetX(), b.GetY(), b.GetZ()));
  case 2:
    return CAABox(CVector3f(a.GetX(), b.GetY(), a.GetZ()), CVector3f(b.GetX(), c.GetY(), b.GetZ()));
  case 3:
    return CAABox(CVector3f(b.GetX(), b.GetY(), a.GetZ()), CVector3f(c.GetX(), c.GetY(), b.GetZ()));
  case 4:
    return CAABox(CVector3f(a.GetX(), a.GetY(), b.GetZ()), CVector3f(b.GetX(), b.GetY(), c.GetZ()));
  case 5:
    return CAABox(CVector3f(b.GetX(), a.GetY(), b.GetZ()), CVector3f(c.GetX(), b.GetY(), c.GetZ()));
  case 6:
    return CAABox(CVector3f(a.GetX(), b.GetY(), b.GetZ()), CVector3f(b.GetX(), c.GetY(), c.GetZ()));
  case 7:
    return CAABox(b, c);
  default:
    return CAABox(a, c);
  }
}

CAreaOctTree::Node CAreaOctTree::Node::GetChild(int index) const {
  ETreeType type = GetChildType(index);
  const uint* offsets = reinterpret_cast< const uint* >(x18_ptr + sizeof(uint));
  const void* node = x18_ptr + 9 * sizeof(uint) + CBasics::SwapBytes(offsets[index]);
  if (type == kTT_Leaf) {
#if TARGET_LITTLE_ENDIAN
    // 0.46.0 test 97: the leaf's bounds read where they are, each float's bytes swapped as
    // CVector3f(CInputStream&) swaps them, where a stream object was made for each leaf (a collision
    // cache's walk reads the bounds of every leaf child of the nodes it visits: some 70 us a cache for
    // Hydra's space pirates at 222 MHz).
    float raw[6];
    memcpy(raw, node, sizeof(raw));
    CAABox bounds(
        CVector3f(CBasics::SwapBytes(raw[0]), CBasics::SwapBytes(raw[1]), CBasics::SwapBytes(raw[2])),
        CVector3f(CBasics::SwapBytes(raw[3]), CBasics::SwapBytes(raw[4]), CBasics::SwapBytes(raw[5])));
#else
    CAABox bounds = *reinterpret_cast< const CAABox* >(node);
#endif
    return Node(node, bounds, GetOwner(), type);
  }
  const CVector3f center = 0.5f * (x0_aabb.GetMinPoint() + x0_aabb.GetMaxPoint());
  CAABox bounds = BoxFromIndex(index, x0_aabb.GetMinPoint(), center, x0_aabb.GetMaxPoint());
  return Node(node, bounds, GetOwner(), type);
}

CAreaOctTree::TriListReference CAreaOctTree::Node::GetTriangleArray() const {
#if NONMATCHING
  static const ushort skDeadArray[sizeof(CAABox) / sizeof(ushort) + 1] = {0};
#else
  static const ushort skDeadArray[2] = {0, 0};
#endif
  if (GetTreeType() != kTT_Leaf) {
    return TriListReference(skDeadArray);
  }

  return TriListReference(x18_ptr);
}

CAreaOctTree::CAreaOctTree(const CAABox& bounds, Node::ETreeType treeType, uchar* buf,
                           void* treeBuf, uint materialCount, uint* materials,
                           uchar* vertexMaterials, uchar* edgeMaterials, uchar* polyMaterials,
                           uint edgeCount, CCollisionEdge* edges, uint polyCount, ushort* polyEdges,
                           uint vertexCount, CVector3f* vertices)
: x0_aabb(bounds)
, x18_treeType(treeType)
, x1c_buf(buf)
, x20_treeBuf(treeBuf)
, x24_matCount(materialCount)
, x28_materials(materials)
, x2c_vertMats(vertexMaterials)
, x30_edgeMats(edgeMaterials)
, x34_polyMats(polyMaterials)
, x38_edgeCount(edgeCount)
, x3c_edges(edges)
, x40_polyCount(polyCount)
, x44_polyEdges(polyEdges)
, x48_vertCount(vertexCount)
, x4c_verts(vertices) {}

#if TARGET_LITTLE_ENDIAN
template < typename T >
static void ReadCollisionArray(rstl::vector< T >& out, CInputStream& in) {
  const uint count = in.ReadLong();
  out.reserve(count);
  for (uint i = 0; i < count; ++i) {
    out.push_back(in.Get< T >());
  }
}
#endif

void CAreaOctTree::MakeFromMemory(void* buf, const uint bufLen, CAreaOctTree** treeOut,
                                  bool* valid) {
  CMemoryInStream in(buf, bufLen, CMemoryInStream::kOS_NotOwned);
  in.ReadLong();
  in.ReadLong();
  CAABox bounds(in);
  Node::ETreeType treeType = static_cast< Node::ETreeType >(in.ReadLong());
  uint treeSize = in.ReadLong();

  uchar* treeBuf = static_cast< uchar* >(buf) + in.GetReadPosition();
#if TARGET_LITTLE_ENDIAN
  // The accessors expose native references and arrays. Decode these separately;
  // the packed resource does not guarantee alignment for every array element.
  CMemoryInStream data(treeBuf + treeSize, bufLen - in.GetReadPosition() - treeSize);
  rstl::auto_ptr< CAreaOctTree > tree(rs_new CAreaOctTree(
      bounds, treeType, static_cast< uchar* >(buf), treeBuf, 0, nullptr, nullptr, nullptr,
      nullptr, 0, nullptr, 0, nullptr, 0, nullptr));
  ReadCollisionArray(tree->mNativeMaterials, data);
  ReadCollisionArray(tree->mNativeVertexMaterials, data);
  ReadCollisionArray(tree->mNativeEdgeMaterials, data);
  ReadCollisionArray(tree->mNativeTriangleMaterials, data);
  ReadCollisionArray(tree->mNativeEdges, data);
  ReadCollisionArray(tree->mNativeTriangleEdges, data);
  ReadCollisionArray(tree->mNativeVertices, data);

  tree->x24_matCount = tree->mNativeMaterials.size();
  tree->x28_materials = tree->mNativeMaterials.data();
  tree->x2c_vertMats = tree->mNativeVertexMaterials.data();
  tree->x30_edgeMats = tree->mNativeEdgeMaterials.data();
  tree->x34_polyMats = tree->mNativeTriangleMaterials.data();
  tree->x38_edgeCount = tree->mNativeEdges.size();
  tree->x3c_edges = tree->mNativeEdges.data();
  tree->x40_polyCount = tree->mNativeTriangleEdges.size() / 3;
  tree->x44_polyEdges = tree->mNativeTriangleEdges.data();
  tree->x48_vertCount = tree->mNativeVertices.size();
  tree->x4c_verts = tree->mNativeVertices.data();
#ifdef TARGET_PC
  tree->PortBuildTriangleBounds();
#endif
  *treeOut = tree.release();
#else
  uint* materialHeader = reinterpret_cast< uint* >(treeBuf + treeSize);
  uint matCount = *materialHeader;
  uint* materials = materialHeader + 1;

  uint* vertexMaterialHeader = materials + matCount;
  uchar* vertexMaterials = reinterpret_cast< uchar* >(vertexMaterialHeader + 1);
  uint* edgeMaterialHeader = reinterpret_cast< uint* >(vertexMaterials + *vertexMaterialHeader);
  uchar* edgeMaterials = reinterpret_cast< uchar* >(edgeMaterialHeader + 1);
  uint* polyMaterialHeader = reinterpret_cast< uint* >(edgeMaterials + *edgeMaterialHeader);
  uchar* polyMaterials = reinterpret_cast< uchar* >(polyMaterialHeader + 1);

  uint* edgeHeader = reinterpret_cast< uint* >(polyMaterials + *polyMaterialHeader);
  uint edgeCount = *edgeHeader;
  CCollisionEdge* edges = reinterpret_cast< CCollisionEdge* >(edgeHeader + 1);
  uint* polyHeader = reinterpret_cast< uint* >(edges + edgeCount);
  uint polyCount = *polyHeader / 3;
  ushort* polyEdges = reinterpret_cast< ushort* >(polyHeader + 1);
  uint* vertexHeader = reinterpret_cast< uint* >(polyEdges + polyCount * 3);
  uint vertexCount = *vertexHeader;
  CVector3f* vertices = reinterpret_cast< CVector3f* >(vertexHeader + 1);

  *treeOut = rs_new CAreaOctTree(bounds, treeType, static_cast< uchar* >(buf), treeBuf, matCount,
                                 materials, vertexMaterials, edgeMaterials, polyMaterials,
                                 edgeCount, edges, polyCount, polyEdges, vertexCount, vertices);
#endif
  *valid = true;
}

#ifdef TARGET_PC
namespace {
// A value's place on the grid, rounded down (low) or up (high) and a step further out, within 0-65535.
// One not on the grid at all (not a number) takes the whole range: never skipped by it.
ushort PortGridLow(float value, float origin, float scale) {
  const float g = (value - origin) * scale;
  if (!(g >= -2.f && g <= 65537.f)) {
    return 0;
  }
  const int q = static_cast< int >(floorf(g)) - 1;
  return static_cast< ushort >(q < 0 ? 0 : q > 65535 ? 65535 : q);
}

ushort PortGridHigh(float value, float origin, float scale) {
  const float g = (value - origin) * scale;
  if (!(g >= -2.f && g <= 65537.f)) {
    return 65535;
  }
  const int q = static_cast< int >(ceilf(g)) + 1;
  return static_cast< ushort >(q < 0 ? 0 : q > 65535 ? 65535 : q);
}
} // namespace

void CAreaOctTree::PortBuildTriangleBounds() {
  const uint triCount = x40_polyCount;
  const uint vertCount = x48_vertCount;
  if (triCount == 0 || vertCount == 0 || triCount > 65536) {
    return;
  }
  // The grid: over all the room's collision vertices, so every triangle lies on it.
  float lo[3] = {x4c_verts[0].GetX(), x4c_verts[0].GetY(), x4c_verts[0].GetZ()};
  float hi[3] = {lo[0], lo[1], lo[2]};
  for (uint i = 1; i < vertCount; ++i) {
    for (int a = 0; a < 3; ++a) {
      const float v = x4c_verts[i][a];
      if (v < lo[a]) {
        lo[a] = v;
      }
      if (v > hi[a]) {
        hi[a] = v;
      }
    }
  }
  float scale[3];
  for (int a = 0; a < 3; ++a) {
    const float extent = hi[a] - lo[a];
    scale[a] = extent > 0.f ? 65535.f / extent : 0.f;
  }
  mPortGridOrigin = CVector3f(lo[0], lo[1], lo[2]);
  mPortGridScale = CVector3f(scale[0], scale[1], scale[2]);
  mPortTriBounds.reserve(triCount * 6);
  for (uint t = 0; t < triCount; ++t) {
    ushort idx[3];
    GetTriangleVertexIndices(static_cast< ushort >(t), idx);
    for (int a = 0; a < 3; ++a) {
      float least = x4c_verts[idx[0]][a];
      if (x4c_verts[idx[1]][a] < least) {
        least = x4c_verts[idx[1]][a];
      }
      if (x4c_verts[idx[2]][a] < least) {
        least = x4c_verts[idx[2]][a];
      }
      mPortTriBounds.push_back(PortGridLow(least, lo[a], scale[a]));
    }
    for (int a = 0; a < 3; ++a) {
      float most = x4c_verts[idx[0]][a];
      if (x4c_verts[idx[1]][a] > most) {
        most = x4c_verts[idx[1]][a];
      }
      if (x4c_verts[idx[2]][a] > most) {
        most = x4c_verts[idx[2]][a];
      }
      mPortTriBounds.push_back(PortGridHigh(most, lo[a], scale[a]));
    }
  }
  PortLog::Write("port: a room's collision: %u triangles, their bounds kept in %u KiB\n", triCount,
                 static_cast< uint >(triCount * 6 * sizeof(ushort) / 1024));
}

void CAreaOctTree::PortMakeTriQuery(const CAABox& box, PortTriQuery& q) const {
  // Grown by 2 cm, far more than the float error of the checks' own sums at a room's coordinates.
  const float margin = 0.02f;
  for (int a = 0; a < 3; ++a) {
    const float lo = (box.GetMinPoint()[a] - margin - mPortGridOrigin[a]) * mPortGridScale[a];
    const float hi = (box.GetMaxPoint()[a] + margin - mPortGridOrigin[a]) * mPortGridScale[a];
    if (lo >= -1.0e8f && lo <= 1.0e8f && hi >= -1.0e8f && hi <= 1.0e8f) {
      q.min[a] = static_cast< int >(floorf(lo)) - 1;
      q.max[a] = static_cast< int >(ceilf(hi)) + 1;
    } else {
      // A box off the grid by far, or not a number: nothing skipped on this axis.
      q.min[a] = -0x40000000;
      q.max[a] = 0x40000000;
    }
  }
}
#endif

CCollisionSurface CAreaOctTree::GetMasterListTriangle(ushort idx) const {
  int start = idx * 3;
  ushort edgeIndex0 = x44_polyEdges[start];
  ushort edgeIndex1 = x44_polyEdges[start + 1];
  const CCollisionEdge& edge0 = x3c_edges[edgeIndex0];
  const CCollisionEdge& edge1 = x3c_edges[edgeIndex1];
  ushort vert2 = edge1.GetVertIndex1() != edge0.GetVertIndex1() &&
                         edge1.GetVertIndex1() != edge0.GetVertIndex2()
                     ? edge1.GetVertIndex1()
                     : edge1.GetVertIndex2();
  uint material = x28_materials[x34_polyMats[idx]];
  if ((material & 0x2000000) != 0) {
    const CVector3f& thirdVertex = x4c_verts[vert2];
    return CCollisionSurface(x4c_verts[edge0.GetVertIndex2()], x4c_verts[edge0.GetVertIndex1()],
                             thirdVertex, material);
  }
  const CVector3f& thirdVertex = x4c_verts[vert2];
  return CCollisionSurface(x4c_verts[edge0.GetVertIndex1()], x4c_verts[edge0.GetVertIndex2()],
                           thirdVertex, material);
}

void CAreaOctTree::GetTriangleVertexIndices(ushort idx, ushort indicesOut[3]) const {
  int start = idx * 3;
  ushort edgeIndex0 = x44_polyEdges[start];
  ushort edgeIndex1 = x44_polyEdges[start + 1];
  const CCollisionEdge& edge0 = x3c_edges[edgeIndex0];
  const CCollisionEdge& edge1 = x3c_edges[edgeIndex1];
  indicesOut[2] = edge1.GetVertIndex1() != edge0.GetVertIndex1() &&
                          edge1.GetVertIndex1() != edge0.GetVertIndex2()
                      ? edge1.GetVertIndex1()
                      : edge1.GetVertIndex2();
  uint material = x28_materials[x34_polyMats[idx]];
  if ((material & 0x2000000) != 0) {
    indicesOut[0] = edge0.GetVertIndex2();
    indicesOut[1] = edge0.GetVertIndex1();
  } else {
    indicesOut[0] = edge0.GetVertIndex1();
    indicesOut[1] = edge0.GetVertIndex2();
  }
}

const ushort* CAreaOctTree::GetTriangleEdgeIndices(ushort idx) const {
  return &x44_polyEdges[idx * 3];
}
