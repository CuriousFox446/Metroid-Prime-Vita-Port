#ifndef _CSKINNEDMODEL
#define _CSKINNEDMODEL

#include "types.h"

#include "Kyoto/Animation/CSkinRules.hpp"
#include "Kyoto/TToken.hpp"

#include "rstl/auto_ptr.hpp"
#include "rstl/optional_object.hpp"

class CModel;
class CModelFlags;
class CCharLayoutInfo;
class CPoseAsTransforms;
class CVector3f;
class CVertexMorphEffect;

typedef void (*TDrawFunc)(const float*, const float*, const void*);

class CSkinnedModel {
public:
  enum EDataOwnership {
    kDO_Unowned,
    kDO_Owned,
  };

  CSkinnedModel(const CSkinnedModel&);
  CSkinnedModel(const TLockedToken< CModel >&, const TLockedToken< CSkinRules >&,
                const TLockedToken< CCharLayoutInfo >&, EDataOwnership);
  virtual ~CSkinnedModel();

  TLockedToken< CModel >& Model() { return x4_model; }
  const TLockedToken< CModel >& GetModel() const { return x4_model; }
  const TLockedToken< CCharLayoutInfo >& GetLayoutInfo() const { return x1c_layoutInfo; }
  void SetLayoutInfo(const TLockedToken< CCharLayoutInfo >& layout) { x1c_layoutInfo = layout; }

  void CalculateDefault();
  int GetNumPoints() const { return x10_skinRules->GetNumPoints(); }
  const CVector3f* GetPositions() const;
  void Calculate(const CPoseAsTransforms&, const rstl::optional_object< CVertexMorphEffect >&,
                 const float*, float*);
  void Draw(const CModelFlags&) const;
  void Draw(const float* positions, const float* normals, const CModelFlags& flags) const;
  void Draw(TDrawFunc func, void* data);
  void PostDrawFunc() const;

  float* AllocateNewWorkspace(float** vertOut);

  static void SetPointGeneratorFunc(void*,
                                    void (*)(void*, const CVector3f*, const CVector3f*, int));
  static void ClearPointGeneratorFunc();
#ifdef TARGET_PC
  // 0.46.0 test 78: the point generator just set reads only a few of the points it is handed, as
  // the rain's splashes do (three random vertices a splash, CRainSplashGenerator::GetNextBestPt).
  // On the PS Vita the model then skins on the side worker as one without a generator, and the
  // generator is handed every Nth vertex, skinned here (PortGenerateSparsePoints): skinning the
  // whole model on the game thread for it was 4.5 ms a frame at the Landing Site. Cleared with
  // the generator (and by setting another).
  static void PortSetPointGeneratorSparse();
#endif
#if VERSION >= VERSION_GM8P_00 && VERSION != VERSION_GM8E_02
  static void SetSkinningBuffer(void* buffer, int size);
#endif
  static void AddDummySkinnedModelRef();
  static void RemoveDummySkinnedModelRef();

  void Construct();
  void AllocateStorage();
  static void TickAllocations();
  static void* EnsureAllocation(int size);
#ifdef TARGET_PC
  // 0.46.0 test 77: `size` bytes of the skinning ring for vertices made by a caller of its own (the
  // HUD's warped widescreen models, CGuiFrame::Draw), held until the GPU has passed the draws sent
  // before the next PortScratchDrawn, as a skinned model's workspace is (AllocateStorage and
  // PostDrawFunc). Null without a ring (no skinned model alive).
  static void* PortScratch(int size);
  static void PortScratchDrawn();
#endif

  typedef void (*TPointGenFunc)(void*, const CVector3f*, const CVector3f*, int);
  static TPointGenFunc sPointGen;
  static void* sPointGenData;

  static void Draw(const TDrawFunc func, const float* positions, const float* normals, void* data) {
    func(positions, normals, data);
  }

private:
#ifdef TARGET_PC
  void PortBuildLegacy(volatile void* pipe) const;
  void PortVerify(const float* verts, size_t size) const;
  // PS Vita (0.42.0 test 18): the side job making this model's vertices (CSkinRules::
  // PortSubmitPointsAndNormals), 0 when none may be running. The FIFO processor is told to wait
  // for it before the model's draws (PortFenceSkinJob); the game thread waits itself before the
  // workspace is written again or freed (PortWaitSkinJob).
  void PortFenceSkinJob() const;
  void PortWaitSkinJob() const;
  // The sparse generator's points (PortSetPointGeneratorSparse), from the bones as Calculate left them.
  void PortGenerateSparsePoints() const;
#endif

  TLockedToken< CModel > x4_model;
  TLockedToken< CSkinRules > x10_skinRules;
  TLockedToken< CCharLayoutInfo > x1c_layoutInfo;
  mutable rstl::auto_ptr< float[] > x28_vertWorkspace;
  mutable rstl::auto_ptr< float[] > x30_normalWorkspace;
  bool x38_owned;
  bool x39_disableWorkspaces;
#ifdef TARGET_PC
  mutable uint xPortSkinJob = 0;
#endif
};

class CSkinnedModelWithAvgNormals {
  CSkinnedModel x0_skinnedModel;
  rstl::auto_ptr< float[] > x3c_avgNormals;

public:
  CSkinnedModelWithAvgNormals(const CSkinnedModel& model);
  const CSkinnedModel& GetSkinnedModel() const { return x0_skinnedModel; }
  float* GetAvgNormals() const { return x3c_avgNormals.get(); }
};

#endif // _CSKINNEDMODEL
