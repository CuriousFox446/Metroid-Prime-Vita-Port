#pragma once

// The first-person arm cannon closed for third person (0.46.0 tests 123-124).
//
// With Video > "Third-person cannon moves" (third_person_cannon_moves, test 122) third person draws
// the current beam's first-person gun, which is modelled only where the first-person camera looks:
// its outer right side and much of its underside have no faces (Prime's own gun lacks 19% of its
// cutscene cannon's surface, Corruption's 15%), so the cannon showed its inside there. The user's
// idea, the right side being the one first person never sees: the gun's own left side mirrored about
// the barrel (x = 0 of the gun's space, where its nozzles and rings are centred). Test 123 mirrored
// it in only where the right had nothing, which left the right's own differing parts; since test 124
// (the user on ped-suit's cannon: "still not perfectly symmetrical") the right half is made the mirror
// of the left whole: each triangle of the left half mirrored (the same material and UVs, the mirrored
// position and normal as new vertices, each joint of its weights swapped for its mirror partner, so
// the parts that open for missiles open alike on both sides), the right's own triangles kept where a
// mirror matches them and taken out where none does. First person stays as it was: nothing facing its
// eye is taken out, and a mirror facing it goes in only where the model has nothing and the eye sees
// none of it (the rest face away from it, culled as back faces there).
//
// PortCannonFill::Mirror is the model work, on bytes alone (the tests and tools run it);
// port_cannon_fill_disc.cpp makes the guns the game will load once, into
// <user folder>/generated/cannon-fill/, and serves them as a generated layer over the mods.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "port_dread_reskin.h"
#include "port_mods.h"

