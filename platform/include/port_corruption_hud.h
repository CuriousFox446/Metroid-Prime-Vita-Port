#pragma once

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
namespace PortCorruptionHud {
// The selected visor frame, once loaded (CSamusHud::InitializeFrameGlueMutable); null detaches.
void Attach(CGuiFrame* frame);
// Before the frame goes (CSamusHud::UninitializeFrameGlueMutable, ~CSamusHud).
void Detach();
// Once a frame, after the frame's own update.
void Update(float dt, const CStateManager& mgr);
// A hit Samus took at a world position (CSamusHud::ShowDamage).
void OnDamage(const CVector3f& position, const CStateManager& mgr);
} // namespace PortCorruptionHud
