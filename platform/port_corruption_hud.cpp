#include "port_corruption_hud.h"

#include "GuiSys/CGuiCamera.hpp"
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
// Round 5: the scan frame's corner chevrons, pulled in with the brackets, turn into "[" corners: fitted to
// the user's Corruption screenshot (~/cohud/tools/chevfit.py, front faces 77%; Corruption's main.dol moves
// no chevron, so this is the look, not its code): 65 degrees, 5 px out and 2 px apart (Vita pixels, a
// 544-high screen), before the brackets' swing.
const float kChevronTurn = 65.f;
const float kChevronOut = 5.f;
const float kChevronApart = 2.f;
const float kScreenHeight = 544.f;

struct Part {
  CGuiWidget* w;
  CTransform4f rest;
  CColor color;
  Part() : w(nullptr), rest(CTransform4f::Identity()), color(CColor::White()) {}
};

// A corner chevron: L(k) = parent_rest^-1 * T(P + k shift) * RotateY(k turn) * T(-P) * W_rest, its local
// transform under its (swinging) parent, so the swing carries the turned corner as it carries the rest.
struct Chevron {
  CGuiWidget* w;
  CTransform4f parentInv; // its parent's rest world transform, inverted (general: the frame is widened)
  CTransform4f world;     // W_rest
  CVector3f pivot;        // P, its rest origin
  CVector3f shift;        // the move out, in world units
  float turn;             // degrees, RotateY's sense (clockwise as seen for the left top)
  Chevron()
  : w(nullptr)
  , parentInv(CTransform4f::Identity())
  , world(CTransform4f::Identity())
  , pivot(CVector3f::Zero())
  , shift(CVector3f::Zero())
  , turn(0.f) {}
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
  Chevron chevron[4];
  Part icon[2][kIconCount];
  Part xBracketL, xBracketR, xStripeL, xStripeR;
  Part xBracketModelL, xBracketModelR, xStripeModelL, xStripeModelR;
  Part scopeFrame, scopeRing, bigRing, xFrame, xFrameTop;
  float lock;
  float red;
  float hit[3];
  float scan;
  int iconShown;
  float xrayA, xrayV;
  State()
  : frame(nullptr), lock(0.f), red(0.f), scan(0.f), iconShown(-1), xrayA(0.f), xrayV(0.f) {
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

void FindChevron(CGuiFrame* frame, const char* name, bool left, bool top, Chevron& c) {
  c.w = frame->FindWidget(name);
  if (c.w == nullptr) {
    return;
  }
  const CGuiCamera* camera = frame->GetFrameCamera();
  const float fov = camera != nullptr ? camera->GetParms().perspective.fov : 65.f;
  const float camY = camera != nullptr ? camera->GetWorldPosition().GetY() : -20.f;
  c.world = c.w->GetWorldTransform();
  const CGuiObject* parent = c.w->GetParent();
  c.parentInv = parent != nullptr ? parent->GetWorldTransform().GetInverse() : CTransform4f::Identity();
  c.pivot = c.world.GetTranslation();
  // World units a screen pixel spans at the chevron's depth.
  const float upp = 2.f * (c.pivot.GetY() - camY) * tanf(0.5f * fov * kDegrees) / kScreenHeight;
  const float dx = left ? -kChevronOut : kChevronOut;
  const float dy = top ? -kChevronApart : kChevronApart; // screen y runs down
  c.shift = CVector3f(dx * upp, 0.f, -dy * upp);
  c.turn = left == top ? kChevronTurn : -kChevronTurn;
}

void PoseChevron(const Chevron& c, float k) {
  if (c.w == nullptr) {
    return;
  }
  const CVector3f at = c.pivot + c.shift * k;
  const CTransform4f turned = CTransform4f::Translate(at) *
                              CTransform4f::RotateY(CRelAngle(c.turn * k * kDegrees)) *
                              CTransform4f::Translate(-c.pivot.GetX(), -c.pivot.GetY(), -c.pivot.GetZ());
  c.w->SetLocalTransform(c.parentInv * turned * c.world);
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
  // Round 5: the chevrons at the parts' rest (the frame as loaded), and the category icons, hidden.
  FindChevron(frame, "model_scanframelefttop", true, true, s.chevron[0]);
  FindChevron(frame, "model_scanframeleftbottom", true, false, s.chevron[1]);
  FindChevron(frame, "model_scanframerighttop", false, true, s.chevron[2]);
  FindChevron(frame, "model_scanframerightbottom", false, false, s.chevron[3]);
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
  int chevrons = 0;
  for (int i = 0; i < 4; ++i) {
    chevrons += s.chevron[i].w != nullptr ? 1 : 0;
  }
  std::fprintf(stderr,
               "[cohud] Corruption HUD parts: lock-on %s, damage arcs %d, scan brackets %s (chevrons %d, icons %d), "
               "X-ray scope %s\n",
               lock ? "yes" : "no", arcs, scan ? "yes" : "no", chevrons, icons, xray ? "yes" : "no");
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

  // Scan (0x800d218c): while a target is scanned the brackets close in (left -13.5, right +13.5 degrees at
  // the full blend) and the middle frame fades; the blend rises in half the time it falls. Round 5 (the
  // user's choice): only a scan with pictures pulls the frame in, its corner chevrons turning into "["
  // corners with the blend.
  if (s.scanL.w != nullptr) {
    const CPlayer::EPlayerScanState scanState = player.GetPlayerScanState();
    const bool scanning =
        scanState == CPlayer::kSS_Scanning || scanState == CPlayer::kSS_ScanComplete;
    const bool pull = scanning && ScanHasPictures(mgr);
    s.scan = Approach(s.scan, pull ? 1.f : 0.f, (pull ? 2.f : 1.f) * dt / kScanTime);
    Pose(s.scanL, RotZ(-kScanSwing * s.scan));
    Pose(s.scanR, RotZ(kScanSwing * s.scan));
    Fade(s.scanFrame, 1.f - s.scan);
    for (int i = 0; i < 4; ++i) {
      PoseChevron(s.chevron[i], s.scan);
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
