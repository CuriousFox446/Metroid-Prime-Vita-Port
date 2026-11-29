#ifndef _CMAPAREA
#define _CMAPAREA

#include <stdint.h>

#include "MetroidPrime/CMappableObject.hpp"

#include "Kyoto/CFactoryFnReturn.hpp"
#include "Kyoto/Graphics/CColor.hpp"
#include "Kyoto/Math/CAABox.hpp"
#include "Kyoto/Math/CVector3f.hpp"

#include "rstl/single_ptr.hpp"
#include "rstl/vector.hpp"

#ifdef TARGET_PC
#include <vector>
#endif

class IWorld;

class CMapArea {
public:
  class CMapAreaSurface {
    friend class CMapArea;
    CVector3f x0_normal;
    CVector3f xc_centroid;
    const int* x18_surfOffset;
    const int* x1c_outlineOffset;

  public:
#if UINTPTR_MAX > UINT32_MAX
    CMapAreaSurface(CInputStream& in, const void* buf);
#else
    void PostConstruct(const void* buf);
#endif
    void Draw(const CVector3f* verts, uint vertexCount, const CColor& surfColor,
              const CColor& lineColor, float lineWidth) const;

    static void SetupGXMaterial();

    CVector3f GetNormal() const { return x0_normal; }
    CVector3f GetCenterPosition() const { return xc_centroid; }
#ifdef TARGET_PC
    // Calls fn with the vertex indices of each filled triangle Draw emits.
    void PortForEachTriangle(void (*fn)(void* ctx, int a, int b, int c), void* ctx) const;
    // 0.46.0 test 80 (PS Vita): whether the map's draws send their positions in the commands
    // (GX_DIRECT) rather than as indices into an array, and the vertex descriptor for either (CGX
    // caches it: setting it again costs a compare).
    static bool PortDirectPositions();
    static void PortSetPositionsDesc(bool direct);
    // 0.46.0 test 84: the index lists Draw makes of the surface each time (its fills as triangles,
    // fillsOk false when one is of another kind and the surface is sent as it was; its outlines as
    // segments), kept by CMapArea::PortDrawSurface; Draw with them given makes none.
    struct PortLists {
      const uchar* fills;
      uint fillCount;
      bool fillsOk;
      const uchar* outlines;
      uint outlineCount;
    };
    void PortDraw(const CVector3f* verts, uint vertexCount, const CColor& surfColor, const CColor& lineColor,
                  float lineWidth, const PortLists* lists) const;
#endif
  };
  enum EVisMode { kVM_Always, kVM_MapStationOrVisit, kVM_Visit, kVM_Never };

  CMapArea(CInputStream& in, uint size);
  ~CMapArea();

  int GetNumMappableObjects() const { return x28_mappableObjCount; }
#ifdef TARGET_PC
  void PortSetDoorTypes(uint mapa);
  // 0.46.0 test 84: GetSurface(idx).Draw(verts, GetVertexCount(), ...), with the surface's index lists
  // made once for all the area's surfaces (at its first draw) where Draw made them at every draw.
  void PortDrawSurface(int idx, const CVector3f* verts, const CColor& surfColor, const CColor& lineColor,
                       float lineWidth) const;
#endif
  const CMappableObject& GetMappableObject(int idx) const { return x38_moStart[idx]; }
  int GetNumSurfaces() const { return x30_surfaceCount; }
  const CMapAreaSurface& GetSurface(int idx) const { return x40_surfaceStart[idx]; }
  const CVector3f* GetVertices() const { return x3c_vertexStart; }
  uint GetVertexCount() const { return static_cast< uint >(x2c_vertexCount); }

  void PostConstruct();
  bool GetIsVisibleToAutoMapper(bool worldVis, bool areaVis) const;
  CVector3f GetAreaCenterPoint() const;
  const CAABox& GetBoundingBox() const { return x10_box; }
  CTransform4f GetAreaPostTransform(const IWorld&, int);
  static const CVector3f& GetAreaPostTranslate(const IWorld&, int);

private:
  uint x0_magic;
  uint x4_version;
  uint x8_;
  EVisMode xc_visibilityMode;
  CAABox x10_box;
  int x28_mappableObjCount;
  int x2c_vertexCount;
  int x30_surfaceCount;
  uint x34_size;
  CMappableObject* x38_moStart;
  CVector3f* x3c_vertexStart;
  CMapAreaSurface* x40_surfaceStart;
  rstl::single_ptr< rstl::game_memory< uchar > > x44_buf;

#if UINTPTR_MAX > UINT32_MAX
  rstl::vector< CMapAreaSurface > mNativeSurfaces;
#endif
#ifdef TARGET_PC
  // PortDrawSurface's lists: every surface's fills then outlines in one buffer, and where each
  // surface's are (empty until the area's first such draw; they go with the area).
  struct SPortSpan {
    uint fillsAt;
    uint fillCount;
    uint outlinesAt;
    uint outlineCount;
    bool fillsOk;
  };
  mutable std::vector< uchar > xPort_indices;
  mutable std::vector< SPortSpan > xPort_spans;
#endif

  static int gUsedMemory;
};

const CFactoryFnReturn FMapAreaFactory(const SObjectTag& objTag, CInputStream& in,
                                 const CVParamTransfer&);

#endif // _CMAPAREA
