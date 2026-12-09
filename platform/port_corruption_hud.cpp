#include "port_corruption_hud.h"

#include "GuiSys/CGuiFrame.hpp"
#include "GuiSys/CGuiWidget.hpp"
#include "Kyoto/Graphics/CColor.hpp"
#include "Kyoto/Math/CRelAngle.hpp"
#include "Kyoto/Math/CTransform4f.hpp"
#include "Kyoto/Math/CVector3f.hpp"
#include "MetroidPrime/CControlMapper.hpp"
#include "MetroidPrime/CStateManager.hpp"
#include "MetroidPrime/Player/CPlayer.hpp"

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

struct Part {
  CGuiWidget* w;
  CTransform4f rest;
  CColor color;
  Part() : w(nullptr), rest(CTransform4f::Identity()), color(CColor::White()) {}
};

struct State {
  CGuiFrame* frame;
  Part lockL, lockR;
  Part damage[3];
  Part scanL, scanR, scanFrame;
  Part xBracketL, xBracketR, xStripeL, xStripeR;
  Part xBracketModelL, xBracketModelR, xStripeModelL, xStripeModelR;
  Part scopeFrame, scopeRing, bigRing, xFrame, xFrameTop;
  float lock;
  float red;
  float hit[3];
  float scan;
  float xrayA, xrayV;
  State() : frame(nullptr), lock(0.f), red(0.f), scan(0.f), xrayA(0.f), xrayV(0.f) {
    hit[0] = hit[1] = hit[2] = 0.f;
  }
};

State s;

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
  std::fprintf(stderr, "[cohud] Corruption HUD parts: lock-on %s, damage arcs %d, scan brackets %s, X-ray scope %s\n",
               lock ? "yes" : "no", arcs, scan ? "yes" : "no", xray ? "yes" : "no");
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
  // the full blend) and the middle frame fades; the blend rises in half the time it falls.
  if (s.scanL.w != nullptr) {
    const CPlayer::EPlayerScanState scanState = player.GetPlayerScanState();
    const bool scanning =
        scanState == CPlayer::kSS_Scanning || scanState == CPlayer::kSS_ScanComplete;
    s.scan = Approach(s.scan, scanning ? 1.f : 0.f, (scanning ? 2.f : 1.f) * dt / kScanTime);
    Pose(s.scanL, RotZ(-kScanSwing * s.scan));
    Pose(s.scanR, RotZ(kScanSwing * s.scan));
    Fade(s.scanFrame, 1.f - s.scan);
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

} // namespace PortCorruptionHud
