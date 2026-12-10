#include "port_corruption_hud.h"

#include "GuiSys/CGuiFrame.hpp"
#include "GuiSys/CGuiWidget.hpp"
#include "Kyoto/CResFactory.hpp"
#include "Kyoto/Graphics/CColor.hpp"
#include "Kyoto/Graphics/CGraphics.hpp"
#include "Kyoto/Math/CRelAngle.hpp"
#include "Kyoto/Math/CTransform4f.hpp"
#include "Kyoto/Math/CVector3f.hpp"
#include "MetroidPrime/CActor.hpp"
#include "MetroidPrime/CControlMapper.hpp"
#include "MetroidPrime/CStateManager.hpp"
#include "MetroidPrime/Factories/CScannableObjectInfo.hpp"
#include "MetroidPrime/Player/CPlayer.hpp"
#include "MetroidPrime/Player/CPlayerState.hpp"
#include "MetroidPrime/TCastTo.hpp"

#include <math.h>
#include <cstdio>

#if defined(__vita__)
#include <psp2/power.h>
#else
#include <SDL3/SDL_power.h>
#endif

namespace PortCorruptionHud {
namespace {

// The lock-on brackets' swing in, in degrees. Corruption takes it from TweakTargeting (+416), whose value
// the disc doesn't store (Standard.ntwk keeps 13 of its values, not this one); the frame rests them 54
// degrees out. The user's Corruption screenshot (test 127's 36 closed them on the middle: "not supposed to
// appear in the center, supposed to appear on the sides") shows them 11 in: their inner edges at x 80 and
// 880 of 960.
const float kLockSwing = 11.f;
const float kLockRate = 5.f;      // the blends' speed (a fifth of a second), eased
// Their groups' colours (test 129): Corruption's lock-on blue while lock-on is held, red on a lock (the
// user: "appear regardless when you press the lock on button, if there's something to lock onto and turns
// red when it does lock onto something").
const CColor kLockHeld(0.538f, 0.84f, 1.f, 0.627f);
const CColor kLockLocked(0.663f, 0.165f, 0.f, 0.788f);
const float kXRayLockRate = 6.f;  // Corruption's X-ray lock blend: +-6 a second
const float kXRayFadeRate = 1.f;  // Corruption's X-ray fade-in: +1 a second
const float kXRayBracket = 9.f;   // the X-ray brackets' and stripes' swing, degrees
const float kXRayStripe = 4.5f;
const float kScanSwing = 13.5f;   // the scan brackets' swing, degrees (0x8067fa54, 0x8067fa5c)
const float kScanTime = 0.5f;     // closing in takes half of it, opening it all (TweakGui's time isn't stored)
const float kDamageFade = 1.f;    // a lit damage arc fades over a second
const float kDegrees = 3.14159265f / 180.f;
// Round 6: the scan frame's four corner pieces as Corruption's code turns them (0x800d218c): about their own
// depth axes by these angles times the corners' blend, in Corruption's list order (0x80577b40).
const int kCornerCount = 4;
const char* const kCornerNames[kCornerCount] = {"model_scanframerighttop", "model_scanframeleftbottom",
                                                "model_scanframerightbottom", "model_scanframelefttop"};
const float kCornerTurn[kCornerCount] = {-60.f, -60.f, 60.f, 60.f};

struct Part {
  CGuiWidget* w;
  CTransform4f rest;
  CColor color;
  Part() : w(nullptr), rest(CTransform4f::Identity()), color(CColor::White()) {}
};

// The category icons in the bottom corners (co_scanicon_l/r_*): the scan's logbook category once it is
// scanned, the question mark before.
enum { kIconGeneric, kIconLore, kIconCreature, kIconResearch, kIconUnknown, kIconCount };
const char* const kIconNames[kIconCount] = {"generic", "lore", "creature", "research", "unknown"};

struct State {
  CGuiFrame* frame;
  Part lockL, lockR;
  Part damage[3];
  Part scanL, scanR, scanFrame;
  Part corner[kCornerCount];
  Part icon[2][kIconCount];
  Part xBracketL, xBracketR, xStripeL, xStripeR;
  Part xBracketModelL, xBracketModelR, xStripeModelL, xStripeModelR;
  Part scopeFrame, scopeRing, bigRing, xFrame, xFrameTop;
  float lock;
  float red;
  float hit[3];
  float scanA;   // the brackets' blend (Corruption's x164)
  float scanB;   // the corners' (x168)
  int iconShown;
  float xrayA, xrayV;
  State()
  : frame(nullptr)
  , lock(0.f)
  , red(0.f)
  , scanA(0.f)
  , scanB(0.f)
  , iconShown(-1)
  , xrayA(0.f)
  , xrayV(0.f) {
    hit[0] = hit[1] = hit[2] = 0.f;
  }
};

State s;
// The scan reticle's framed target and its fade (CCompoundTargetReticle::Update), kept apart from the
// frame's state: the reticle outlives visor frames.
TUniqueId sScanTarget = kInvalidUniqueId;
float sScanFade = 0.f;

// Corruption's icon for a scan's logbook category (SCAN's category: 1 pirate data, 2 Chozo lore, 3
// creatures, 4 research).
int CategoryIcon(int category) {
  switch (category) {
  case 1:
  case 2:
    return kIconLore;
  case 3:
    return kIconCreature;
  case 4:
    return kIconResearch;
  default:
    return kIconGeneric;
  }
}

bool Find(CGuiFrame* frame, const char* name, Part& part) {
  part.w = frame->FindWidget(name);
  if (part.w == nullptr) {
    return false;
  }
  part.rest = part.w->GetO2PTransform();
  part.color = part.w->GetColor();
  return true;
}

void Pose(Part& part, const CTransform4f& xf) {
  if (part.w != nullptr) {
    part.w->SetLocalTransform(part.rest * xf);
  }
}

void Fade(Part& part, float k) {
  if (part.w != nullptr) {
    part.w->SetColor(part.color.WithAlphaOf(part.color.GetAlpha() * k));
  }
}

float Approach(float v, float target, float step) {
  if (v < target) {
    return v + step < target ? v + step : target;
  }
  return v - step > target ? v - step : target;
}

float Ease(float t) { return t * t * (3.f - 2.f * t); }

CTransform4f RotZ(float degrees) { return CTransform4f::RotateZ(CRelAngle(degrees * kDegrees)); }

CTransform4f RotY(float degrees) { return CTransform4f::RotateY(CRelAngle(degrees * kDegrees)); }

CTransform4f ScaleXZ(float k) { return CTransform4f::Scale(k, 1.f, k); }

} // namespace

void Detach() { s = State(); }

void Attach(CGuiFrame* frame) {
  Detach();
  if (frame == nullptr) {
    return;
  }
  s.frame = frame;
  const bool lock = Find(frame, "basewidget_lockon_left", s.lockL) &
                    Find(frame, "basewidget_lockon_right", s.lockR);
  int arcs = 0;
  static const char* const kArcs[3] = {"model_damage1", "model_damage2", "model_damage3"};
  for (int i = 0; i < 3; ++i) {
    arcs += Find(frame, kArcs[i], s.damage[i]) ? 1 : 0;
  }
  const bool scan = Find(frame, "basewidget_scanframe_left", s.scanL) &
                    Find(frame, "basewidget_scanframe_right", s.scanR);
  Find(frame, "model_scanframe", s.scanFrame);
  // Round 6: the corner pieces at their rest (the frame as loaded); round 5: the category icons, hidden.
  for (int i = 0; i < kCornerCount; ++i) {
    Find(frame, kCornerNames[i], s.corner[i]);
  }
  int icons = 0;
  for (int side = 0; side < 2; ++side) {
    for (int i = 0; i < kIconCount; ++i) {
      char name[48];
      std::snprintf(name, sizeof(name), "co_scanicon_%c_%s", side == 0 ? 'l' : 'r', kIconNames[i]);
      if (Find(frame, name, s.icon[side][i])) {
        s.icon[side][i].w->SetVisibility(false, kTM_Children);
        ++icons;
      }
    }
  }
  const bool xray = Find(frame, "basewidget_xraybracket_left", s.xBracketL) &
                    Find(frame, "basewidget_xraybracket_right", s.xBracketR);
  Find(frame, "basewidget_xraystripe_left", s.xStripeL);
  Find(frame, "basewidget_xraystripe_right", s.xStripeR);
  Find(frame, "model_xraybracket_left", s.xBracketModelL);
  Find(frame, "model_xraybracket_right", s.xBracketModelR);
  Find(frame, "model_xraystripe_left", s.xStripeModelL);
  Find(frame, "model_xraystripe_right", s.xStripeModelR);
  Find(frame, "model_scopeframe", s.scopeFrame);
  Find(frame, "model_scopering", s.scopeRing);
  Find(frame, "model_bigring", s.bigRing);
  Find(frame, "model_xrayframe", s.xFrame);
  Find(frame, "model_xrayframe_top", s.xFrameTop);
  if (!lock && arcs == 0 && !scan && !xray) {
    s = State();
    return;
  }
  int corners = 0;
  for (int i = 0; i < kCornerCount; ++i) {
    corners += s.corner[i].w != nullptr ? 1 : 0;
  }
  std::fprintf(stderr,
               "[cohud] Corruption HUD parts: lock-on %s, damage arcs %d, scan brackets %s (corners %d, icons %d), "
               "X-ray scope %s\n",
               lock ? "yes" : "no", arcs, scan ? "yes" : "no", corners, icons, xray ? "yes" : "no");
  // As Corruption starts them: brackets out and hidden, arcs dark, the X-ray scope fading in.
  if (lock) {
    s.lockL.w->SetVisibility(false, kTM_Children);
    s.lockR.w->SetVisibility(false, kTM_Children);
  }
  for (int i = 0; i < 3; ++i) {
    if (s.damage[i].w != nullptr) {
      s.damage[i].color = s.damage[i].color.WithAlphaOf(1.f);
      Fade(s.damage[i], 0.f);
    }
  }
}

void OnDamage(const CVector3f& position, const CStateManager& mgr) {
  if (s.frame == nullptr) {
    return;
  }
  // Corruption (0x801c5ac8) keeps the hit's direction and lights the arc on its side of the radar: the top
  // arc for hits from ahead, the lower right one for hits from the right and behind, the lower left one for
  // the left and behind (their geometry: -21..22, 95..151 and -152..-95 degrees). A hit with no direction
  // (a hazard Samus stands in) lights all three.
  const CPlayer& player = *mgr.GetPlayer();
  const CTransform4f& xf = player.GetTransform();
  const CVector3f d = position - player.GetTranslation();
  const float right = CVector3f::Dot(d, xf.GetColumn(kDX));
  const float ahead = CVector3f::Dot(d, xf.GetColumn(kDY));
  if (right * right + ahead * ahead < 0.01f) {
    s.hit[0] = s.hit[1] = s.hit[2] = 1.f;
    return;
  }
  const float angle = atan2f(right, ahead) / kDegrees;
  s.hit[angle > 60.f ? 1 : angle < -60.f ? 2 : 0] = 1.f;
}

void Update(float dt, const CStateManager& mgr) {
  if (s.frame == nullptr) {
    return;
  }
  const CPlayer& player = *mgr.GetPlayer();
  const bool locked = player.GetOrbitTargetId() != kInvalidUniqueId;

  // Lock-on (0x801bd0d4): the left bracket turned by -angle, the right by +angle about their pivots. Test
  // 129: the blend follows lock-on held (an orbit button down, or an orbit still running), with or without
  // a target, and fades them in as they swing; their colour turns from blue to red on a lock. Shown while
  // the blend isn't 0.
  if (s.lockL.w != nullptr) {
    const CFinalInput& input = mgr.GetFinalInput();
    const bool held = player.GetOrbitState() != CPlayer::kOS_NoOrbit ||
                      ControlMapper::GetDigitalInput(ControlMapper::kC_OrbitClose, input) ||
                      ControlMapper::GetDigitalInput(ControlMapper::kC_OrbitFar, input) ||
                      ControlMapper::GetDigitalInput(ControlMapper::kC_OrbitObject, input);
    s.lock = Approach(s.lock, held ? 1.f : 0.f, kLockRate * dt);
    s.red = Approach(s.red, locked ? 1.f : 0.f, kLockRate * dt);
    const float k = Ease(s.lock);
    Pose(s.lockL, RotZ(-k * kLockSwing));
    Pose(s.lockR, RotZ(k * kLockSwing));
    const CColor c = CColor::Lerp(kLockHeld, kLockLocked, Ease(s.red));
    const CColor shown = c.WithAlphaOf(c.GetAlpha() * k);
    s.lockL.w->SetColor(shown);
    s.lockR.w->SetColor(shown);
    s.lockL.w->SetVisibility(k != 0.f, kTM_Children);
    s.lockR.w->SetVisibility(k != 0.f, kTM_Children);
  }

  // Damage (0x801c1a70): each arc's alpha its hit's intensity, fading.
  for (int i = 0; i < 3; ++i) {
    if (s.damage[i].w != nullptr) {
      s.hit[i] = Approach(s.hit[i], 0.f, dt / kDamageFade);
      Fade(s.damage[i], s.hit[i]);
    }
  }

  // Scan (0x800d218c), on every scan (round 6; round 5 pulled the frame in only for scans with pictures):
  // a, the brackets' blend, and b, the corners'. While a scan runs (scanning, or complete with the button
  // still held) a rises over half of kScanTime, then b over the next half; with none, a falls over kScanTime
  // and b is set a step below a, so the corners turn back with the brackets (a scan given up before the
  // brackets close turns them part way at once and back: Corruption's code). The left bracket turns -13.5a
  // degrees and the right +13.5a about their pivots, the middle frame fades by a, and each corner turns about
  // its own depth axis by its angle times b (their parents carry them with the brackets).
  if (s.scanL.w != nullptr) {
    const CPlayer::EPlayerScanState scanState = player.GetPlayerScanState();
    const bool scanning =
        scanState == CPlayer::kSS_Scanning || scanState == CPlayer::kSS_ScanComplete;
    if (scanning) {
      const float step = dt / (0.5f * kScanTime);
      s.scanA = s.scanA + step < 1.f ? s.scanA + step : 1.f;
      if (s.scanA == 1.f) {
        s.scanB = s.scanB + step < 1.f ? s.scanB + step : 1.f;
      }
    } else {
      const float step = dt / kScanTime;
      s.scanA = s.scanA - step > 0.f ? s.scanA - step : 0.f;
      s.scanB = s.scanA - step > 0.f ? s.scanA - step : 0.f;
    }
    Pose(s.scanL, RotZ(-kScanSwing * s.scanA));
    Pose(s.scanR, RotZ(kScanSwing * s.scanA));
    Fade(s.scanFrame, 1.f - s.scanA);
    for (int i = 0; i < kCornerCount; ++i) {
      Pose(s.corner[i], RotY(kCornerTurn[i] * s.scanB));
    }
  }

  // Round 5: the category icons follow the scan reticle's framed target, fading with its brackets: the
  // question mark until the target is scanned, its category's icon after.
  if (s.icon[0][kIconUnknown].w != nullptr || s.icon[1][kIconUnknown].w != nullptr) {
    if (const CActor* actor = TCastToConstPtr< CActor >(mgr.GetObjectById(sScanTarget))) {
      if (const CScannableObjectInfo* info = actor->GetScannableObjectInfo()) {
        const bool scanned = mgr.GetPlayerState()->GetScanTime(info->GetScannableObjectId()) >= 1.f;
        s.iconShown = scanned ? CategoryIcon(info->GetCategory()) : kIconUnknown;
      }
    }
    const float fade = s.iconShown >= 0 ? sScanFade : 0.f;
    for (int side = 0; side < 2; ++side) {
      for (int i = 0; i < kIconCount; ++i) {
        Part& part = s.icon[side][i];
        if (part.w == nullptr) {
          continue;
        }
        const bool shown = i == s.iconShown && fade > 0.f;
        part.w->SetVisibility(shown, kTM_Children);
        if (shown) {
          Fade(part, fade);
        }
      }
    }
  }

  // X-ray (0x801c0274): a, the lock blend (+-6 a second); v, the fade-in (+1 a second). The brackets close
  // in by 9a degrees, the stripes by 4.5a more; the scope frame and ring grow by 1 + a; the big ring turns
  // with Samus and fades as a rises, the scope ring turns twice as fast the other way.
  if (s.xBracketL.w != nullptr) {
    s.xrayA = Approach(s.xrayA, locked ? 1.f : 0.f, kXRayLockRate * dt);
    s.xrayV = Approach(s.xrayV, 1.f, kXRayFadeRate * dt);
    const float a = s.xrayA;
    const float v = s.xrayV;
    const float yaw = player.GetYaw();
    Pose(s.xBracketL, RotZ(-kXRayBracket * a));
    Pose(s.xBracketR, RotZ(kXRayBracket * a));
    Pose(s.xStripeL, RotZ(-kXRayStripe * a));
    Pose(s.xStripeR, RotZ(kXRayStripe * a));
    Pose(s.scopeFrame, ScaleXZ(1.f + a));
    Pose(s.scopeRing, ScaleXZ(1.f + a) * CTransform4f::RotateY(CRelAngle(-2.f * yaw)));
    Pose(s.bigRing, CTransform4f::RotateY(CRelAngle(yaw)));
    Fade(s.bigRing, (1.f - a) * v);
    Fade(s.scopeRing, v);
    Fade(s.scopeFrame, v);
    Fade(s.xFrame, v);
    Fade(s.xFrameTop, v);
    Fade(s.xBracketModelL, v);
    Fade(s.xBracketModelR, v);
    Fade(s.xStripeModelL, v);
    Fade(s.xStripeModelR, v);
  }
}

bool ScanAssets() {
  // Asked several times a frame (the reticle, the visor, the scan HUD): looked up once a frame.
  static int sFrame = -1;
  static bool sHave = false;
  const int frame = CGraphics::GetFrameCounter();
  if (frame != sFrame) {
    sFrame = frame;
    sHave = gpResourceFactory != nullptr &&
            gpResourceFactory->GetResourceTypeById(static_cast< CAssetId >(0x434F5300)) == 'CMDL' &&
            gpResourceFactory->GetResourceTypeById(static_cast< CAssetId >(0x434F5301)) == 'CMDL' &&
            gpResourceFactory->GetResourceTypeById(static_cast< CAssetId >(0x434F5302)) == 'CMDL';
  }
  return sHave;
}

bool IsCorruptionFrame(CGuiFrame& frame) { return frame.FindWidget("basewidget_corruption") != nullptr; }

int BatteryLevel() {
  int percent = -1;
#if defined(__vita__)
  percent = scePowerGetBatteryLifePercent(); // negative: an error
#else
  int seconds = 0;
  const SDL_PowerState state = SDL_GetPowerInfo(&seconds, &percent);
  if (state != SDL_POWERSTATE_ON_BATTERY && state != SDL_POWERSTATE_CHARGING &&
      state != SDL_POWERSTATE_CHARGED) {
    percent = -1;
  }
#endif
  if (percent < 0) {
    return 4;
  }
  return percent > 75 ? 4 : percent > 50 ? 3 : percent > 25 ? 2 : percent > 10 ? 1 : 0;
}

void SetScanFrame(TUniqueId target, float fade) {
  sScanTarget = target;
  sScanFade = fade;
}

TUniqueId ScanFrameTarget() { return sScanTarget; }

float ScanFrameFade() { return sScanFade; }

bool ScanHasPictures(const CStateManager& mgr) {
  const CPlayer& player = *mgr.GetPlayer();
  TUniqueId id = player.GetScanningObjectId();
  if (id == kInvalidUniqueId) {
    id = player.GetOrbitTargetId();
  }
  const CActor* actor = TCastToConstPtr< CActor >(mgr.GetObjectById(id));
  const CScannableObjectInfo* info = actor != nullptr ? actor->GetScannableObjectInfo() : nullptr;
  if (info == nullptr) {
    return false;
  }
  // A scan holds four buckets (CScannableObjectInfo::Load fills them all); a picture is one with a pane.
  for (int i = 0; i < 4; ++i) {
    if (info->GetBucket(i).GetImagePosition() != CScannableObjectInfo::kPT_Invalid) {
      return true;
    }
  }
  return false;
}

} // namespace PortCorruptionHud
