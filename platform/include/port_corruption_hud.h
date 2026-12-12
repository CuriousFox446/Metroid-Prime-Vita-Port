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
// (CHudDecoInterfaceScan) and shows the category icons in the bottom corners; the side panels open only for
// scans with pictures (the user's choice).
//
// Round 6 (test 131): the scan frame closes as Corruption's code closes it, on every scan (the user: "scanning
// some objects don't do the scan animation"): the brackets, then the four corner pieces turning 60 degrees about
// their depth axes (0x800d218c); the helmet's four lights show the battery (CHudHelmetInterface, BatteryLevel);
// the missile meter takes Corruption's low and empty colours (CHudMissileInterface); the Morph Ball frame's boss
// panel is filled (CSamusHud).
//
// Round 7 (test 132, the user's notes on test 131 with Corruption pictures): the scan reticle shows (its
// models were never locked, so it never drew) with its hexagon's six progress bars (0x80297704); the scan
// frame's two corner meters fill with the scan and go when it completes (Corruption's missile meter and its
// mirror, 0x801c6e60), its two blink lights pulse meanwhile; the category icons spin (0x801c84a4) and stay
// out while a hint shows (0x801c9874); no scan starts while a hint shows (0x801c6d94), lock-on still works.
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
// Round 11 (test 133): true while the mod's next-target and lock-on models (CMDL 434F5303 arm, 434F5304 base,
// 434F5305 brackets, 434F5306 tech) are loadable: the targeting reticle then draws Corruption's arms and
// lock-on (CCompoundTargetReticle) in place of Prime's next-target and lock-on groups.
bool LockAssets();
// True for a frame the mod built (it carries basewidget_corruption).
bool IsCorruptionFrame(CGuiFrame& frame);
// The target the scan reticle frames and how far its brackets are in (CCompoundTargetReticle's
// x456_scanTargetId and x404_scanFade), set each tick by the reticle.
void SetScanFrame(TUniqueId target, float fade);
TUniqueId ScanFrameTarget();
float ScanFrameFade();
// Whether the scan in progress (the player's scanning object) has pictures: only those open the side
// panels.
bool ScanHasPictures(const CStateManager& mgr);
// The battery as Corruption's helmet shows the Wii Remote's: 4 above 75%, 3 above 50%, 2 above 25%, 1 above
// 10%, else 0; 4 when there is no battery to read (the PS Vita's own reading, SDL's elsewhere). A system call:
// read it every few seconds.
int BatteryLevel();
// Round 7: whether the base frame's hint (Prime's hint memo, basewidget_message) shows, set by CSamusHud
// before each update.
void SetHintShown(bool shown);
// Whether a scan may start (CPlayer::UpdateScanningState): not while the Corruption HUD shows a hint, as
// Corruption starts none while a transmission shows (0x801c6d94). Only the start: a scan under way goes on.
bool ScanAllowed();
// How far the scan of the scanning object (else the orbit target) has come, 0 to 1: the player's scanning
// time over the scan's download time, 0 with neither (Corruption's reticle, 0x80297704).
float ScanProgress(const CStateManager& mgr);
} // namespace PortCorruptionHud
