#pragma once

// The first-person arm cannon closed for third person (0.46.0 test 123).
//
// With Video > "Third-person cannon moves" (third_person_cannon_moves, test 122) third person draws
// the current beam's first-person gun, which is modelled only where the first-person camera looks:
// its outer right side and much of its underside have no faces (Prime's own gun lacks 19% of its
// cutscene cannon's surface, Corruption's 15%), so the cannon showed its inside there. The user's
// idea, the right side being the one first person never sees: the gun's own left side mirrored about
// the barrel (x = 0 of the gun's space, where its nozzles and rings are centred) wherever the right
// has nothing, each mirrored triangle drawn in its source's surface (the same material and UVs, the
// mirrored positions and normals as new vertices), riding on the weights of the gun's nearest vertex,
// or on the part that opens for missiles when it lies on one. First person never sees the added
// triangles: those facing its eye are never added, and the rest are culled as back faces there.
//
// PortCannonFill::Mirror is the model work, on bytes alone (the tests and tools run it);
// port_cannon_fill_disc.cpp makes the guns the game will load once, into
// <user folder>/generated/cannon-fill/, and serves them as a generated layer over the mods.

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "port_dread_reskin.h"
#include "port_mods.h"

namespace PortCannonFill {

// Bumped whenever Mirror's result changes: the cache is made again.
constexpr int kVersion = 1;

struct Stats {
  size_t triangles = 0;    // the model's, as drawn
  size_t added = 0;        // mirrored triangles added
  size_t riding = 0;       // of those, riding on a part that opens for missiles
  size_t vertices = 0;     // vertices added (positions and normals alike)
  double share = 0.0;      // the mirrored triangles found missing, by area, over all the model's
  bool closed = false;     // nothing worth adding: the model is left as it is
};

// `cmdl` (a Prime CMDL, version 2) skinned by `cskr` on `skeleton` (the gun's CINF, for the names of
// the parts that open) with its missing side mirrored in. A mirrored triangle is missing when, of its
// centre and the three points halfway to its corners, fewer than two meet a surface of the model
// within 8 mm behind or 2 cm in front along its normal (in the gun's own units). Under 3% of the
// area missing, the model counts as closed already (a mod's own complete cannon): stats.closed,
// the outputs left empty. False with *error when the model or skin is not one this reads (direct
// or 8-bit position or normal indices, matrix indices, base indices, a skin not covering its
// positions); the caller then keeps the model as it is.
bool Mirror(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
            std::vector<uint8_t>& outCmdl, std::vector<uint8_t>& outCskr, Stats& stats, std::string* error);

// The loader's part (PortMods, after every mod and generated layer has its resources): Prime's arm
// cannon and the Echoes cannon variant, each from the mod that serves it or the disc, made once into
// generated/cannon-fill/<model id>/ under a stamp of kVersion, the disc and the sources' sizes and
// CRCs, and served in place of their sources. Logs what it does; leaves `loose` as it is for a
// cannon that cannot be read or is closed already.
void Collect(std::map<std::pair<uint32_t, uint32_t>, PortMods::LooseResource>& loose);

}  // namespace PortCannonFill
