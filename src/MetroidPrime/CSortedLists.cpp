#include "MetroidPrime/CSortedLists.hpp"

#include "MetroidPrime/CActor.hpp"
#include "rstl/algorithm.hpp"

#ifdef TARGET_PC
#include <cmath>
#include <cstring>
#endif

#ifdef TARGET_PC
#include "port_profile.h"
#else
#define PORT_ZONE_SPARSE(name)
#endif

namespace SL {
static inline float GetPointForSL(ESortedLists list, const CAABox& box) {
  // Sorted-list axes follow the six consecutive minimum/maximum box coordinates.
  return reinterpret_cast< const float* >(&box)[list];
}

#ifdef TARGET_PC
// 0.46.0 test 111: CSortedListManager::PortChanges, for every manager.
static uint sPortListChanges = 0;

// 0.46.0 test 112: the change grid (CSortedListManager::PortUnchangedSince).
const float kPortCellScale = 0.25f; // cells of 4 units
const uint kPortCellMask = (1u << 12) - 1;
const int kPortMarkMaxCells = 512;
const int kPortTestMaxCells = 64;
static unsigned long long sPortChangeCount = 0;
static unsigned long long sPortAllCellsChanged = 0;
static unsigned long long sPortCellChanged[kPortCellMask + 1];

// The cells `box` covers, false for a NaN or a value too big for a cell index.
static bool PortCellRange(const CAABox& box, int (&lo)[3], int (&hi)[3]) {
  const float* const v = reinterpret_cast< const float* >(&box);
  for (int axis = 0; axis < 3; ++axis) {
    const float a = v[axis] * kPortCellScale;
    const float b = v[axis + 3] * kPortCellScale;
    if (!(a > -1.0e6f && a < 1.0e6f && b > -1.0e6f && b < 1.0e6f)) {
      return false;
    }
    const float low = a < b ? a : b;
    const float high = a < b ? b : a;
    lo[axis] = static_cast< int >(floorf(low));
    hi[axis] = static_cast< int >(floorf(high));
  }
  return true;
}

static inline uint PortCellHash(int x, int y, int z) {
  return (static_cast< uint >(x) * 73856093u ^ static_cast< uint >(y) * 19349663u ^
          static_cast< uint >(z) * 83492791u) &
         kPortCellMask;
}

static void PortMarkBox(const CAABox& box, unsigned long long change) {
  int lo[3], hi[3];
  if (!PortCellRange(box, lo, hi) ||
      (hi[0] - lo[0] + 1) * (hi[1] - lo[1] + 1) * (hi[2] - lo[2] + 1) > kPortMarkMaxCells) {
    sPortAllCellsChanged = change;
    return;
  }
  for (int x = lo[0]; x <= hi[0]; ++x) {
    for (int y = lo[1]; y <= hi[1]; ++y) {
      for (int z = lo[2]; z <= hi[2]; ++z) {
        sPortCellChanged[PortCellHash(x, y, z)] = change;
      }
    }
  }
}

unsigned long long CSortedListManager::PortChangeCount() { return sPortChangeCount; }

bool CSortedListManager::PortUnchangedSince(const CAABox& box, unsigned long long since) {
  if (sPortAllCellsChanged > since) {
    return false;
  }
  int lo[3], hi[3];
  if (!PortCellRange(box, lo, hi) ||
      (hi[0] - lo[0] + 1) * (hi[1] - lo[1] + 1) * (hi[2] - lo[2] + 1) > kPortTestMaxCells) {
    return false;
  }
  for (int x = lo[0]; x <= hi[0]; ++x) {
    for (int y = lo[1]; y <= hi[1]; ++y) {
      for (int z = lo[2]; z <= hi[2]; ++z) {
        if (sPortCellChanged[PortCellHash(x, y, z)] > since) {
          return false;
        }
      }
    }
  }
  return true;
}

static bool PortBoxHasNaN(const CAABox& box) {
  const float* const v = reinterpret_cast< const float* >(&box);
  for (int i = 0; i < 6; ++i) {
    if (v[i] != v[i]) {
      return true;
    }
  }
  return false;
}
#endif

SNode::SNode()
: x0_actor(nullptr), x4_box(CAABox::Identity()), x28_next(-1), x2a_populated(false) {}

SNode::SNode(CActor* actor, const CAABox& box)
: x0_actor(actor), x4_box(box), x28_next(-1), x2a_populated(true) {
  for (int i = 0; i < 6; ++i) {
    x1c_selfIdxs[i] = -1;
  }
}

CSortedListManager::CSortedListManager() { Reset(); }

void CSortedListManager::Reset() {
  SNode node;

  for (uint i = 0; i < kMaxObjects; ++i) {
    x0_nodes[i] = node;
  }

  const SSortedList sorted;
  for (int i = 0; i < 6; ++i) {
    xb000_sortedLists[i] = sorted;
  }
#ifdef TARGET_PC
  xPort_nanNodes = 0;
  ++sPortListChanges;
  sPortAllCellsChanged = ++sPortChangeCount;
#endif
}

#ifdef TARGET_PC
uint CSortedListManager::PortChanges() { return sPortListChanges; }
#endif

bool CSortedListManager::ActorInLists(const CActor* actor) const {
  bool ret = false;
  if (actor != nullptr && x0_nodes[actor->GetUniqueId().Value()].x2a_populated) {
    ret = true;
  }

  return ret;
}

short CSortedListManager::FindInListLower(ESortedLists list, f32 value) const {
#ifdef TARGET_PC
  // 0.46.0 test 92: the same steps as retail's below (the same middles, the same first and count
  // after each), the step's outcome selected instead of branched on. Half these comparisons go
  // each way, so the branch was guessed wrong every other step: test 91's probe had a query's 12
  // searches at some 6 us of its 12, on the copies of the values already (xPort_keys).
  const float* const keys = xPort_keys[list];
  int count = xb000_sortedLists[list].x800_size;
  int first = 0;
  while (count > 0) {
    const int half = count / 2;
    const int middle = first + half;
    const bool below = keys[middle] < value;
    first = below ? middle + 1 : first;
    count = below ? count - half - 1 : half;
  }
  return first;
#else
  const SSortedList& sorted = xb000_sortedLists[list];
  int count = sorted.x800_size;
  int half;
  int first = 0;
  while (count > 0) {
    half = count / 2;
    const int middle = first + half;
    if (GetPointForSL(list, x0_nodes[sorted.x0_ids[middle]].x4_box) < value) {
      first = middle + 1;
      count = count - half - 1;
    } else {
      count = half;
    }
  }
  return first;
#endif
}

short CSortedListManager::FindInListUpper(ESortedLists list, f32 value) const {
#ifdef TARGET_PC
  // 0.46.0 test 92: as FindInListLower, retail's steps with their outcome selected.
  const float* const keys = xPort_keys[list];
  int count = xb000_sortedLists[list].x800_size;
  int first = 0;
  while (count > 0) {
    const int half = count / 2;
    const int middle = first + half;
    const bool above = value < keys[middle];
    first = above ? first : middle + 1;
    count = above ? half : count - half - 1;
  }
  return first;
#else
  const SSortedList& sorted = xb000_sortedLists[list];
  int count = sorted.x800_size;
  int half;
  int first = 0;
  while (count > 0) {
    half = count / 2;
    const int middle = first + half;
    if (value < GetPointForSL(list, x0_nodes[sorted.x0_ids[middle]].x4_box)) {
      count = half;
    } else {
      first = middle + 1;
      count = count - half - 1;
    }
  }
  return first;
#endif
}

void CSortedListManager::InsertInList(ESortedLists list, SNode& node) {
  SSortedList& sorted = xb000_sortedLists[list];
  const float value = GetPointForSL(list, node.x4_box);
  int count = sorted.x800_size;
  int half;
  int first = 0;
  while (count > 0) {
    half = count / 2;
    const int middle = first + half;
#ifdef TARGET_PC
    if (xPort_keys[list][middle] < value) {
#else
    if (GetPointForSL(list, x0_nodes[sorted.x0_ids[middle]].x4_box) < value) {
#endif
      first = middle + 1;
      count = count - half - 1;
    } else {
      count = half;
    }
  }

  for (int i = sorted.x800_size; i > first; --i) {
    x0_nodes[sorted.x0_ids[i - 1]].x1c_selfIdxs[list] = i;
    sorted.x0_ids[i] = sorted.x0_ids[i - 1];
#ifdef TARGET_PC
    xPort_keys[list][i] = xPort_keys[list][i - 1];
    xPort_pairKeys[list][i] = xPort_pairKeys[list][i - 1];
#endif
  }
  sorted.x0_ids[first] = node.x0_actor->GetUniqueId().Value();
#ifdef TARGET_PC
  xPort_keys[list][first] = value;
  xPort_pairKeys[list][first] = GetPointForSL(static_cast< ESortedLists >((list + 3) % 6), node.x4_box);
#endif
  ++sorted.x800_size;
  node.x1c_selfIdxs[list] = first;
}

void CSortedListManager::RemoveFromList(ESortedLists list, short idx) {
  SSortedList& sorted = xb000_sortedLists[list];
  for (int i = idx; i < static_cast< int >(sorted.x800_size) - 1; ++i) {
    x0_nodes[sorted.x0_ids[i + 1]].x1c_selfIdxs[list] = i;
    sorted.x0_ids[i] = sorted.x0_ids[i + 1];
#ifdef TARGET_PC
    xPort_keys[list][i] = xPort_keys[list][i + 1];
    xPort_pairKeys[list][i] = xPort_pairKeys[list][i + 1];
#endif
  }
  --sorted.x800_size;
}

void CSortedListManager::MoveInList(ESortedLists list, const short index) {
  SSortedList& sorted = xb000_sortedLists[list];
  short idx = index;
#ifdef TARGET_PC
  float* const keys = xPort_keys[list];
  float* const pairKeys = xPort_pairKeys[list];
#endif
  while (true) {
#ifdef TARGET_PC
    if (idx > 0 && keys[idx - 1] > keys[idx]) {
#else
    if (idx > 0 && GetPointForSL(list, x0_nodes[sorted.x0_ids[idx - 1]].x4_box) >
                       GetPointForSL(list, x0_nodes[sorted.x0_ids[idx]].x4_box)) {
#endif
      x0_nodes[sorted.x0_ids[idx - 1]].x1c_selfIdxs[list] = idx;
      x0_nodes[sorted.x0_ids[idx]].x1c_selfIdxs[list] = idx - 1;
      rstl::swap(sorted.x0_ids[idx - 1], sorted.x0_ids[idx]);
#ifdef TARGET_PC
      rstl::swap(keys[idx - 1], keys[idx]);
      rstl::swap(pairKeys[idx - 1], pairKeys[idx]);
#endif
      --idx;
    } else {
      if (idx >= static_cast< int >(sorted.x800_size) - 1) {
        return;
      }
#ifdef TARGET_PC
      if (!(keys[idx + 1] < keys[idx])) {
#else
      if (!(GetPointForSL(list, x0_nodes[sorted.x0_ids[idx + 1]].x4_box) <
            GetPointForSL(list, x0_nodes[sorted.x0_ids[idx]].x4_box))) {
#endif
        return;
      }
      x0_nodes[sorted.x0_ids[idx + 1]].x1c_selfIdxs[list] = idx;
      x0_nodes[sorted.x0_ids[idx]].x1c_selfIdxs[list] = idx + 1;
      rstl::swap(sorted.x0_ids[idx + 1], sorted.x0_ids[idx]);
#ifdef TARGET_PC
      rstl::swap(keys[idx + 1], keys[idx]);
      rstl::swap(pairKeys[idx + 1], pairKeys[idx]);
#endif
      ++idx;
    }
  }
}

void CSortedListManager::Insert(CActor* actor, const CAABox& box) {
  if (x0_nodes[actor->GetUniqueId().Value()].x2a_populated) {
    Move(actor, box);
    return;
  }
  SNode node(actor, box);
#ifdef TARGET_PC
  xPort_nanNodes += PortBoxHasNaN(box) ? 1 : 0;
  ++sPortListChanges;
  PortMarkBox(box, ++sPortChangeCount);
#endif

  InsertInList(kSL_MinX, node);
  InsertInList(kSL_MaxX, node);
  InsertInList(kSL_MinY, node);
  InsertInList(kSL_MaxY, node);
  InsertInList(kSL_MinZ, node);
  InsertInList(kSL_MaxZ, node);
  x0_nodes[actor->GetUniqueId().Value()] = node;
}

void CSortedListManager::Remove(const CActor* actor) {
  if (actor == nullptr) {
    return;
  }

  SNode& node = x0_nodes[actor->GetUniqueId().Value()];
  if (node.x2a_populated) {
#ifdef TARGET_PC
    xPort_nanNodes -= PortBoxHasNaN(node.x4_box) ? 1 : 0;
    ++sPortListChanges;
    PortMarkBox(node.x4_box, ++sPortChangeCount);
#endif
    RemoveFromList(kSL_MinX, node.x1c_selfIdxs[kSL_MinX]);
    RemoveFromList(kSL_MaxX, node.x1c_selfIdxs[kSL_MaxX]);
    RemoveFromList(kSL_MinY, node.x1c_selfIdxs[kSL_MinY]);
    RemoveFromList(kSL_MaxY, node.x1c_selfIdxs[kSL_MaxY]);
    RemoveFromList(kSL_MinZ, node.x1c_selfIdxs[kSL_MinZ]);
    RemoveFromList(kSL_MaxZ, node.x1c_selfIdxs[kSL_MaxZ]);
    node.x2a_populated = false;
  }
}

void CSortedListManager::Move(const CActor* actor, const CAABox& box) {
  SNode& node = x0_nodes[actor->GetUniqueId().Value()];
#ifdef TARGET_PC
  if (node.x2a_populated) {
    xPort_nanNodes += (PortBoxHasNaN(box) ? 1 : 0) - (PortBoxHasNaN(node.x4_box) ? 1 : 0);
  }
  ++sPortListChanges;
  // 0.46.0 test 112: a move to another box marks the cells of both (the same box changes no near
  // list: actors re-sent unmoved, or turned in place).
  if (std::memcmp(&box, &node.x4_box, sizeof(CAABox)) != 0) {
    const unsigned long long change = ++sPortChangeCount;
    PortMarkBox(node.x4_box, change);
    PortMarkBox(box, change);
  }
#endif
  node.x4_box = box;
#ifdef TARGET_PC
  // The node's values where it stands in each list, before MoveInList compares them, and those of
  // its axis's other end beside them (xPort_pairKeys).
  for (int list = 0; list < 6; ++list) {
    const int at = node.x1c_selfIdxs[list];
    if (at >= 0 && at < static_cast< int >(xb000_sortedLists[list].x800_size)) {
      xPort_keys[list][at] = GetPointForSL(static_cast< ESortedLists >(list), box);
      xPort_pairKeys[list][at] = GetPointForSL(static_cast< ESortedLists >((list + 3) % 6), box);
    }
  }
#endif
  MoveInList(kSL_MinX, node.x1c_selfIdxs[kSL_MinX]);
  MoveInList(kSL_MaxX, node.x1c_selfIdxs[kSL_MaxX]);
  MoveInList(kSL_MinY, node.x1c_selfIdxs[kSL_MinY]);
  MoveInList(kSL_MaxY, node.x1c_selfIdxs[kSL_MaxY]);
  MoveInList(kSL_MinZ, node.x1c_selfIdxs[kSL_MinZ]);
  MoveInList(kSL_MaxZ, node.x1c_selfIdxs[kSL_MaxZ]);
}

void CSortedListManager::AddToLinkedList(const short nodeId, short& headId, short& tailId) const {
  if (headId == -1) {
    x0_nodes[nodeId].x28_next = headId;
    tailId = nodeId;
    headId = nodeId;
    return;
  }
  if (x0_nodes[nodeId].x28_next != -1) {
    return;
  }
  if (nodeId == tailId) {
    return;
  }
  x0_nodes[nodeId].x28_next = headId;
  headId = nodeId;
}

short CSortedListManager::CalculateIntersections(const ESortedLists la, const ESortedLists lb,
                                                 const short a, const short b, const short c,
                                                 const short d, const ESortedLists slA,
                                                 const ESortedLists slB, const ESortedLists slC,
                                                 const ESortedLists slD, const CAABox& aabb) const {
  // 0.46.0 test 91: the walk of a query's candidates, beside its whole (ConstructIntersectionArray).
  PORT_ZONE_SPARSE("sorted lists: a query's candidates walked (CalculateIntersections)");
  short headId = -1;
  short tailId = -1;
  for (short i = a; i < b; ++i) {
    AddToLinkedList(xb000_sortedLists[la].x0_ids[i], headId, tailId);
  }
  for (short i = c; i < d; ++i) {
    AddToLinkedList(xb000_sortedLists[lb].x0_ids[i], headId, tailId);
  }

#ifdef TARGET_PC
  // 0.46.0 test 92: the outside part's scan compares the nodes' other-end values from the copies
  // beside the scanned list (xPort_pairKeys: la's are the nodes' lb values, lb's their la values),
  // where it read each node's box from the node array. la and lb are always an axis's minimum and
  // maximum lists (ConstructIntersectionArray); otherwise the boxes, as retail.
  const bool paired = lb == (la + 3) % 6;
#endif
  if (a < static_cast< int >(xb000_sortedLists[lb].x800_size) - d) {
#ifdef TARGET_PC
    if (paired) {
      const float bound = GetPointForSL(lb, aabb);
      const float* const others = xPort_pairKeys[la];
      for (short i = 0; i < a; ++i) {
        if (others[i] > bound) {
          AddToLinkedList(xb000_sortedLists[la].x0_ids[i], headId, tailId);
        }
      }
    } else
#endif
    for (short i = 0; i < a; ++i) {
      const short id = xb000_sortedLists[la].x0_ids[i];
      if (GetPointForSL(lb, x0_nodes[id].x4_box) > GetPointForSL(lb, aabb)) {
        AddToLinkedList(id, headId, tailId);
      }
    }
  } else {
#ifdef TARGET_PC
    if (paired) {
      const float bound = GetPointForSL(la, aabb);
      const float* const others = xPort_pairKeys[lb];
      const int size = static_cast< int >(xb000_sortedLists[lb].x800_size);
      for (short i = d; i < size; ++i) {
        if (others[i] < bound) {
          AddToLinkedList(xb000_sortedLists[lb].x0_ids[i], headId, tailId);
        }
      }
    } else
#endif
    for (short i = d; i < static_cast< int >(xb000_sortedLists[lb].x800_size); ++i) {
      const short id = xb000_sortedLists[lb].x0_ids[i];
      if (GetPointForSL(la, x0_nodes[id].x4_box) < GetPointForSL(la, aabb)) {
        AddToLinkedList(id, headId, tailId);
      }
    }
  }

  for (short* id = &headId; *id != -1;) {
    const SNode& node = x0_nodes[*id];
    if (GetPointForSL(slA, node.x4_box) > GetPointForSL(slB, aabb) ||
        GetPointForSL(slB, node.x4_box) < GetPointForSL(slA, aabb) ||
        GetPointForSL(slC, node.x4_box) > GetPointForSL(slD, aabb) ||
        GetPointForSL(slD, node.x4_box) < GetPointForSL(slC, aabb)) {
      *id = node.x28_next;
      node.x28_next = -1;
      continue;
    }
    id = &node.x28_next;
  }
  return headId;
}

short CSortedListManager::ConstructIntersectionArray(const CAABox& aabb) const {
  // 0.46.0 test 91: a query whole: its 12 binary searches are this less the candidates' walk.
  PORT_ZONE_SPARSE("sorted lists: a query (ConstructIntersectionArray)");
  const short minXa = FindInListLower(kSL_MinX, aabb.GetMinPoint().GetX());
  const short maxXa = FindInListUpper(kSL_MinX, aabb.GetMaxPoint().GetX());
  const short minXb = FindInListLower(kSL_MaxX, aabb.GetMinPoint().GetX());
  const short maxXb = FindInListUpper(kSL_MaxX, aabb.GetMaxPoint().GetX());
  const short xOutside =
      rstl::min_val< short >(minXa, xb000_sortedLists[kSL_MaxX].x800_size - maxXb);

  const short minYa = FindInListLower(kSL_MinY, aabb.GetMinPoint().GetY());
  const short maxYa = FindInListUpper(kSL_MinY, aabb.GetMaxPoint().GetY());
  const short minYb = FindInListLower(kSL_MaxY, aabb.GetMinPoint().GetY());
  const short maxYb = FindInListUpper(kSL_MaxY, aabb.GetMaxPoint().GetY());
  const short yOutside =
      rstl::min_val< short >(minYa, xb000_sortedLists[kSL_MaxY].x800_size - maxYb);

  const short minZa = FindInListLower(kSL_MinZ, aabb.GetMinPoint().GetZ());
  const short maxZa = FindInListUpper(kSL_MinZ, aabb.GetMaxPoint().GetZ());
  const short minZb = FindInListLower(kSL_MaxZ, aabb.GetMinPoint().GetZ());
  const short maxZb = FindInListUpper(kSL_MaxZ, aabb.GetMaxPoint().GetZ());
  const short zOutside =
      rstl::min_val< short >(minZa, xb000_sortedLists[kSL_MaxZ].x800_size - maxZb);

  const int xCount = xOutside + (maxXb + (maxXa - minXa) - minXb) / 2;
  const int yCount = yOutside + (maxYb + (maxYa - minYa) - minYb) / 2;
  const int zCount = zOutside + (maxZb + (maxZa - minZa) - minZb) / 2;

  if (xCount < yCount && xCount < zCount) {
    return CalculateIntersections(kSL_MinX, kSL_MaxX, minXa, maxXa, minXb, maxXb, kSL_MinY,
                                  kSL_MaxY, kSL_MinZ, kSL_MaxZ, aabb);
  } else if (yCount < zCount) {
    return CalculateIntersections(kSL_MinY, kSL_MaxY, minYa, maxYa, minYb, maxYb, kSL_MinX,
                                  kSL_MaxX, kSL_MinZ, kSL_MaxZ, aabb);
  } else {
    return CalculateIntersections(kSL_MinZ, kSL_MaxZ, minZa, maxZa, minZb, maxZb, kSL_MinX,
                                  kSL_MaxX, kSL_MinY, kSL_MaxY, aabb);
  }
}

void CSortedListManager::BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut,
                                       const CAABox& box, const CMaterialFilter& filter,
                                       const CActor* actor) const {
  short id = ConstructIntersectionArray(box);
  while (id != -1) {
    const SNode& node = x0_nodes[id];
    CActor* candidate = node.x0_actor;
    if (actor != candidate && filter.Passes(candidate->GetMaterialList())) {
      nearListOut.push_back(candidate->GetUniqueId());
    }
    id = node.x28_next;
    node.x28_next = -1;
  }
}

// TODO: check how material and filters are retrieve
static inline void GetActorMaterialData(const CActor& actor, const CMaterialFilter*& filter,
                                        const CMaterialList*& materials) {
  filter = &actor.GetMaterialFilter();
  materials = &actor.GetMaterialList();
}

void CSortedListManager::BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut,
                                       const CActor& actor, const CAABox& box) const {
  const CMaterialList* materials;
  const CMaterialFilter* filter;
  GetActorMaterialData(actor, filter, materials);

  for (short id = ConstructIntersectionArray(box); id != -1;) {
    const SNode& node = x0_nodes[id];
    const CActor* const candidate = node.x0_actor;
    if (&actor != candidate && filter->Passes(candidate->GetMaterialList()) &&
        candidate->GetMaterialFilter().Passes(*materials)) {
      nearListOut.push_back(candidate->GetUniqueId());
    }
    id = node.x28_next;
    node.x28_next = -1;
  }
}

void CSortedListManager::BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut,
                                       const CVector3f& pos, const CVector3f& dir, const f32 mag,
                                       const CMaterialFilter& filter, const CActor* actor) const {
  const float length = mag ? mag : 8000.f;
  const CVector3f ray = dir * length;
  const CVector3f end = pos + ray;
  const CAABox box(rstl::min_val(pos.GetX(), end.GetX()), rstl::min_val(pos.GetY(), end.GetY()),
                   rstl::min_val(pos.GetZ(), end.GetZ()), rstl::max_val(pos.GetX(), end.GetX()),
                   rstl::max_val(pos.GetY(), end.GetY()), rstl::max_val(pos.GetZ(), end.GetZ()));
  BuildNearList(nearListOut, box, filter, actor);
}

} // namespace SL
