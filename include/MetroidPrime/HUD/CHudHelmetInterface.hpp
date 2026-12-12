#ifndef _CHUDHELMETINTERFACE
#define _CHUDHELMETINTERFACE

#include "Kyoto/Math/CMatrix3f.hpp"
#ifdef TARGET_PC
#include "Kyoto/Graphics/CColor.hpp"
#endif
#include "types.h"

class CGuiFrame;
class CGuiWidget;
class CGuiModel;
class CGuiTextPane;
class CGuiCamera;
class CAuiEnergyBarT01;
class CAuiMeter;
class CStateManager;

class CHudHelmetInterface {
public:
  explicit CHudHelmetInterface(CGuiFrame& frame);
  void Update(float dt);
  void SetHudLagOffset(const CVector3f& offset);
  void SetHudLagRotation(const CMatrix3f& rotation);
  void AddHelmetLightValue(float value);
  void UpdateCameraDebugSettings(float fov, float y, float z);
  void UpdateHelmetAlpha();
  void SetIsVisibleDebug(const bool helmet, const bool glow);
#ifdef TARGET_PC
  // Round 11 (test 133): Corruption's helmet lights take the HUD's colour, as Corruption's do: 0 their own
  // (combat's; also thermal's, which Corruption lacks), 1 the scan visor's, 2 the X-ray visor's; -1 leaves
  // them as they are.
  void PortSetLightState(int state);
#endif

private:
  void UpdateVisibility();

  CMatrix3f x0_hudLagRotation;
  CVector3f x24_pivotPosition;
  CVector3f x30_hudLagPosition;
  bool x3c_24_helmetVisibleDebug : 1;
  bool x3c_25_helmetVisibleGame : 1;
  bool x3c_26_glowVisibleDebug : 1;
  bool x3c_27_glowVisibleGame : 1;
  bool x3c_28_hudLagDirty : 1;
  CGuiCamera* x40_camera;
  CGuiWidget* x44_BaseWidget_Pivot;
  CGuiWidget* x48_BaseWidget_Helmet;
  CGuiWidget* x4c_BaseWidget_Glow;
  CGuiWidget* x50_BaseWidget_HelmetLight;
#ifdef TARGET_PC
  // Port (the corruption-hud mod, round 6): Corruption's four battery lights, co_battery1-4 from the
  // left, showing the battery as Corruption's show the Wii Remote's (PortShowBattery); null in other
  // helmets.
  void PortShowBattery();
  CGuiWidget* x54_port_battery[4];
  CColor x64_port_batteryColor; // co_battery1's own colour
  float x68_port_batteryTimer;  // seconds to the next reading
  int x6c_port_batteryLevel;    // PortCorruptionHud::BatteryLevel's 0-4
  // Round 11: the glass and its two rows of light (co_glass, co_lighthole, co_lightholebottom; null where the
  // helmet lacks one) and their own colours, the battery lights' own colours, and the light state last set.
  CGuiWidget* x70_port_light[3];
  CColor x7c_port_lightColor[3];
  CColor x88_port_batteryOwn[4];
  int x98_port_lightState;
#endif
};
CHECK_SIZEOF(CHudHelmetInterface, 0x54)

#endif // _CHUDHELMETINTERFACE
