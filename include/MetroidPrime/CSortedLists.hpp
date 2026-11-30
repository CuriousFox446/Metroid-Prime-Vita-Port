#ifndef _CSORTEDLISTS
#define _CSORTEDLISTS

#include "types.h"

#include "MetroidPrime/CObjectList.hpp"

#include "Kyoto/Math/CAABox.hpp"

class CActor;
class CMaterialFilter;

namespace SL {
enum ESortedLists {
  kSL_MinX,
  kSL_MinY,
  kSL_MinZ,
  kSL_MaxX,
  kSL_MaxY,
  kSL_MaxZ,
};

struct SNode {
  CActor* x0_actor;
  CAABox x4_box;
  short x1c_selfIdxs[6];
  mutable short x28_next;
  bool x2a_populated;

  SNode();
  SNode(CActor* actor, const CAABox& box);
};
CHECK_SIZEOF(SNode, 0x2c);

struct SSortedList {
  short x0_ids[kMaxObjects];
  uint x800_size;

  SSortedList() : x800_size(0) {
    for (int i = 0; i < kMaxObjects; ++i) {
      x0_ids[i] = -1;
    }
  }
};
CHECK_SIZEOF(SSortedList, 0x804);

class CSortedListManager {
public:
  CSortedListManager();
  void Reset();
  bool ActorInLists(const CActor* actor) const;
  short FindInListLower(ESortedLists list, f32 value) const;
  short FindInListUpper(ESortedLists list, f32 value) const;
  void InsertInList(ESortedLists list, SNode& node);
  void RemoveFromList(ESortedLists list, short idx);
  void MoveInList(ESortedLists list, short idx);
  void Insert(CActor* actor, const CAABox& box);
  void Remove(const CActor* actor);
  void Move(const CActor* actor, const CAABox& box);
  void AddToLinkedList(const short nodeId, short& headId, short& tailId) const;
  short CalculateIntersections(ESortedLists la, ESortedLists lb, short a, short b, short c, short d,
                               ESortedLists slA, ESortedLists slB, ESortedLists slC,
                               ESortedLists slD, const CAABox& aabb) const;
  short ConstructIntersectionArray(const CAABox& aabb) const;
  void BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut, const CAABox& box,
                     const CMaterialFilter& filter, const CActor* actor) const;

  void BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut, const CActor& actor,
                     const CAABox& box) const;
  void BuildNearList(rstl::reserved_vector< TUniqueId, kMaxObjects >& nearListOut, const CVector3f& pos,
                     const CVector3f& dir, f32 mag, const CMaterialFilter& filter,
                     const CActor* actor) const;

private:
  SNode x0_nodes[kMaxObjects];
  SSortedList xb000_sortedLists[6];
#ifdef TARGET_PC
  // 0.46.0 test 91: each list's values in its order beside its ids: xPort_keys[list][i] is always
  // the value of the node at xb000_sortedLists[list].x0_ids[i] (GetPointForSL of its box), kept so
  // by InsertInList, RemoveFromList, MoveInList and Move. The binary searches (12 a near list) and
  // MoveInList compare these copies, the same floats, where each step read a node's box from the
  // 45 KB node array: on the Vita a miss of the first-level cache a step.
  float xPort_keys[6][kMaxObjects];
  // 0.46.0 test 92: beside each list's values, the same nodes' values on the axis's other end: for a
  // minimum list the node's maximum, for a maximum list its minimum (xPort_pairKeys[list][i] is
  // GetPointForSL((list + 3) % 6) of the box of the node at x0_ids[i]), kept with xPort_keys. The
  // candidates' walk (CalculateIntersections) scans one list's outside part comparing those.
  float xPort_pairKeys[6][kMaxObjects];
#endif
};
CHECK_SIZEOF(CSortedListManager, 0xe018);
} // namespace SL

#endif // _CSORTEDLISTS