namespace PortCannonFill {

// Bumped whenever Mirror's, LiveBarrel's or StaticBarrel's result changes: the cache is made again.
// 1: test 123, the left side mirrored in where the right had nothing.
// 2: test 124, the right half the mirror of the left.
// 3: test 124, the barrels.
// 4: test 125, the first-person guns' muzzle the Power Beam's cutscene cannon's.
// 5: test 126, each petal closed between its shell and the bore.
constexpr int kVersion = 5;

// The first-person gun's model space -> GUN_LCTR's at the third-person body's scale, row by row
// (port_third_person_body.cpp's FirstPersonToGun: fitted on Corruption's PED pair, its first-person
// cannon onto its logbook one, 1.3 cm rms), and that scale (its kBodyScale). The cutscene cannon is
// drawn at GUN_LCTR at that scale, so its model space is GUN_LCTR's divided by it.
constexpr float kFirstPersonToGun[12] = {0.0028572f, 1.9205095f, -0.0671423f, -0.1711159f,
                                         0.0014753f, 0.0671402f,  1.9205111f, -0.0075155f,
                                         1.9216823f, -0.0029070f, -0.0013746f, 0.0045395f};
constexpr float kBodyScale = 1.799f;

struct Stats {
  size_t triangles = 0;    // the model's, as drawn
  size_t added = 0;        // mirrored triangles added
  size_t removed = 0;      // the right half's own triangles taken out
  size_t vertices = 0;     // vertices added (positions and normals alike)
  size_t weldedSame = 0;   // mirrored vertices placed on a kept one of the same weights
  size_t weldedOther = 0;  // or of other weights
  double share = 0.0;      // the area added and taken out, over all the model's
  bool closed = false;     // symmetric already: the model is left as it is
};

// `cmdl` (a Prime CMDL, version 2) skinned by `cskr` on `skeleton` (the gun's CINF: its joints'
// places and names pair them across the barrel) with its right half (+x) made the mirror of its left.
// A left triangle (every corner at x <= 1 mm, not all on the plane) is mirrored; a mirrored vertex
// lands on a kept vertex of the right half or the plane within 1.5 mm (3 mm of the same partnered
// weights), so the two meet without a crack; a right triangle with a vertex that near each corner of a
// mirror stays (so a mirrored cannon matches its mirrors), one no mirror matches goes unless it faces
// the first-person eye. A mirror facing the eye goes in only where, of its centre
// and the three points halfway to its corners, fewer than two meet a surface of the model within 8 mm
// behind or 2 cm in front along its normal, and the eye at rest (pitched -10 to 50 degrees) sees none
// of it. Under 0.5% of the area changed, the model counts as symmetric already (a mod's own mirrored
// cannon): stats.closed, the outputs left empty. False with *error when the model, skin or skeleton is
// not one this reads (direct or 8-bit position or normal indices, matrix indices, base indices, a skin
// not covering its positions, joints without mirror partners); the caller then keeps the model as it
// is.
bool Mirror(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
            std::vector<uint8_t>& outCmdl, std::vector<uint8_t>& outCskr, Stats& stats, std::string* error);

// The barrels (test 124, the user on the PED cannon's muzzle: "Make the barrels not flat", then "I
// want all three arm cannon barrels to render and not just be a flat texture"). Every cannon's bore
// was flat: the first-person guns (Prime's, Echoes', Corruption's) have none at all, their four
// nozzle petals being outer shells only, so the muzzle showed through to what lay behind (the
// shells' backs since test 124's insides); the cutscene and pause screen cannons have a smooth tube
// painted with slanted stripes. Both get a ribbed bore of their own: ribs as rings, each a groove,
// a flat top 35-65% along it and the next groove, the top moved in towards the axis.
struct BarrelStats {
  size_t vertices = 0;        // added
  size_t triangles = 0;       // added
  size_t removed = 0;         // the old bore's walls taken out (StaticBarrel)
  size_t surfaces = 0;        // added (LiveBarrel)
  size_t lines = 0, kept = 0;   // the old bore's lines, and its walls kept beside openings (StaticBarrel)
  size_t ribs = 0;
  uint32_t wallMaterial = 0;
  size_t uvHits = 0;          // LiveBarrel: rings given their petal's outside's texture coordinates
  int capLuminance = -1;      // LiveBarrel: the cap's texel (0-255), -1 when it took the back ring's
  double front = 0, inner = 0, outer = 0;  // LiveBarrel: the petals' front (y), their front edge's radii
  double length = 0, radius = 0;  // the bore's mean length and radius (LiveBarrel: its radius at its front)
  size_t muzzle = 0;          // LiveBarrel: the cutscene cannon's muzzle triangles copied (0: a flat face of its own)
  size_t rimCorners = 0;      // LiveBarrel: their outer corners, each put on a petals' front corner
  std::string muzzleWhy;      // LiveBarrel: why it has none, when it was given one
  int fadeLight = -1;         // LiveBarrel: the walls' fade's light texel (0-255), -1 without the fade
  size_t closed = 0;          // LiveBarrel: petals closed between their shell and the bore (test 126)
  size_t closing = 0;         // LiveBarrel: those closing walls' triangles (in `triangles` too)
  std::string closedWhy;      // LiveBarrel: why a petal wasn't, when one wasn't
  size_t banded = 0;          // LiveBarrel: petals whose closing walls carry the copied face's bands
  size_t bands = 0;           // and how many (0: the walls textured as the outside)
  size_t plug = 0;            // LiveBarrel: the plug's triangles (in `triangles` too; 0: none)
  std::string plugWhy;        // LiveBarrel: why it has none
};

// The first-person gun's (after Mirror, or as it is when that finds it closed): a bore inside its
// four nozzle petals (gNoz{Top,Bot}{Right,Left}_SDK), 15 cm long from 0.5 mm behind their front,
// 0.5 mm inside their front edge's least radius, with 10 ribs 3.5 mm high; a front face from it out
// to the petals' outer edge, closing their shells' fronts; and a cap at its back. In quarters, one a
// petal, each on its petal's joint alone (one new skin run each), so the bore opens with the petals.
// Its vertex records copy one of their petal's (its vertex nearest the middle of its outside: its
// material); each ring's texture coordinates are those of the petal's outside straight out from the
// axis at the quarter's middle at that depth (every map of the material), so the barrel's metal, its
// panels and their seams carry on inside; the front face takes the front ring's. The cap takes the
// darkest texel of the material's first texture (CMPR, read through `texture`; one whose 3x3
// neighbourhood is opaque and as dark), so the bore ends in shadow, not a lit disc; the back ring's
// when that texture can't be had or read. Its surfaces are tagged PortVisorMesh::kThirdPerson: first
// person (whose camera never looks into the barrel) draws as it did, only the third-person cannon
// (CCubeModel::PortSetCannonInsides) draws them. False with *error for a gun this doesn't read (as
// Mirror, and one without the petal joints, normals not indexed with their positions); the caller
// then keeps the gun without a barrel.
//
// Since test 125 (the user on ped-suit's cannon, "Third-person cannon moves" on and off: "Can you
// make the muzzle consistent?") the muzzle is `muzzle`'s, the Power Beam's cutscene cannon as the
// game would load it, when that has one this can read: its muzzle face (the front face, the step and
// the ring inside it: the triangles within 6 mm of the petals' front plane facing forward, placed
// through kFirstPersonToGun) is copied with its normals and its first map's texture coordinates
// (into every map of the petal's material: the guns' first texture and the cutscene cannons' share
// one layout), a quarter on each petal, and fitted onto the petals' front edge with no crack: moved
// and scaled across the barrel to the petals' front corners nearest its outer corners in angle, its
// front on theirs, its outer corners then on those corners themselves (stats.rimCorners). The bore
// then starts at the face's inner edge (3.5 cm out, where the petals' own opening is 4.7 cm) and
// widens down its length as the cutscene cannons' bores do (by 0.034 of it), with their ribs' spacing
// and height at the fit's scale; its walls fade along their length from a light texel of the
// material's first texture towards a black one beside it as the cutscene bores fade on their stripe
// texture's three (to 64/92 of the light halfway, black at the back), and the cap takes that black
// texel. Without such a face (stats.muzzleWhy) the muzzle stays test 124's; without a fade in the
// texture the walls are textured as test 124's.
//
// Since test 126 (the user on ped-suit's cannon open for missiles: "gaps that needs to be covered")
// each petal is closed: its shell is open towards the axis (its outside, back and sides bent in to
// 4.7-5.4 cm from it, nothing nearer), so the bore's quarter left a slot 1-1.7 cm deep along each side
// and across the back, which showed the shell's and the bore's insides and the ribs' sawtooth edge
// once the petals turned apart. Three walls on the petal's joint close it, from the bore's first line,
// back ring and last line to the shell's open edge beside them (the edges of the petal's own triangles
// one alone uses, the face's front run left out), each zipped between the two by depth (the sides) or
// angle (the back), on vertices of their own (hard corners between them) (stats.closed,
// stats.closing; a petal whose shell has no such edge stays open, stats.closedWhy). With the copied
// face they carry its profile on round the shell's edge (the user: "matching the sides with front
// muzzle", then "based on the line on the front muzzle, it's not aligned"): its bands across each
// side's line (the inner band, the dark step, the ring: the edges on the line of its triangles in the
// quarter), each wall zipped band by band between lines along the side (from the band's corner on the
// face back to the back ring, its offset out from the bore's grooves as the bore widens) and arcs
// across the back, each band textured as the face at its edges, so the face's lines run straight back
// along the sides (stats.banded, stats.bands); else as the petal's outside straight out from the axis
// at their depth, 5 degrees inside the quarter at the sides. And a plug closes gCenterExt_SDK,
// the tube the petals' backs sit in, whose hollow showed between them: a disc on that joint 4.8 cm
// behind the bore's back (the missile animations slide the tube at most 4.2 cm further than the
// petals), its rim 0.3 mm inside the tube, facing forward, as dark as the cap (stats.plug, else
// stats.plugWhy).
using TextureFetch = std::function<bool(uint32_t id, std::vector<uint8_t>& txtr)>;
bool LiveBarrel(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
                const TextureFetch& texture, const std::vector<uint8_t>& muzzle, std::vector<uint8_t>& outCmdl,
                std::vector<uint8_t>& outCskr, BarrelStats& stats, std::string* error);

// A cutscene or pause screen cannon's (barrel along +x, its muzzle at the greatest x): its bore is
// the material with the most area facing the axis within 30 cm of the muzzle and 8 cm of the axis
// (the middle of what lies within 1 cm of the muzzle); its walls, the triangles of it there facing
// the axis, must make a whole grid of lines (corners at one angle about the axis) and rings. They
// are made again as ribs (one about every 1.5 cm, 6.7% of the bore's mean radius high) along those
// lines, so the bore keeps its taper, its front ring (the muzzle face's edge) and its back ring;
// the cap and the rest stay. The stripes went with the old walls: the new ones fade along their
// length from a light texel of the stripe texture to a black one beside it on the same row, the
// bore's light falling off as before. False with *error when there is no such bore, its texture
// isn't the stripe texture (67245693, ped-suit's copy 4272110A or Echoes' 35E04CE5) or the model is one
// this doesn't read; the caller then keeps the model as it is.
bool StaticBarrel(const std::vector<uint8_t>& cmdl, std::vector<uint8_t>& outCmdl, BarrelStats& stats, std::string* error);

// The loader's part (PortMods, after every mod and generated layer has its resources): Prime's arm
// cannon and the Echoes cannon variant, mirrored (Mirror) and given barrels (LiveBarrel, with the
// Power Beam's cutscene cannon's muzzle and the walls' texture as the game would load them), and the
// five cutscene cannons, the Morph Ball transitions' and the pause screen's four given ribbed bores
// (StaticBarrel) with the Echoes mod's own of them (PortEchoesSuits::kBodyCannons, 0.46.0 test 147),
// each from the mod that serves it or the disc, made once into
// generated/cannon-fill/<model id>/ under a stamp of kVersion, the disc and the sources' sizes and
// CRCs (the muzzle's and the texture's too, checked on later boots), and served in place of their
// sources. Logs what it does; leaves `loose` as it is for a cannon that cannot be read or has nothing
// to change.
void Collect(std::map<std::pair<uint32_t, uint32_t>, PortMods::LooseResource>& loose);

}  // namespace PortCannonFill
