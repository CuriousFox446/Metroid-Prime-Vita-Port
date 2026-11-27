#pragma once

#include <cstdint>
#include <string>

class CStateManager;

// The probe run (0.46.0 test 74), as the Metroid Prime 2 Vita port has one: with a file probe.txt in
// the user folder (ux0:data/MetroidPrime/ on the Vita), the game takes that run's MP_ settings, can
// continue a save by itself (MP_PROBE_CONTINUE) and follows the file's route of console lines
// (warps above all), timing each of its sections; the log's [probe] lines then compare room by room
// and build by build. Without the file the game starts as ever. port_probe.cpp says what the file
// holds; docs/probe.txt is a sample route.
namespace PortProbe {

// At start, before anything reads the environment (the Vita's vitaSetup): <userDir>/probe.txt, if
// there is one. Its settings go into the environment for this run; its route is kept for Frame.
void Load(const std::string& userDir);
// Whether a probe file was read. A probe run saves no settings and no quick resume state, so its
// warps and switches never become the next normal start's.
bool Active();
// MP_PROBE_CONTINUE: the save slot (1 to 3) the front end continues from by itself; 0 for none. An
// empty slot starts a new game there instead (0.46.0 test 76; nothing is saved till a save station).
int ContinueSlot();
// MP_PROBE_WORLD=<MLVL>,<MREA> (hex): where that new game starts, as the Metroid Prime 2 probe's
// MP2_WORLD boots straight into a room; false when unset.
bool StartWorld(uint32_t& world, uint32_t& area);

// Each game update (CStateManager::Update, the game thread): counts them, and how many in a row were
// played (running, not in a cutscene), which the route's `settle` waits for.
void GameUpdate(const CStateManager& mgr);

// Once a frame at its work's end (the main loop, the game thread): the clock's readings at its parts'
// ends (SDL_GetTicksNS) and the ticks it ran. Runs the route's steps that are due, and adds the frame
// to the open section.
struct FrameTimes {
  uint64_t start = 0;      // the loop's start
  uint64_t input = 0;      // the input and events done
  uint64_t tick = 0;       // the ticks done
  uint64_t beginScene = 0; // BeginScene's wait for the render worker done (presented frames)
  uint64_t draw = 0;       // the draw done
  uint64_t idle = 0;       // the loader's idle time done
  uint64_t endScene = 0;   // EndScene done
  uint64_t end = 0;        // the frame's work done
  unsigned ticks = 0;
  bool presented = false;
};
void Frame(const FrameTimes& times);

// Parts of the picture left out (the console's `skip`, for a probe's sections that measure what each
// costs): their drawing is skipped while set. For this run only, never saved.
enum Skip : unsigned {
  kSkipMinimap = 1u << 0,   // the HUD's minimap (CAutoMapper::Draw in the HUD, not the map screen)
  kSkipHud = 1u << 1,       // the HUD (CSamusHud::Draw)
  kSkipEnvFx = 1u << 2,     // snow and rain (CEnvFxManager::Render)
  kSkipParticles = 1u << 3, // particle systems (CElementGen::Render)
  kSkipGun = 1u << 4,       // the arm cannon and the left arm (CPlayerGun::Render)
};
inline unsigned gSkips = 0;
inline bool Skipped(Skip what) { return (gSkips & what) != 0; }

} // namespace PortProbe
