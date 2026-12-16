// F1 overlay: Shared overlay plumbing: page layout, themes, menu sounds, UI scale, the GPU self-
// test, controller navigation, the toggle and help markers. State and helpers shared with the other
// parts are in debug_ui_internal.h.

#include "debug_ui_internal.h"

#include "port_env.h"
#include "port_debug.h"
#include "port_steam_triton.h"
#include "port_graphics_backend.h"
#include "port_gyro_motion.h"
#include "port_pointer.h"
#include "port_log.h"
#include "port_paths.h"
#include "port_input_devices.h"
#include "port_input_remap_ui.h"
#include "port_mods.h"
#include "port_profile.h"
#include "port_discord.h"
#include "port_savestate.h"

#include "MetroidPrime/Cameras/CCameraManager.hpp"
#include "Kyoto/Graphics/CGX.hpp"
#include "Kyoto/Audio/CSfxManager.hpp"
#include "MetroidPrime/SFX/UI.h"

#include <aurora/aurora.h>
#include <aurora/imgui.h>
#include <imgui_internal.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_events.h>

#if defined(PORT_TOUCH_CONTROLS)
#include "touch_pad.h"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>

namespace PortDebug {

// State only this part uses.
namespace {
std::atomic< bool > sToggleRequested{false};
} // namespace

// The overlay is a full-screen panel with a page list instead of tabs, which
// fits a touchscreen and reads better on the desktop too. The desktop can go
// back to the old floating tabbed window (System > Overlay as a floating
// window); MP_TOUCH_UI forces the page layout regardless.
bool PageLayout() {
#if defined(PORT_TOUCH_CONTROLS)
  return true;
#else
  static const bool sForced = port::EnvFlag("MP_TOUCH_UI");
  return sForced || !sOverlayWindowed;
#endif
}

SDL_Window* MainWindow() {
  static SDL_Window* sWindow = nullptr;
  if (sWindow == nullptr) {
    int windowCount = 0;
    if (SDL_Window** windows = SDL_GetWindows(&windowCount)) {
      if (windowCount > 0) {
        sWindow = windows[0];
      }
      SDL_free(windows);
    }
  }
  return sWindow;
}

bool WindowSize(int& width, int& height) {
  SDL_Window* window = MainWindow();
  return window != nullptr && SDL_GetWindowSize(window, &width, &height) && width > 0 &&
         height > 0;
}

// Sizes in unscaled pixels; UpdateUiScale multiplies them by the display scale
// like the defaults. A fingertip covers far more than a cursor does, so frames,
// grabs and scrollbars grow, and TouchExtraPadding widens every hit box a
// little beyond what is drawn.
void ApplyTouchStyle(ImGuiStyle& style) {
  style.WindowPadding = ImVec2(10.f, 10.f);
  style.FramePadding = ImVec2(10.f, 7.f);
  style.ItemSpacing = ImVec2(10.f, 8.f);
  style.ItemInnerSpacing = ImVec2(8.f, 6.f);
  style.CellPadding = ImVec2(6.f, 4.f);
  style.TouchExtraPadding = ImVec2(3.f, 3.f);
  style.IndentSpacing = 22.f;
  style.ScrollbarSize = 18.f;
  style.GrabMinSize = 18.f;
  style.FrameRounding = 5.f;
  style.GrabRounding = 5.f;
  style.ScrollbarRounding = 9.f;
  style.TabRounding = 5.f;
}

// --- F1 overlay themes ---------------------------------------------------------------------------

enum UiThemeId { kThemeAuto = 0, kThemePrime = 1, kThemeRemastered = 2, kThemePlain = 3 };

// The scale UpdateUiScale has applied to the style so far. Border sizes and rounding are set
// here in unscaled units times this, so they stay consistent with the sizes ScaleAllSizes made.
float sUiAppliedScale = 1.f;
#if defined(__vita__)
float sVitaKnownUiScale = 0.f; // UpdateUiScale's, once SDL has given it (0: not yet)
#endif
int sThemeApplied = -1;        // the resolved theme the style holds, -1 = none yet
float sThemeAppliedScale = 0.f;
int sThemeResolved = kThemePrime; // what Auto resolves to now; read by the colour helpers

// Whether the Remastered import is loaded: the mods are on, and a mod made by the import is
// enabled. CurrentStatus is in memory (rescanned only on a reload), so this is cheap per frame.
bool RemasteredImportLoaded() {
  const PortMods::Status& status = PortMods::CurrentStatus();
  if (!status.active || PortMods::Suspended()) {
    return false;
  }
  for (const PortMods::ModInfo& mod : status.mods) {
    if (mod.import && mod.enabled) {
      return true;
    }
  }
  return false;
}

int ResolveTheme() {
  if (sUiTheme != kThemeAuto) {
    return sUiTheme;
  }
  return RemasteredImportLoaded() ? kThemeRemastered : kThemePrime;
}

// Colours for one theme. Every ImGuiCol_ is derived from these so none is left at the stock value.
struct ThemeRgb {
  float x, y, z;
  ThemeRgb() : x(0.f), y(0.f), z(0.f) {}
  ThemeRgb(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
};

struct ThemePalette {
  ThemeRgb bg;     // window background (alpha below)
  float bgAlpha;
  ThemeRgb deep;   // child / title / menu background
  ThemeRgb frame;  // frames, buttons, tabs
  ThemeRgb frameHi; // hovered frames
  ThemeRgb accent;
  ThemeRgb text;
  ThemeRgb textDim;
};

ImVec4 Rgba(const ThemeRgb& c, float a) { return ImVec4(c.x, c.y, c.z, a); }

void FillThemeColors(ImGuiStyle& style, const ThemePalette& p) {
  ImVec4* c = style.Colors;
  const ThemeRgb a = p.accent;
  c[ImGuiCol_Text] = Rgba(p.text, 1.f);
  c[ImGuiCol_TextDisabled] = Rgba(p.textDim, 1.f);
  c[ImGuiCol_WindowBg] = Rgba(p.bg, p.bgAlpha);
  c[ImGuiCol_ChildBg] = Rgba(p.deep, 0.55f);
  c[ImGuiCol_PopupBg] = Rgba(p.bg, 0.97f);
  c[ImGuiCol_Border] = Rgba(a, 0.55f);
  c[ImGuiCol_BorderShadow] = ImVec4(0.f, 0.f, 0.f, 0.f);
  c[ImGuiCol_FrameBg] = Rgba(p.frame, 0.90f);
  c[ImGuiCol_FrameBgHovered] = Rgba(p.frameHi, 0.95f);
  c[ImGuiCol_FrameBgActive] = Rgba(a, 0.35f);
  c[ImGuiCol_TitleBg] = Rgba(p.deep, 1.f);
  c[ImGuiCol_TitleBgActive] = Rgba(p.frame, 1.f);
  c[ImGuiCol_TitleBgCollapsed] = Rgba(p.deep, 0.75f);
  c[ImGuiCol_MenuBarBg] = Rgba(p.deep, 1.f);
  c[ImGuiCol_ScrollbarBg] = ImVec4(0.f, 0.f, 0.f, 0.30f);
  c[ImGuiCol_ScrollbarGrab] = Rgba(p.frameHi, 1.f);
  c[ImGuiCol_ScrollbarGrabHovered] = Rgba(a, 0.60f);
  c[ImGuiCol_ScrollbarGrabActive] = Rgba(a, 0.90f);
  c[ImGuiCol_CheckMark] = Rgba(a, 1.f);
  c[ImGuiCol_SliderGrab] = Rgba(a, 0.85f);
  c[ImGuiCol_SliderGrabActive] = Rgba(a, 1.f);
  c[ImGuiCol_Button] = Rgba(p.frame, 0.90f);
  c[ImGuiCol_ButtonHovered] = Rgba(p.frameHi, 1.f);
  c[ImGuiCol_ButtonActive] = Rgba(a, 0.55f);
  c[ImGuiCol_Header] = Rgba(p.frame, 0.80f);
  c[ImGuiCol_HeaderHovered] = Rgba(a, 0.35f);
  c[ImGuiCol_HeaderActive] = Rgba(a, 0.55f);
  c[ImGuiCol_Separator] = Rgba(a, 0.35f);
  c[ImGuiCol_SeparatorHovered] = Rgba(a, 0.70f);
  c[ImGuiCol_SeparatorActive] = Rgba(a, 1.f);
  c[ImGuiCol_ResizeGrip] = Rgba(a, 0.30f);
  c[ImGuiCol_ResizeGripHovered] = Rgba(a, 0.65f);
  c[ImGuiCol_ResizeGripActive] = Rgba(a, 0.90f);
  c[ImGuiCol_TabHovered] = Rgba(a, 0.50f);
  c[ImGuiCol_Tab] = Rgba(p.frame, 0.85f);
  c[ImGuiCol_TabSelected] = Rgba(a, 0.40f);
  c[ImGuiCol_TabSelectedOverline] = Rgba(a, 1.f);
  c[ImGuiCol_TabDimmed] = Rgba(p.deep, 0.90f);
  c[ImGuiCol_TabDimmedSelected] = Rgba(a, 0.25f);
#ifdef IMGUI_HAS_DOCK
  c[ImGuiCol_TabDimmedSelectedOverline] = Rgba(a, 0.55f);
  c[ImGuiCol_DockingPreview] = Rgba(a, 0.45f);
  c[ImGuiCol_DockingEmptyBg] = Rgba(p.deep, 1.f);
#endif
  c[ImGuiCol_PlotLines] = Rgba(a, 0.90f);
  c[ImGuiCol_PlotLinesHovered] = Rgba(p.text, 1.f);
  c[ImGuiCol_PlotHistogram] = Rgba(a, 0.80f);
  c[ImGuiCol_PlotHistogramHovered] = Rgba(p.text, 1.f);
  c[ImGuiCol_TableHeaderBg] = Rgba(p.frame, 1.f);
  c[ImGuiCol_TableBorderStrong] = Rgba(a, 0.50f);
  c[ImGuiCol_TableBorderLight] = Rgba(a, 0.20f);
  c[ImGuiCol_TableRowBg] = ImVec4(0.f, 0.f, 0.f, 0.f);
  c[ImGuiCol_TableRowBgAlt] = ImVec4(1.f, 1.f, 1.f, 0.035f);
  c[ImGuiCol_TextLink] = Rgba(a, 1.f);
  c[ImGuiCol_TextSelectedBg] = Rgba(a, 0.35f);
  c[ImGuiCol_DragDropTarget] = Rgba(a, 0.90f);
  c[ImGuiCol_NavCursor] = Rgba(a, 1.f);
  c[ImGuiCol_NavWindowingHighlight] = ImVec4(1.f, 1.f, 1.f, 0.70f);
  c[ImGuiCol_NavWindowingDimBg] = Rgba(p.bg, 0.55f);
  c[ImGuiCol_ModalWindowDimBg] = Rgba(p.bg, 0.60f);
}

// Only colours, borders and rounding; paddings and sizes stay ApplyTouchStyle's. Border and
// rounding values are unscaled units times the scale applied so far (ScaleAllSizes never runs here).
void ApplyPrimeTheme(ImGuiStyle& style, int theme) {
  const float scale = sUiAppliedScale;
  if (theme == kThemePlain) {
    ImGui::StyleColorsDark(&style);
    style.WindowBorderSize = style.ChildBorderSize = style.PopupBorderSize = std::round(scale);
    style.FrameBorderSize = 0.f;
    style.TabBorderSize = 0.f;
    style.WindowRounding = style.ChildRounding = style.PopupRounding = 0.f;
    // ApplyTouchStyle's values, which a switch from another theme must restore.
    style.FrameRounding = style.GrabRounding = style.TabRounding = 5.f * scale;
    style.ScrollbarRounding = 9.f * scale;
    return;
  }
  ThemePalette p;
  if (theme == kThemeRemastered) {
    // Cooler glass HUD: dark navy, ice-blue accent.
    p.bg = ThemeRgb(0.035f, 0.055f, 0.105f);
    p.bgAlpha = 0.88f;
    p.deep = ThemeRgb(0.045f, 0.075f, 0.140f);
    p.frame = ThemeRgb(0.075f, 0.140f, 0.240f);
    p.frameHi = ThemeRgb(0.110f, 0.210f, 0.340f);
    p.accent = ThemeRgb(0.373f, 0.847f, 1.000f); // #5FD8FF
    p.text = ThemeRgb(0.97f, 0.99f, 1.00f);
    p.textDim = ThemeRgb(0.50f, 0.60f, 0.72f);
  } else {
    // Retail pause / scan visor: near-black blue, teal frames, amber accent.
    p.bg = ThemeRgb(0.020f, 0.063f, 0.102f); // #05101A
    p.bgAlpha = 0.92f;
    p.deep = ThemeRgb(0.030f, 0.090f, 0.140f);
    p.frame = ThemeRgb(0.045f, 0.170f, 0.230f);
    p.frameHi = ThemeRgb(0.070f, 0.260f, 0.340f);
    p.accent = ThemeRgb(1.000f, 0.604f, 0.180f); // #FF9A2E
    p.text = ThemeRgb(0.95f, 0.91f, 0.82f);
    p.textDim = ThemeRgb(0.45f, 0.55f, 0.65f);
  }
  FillThemeColors(style, p);
  const float round = theme == kThemeRemastered ? 8.f : 2.f;
  style.WindowBorderSize = style.ChildBorderSize = style.PopupBorderSize = style.FrameBorderSize =
      std::max(1.f, std::round(scale));
  style.TabBorderSize = 0.f;
  style.WindowRounding = style.ChildRounding = style.PopupRounding = round * scale;
  style.FrameRounding = style.GrabRounding = style.TabRounding = (theme == kThemeRemastered ? 7.f : 2.f) * scale;
  style.ScrollbarRounding = (theme == kThemeRemastered ? 9.f : 2.f) * scale;
}

// Called every frame: restyles only when the resolved theme or the UI scale changed.
void ApplyThemeIfChanged() {
  if (ImGui::GetCurrentContext() == nullptr) {
    return;
  }
  sThemeResolved = ResolveTheme();
  if (sThemeResolved == sThemeApplied && sUiAppliedScale == sThemeAppliedScale) {
    return;
  }
  sThemeApplied = sThemeResolved;
  sThemeAppliedScale = sUiAppliedScale;
  ApplyPrimeTheme(ImGui::GetStyle(), sThemeResolved);
}

// Status colours that stay legible on the current theme. Plain returns `plain`, the old values.
ImVec4 ThemeWarnColor(const ImVec4& plain) {
  switch (sThemeResolved) {
  case kThemePrime: return ImVec4(1.f, 0.88f, 0.32f, 1.f); // yellow, apart from the amber accent
  case kThemeRemastered: return ImVec4(1.f, 0.82f, 0.38f, 1.f);
  default: return plain;
  }
}

ImVec4 ThemeGoodColor(const ImVec4& plain) {
  switch (sThemeResolved) {
  case kThemePrime: return ImVec4(0.45f, 0.95f, 0.55f, 1.f);
  case kThemeRemastered: return ImVec4(0.45f, 1.f, 0.80f, 1.f);
  default: return plain;
  }
}

ImVec4 ThemeBadColor(const ImVec4& plain) {
  switch (sThemeResolved) {
  case kThemePrime: return ImVec4(1.f, 0.42f, 0.35f, 1.f);
  case kThemeRemastered: return ImVec4(1.f, 0.45f, 0.52f, 1.f);
  default: return plain;
  }
}

// --- F1 overlay sounds ---------------------------------------------------------------------------
//
// The game's own UI effects (group UI_AGSC 40, preloaded at boot, so loaded at the title screen and
// in game), started through CSfxManager like the pause screen does. Chosen by name and by what
// CPauseScreenBlur does:
//   open  -> SFXui_x_pause_00   (the map/pause screen opening)
//   close -> SFXui_x_pause_01   (the same screen closing)
//   click / activate (button, checkbox, combo, tab, selectable) -> SFXui_x_invchoos_00 (choose)
//   keyboard/pad focus move  -> SFXui_x_invscrol_00 (scroll between inventory items)
//   back (Esc, pad B)        -> SFXui_x_invback_00
// CSfxManager::Update runs in the main loop even while the overlay is open (the overlay holds the
// simulation, not the audio), so these play with F1 up. They queue into the current channel.
enum MenuSound { kMenuOpen, kMenuClose, kMenuChoose, kMenuMove, kMenuBack };

// `always` skips the rate limit: opening and closing are rare and must not be swallowed by the
// press that caused them.
void PlayMenuSound(MenuSound sound, bool always = false) {
  if (!sUiSounds || sThemeResolved == kThemePlain || !sMainLoopRan) {
    return;
  }
  static uint64_t sLastMs = 0;
  const uint64_t now = SDL_GetTicks();
  if (!always && sLastMs != 0 && now - sLastMs < 50) {
    return;
  }
  sLastMs = now;
  ushort id = 0;
  switch (sound) {
  case kMenuOpen: id = SFXui_x_pause_00; break;
  case kMenuClose: id = SFXui_x_pause_01; break;
  case kMenuChoose: id = SFXui_x_invchoos_00; break;
  case kMenuMove: id = SFXui_x_invscrol_00; break;
  case kMenuBack: id = SFXui_x_invback_00; break;
  }
  CSfxManager::SfxStart(id, 127, 64, false, CSfxManager::kMedPriority);
}

// Derives sounds from ImGui's own state once a frame instead of hooking widgets: a new active item
// is a press (a held slider is one press, not one per frame), and a nav focus change with the nav
// cursor showing is a keyboard or pad move (mouse hover never moves nav focus or shows the cursor).
// `visible` is whether the overlay is open this frame; call it at the end of DrawUI.
void UpdateMenuSounds(bool visible) {
  static bool sWasVisible = false;
  static ImGuiID sPrevActive = 0;
  static ImGuiID sPrevNav = 0;
  if (visible != sWasVisible) {
    sWasVisible = visible;
    sPrevActive = sPrevNav = 0;
    // A back press that closes the overlay is the close, not a second sound: this branch returns
    // before the back check below, and the close ignores the rate limit.
    PlayMenuSound(visible ? kMenuOpen : kMenuClose, true);
    return;
  }
  if (!visible || ImGui::GetCurrentContext() == nullptr) {
    return;
  }
  ImGuiContext& g = *ImGui::GetCurrentContext();
  const ImGuiID active = g.ActiveId;
  const ImGuiID nav = g.NavId;
  bool pressed = active != 0 && active != sPrevActive;
  if (pressed && g.ActiveIdWindow != nullptr) {
    // Dragging a window by its title, or a scrollbar, is not a choice.
    ImGuiWindow* window = g.ActiveIdWindow;
    pressed = active != window->MoveId && active != ImGui::GetWindowScrollbarID(window, ImGuiAxis_X) &&
              active != ImGui::GetWindowScrollbarID(window, ImGuiAxis_Y);
  }
  const bool moved = nav != 0 && nav != sPrevNav && g.NavCursorVisible && active == 0;
  const bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
  sPrevActive = active;
  sPrevNav = nav;
  if (back) {
    PlayMenuSound(kMenuBack);
  } else if (pressed) {
    PlayMenuSound(kMenuChoose);
  } else if (moved) {
    PlayMenuSound(kMenuMove);
  }
}

// Phones report a density of roughly 3, which leaves ImGui's default 13px font
// unreadably small, so scale the overlay to match the display. The scale is not
// known on the first frame, so keep watching for it instead of latching once.
void UpdateUiScale() {
  if (ImGui::GetCurrentContext() == nullptr) {
    return;
  }
  static bool sInitialized = false;
  if (!sInitialized) {
    sInitialized = true;
    // The overlay has to size itself to the scaled font, so do not restore a
    // window size remembered from a previous, smaller run.
    ImGui::GetIO().IniFilename = nullptr;
    // Before any scaling, so the scaling applies to these sizes too. Both
    // layouts use it, so switching layout needs no restyle.
    ApplyTouchStyle(ImGui::GetStyle());
  }
  SDL_Window* window = MainWindow();
  if (window == nullptr) {
    return;
  }
  float uiScale;
#if defined(__vita__)
  // 0.46.0 test 88: the Vita's one screen never changes its density or its scale, and each is an SDL
  // call behind SDL's locks (this step was 0.16 to 0.43 ms a frame in test 87's sections): once SDL has
  // given both, the scale they make is kept, the same every frame after as it would have been.
  if (sVitaKnownUiScale > 0.f) {
    uiScale = sVitaKnownUiScale;
  } else
#endif
  {
    // The overlay works in window coordinates, which on iOS and macOS are points already scaled up by
    // the pixel density (ImGui's framebuffer scale), so take only the remaining content scale.
    const float pixelDensity = SDL_GetWindowPixelDensity(window);
    const float windowScale = SDL_GetWindowDisplayScale(window);
    const float displayScale = windowScale / (pixelDensity > 0.f ? pixelDensity : 1.f);
    uiScale = std::clamp(displayScale, 1.f, 4.f);
#if defined(__vita__)
    if (pixelDensity > 0.f && windowScale > 0.f) {
      sVitaKnownUiScale = uiScale;
    }
#endif
  }
  if (uiScale == sUiAppliedScale) {
    return;
  }
  const float ratio = uiScale / sUiAppliedScale;
  sUiAppliedScale = uiScale;
  ImGui::GetStyle().ScaleAllSizes(ratio);
  ImGui::GetIO().FontGlobalScale *= ratio;
}

void RequestToggle() { sToggleRequested.store(true, std::memory_order_release); }

static std::atomic<bool> sGpuSelfTestRequested{false};

void RequestGpuSelfTest() { sGpuSelfTestRequested.store(true, std::memory_order_release); }

// The test leaves its own GX state behind: drop the game's cached copy of it, and put back the copy
// clear colour its efb-clear-copy case sets (the game sets it rarely, so it isn't re-sent every frame).
void RestoreGxAfterGpuSelfTest() {
  CGX::ResetGXStatesFull();
  CGraphics::SetViewMatrix();
  CGraphics::PortResendCopyClear();
}

void RunGpuSelfTestIfRequested() {
  // Pipelines compile asynchronously and a draw is skipped until its pipeline is ready, so a request first
  // runs a silent warm-up pass that waits for the test's own pipelines (selftest.cpp), then the logged pass.
  enum class Stage { Idle, WarmingUp };
  static Stage stage = Stage::Idle;
  static unsigned waited = 0;
  static unsigned frames = 0;
  static unsigned warmUps = 0;
  static const bool envRun = port::EnvFlag("MP_GPU_SELFTEST");
  if (envRun && ++frames == 120) {
    RequestGpuSelfTest();
  }
  bool runReal = false;
  if (stage == Stage::WarmingUp) {
    if (aurora_gpu_selftest_pending()) {
      return;
    }
    // The warm-up's lookups waited for every case's pipeline, so the logged pass cannot lose a draw:
    // a couple of frames between the passes is all that is left to do.
    if (++waited < 2) {
      return;
    }
    // The PS Vita builds a new material's program over some frames (its draws fixed-function till
    // then): the warm-up is drawn again, 20 frames apart, until all of its draws had theirs, some
    // 15 tries at most (0.46.0 test 134). Elsewhere a warm-up waits for its pipelines: once does.
    if (!aurora_gpu_selftest_warm() && warmUps < 15) {
      if (waited < 20) {
        return;
      }
      if (aurora_gpu_selftest_run(true)) {
        ++warmUps;
        waited = 0;
        RestoreGxAfterGpuSelfTest();
      }
      return;
    }
    stage = Stage::Idle;
    runReal = true;
  } else if (sGpuSelfTestRequested.exchange(false, std::memory_order_acq_rel)) {
    if (aurora_gpu_selftest_run(true)) {
      stage = Stage::WarmingUp;
      waited = 0;
      warmUps = 1;
      RestoreGxAfterGpuSelfTest();
    }
    return;
  }
  if (runReal && aurora_gpu_selftest_run(false)) {
    RestoreGxAfterGpuSelfTest();
  }
}

#ifdef __vita__
// A character of the system keyboard's text as the field's flags let typing through (ImGui's
// InputTextFilterCharacter, its named filters: the field is single-line, and none here filters by
// callback): false to leave it out.
static bool FilterTypedCharacter(unsigned int& c, ImGuiInputTextFlags flags) {
  if (c < 0x20 || c == 127 || (c >= 0xE000 && c <= 0xF8FF)) {
    return false;
  }
  if ((flags & (ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_CharsHexadecimal |
                ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_CharsNoBlank |
                ImGuiInputTextFlags_CharsScientific | ImGuiInputTextFlags_LocalizeDecimalPoint)) == 0) {
    return true;
  }
  const auto point = static_cast< unsigned int >(ImGui::GetPlatformIO().Platform_LocaleDecimalPoint);
  if ((flags & (ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_CharsScientific |
                ImGuiInputTextFlags_LocalizeDecimalPoint)) != 0 && (c == '.' || c == ',')) {
    c = point;
  }
  if ((flags & (ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_CharsScientific |
                ImGuiInputTextFlags_CharsHexadecimal)) != 0 && c >= 0xFF01 && c <= 0xFF5E) {
    c = c - 0xFF01 + 0x21; // full width to half width
  }
  const bool digit = c >= '0' && c <= '9';
  const bool arithmetic = c == point || c == '-' || c == '+' || c == '*' || c == '/';
  if ((flags & ImGuiInputTextFlags_CharsDecimal) != 0 && !digit && !arithmetic) {
    return false;
  }
  if ((flags & ImGuiInputTextFlags_CharsScientific) != 0 && !digit && !arithmetic && c != 'e' && c != 'E') {
    return false;
  }
  if ((flags & ImGuiInputTextFlags_CharsHexadecimal) != 0 && !digit && !(c >= 'a' && c <= 'f') &&
      !(c >= 'A' && c <= 'F')) {
    return false;
  }
  if ((flags & ImGuiInputTextFlags_CharsUppercase) != 0 && c >= 'a' && c <= 'z') {
    c += static_cast< unsigned int >('A' - 'a');
  }
  if ((flags & ImGuiInputTextFlags_CharsNoBlank) != 0 && (c == ' ' || c == '\t' || c == 0x3000)) {
    return false;
  }
  return true;
}

// The active field's text made `text` (filtered as typing it would be, cut to the field's buffer
// at a character's end), everything selected: the field copies its edit buffer to its own at its
// next frame, before Enter releases it (InputTextEx applies the live buffer, then lets go).
static void SetFieldText(ImGuiInputTextState& state, const char* text) {
  const int capacity = std::max(state.BufCapacity - 1, 0);
  std::string filtered;
  for (const char* s = text; *s != '\0';) {
    unsigned int c = 0;
    s += ImTextCharFromUtf8(&c, s, nullptr);
    if (!FilterTypedCharacter(c, state.Flags)) {
      continue;
    }
    char utf8[5] = {};
    ImTextCharToUtf8(utf8, c);
    const size_t length = std::strlen(utf8);
    if (filtered.size() + length > static_cast< size_t >(capacity)) {
      break;
    }
    filtered += utf8;
  }
  const int length = static_cast< int >(filtered.size());
  if (state.TextA.Size < length + 1) {
    state.TextA.resize(length + 1);
  }
  std::memcpy(state.TextA.Data, filtered.c_str(), static_cast< size_t >(length) + 1);
  state.TextLen = length;
  state.SelectAll();
  state.CursorClamp();
  state.CursorFollow = true;
  state.CursorAnimReset();
}

// The Vita has no keyboard. A text field that becomes active (the settings search, a seed, an
// address, a room filter, a colour's hex) opens the system's, which Aurora draws over the frame;
// while it is up, and until the button that closed it is let go, the pad does not reach the
// overlay. Closed with its text (Enter, or its close button, as SDL's own Vita keyboard takes it),
// the text is put in the field and Enter closes the field; no text could be had, the field closes
// as it was. SDL used to open the system keyboard itself without vitaGL ever drawing it, and the
// field waited for typing that could not come: the search box held on to the pad, and the overlay
// could not be left (tallon7). Until 0.42.0 test 15 the text went in as key presses (select all,
// the characters, Enter), and in this ImGui what was typed did not register (the user: "whatever I
// type just doesn't register"); the field's edit buffer is now set directly. True while the
// overlay should not see the pad.
static bool UpdateSystemKeyboard(bool padHeld) {
  enum class Step { Idle, Up, Applying, Releasing };
  static Step sStep = Step::Idle;
  static ImGuiID sField = 0;
  static int sFrames = 0;
  ImGuiContext& g = *ImGui::GetCurrentContext();
  ImGuiIO& io = ImGui::GetIO();
  switch (sStep) {
  case Step::Idle: {
    const ImGuiInputTextState* state = io.WantTextInput ? ImGui::GetInputTextState(g.ActiveId) : nullptr;
    if (state == nullptr) {
      return false;
    }
    const std::string text(state->TextA.Data, static_cast< size_t >(state->TextLen));
    if (!aurora_open_system_keyboard(text.c_str(), static_cast< uint32_t >(std::max(state->BufCapacity - 1, 1)))) {
      ImGui::ClearActiveID(); // no keyboard: the field must not wait for one
      return false;
    }
    sField = g.ActiveId;
    sStep = Step::Up;
    return true;
  }
  case Step::Up: {
    static char sText[3 * 2048 + 1];
    const int result = aurora_system_keyboard_result(sText, sizeof(sText));
    if (result == 0) {
      return true;
    }
    ImGuiInputTextState* state = ImGui::GetInputTextState(sField);
    const bool active = g.ActiveId == sField && state != nullptr;
    if (active && result > 0) {
      SetFieldText(*state, sText);
      io.AddKeyEvent(ImGuiKey_Enter, true);
      io.AddKeyEvent(ImGuiKey_Enter, false);
    } else if (active) {
      ImGui::ClearActiveID();
    }
    PortLog::Write("port: system keyboard %s (%zu bytes)%s\n", result > 0 ? "closed with its text" : "cancelled",
                   result > 0 ? std::strlen(sText) : size_t{0},
                   active ? "" : "; the field it was opened for had closed meanwhile");
    sStep = Step::Applying;
    sFrames = 0;
    return true;
  }
  case Step::Applying:
    // The keys land over a few frames. A field still active after them (one that takes the focus
    // back after Enter) is closed, so the keyboard does not come straight back.
    if (g.ActiveId == sField && ++sFrames < 30) {
      return true;
    }
    if (g.ActiveId == sField) {
      ImGui::ClearActiveID();
    }
    sStep = Step::Releasing;
    [[fallthrough]];
  case Step::Releasing:
    if (padHeld) {
      return true;
    }
    sStep = Step::Idle;
    return false;
  }
  return false;
}
#endif

void UpdateControllerNav() {
  EnsureInitialized();
  // Registered here rather than in EnsureInitialized so the event system is only
  // touched from the game thread; the Java visibility query can reach that
  // initialization from the UI thread.
  static bool sEventWatchRegistered = false;
  if (!sEventWatchRegistered) {
    sEventWatchRegistered = true;
    SDL_AddEventWatch(debug_event_watch, nullptr);
#if defined(PORT_TOUCH_OVERLAY)
    InstallTouchOverlay();
#endif
  }
  {
    PORT_ZONE_TIMED("frame: UI scale and theme");
    UpdateUiScale();
    ApplyThemeIfChanged();
  }
#if !defined(__vita__)
  // The Vita's own pad is its only one, on port 0 already; asking would be an SDL call (some
  // 20 us there) on each frame a stick moves.
  TakePadPortForLastUsed();
#endif
  // The Steam Controller's and Deck's own reports (gyro and back buttons) first, so the polls
  // after this read this frame's.
  PortSteamTriton::Update();
  {
    PORT_ZONE_TIMED("frame: Port actions (PollPortActions)");
    PortInputDevices::PollPortActions();
  }
  if (sToggleRequested.exchange(false, std::memory_order_acq_rel)) {
    Toggle();
  }
  if (const int hotkey = sSaveStateHotkey.exchange(0, std::memory_order_acq_rel);
      hotkey != 0 && sSaveStateHotkeys) {
    if (hotkey == 1) {
      PortSaveState::RequestSave(PortSaveState::SelectedSlot());
    } else {
      PortSaveState::RequestLoad(PortSaveState::SelectedSlot());
    }
  }
  sOverlayVisible.store(sVisible, std::memory_order_release);
  sTouchColorsFlag.store(sInput.touchColors, std::memory_order_release);
  sTouchLabelsFlag.store(sInput.touchLabels, std::memory_order_release);
  sTouchTurboFlag.store(sInput.touchTurbo && !sOriginalExperience, std::memory_order_release);
  sTouchFloatingStickFlag.store(sInput.touchFloatingStick, std::memory_order_release);

  ImGuiIO& io = ImGui::GetIO();
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
  // ImGui applies one change per key and frame and holds everything queued
  // behind a second one. Whatever queues changes faster than that stalls the
  // overlay's input until it stops, and then the backlog replays. Nothing
  // should; if something does, take the queue in one go and say so.
  {
    const int queued = ImGui::GetCurrentContext()->InputEventsQueue.Size;
    io.ConfigInputTrickleEventQueue = queued <= 64;
    static uint64_t sLastLogNs = 0;
    const uint64_t now = SDL_GetTicksNS();
    if (queued > 64 && (sLastLogNs == 0 || now - sLastLogNs > 2000000000ull)) {
      sLastLogNs = now;
      PortLog::Write("metroid_prime_port: %d overlay input events were queued; flushed\n", queued);
    }
  }
  // The SDL3 backend calls SDL_ShowCursor on every NewFrame, and the main loop
  // hides the cursor again during play, so it flickered wherever relative
  // mouse mode wasn't hiding it (Android, menus, cutscenes). Let the backend
  // own the cursor only while the overlay is open.
  if (sVisible) {
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
  } else {
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
  }

  // This is the only writer of the gamepad keys (Aurora turns the backend's
  // own pad polling off): a second one that disagrees about a key, as the
  // backend did with a stick held as a d-pad or with another pad than the
  // player's, queues two changes a frame where ImGui applies one.
  const s32 padIndex = PADGetIndexForPort(PAD_CHAN0);
  SDL_Gamepad* pad = PADGetSDLGamepadForIndex(padIndex >= 0 ? static_cast< u32 >(padIndex) : 0);
  // The pad is read as the PAD calls read it (PADGetGamepadButton, PADGetGamepadAxis): the Vita
  // takes these 40 or so reads a frame from one read of the pad an event pump, where SDL's own
  // calls cost about 20 us each (1.2 ms a frame here in 0.42.0 test 6).
#ifdef __vita__
  const auto anyHeld = [pad] {
    for (int button = 0; pad != nullptr && button < SDL_GAMEPAD_BUTTON_COUNT; ++button) {
      if (PADGetGamepadButton(pad, button)) {
        return true;
      }
    }
    return false;
  };
  const bool keyboard = UpdateSystemKeyboard(anyHeld());
#else
  constexpr bool keyboard = false;
#endif
  // While the Controls tab captures a pad input, the pad binds instead of
  // navigating (releasing everything here also ends any nav press in progress).
  // A pad that went away releases everything the same way, as does the Vita's
  // system keyboard while it is up.
  const bool capturing = pad == nullptr || PortInputRemap::Capturing() || keyboard;
  const auto held = [pad, capturing](SDL_GamepadButton button) {
    return !capturing && PADGetGamepadButton(pad, button) != FALSE;
  };
  const auto axis = [pad, capturing](SDL_GamepadAxis a) {
    return capturing ? Sint16{0} : static_cast< Sint16 >(PADGetGamepadAxis(pad, a));
  };
  constexpr Sint16 kStickThreshold = 16000;
  io.AddKeyEvent(ImGuiKey_GamepadDpadUp,
                 held(SDL_GAMEPAD_BUTTON_DPAD_UP) || axis(SDL_GAMEPAD_AXIS_LEFTY) < -kStickThreshold);
  io.AddKeyEvent(ImGuiKey_GamepadDpadDown,
                 held(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || axis(SDL_GAMEPAD_AXIS_LEFTY) > kStickThreshold);
  io.AddKeyEvent(ImGuiKey_GamepadDpadLeft,
                 held(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || axis(SDL_GAMEPAD_AXIS_LEFTX) < -kStickThreshold);
  io.AddKeyEvent(ImGuiKey_GamepadDpadRight,
                 held(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || axis(SDL_GAMEPAD_AXIS_LEFTX) > kStickThreshold);
  // ImGui activates with FaceDown and cancels with FaceRight. On a Nintendo
  // pad (A on the right, as the game's default mapping there) confirm on A.
  const PADControllerType padType = pad != nullptr ? PADGetControllerTypeForIndex(0) : PAD_TYPE_UNKNOWN;
  const bool nintendo = padType == PAD_TYPE_SWITCH_PROCON || padType == PAD_TYPE_JOYCON_PAIR;
  io.AddKeyEvent(ImGuiKey_GamepadFaceDown, held(nintendo ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH));
  io.AddKeyEvent(ImGuiKey_GamepadFaceRight, held(nintendo ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST));
  io.AddKeyEvent(ImGuiKey_GamepadFaceLeft, held(nintendo ? SDL_GAMEPAD_BUTTON_NORTH : SDL_GAMEPAD_BUTTON_WEST));
  io.AddKeyEvent(ImGuiKey_GamepadFaceUp, held(nintendo ? SDL_GAMEPAD_BUTTON_WEST : SDL_GAMEPAD_BUTTON_NORTH));
  io.AddKeyEvent(ImGuiKey_GamepadL1, held(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER));
  io.AddKeyEvent(ImGuiKey_GamepadR1, held(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER));
}

void Toggle() {
  EnsureInitialized();
  // Metroid Prime Demo has no port menu: it does not open, whatever asks.
  if (!sVisible && Demo()) {
    return;
  }
  sVisible = !sVisible;
  SetMouseCaptured(false);
  // A press that never got its release (seen on the Android tablet with a mouse
  // while the pointer was captured) leaves ImGui holding the button, and every
  // later tap is ignored. Opening the overlay drops held mouse buttons and keys,
  // as a focus loss would.
  if (sVisible && ImGui::GetCurrentContext() != nullptr) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddFocusEvent(false);
    io.AddFocusEvent(true);
  }
}

// What a setting does (kInlineHelp: printed under it on Android, a tooltip elsewhere).
void ItemHelp(const char* text) {
  if (kInlineHelp) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
  } else if (ImGui::BeginItemTooltip()) {
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
  }
}

// SameLine, except after an ItemHelp that printed its text on Android.
void SameLineAfterHelp() {
  if (!kInlineHelp) {
    ImGui::SameLine();
  }
}

// Rows the Original experience overrides: shown with their saved values, which
// come back when it's turned off.
bool BeginOriginalLocked() {
  if (!sOriginalExperience) {
    return false;
  }
  ImGui::TextDisabled("Original experience is on: these keep their values for later.");
  ImGui::BeginDisabled();
  return true;
}

void EndOriginalLocked(bool locked) {
  if (locked) {
    ImGui::EndDisabled();
  }
}

} // namespace PortDebug
