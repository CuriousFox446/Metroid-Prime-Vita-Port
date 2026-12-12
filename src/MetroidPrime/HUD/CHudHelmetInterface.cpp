#include "MetroidPrime/HUD/CHudHelmetInterface.hpp"

#include "GuiSys/CGuiCamera.hpp"
#include "GuiSys/CGuiFrame.hpp"
#include "MetroidPrime/Player/CGameState.hpp"
#include "MetroidPrime/Tweaks/CTweakGuiColors.hpp"
#include "rstl/string.hpp"

#ifdef TARGET_PC
#include "port_corruption_hud.h"

#include <stdio.h>

// The battery is read this often, in seconds.
static const float skPortBatteryPeriod = 5.f;

// Round 11 (test 133): Corruption's helmet light colours for the scan and X-ray visors (TweakGuiColors: the
// second colour of the pair 0x802e8678 picks for the HUD state). Combat's, (61, 154, 190), is the mod's own.
static const CColor skPortLightScan(uchar(70), uchar(81), uchar(84), uchar(255));
static const CColor skPortLightXRay(uchar(157), uchar(228), uchar(255), uchar(255));
static const char* const skPortLightNames[3] = {"co_glass", "co_lighthole", "co_lightholebottom"};
#endif

static const char skPivotWidgetName[] = "BaseWidget_Pivot";
static const char skHelmetWidgetName[] = "BaseWidget_Helmet";
static const char skGlowWidgetName[] = "BaseWidget_Glow";
static const char skHelmetLightWidgetName[] = "BaseWidget_HelmetLight";

CHudHelmetInterface::CHudHelmetInterface(CGuiFrame& frame)
: x0_hudLagRotation(CMatrix3f::Identity())
, x24_pivotPosition(CVector3f::Zero())
, x30_hudLagPosition(CVector3f::Zero())
, x3c_24_helmetVisibleDebug(true)
, x3c_25_helmetVisibleGame(true)
, x3c_26_glowVisibleDebug(true)
, x3c_27_glowVisibleGame(true)
, x3c_28_hudLagDirty(false) {
  x40_camera = frame.GetFrameCamera();
  x44_BaseWidget_Pivot = frame.FindWidget(rstl::string_l(skPivotWidgetName));
  x48_BaseWidget_Helmet = frame.FindWidget(rstl::string_l(skHelmetWidgetName));
  x4c_BaseWidget_Glow = frame.FindWidget(rstl::string_l(skGlowWidgetName));
  x50_BaseWidget_HelmetLight = frame.FindWidget(rstl::string_l(skHelmetLightWidgetName));
  x24_pivotPosition = x44_BaseWidget_Pivot->GetIdleXform().GetTranslation();
  x50_BaseWidget_HelmetLight->SetColor(gpTweakGuiColors->GetHelmetLightColor());
#ifdef TARGET_PC
  // The battery lights when all four are there.
  bool battery = true;
  for (int i = 0; i < 4; ++i) {
    char name[16];
    sprintf(name, "co_battery%d", i + 1);
    x54_port_battery[i] = frame.FindWidget(rstl::string_l(name));
    battery = battery && x54_port_battery[i] != nullptr;
  }
  if (!battery) {
    for (int i = 0; i < 4; ++i) {
      x54_port_battery[i] = nullptr;
    }
  }
  x64_port_batteryColor = battery ? x54_port_battery[0]->GetColor() : CColor::White();
  x68_port_batteryTimer = skPortBatteryPeriod;
  x6c_port_batteryLevel = battery ? PortCorruptionHud::BatteryLevel() : 4;
  for (int i = 0; i < 3; ++i) {
    x70_port_light[i] = frame.FindWidget(rstl::string_l(skPortLightNames[i]));
    x7c_port_lightColor[i] = x70_port_light[i] != nullptr ? x70_port_light[i]->GetColor() : CColor::White();
  }
  for (int i = 0; i < 4; ++i) {
    x88_port_batteryOwn[i] = battery ? x54_port_battery[i]->GetColor() : CColor::White();
  }
  x98_port_lightState = 0;
  // Below 4:3 the shell and its glass would slide by their own heights and come apart.
  frame.SetSpreadSlideTree(x48_BaseWidget_Helmet);
  frame.SetSpreadSlideTree(x4c_BaseWidget_Glow);
#endif
}

void CHudHelmetInterface::SetIsVisibleDebug(const bool helmet, const bool glow) {
  x3c_24_helmetVisibleDebug = helmet;
  x3c_26_glowVisibleDebug = glow;
  UpdateVisibility();
}

void CHudHelmetInterface::UpdateHelmetAlpha() {
  x44_BaseWidget_Pivot->SetColor(
      CColor::White().WithAlphaOf(gpGameState->GameOptions().GetHelmetAlpha()));
}

