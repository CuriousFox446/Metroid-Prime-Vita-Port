#pragma once

#include "MetroidPrime/TGameTypes.hpp"

class CGuiFrame;
class CStateManager;
class CVector3f;

// The corruption-hud mod's moving parts (2026-12-09, round 3: "I want the HUD to work like it does in
// Corruption"). The mod's visor frames carry the parts Corruption's code moves by Corruption's own names,
// groups and pivots (the mod's build_cohud.py, co_subtree): the lock-on brackets
// (basewidget_lockon_left/right), the radar's damage arcs (model_damage1-3), the X-ray scope
// (basewidget_xrayvisor) and the scan brackets (basewidget_scanframe_left/right, model_scanframe). This moves
// them as Corruption's main.dol does: lock-on 0x801bd0d4, damage 0x801c1a70/0x801c5ac8, X-ray 0x801c0274,
// scan 0x800d218c. A frame without them (Prime's own, any other mod) is left alone.
//
// Round 5 (test 130), the scan visor (the user: "it highlights scannable objects, green when something was
// already scanned and blue when something hasn't been scanned before"): with the mod's scan reticle models
// present the scan visor draws Corruption's ring and corner brackets (CCompoundTargetReticle), outlines the
// scannable objects over a greyed world (CPlayerVisor), prompts "Press [L] to Scan"
// (CHudDecoInterfaceScan) and shows the category icons in the bottom corners; the side panels and the
// frame's pull-in open only for scans with pictures (the user's choice).
namespace PortCorruptionHud {
// The selected visor frame, once loaded (CSamusHud::InitializeFrameGlueMutable); null detaches.
void Attach(CGuiFrame* frame);
// Before the frame goes (CSamusHud::UninitializeFrameGlueMutable, ~CSamusHud).
void Detach();
// Once a frame, after the frame's own update.
void Update(float dt, const CStateManager& mgr);
// A hit Samus took at a world position (CSamusHud::ShowDamage).
void OnDamage(const CVector3f& position, const CStateManager& mgr);

// True while the mod's scan reticle models (CMDL 434F5300 ring, 434F5301 bracket, 434F5302 progress) are
// loadable: the scan visor is then Corruption's.
bool ScanAssets();
// True for a frame the mod built (it carries basewidget_corruption).
bool IsCorruptionFrame(CGuiFrame& frame);
// The target the scan reticle frames and how far its brackets are in (CCompoundTargetReticle's
// x456_scanTargetId and x404_scanFade), set each tick by the reticle.
void SetScanFrame(TUniqueId target, float fade);
TUniqueId ScanFrameTarget();
float ScanFrameFade();
// Whether the scan in progress (the player's scanning object) has pictures: only those open the side
// panels and pull the frame in.
bool ScanHasPictures(const CStateManager& mgr);
} // namespace PortCorruptionHud