void CHudHelmetInterface::UpdateVisibility() {
  const bool helmet = x3c_24_helmetVisibleDebug && x3c_25_helmetVisibleGame;
  const bool glow = x3c_26_glowVisibleDebug && x3c_27_glowVisibleGame;
  x48_BaseWidget_Helmet->SetVisibility(helmet, kTM_Children);
  x4c_BaseWidget_Glow->SetVisibility(glow, kTM_Children);
#ifdef TARGET_PC
  PortShowBattery();
#endif
}

#ifdef TARGET_PC
// Corruption's battery gauge: max(level, 1) lights lit from the left, the first yellow at level 1 and
// red at 0 (its own colour above). After the glow's visibility, which shows all four.
void CHudHelmetInterface::PortShowBattery() {
  if (x54_port_battery[0] == nullptr) {
    return;
  }
  const bool glow = x3c_26_glowVisibleDebug && x3c_27_glowVisibleGame;
  const int lit = x6c_port_batteryLevel > 1 ? x6c_port_batteryLevel : 1;
  for (int i = 0; i < 4; ++i) {
    x54_port_battery[i]->SetIsVisible(glow && i < lit);
  }
  x54_port_battery[0]->SetColor(x6c_port_batteryLevel == 1   ? CColor(1.f, 1.f, 0.f, 1.f)
                                : x6c_port_batteryLevel == 0 ? CColor(1.f, 0.f, 0.f, 1.f)
                                                             : x64_port_batteryColor);
}

// Round 11: Corruption's helmet lights in the HUD state's colour (801bb174 sets model_glass,
// model_lighthole(bottom) and model_battery1-4 to it when the state changes). Each keeps its own alpha; the
// battery's yellow and red still win over it.
void CHudHelmetInterface::PortSetLightState(int state) {
  if (state < 0 || state == x98_port_lightState) {
    return;
  }
  x98_port_lightState = state;
  const CColor* const shown = state == 1 ? &skPortLightScan : state == 2 ? &skPortLightXRay : nullptr;
  for (int i = 0; i < 3; ++i) {
    if (x70_port_light[i] != nullptr) {
      const CColor& own = x7c_port_lightColor[i];
      x70_port_light[i]->SetColor(shown != nullptr ? shown->WithAlphaOf(own.GetAlpha()) : own);
    }
  }
  if (x54_port_battery[0] != nullptr) {
    for (int i = 0; i < 4; ++i) {
      const CColor& own = x88_port_batteryOwn[i];
      x54_port_battery[i]->SetColor(shown != nullptr ? shown->WithAlphaOf(own.GetAlpha()) : own);
    }
    x64_port_batteryColor = x54_port_battery[0]->GetColor();
    PortShowBattery();
  }
}
#endif

void CHudHelmetInterface::UpdateCameraDebugSettings(float fov, float y, float z) {
  CGuiCamera::UCameraParms parms = x40_camera->GetParms();
  parms.perspective.fov = fov;
  x40_camera->SetParms(parms);
  x40_camera->SetIdleXform(
      CTransform4f(x40_camera->GetIdleXform().BuildMatrix3f(), CVector3f(0.f, y, z)));
}

void CHudHelmetInterface::AddHelmetLightValue(float value) {
  const CColor light(value, value, value, value);
  x50_BaseWidget_HelmetLight->SetColor(CColor::Add(gpTweakGuiColors->GetHelmetLightColor(), light));
}

void CHudHelmetInterface::SetHudLagRotation(const CMatrix3f& rotation) {
  x0_hudLagRotation = rotation;
  x3c_28_hudLagDirty = true;
}

void CHudHelmetInterface::SetHudLagOffset(const CVector3f& offset) {
  x30_hudLagPosition = offset;
  x3c_28_hudLagDirty = true;
}

void CHudHelmetInterface::Update(float dt) {
#ifdef TARGET_PC
  if (x54_port_battery[0] != nullptr) {
    x68_port_batteryTimer -= dt;
    if (x68_port_batteryTimer <= 0.f) {
      x68_port_batteryTimer = skPortBatteryPeriod;
      const int level = PortCorruptionHud::BatteryLevel();
      if (level != x6c_port_batteryLevel) {
        x6c_port_batteryLevel = level;
        PortShowBattery();
      }
    }
  }
#endif
  if (x3c_28_hudLagDirty) {
    x3c_28_hudLagDirty = false;
    x44_BaseWidget_Pivot->SetIdleXform(
        CTransform4f(x0_hudLagRotation, x24_pivotPosition + x30_hudLagPosition));
#ifdef TARGET_PC
    // The helmet lags by moving its pivot, not the camera: the spread warp follows the move,
    // taken into the camera's view space.
    const CTransform4f view = x40_camera->GetWorldTransform();
    const CTransform4f move =
        CTransform4f(x0_hudLagRotation, x24_pivotPosition + x30_hudLagPosition) *
        CTransform4f::Translate(-x24_pivotPosition);
    x40_camera->SetSpreadLag(view.GetQuickInverse() * move * view);
#endif
  }
}
