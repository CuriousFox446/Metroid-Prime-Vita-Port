// The arm cannons' barrels made real (port_cannon_fill.h, 0.46.0 tests 124-125): LiveBarrel and
// StaticBarrel, on bytes alone. The disc, the cache and the mods are port_cannon_fill_disc.cpp's.

#include "port_cannon_fill.h"

#include "port_bytes.h"
#include "port_echoes_suits.h"
#include "port_visor_mesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#ifdef PORT_BARREL_DEBUG
#include <cstdio>
#endif
#include <map>
#include <set>
#include <tuple>

namespace PortCannonFill {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kPortBaseMagic = 0x50424958;  // 'PBIX': base indices (CCubeSurface::PortBaseIndices)

// A rib, along its length: the groove, its top's two edges (the next rib's groove ends it).
constexpr double kRibAt[3] = {0.0, 0.35, 0.65};
constexpr bool kRibTop[3] = {false, true, true};

// The live barrel, in the first-person gun's space (the barrel along +y on x = z = 0).
constexpr const char* kPetals[4] = {"gNozTopRight_SDK", "gNozTopLeft_SDK", "gNozBotLeft_SDK", "gNozBotRight_SDK"};
constexpr double kPetalFrom[4] = {0.0, 90.0, 180.0, 270.0};  // each one's quarter: atan2(z, x), degrees on
constexpr int kLiveSteps = 4;          // segments a quarter
constexpr int kLiveRibs = 10;
constexpr double kLiveDepth = 0.15;    // the bore's length behind the petals' front
constexpr double kLiveRib = 0.0035;    // a rib's height
constexpr double kLiveInset = 0.0005;  // the bore and its front face this far inside the petals
constexpr double kLiveFront = 0.003;   // a petal vertex this near its front is on its front edge
constexpr double kRigid = 0.999;       // a vertex with this much of its weight on one joint rides on it
constexpr double kShellWeld = 0.0001;  // test 126: a petal's shell's corners this near are one (its open edge)
constexpr double kSideFace = 5.0;      // degrees: without the copied face, the closing walls textured as the
                                       // outside this far inside the quarter
constexpr double kSideDepth = 0.002;   // and at depths this far inside the shell's front and back
constexpr double kBandLeast = 0.0002;  // with it, the face's bands across a line: none narrower than this,
constexpr double kBandJoin = 0.0002;   // each starting this near where the last ended,
constexpr double kBandClear = 0.0005;  // the lines between them this far clear of the bore's grooves and the shell
// Test 126: the plug across gCenterExt_SDK (the tube the petals' backs sit in, which slides forward as
// they open): this far behind the bore's back. The guns' missile animations move it at most 4.2 cm
// further forward than the petals (Echoes' and ped-suit's opening: 6.8 cm against 2.6-2.9 cm), so it
// stays behind the bore's back in every pose but the shot's recoil (the petals back 12 cm).
constexpr const char* kPlugJoint = "gCenterExt_SDK";
constexpr double kPlugBack = 0.048;
constexpr double kPlugInset = 0.0003;  // its rim this far inside the tube
constexpr int kPlugSteps = 64;         // its rim's corners

// Test 125: the live barrel's muzzle copied from the Power Beam's cutscene cannon (LiveBarrel's
// `muzzle`), placed in the gun's space through kFirstPersonToGun.
constexpr double kMuzzleNear = 0.006;   // its face: triangles with every corner this near the petals' front plane
constexpr double kMuzzleFacing = 0.5;   // facing forward (+y) this much at least
constexpr double kMuzzleLine = 4.0;     // degrees: a face corner this near a line's angle is on it
constexpr double kMuzzleOuter = 0.9;    // a face corner this much of its farthest out is on its outer edge
constexpr double kMuzzleRim = 4.0;      // degrees: an outer corner goes on the petals' front corner this near it
constexpr double kMuzzleWiden = 0.034;  // the bore's radius grows by this much of its length (the cutscene cannons')
constexpr int kFadeDark = 8;            // the walls' fade: its black end, and the texel on from it, at most this
constexpr int kFadeLight = 92;          // its light end as near this as there is (the stripe texture's texel 115)
constexpr double kFadeMiddle = 64.0 / 92.0;  // halfway along, this much of the light (texel 116 of the stripe
                                             // texture's ramp, between 115 and 117)

// The static barrel, in the cutscene cannon's space (the barrel along +x, its muzzle at the model's
// greatest x).
constexpr double kStaticNear = 0.3;      // the bore lies within this depth of the muzzle
constexpr double kStaticRadius = 0.08;   // and this radius of its axis
constexpr double kStaticBoreArea = 0.005;  // at least this much of it faces the axis
constexpr double kStaticAngle = 3.0;     // degrees: a wall corner this near a line's angle is on it
constexpr double kStaticEnds = 0.01;     // every line's front and back this near the first's (its rings lean)
constexpr double kStaticPeriod = 0.015;  // a rib's length
constexpr double kStaticRib = 0.0667;    // a rib's height over the bore's mean radius
// The stripe texture of the cutscene cannons' bores (67245693, ped-suit's copy 4272110A, Echoes' 35E04CE5,
// the same picture): 128 x 64,
// its slanted stripes noisy everywhere (no path through them stays smooth) but its black edge
// (column 117 on). The new walls fade along their length from texel (115, 44), light, through 116 to
// 117, black, on that one row: the light falls off down the barrel with no painted stripe left.
constexpr uint32_t kStripeTextures[] = {0x67245693u, 0x4272110Au, 0x35E04CE5u};
constexpr double kRampU0 = 115.5 / 128.0, kRampU1 = 117.5 / 128.0, kRampV = 44.5 / 64.0;

bool Fail(std::string* error, const std::string& why) {
  if (error != nullptr) {
    *error = why;
  }
  return false;
}

struct V3 {
  double x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double Length(V3 a) { return std::sqrt(Dot(a, a)); }
V3 Unit(V3 a, V3 fallback) {
  const double l = Length(a);
  return l > 1e-12 ? a * (1.0 / l) : fallback;
}

V3 ReadV3(const uint8_t* p) {
  return {double(port::ReadBEFloat(p)), double(port::ReadBEFloat(p + 4)), double(port::ReadBEFloat(p + 8))};
}
void PutFloat(std::vector<uint8_t>& out, double value) {
  const size_t at = out.size();
  out.resize(at + 4);
  port::WriteBEFloat(out.data() + at, float(value));
}
void Put32(std::vector<uint8_t>& out, uint32_t value) {
  const size_t at = out.size();
  out.resize(at + 4);
  port::WriteBE32(out.data() + at, value);
}
void Put16(std::vector<uint8_t>& out, uint16_t value) {
  const size_t at = out.size();
  out.resize(at + 2);
  port::WriteBE16(out.data() + at, value);
}
void Pad32(std::vector<uint8_t>& out) { out.resize((out.size() + 31) & ~size_t(31), 0); }
void PutNormal(std::vector<uint8_t>& out, V3 n, bool shorts) {
  for (const double c : {n.x, n.y, n.z}) {
    if (shorts) {
      Put16(out, uint16_t(int16_t(std::lround(std::clamp(c * 16384.0, -32768.0, 32767.0)))));
    } else {
      PutFloat(out, c);
    }
  }
}
// An array cut to whole elements (its padding off): how many it holds.
size_t Whole(std::vector<uint8_t>& array, size_t element) {
  const size_t n = array.size() / element;
  array.resize(n * element);
  return n;
}
// Bounds (min floats at `lo`, max at `hi`) grown over `p`.
void Grow(uint8_t* lo, uint8_t* hi, V3 p) {
  const double v[3] = {p.x, p.y, p.z};
  for (int a = 0; a < 3; ++a) {
    if (v[a] < port::ReadBEFloat(lo + a * 4)) port::WriteBEFloat(lo + a * 4, float(v[a]));
    if (v[a] > port::ReadBEFloat(hi + a * 4)) port::WriteBEFloat(hi + a * 4, float(v[a]));
  }
}

// A material's vertex records: each attribute's byte in one (-1 without it) and its index's width.
struct Layout {
  size_t size = 0;
  std::array<int, 12> at{};
  std::array<int, 12> width{};
};

bool LayoutOf(const PortEchoesSuits::MaterialSet& set, uint32_t material, Layout& layout, std::string* error) {
  if (material >= set.materials.size()) return Fail(error, "surface material out of range");
  const std::vector<uint8_t>& mat = set.materials[material];
  if (mat.size() < 8) return Fail(error, "material cut short");
  const size_t flagsAt = 8 + size_t(port::ReadBE32(mat.data() + 4)) * 4;
  if (flagsAt + 4 > mat.size()) return Fail(error, "material cut short");
  const uint32_t vaf = port::ReadBE32(mat.data() + flagsAt);
  if (vaf >> 24) return Fail(error, "matrix indices in a display list");
  layout = Layout{};
  for (int i = 0; i < 12; ++i) {
    const uint32_t mode = (vaf >> (2 * i)) & 3;
    layout.at[size_t(i)] = -1;
    if (mode == 1) return Fail(error, "direct vertex attribute");
    if (mode == 0) continue;
    layout.at[size_t(i)] = int(layout.size);
    layout.width[size_t(i)] = int(mode - 1);
    layout.size += mode - 1;
  }
  if (layout.width[0] != 2 || layout.width[1] != 2) return Fail(error, "position or normal indices not 16-bit");
  return true;
}

// A material's textures, by id.
std::vector<uint32_t> TexturesOf(const PortEchoesSuits::MaterialSet& set, uint32_t material) {
  std::vector<uint32_t> out;
  const std::vector<uint8_t>& mat = set.materials[material];
  const uint32_t count = port::ReadBE32(mat.data() + 4);
  for (uint32_t i = 0; i < count && 8 + size_t(i) * 4 + 4 <= mat.size(); ++i) {
    const uint32_t index = port::ReadBE32(mat.data() + 8 + size_t(i) * 4);
    if (index < set.textures.size()) out.push_back(set.textures[index]);
  }
  return out;
}

struct Surface {
  Layout layout;
  uint32_t material = 0;
  uint8_t vat = 0;
  size_t listAt = 0;                             // its display list's first byte
  std::vector<std::pair<size_t, size_t>> prims;  // each primitive's bytes, its command first
};

struct Tri {
  uint32_t surface = 0;
  size_t prim = 0;  // in its surface
  uint8_t vat = 0;
  size_t at[3] = {};  // its vertex records' bytes in the surface, wound as drawn
  uint32_t pos[3] = {};
};

bool ParseSurfaces(const PortEchoesSuits::PrimeCmdl& model, const PortEchoesSuits::MaterialSet& set,
                   std::vector<Surface>& surfaces, std::vector<Tri>& tris, std::string* error) {
  surfaces.assign(model.surfaces.size(), Surface{});
  tris.clear();
  for (uint32_t s = 0; s < model.surfaces.size(); ++s) {
    const std::vector<uint8_t>& bytes = model.surfaces[s];
    Surface& surface = surfaces[s];
    if (bytes.size() < 0x2C) return Fail(error, "surface header cut short");
    surface.material = port::ReadBE32(bytes.data() + 0x0C);
    if (!LayoutOf(set, surface.material, surface.layout, error)) return false;
    const uint32_t extra = port::ReadBE32(bytes.data() + 0x1C);
    if (extra >= 0x40 && bytes.size() >= 0x5C && port::ReadBE32(bytes.data() + 0x44) == kPortBaseMagic) {
      for (int i = 0; i < 5; ++i) {
        if (port::ReadBE32(bytes.data() + 0x48 + i * 4) != 0) return Fail(error, "base indices in a surface");
      }
    }
    size_t at = (0x2C + size_t(extra) + 31) & ~size_t(31);
    if (at > bytes.size()) return Fail(error, "surface header cut short");
    surface.listAt = at;
    const size_t vs = surface.layout.size;
    while (at < bytes.size() && bytes[at] != 0) {
      if (at + 3 > bytes.size()) return Fail(error, "display list cut short");
      const uint8_t command = bytes[at];
      const uint16_t count = port::ReadBE16(bytes.data() + at + 1);
      const size_t verts = at + 3;
      const size_t end = verts + size_t(count) * vs;
      if (end > bytes.size()) return Fail(error, "display list cut short");
      if (surface.prims.empty()) surface.vat = command & 7;
      const size_t prim = surface.prims.size();
      surface.prims.emplace_back(at, end);
      const auto add = [&](int a, int b, int c) {
        Tri t;
        t.surface = s;
        t.prim = prim;
        t.vat = command & 7;
        const int order[3] = {a, b, c};
        for (int k = 0; k < 3; ++k) {
          t.at[k] = verts + size_t(order[k]) * vs;
          t.pos[k] = port::ReadBE16(bytes.data() + t.at[k]);
        }
        tris.push_back(t);
      };
      switch (command & 0xF8) {
      case 0x90:
        for (int i = 0; i + 2 < count; i += 3) add(i, i + 1, i + 2);
        break;
      case 0x98:
        for (int i = 0; i + 2 < count; ++i) {
          if (i % 2 == 0) {
            add(i, i + 1, i + 2);
          } else {
            add(i + 1, i, i + 2);
          }
        }
        break;
      case 0xA0:
        for (int i = 1; i + 1 < count; ++i) add(0, i, i + 1);
        break;
      default:
        return Fail(error, "a display list primitive other than triangles");
      }
      at = end;
    }
  }
  return true;
}

// Triangles appended to a display list as triangle lists (at most 65535 vertices a primitive).
void PutTriangles(std::vector<uint8_t>& list, uint8_t vat, const std::vector<uint8_t>& records, size_t vs) {
  const size_t triangles = records.size() / (vs * 3);
  for (size_t t = 0; t < triangles; t += 21845) {
    const size_t n = std::min<size_t>(21845, triangles - t);
    list.push_back(uint8_t(0x90 | vat));
    Put16(list, uint16_t(n * 3));
    list.insert(list.end(), records.begin() + std::ptrdiff_t(t * 3 * vs), records.begin() + std::ptrdiff_t((t + n) * 3 * vs));
  }
}

// `surface`'s display list set to `list` (terminated and padded here), its size word to match.
void SetList(std::vector<uint8_t>& surface, size_t listAt, std::vector<uint8_t> list) {
  list.push_back(0);
  Pad32(list);
  const uint32_t sizeWord = port::ReadBE32(surface.data() + 0x10);
  surface.resize(listAt);
  surface.insert(surface.end(), list.begin(), list.end());
  port::WriteBE32(surface.data() + 0x10, (sizeWord & 0x80000000u) | uint32_t(list.size()));
}

// The rings of `ribs` ribs: each one's place along the length (0 front, 1 back) and whether it is a
// rib's top.
void Rings(int ribs, std::vector<double>& at, std::vector<bool>& top) {
  at.clear();
  top.clear();
  for (int i = 0; i < ribs * 3; ++i) {
    at.push_back((double(i / 3) + kRibAt[i % 3]) / double(ribs));
    top.push_back(kRibTop[i % 3]);
  }
  at.push_back(1.0);
  top.push_back(false);
}

// A triangle wound so its face (counter-clockwise as seen, the side GX draws) looks along `facing`.
std::array<uint32_t, 3> Facing(const std::vector<V3>& points, uint32_t a, uint32_t b, uint32_t c, V3 facing) {
  const V3 n = Cross(points[b] - points[a], points[c] - points[a]);
  return Dot(n, facing) >= 0 ? std::array<uint32_t, 3>{a, b, c} : std::array<uint32_t, 3>{a, c, b};
}

// The first level of a TXTR in CMPR (format 10: 8x8 tiles of four DXT1 blocks) as each texel's
// luminance, -1 where it is clear; false for another format or a file cut short.
bool CmprLuminance(const std::vector<uint8_t>& txtr, int& w, int& h, std::vector<int>& lum) {
  if (txtr.size() < 12 || port::ReadBE32(txtr.data()) != 10) return false;
  w = port::ReadBE16(txtr.data() + 4);
  h = port::ReadBE16(txtr.data() + 6);
  if (w < 4 || h < 4 || w > 2048 || h > 2048) return false;
  const size_t tiles = size_t((w + 7) / 8) * size_t((h + 7) / 8);
  if (txtr.size() < 12 + tiles * 32) return false;
  lum.assign(size_t(w) * size_t(h), -1);
  const uint8_t* p = txtr.data() + 12;
  const auto expand = [](uint16_t c, int* rgb) {
    rgb[0] = (c >> 11) * 255 / 31;
    rgb[1] = ((c >> 5) & 63) * 255 / 63;
    rgb[2] = (c & 31) * 255 / 31;
  };
  for (int ty = 0; ty < h; ty += 8) {
    for (int tx = 0; tx < w; tx += 8) {
      for (int sb = 0; sb < 4; ++sb, p += 8) {
        const uint16_t c0 = port::ReadBE16(p), c1 = port::ReadBE16(p + 2);
        int col[4][3];
        expand(c0, col[0]);
        expand(c1, col[1]);
        for (int k = 0; k < 3; ++k) {
          col[2][k] = c0 > c1 ? (2 * col[0][k] + col[1][k]) / 3 : (col[0][k] + col[1][k]) / 2;
          col[3][k] = c0 > c1 ? (col[0][k] + 2 * col[1][k]) / 3 : 0;
        }
        const uint32_t bits = port::ReadBE32(p + 4);
        for (int i = 0; i < 16; ++i) {
          const int idx = int((bits >> (30 - 2 * i)) & 3);
          const int x = tx + (sb % 2) * 4 + i % 4, y = ty + (sb / 2) * 4 + i / 4;
          if (x >= w || y >= h) continue;
          lum[size_t(y) * size_t(w) + size_t(x)] =
              idx == 3 && c0 <= c1 ? -1 : (col[idx][0] * 30 + col[idx][1] * 59 + col[idx][2] * 11) / 100;
        }
      }
    }
  }
  return true;
}

// The middle of the texel whose 3x3 neighbourhood (wrapping) is opaque and darkest at its lightest,
// as texture coordinates, and that lightest; false when no neighbourhood is opaque.
bool DarkTexel(int w, int h, const std::vector<int>& lum, double& u, double& v, int& dark) {
  dark = 1 << 30;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      int worst = 0;
      for (int dy = -1; dy <= 1 && worst >= 0; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
          const int l = lum[size_t((y + dy + h) % h) * size_t(w) + size_t((x + dx + w) % w)];
          if (l < 0) {
            worst = -1;
            break;
          }
          worst = std::max(worst, l);
        }
      }
      if (worst >= 0 && worst < dark) {
        dark = worst;
        u = (x + 0.5) / w;
        v = (y + 0.5) / h;
      }
    }
  }
  return dark < (1 << 30);
}

// Where the ray from `o` along `d` meets triangle abc: its distance and the barycentric weights of b
// and c (Moller-Trumbore).
bool Ray(V3 o, V3 d, V3 a, V3 b, V3 c, double& t, double& u, double& v) {
  const V3 e1 = b - a, e2 = c - a, p = Cross(d, e2);
  const double det = Dot(e1, p);
  if (std::fabs(det) < 1e-12) return false;
  const double inv = 1.0 / det;
  const V3 s = o - a;
  u = Dot(s, p) * inv;
  if (u < 0 || u > 1) return false;
  const V3 q = Cross(s, e1);
  v = Dot(d, q) * inv;
  if (v < 0 || u + v > 1) return false;
  t = Dot(e2, q) * inv;
  return t > 0;
}

// A fade to black in a texture's luminance (CmprLuminance's): a texel at most kFadeDark whose next
// one along a row or a column is as dark (the black goes on) and whose one back is opaque and
// lighter, that one's luminance nearest kFadeLight (no wrapping); the light texel's middle and the
// black one's as texture coordinates, and their luminances. False when the texture has none.
bool FadeTexels(int w, int h, const std::vector<int>& lum, double& u0, double& v0, double& u1, double& v1, int& light,
                int& dark) {
  int best = 1 << 30;
  static constexpr int kDirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int l = lum[size_t(y) * size_t(w) + size_t(x)];
      if (l < 0 || l > kFadeDark) continue;
      for (const auto& dir : kDirs) {
        const int ox = x + dir[0], oy = y + dir[1], bx = x - dir[0], by = y - dir[1];
        if (ox < 0 || oy < 0 || bx < 0 || by < 0 || ox >= w || oy >= h || bx >= w || by >= h) continue;
        const int on = lum[size_t(oy) * size_t(w) + size_t(ox)], back = lum[size_t(by) * size_t(w) + size_t(bx)];
        if (on < 0 || on > kFadeDark || back <= kFadeDark) continue;
        const int score = std::abs(back - kFadeLight);
        if (score < best) {
          best = score;
          light = back;
          dark = l;
          u0 = (bx + 0.5) / w;
          v0 = (by + 0.5) / h;
          u1 = (x + 0.5) / w;
          v1 = (y + 0.5) / h;
        }
      }
    }
  }
  return best < (1 << 30);
}

// The cutscene cannon's model space -> the first-person gun's: kFirstPersonToGun undone (from
// GUN_LCTR at kBodyScale), and its normals'.
struct Fit {
  double m[3][3] = {}, inv[3][3] = {};
  V3 t;
  double scale = 1;  // a cutscene cannon's length over the first-person gun's that matches it
  Fit() {
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) m[r][c] = double(kFirstPersonToGun[r * 4 + c]);
    }
    t = {double(kFirstPersonToGun[3]), double(kFirstPersonToGun[7]), double(kFirstPersonToGun[11])};
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) {
        // The inverse's (r, c): the cofactor of (c, r) over the determinant.
        const int r1 = (c + 1) % 3, r2 = (c + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
        inv[r][c] = (m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1]) / det;
      }
    }
    scale = std::cbrt(det) / double(kBodyScale);
  }
  V3 Point(V3 p) const {
    const V3 g = p * double(kBodyScale) - t;
    return {inv[0][0] * g.x + inv[0][1] * g.y + inv[0][2] * g.z, inv[1][0] * g.x + inv[1][1] * g.y + inv[1][2] * g.z,
            inv[2][0] * g.x + inv[2][1] * g.y + inv[2][2] * g.z};
  }
  // A normal goes through the inverse's inverse transposed: m's transpose.
  V3 Normal(V3 n) const {
    return Unit({m[0][0] * n.x + m[1][0] * n.y + m[2][0] * n.z, m[0][1] * n.x + m[1][1] * n.y + m[2][1] * n.z,
                 m[0][2] * n.x + m[1][2] * n.y + m[2][2] * n.z},
                {0, 1, 0});
  }
};

struct FaceCorner {
  V3 p, n;
  double u = 0, v = 0;
};
using FaceTri = std::array<FaceCorner, 3>;

// The muzzle face of `cmdl` (a cutscene cannon) in the first-person gun's space: its triangles with
// every corner within kMuzzleNear of the plane y = `front` and at most 1.15 x `outer` from the axis,
// facing forward (+y) by kMuzzleFacing at least as drawn, each corner with its normal and its first
// map's texture coordinates (float ones: vertex formats 0 and 1). It must go all round (a triangle in
// every 22.5 degrees), its outer edge within 10% of `outer` and its inner one inside `inner` (it
// narrows the petals' opening). False with *error otherwise.
bool CutsceneMuzzle(const std::vector<uint8_t>& cmdl, double front, double inner, double outer, std::vector<FaceTri>& face,
                    std::string* error) {
  face.clear();
  PortEchoesSuits::PrimeCmdl model;
  if (!PortEchoesSuits::ReadCmdl(cmdl, model, error)) return false;
  PortEchoesSuits::MaterialSet set;
  if (model.materialSets.empty() || !PortEchoesSuits::ParseSet(model.materialSets[0], set, error)) {
    return Fail(error, "it has no material set");
  }
  if (model.arrays.size() < 4) return Fail(error, "it has too few arrays");
  const size_t normalSize = (port::ReadBE32(model.header.data() + 8) & 0x2) != 0 ? 6 : 12;
  std::vector<Surface> surfaces;
  std::vector<Tri> tris;
  if (!ParseSurfaces(model, set, surfaces, tris, error)) return false;
  const std::vector<uint8_t>& positions = model.arrays[0];
  const std::vector<uint8_t>& normals = model.arrays[1];
  const std::vector<uint8_t>& uvs = model.arrays[3];
  const Fit fit;
  bool sector[16] = {};
  double faceOuter = 0, faceInner = 1e30;
  for (const Tri& t : tris) {
    const Layout& layout = surfaces[t.surface].layout;
    if (t.vat >= 2 || layout.at[4] < 0 || layout.width[4] != 2) continue;
    const uint8_t* bytes = model.surfaces[t.surface].data();
    FaceTri tri;
    bool in = true;
    for (int k = 0; k < 3 && in; ++k) {
      const size_t pi = t.pos[k];
      const size_t ni = port::ReadBE16(bytes + t.at[k] + size_t(layout.at[1]));
      const size_t ti = port::ReadBE16(bytes + t.at[k] + size_t(layout.at[4]));
      if (pi * 12 + 12 > positions.size() || ni * normalSize + normalSize > normals.size() || ti * 8 + 8 > uvs.size()) {
        return Fail(error, "an index out of range");
      }
      FaceCorner& c = tri[size_t(k)];
      c.p = fit.Point(ReadV3(positions.data() + pi * 12));
      V3 n;
      if (normalSize == 6) {
        const uint8_t* q = normals.data() + ni * 6;
        n = {int16_t(port::ReadBE16(q)) / 16384.0, int16_t(port::ReadBE16(q + 2)) / 16384.0,
             int16_t(port::ReadBE16(q + 4)) / 16384.0};
      } else {
        n = ReadV3(normals.data() + ni * 12);
      }
      c.n = fit.Normal(n);
      c.u = double(port::ReadBEFloat(uvs.data() + ti * 8));
      c.v = double(port::ReadBEFloat(uvs.data() + ti * 8 + 4));
      in = std::fabs(c.p.y - front) <= kMuzzleNear && std::hypot(c.p.x, c.p.z) <= 1.15 * outer;
    }
    if (!in) continue;
    const V3 n = Cross(tri[1].p - tri[0].p, tri[2].p - tri[0].p);
    const double len = Length(n);
    if (len < 1e-12 || n.y < kMuzzleFacing * len) continue;
    const V3 mid = (tri[0].p + tri[1].p + tri[2].p) * (1.0 / 3.0);
    double angle = std::atan2(mid.z, mid.x) * 180.0 / kPi;
    if (angle < 0) angle += 360.0;
    sector[std::min(15, int(angle / 22.5))] = true;
    for (const FaceCorner& c : tri) {
      const double r = std::hypot(c.p.x, c.p.z);
      faceOuter = std::max(faceOuter, r);
      faceInner = std::min(faceInner, r);
    }
    face.push_back(tri);
  }
  if (face.empty()) return Fail(error, "nothing of it lies on the petals' front facing forward");
  for (const bool any : sector) {
    if (!any) {
      face.clear();
      return Fail(error, "its muzzle face doesn't go all round");
    }
  }
  if (faceOuter < 0.9 * outer || faceOuter > 1.1 * outer || !(faceInner < inner) || faceInner < 0.3 * outer) {
    face.clear();
    return Fail(error, "its muzzle face isn't the petals' size");
  }
  return true;
}

}  // namespace

bool LiveBarrel(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
                const TextureFetch& texture, const std::vector<uint8_t>& muzzle, std::vector<uint8_t>& outCmdl,
                std::vector<uint8_t>& outCskr, BarrelStats& stats, std::string* error) {
  stats = BarrelStats{};
  outCmdl.clear();
  outCskr.clear();
  PortEchoesSuits::PrimeCmdl model;
  if (!PortEchoesSuits::ReadCmdl(cmdl, model, error)) return false;
  PortEchoesSuits::MaterialSet set;
  if (model.materialSets.empty() || !PortEchoesSuits::ParseSet(model.materialSets[0], set, error)) {
    return Fail(error, "model has no material set");
  }
  if (model.arrays.size() < 4) return Fail(error, "model has too few arrays");
  const uint32_t flags = port::ReadBE32(model.header.data() + 8);
  const bool shortNormals = (flags & 0x2) != 0;
  const size_t normalSize = shortNormals ? 6 : 12;

  // The skin: each vertex's joint, when it rides on one alone.
  std::vector<uint32_t> rigid;
  size_t skinEnd = 0;
  uint32_t runCount = 0;
  {
    if (cskr.size() < 4) return Fail(error, "skin cut short");
    runCount = port::ReadBE32(cskr.data());
    size_t at = 4;
    for (uint32_t i = 0; i < runCount; ++i) {
      if (at + 4 > cskr.size()) return Fail(error, "skin cut short");
      const uint32_t n = port::ReadBE32(cskr.data() + at);
      if (n == 0 || n > 64 || at + 8 + size_t(n) * 8 > cskr.size()) return Fail(error, "skin run cut short");
      uint32_t joint = 0xFFFFFFFFu;
      for (uint32_t w = 0; w < n; ++w) {
        if (double(port::ReadBEFloat(cskr.data() + at + 8 + w * 8)) >= kRigid) {
          joint = port::ReadBE32(cskr.data() + at + 4 + w * 8);
        }
      }
      const uint32_t count = port::ReadBE32(cskr.data() + at + 4 + size_t(n) * 8);
      rigid.insert(rigid.end(), count, joint);
      at += 8 + size_t(n) * 8;
    }
    const uint32_t total = uint32_t(rigid.size());
    if (at + 16 > cskr.size() || port::ReadBE32(cskr.data() + at) != 0xFFFFFFFFu ||
        port::ReadBE32(cskr.data() + at + 4) != total || port::ReadBE32(cskr.data() + at + 8) != 0xFFFFFFFFu ||
        port::ReadBE32(cskr.data() + at + 12) != total) {
      return Fail(error, "skin footer not as expected");
    }
    skinEnd = at;
  }
  const uint32_t nfp = uint32_t(rigid.size());
  if (nfp == 0 || model.arrays[0].size() / 12 < nfp || model.arrays[1].size() / normalSize < nfp) {
    return Fail(error, "skin covers more vertices than the model has");
  }
  std::vector<V3> pos(nfp);
  for (uint32_t i = 0; i < nfp; ++i) pos[i] = ReadV3(model.arrays[0].data() + size_t(i) * 12);

  std::vector<Surface> surfaces;
  std::vector<Tri> tris;
  if (!ParseSurfaces(model, set, surfaces, tris, error)) return false;
  for (const Tri& t : tris) {
    const std::vector<uint8_t>& bytes = model.surfaces[t.surface];
    for (int k = 0; k < 3; ++k) {
      if (t.pos[k] >= nfp) return Fail(error, "a vertex the skin doesn't cover");
      if (port::ReadBE16(bytes.data() + t.at[k] + size_t(surfaces[t.surface].layout.at[1])) != t.pos[k]) {
        return Fail(error, "normals not indexed with their positions");
      }
    }
  }

  // The petals: their joints, front, and the radii of their front edge.
  uint32_t joints[4] = {};
  double front = 1e30;
  for (int q = 0; q < 4; ++q) {
    const int found = skeleton.Find(kPetals[q]);
    if (found < 0) return Fail(error, std::string("no joint ") + kPetals[q]);
    joints[q] = skeleton.joints[size_t(found)].id;
    double qFront = -1e30;
    for (uint32_t i = 0; i < nfp; ++i) {
      if (rigid[i] == joints[q]) qFront = std::max(qFront, pos[i].y);
    }
    if (qFront < -1e29) return Fail(error, std::string("nothing rides on ") + kPetals[q]);
    front = std::min(front, qFront);
  }
  double inner = 1e30, outer = 1e30;
  for (int q = 0; q < 4; ++q) {
    double qOuter = 0;
    for (uint32_t i = 0; i < nfp; ++i) {
      if (rigid[i] != joints[q] || pos[i].y < front - kLiveFront) continue;
      const double r = std::hypot(pos[i].x, pos[i].z);
      inner = std::min(inner, r);
      qOuter = std::max(qOuter, r);
    }
    outer = std::min(outer, qOuter);
  }
  if (!(inner < outer) || inner < 0.01) return Fail(error, "the petals' front edge isn't a ring about the barrel");
  stats.front = front;
  stats.inner = inner;
  stats.outer = outer;
  const double groove = inner - kLiveInset, rim = outer - kLiveInset;
  const double y0 = front - kLiveInset, y1 = front - kLiveDepth;

  // Each petal's record to copy: its vertex nearest the middle of its outside (its material and
  // vertex format).
  struct Anchor {
    uint32_t surface = 0;
    size_t at = 0;
  };
  Anchor anchors[4];
  for (int q = 0; q < 4; ++q) {
    const double mid = (kPetalFrom[q] + 45.0) * kPi / 180.0;
    const V3 want{0.056 * std::cos(mid), front - 0.08, 0.056 * std::sin(mid)};
    double best = 1e30;
    for (const Tri& t : tris) {
      if (rigid[t.pos[0]] != joints[q] || rigid[t.pos[1]] != joints[q] || rigid[t.pos[2]] != joints[q]) continue;
      for (int k = 0; k < 3; ++k) {
        const double d = Length(pos[t.pos[k]] - want);
        if (d < best) {
          best = d;
          anchors[q] = {t.surface, t.at[k]};
        }
      }
    }
    if (best > 1e29) return Fail(error, std::string("no triangle rides on ") + kPetals[q] + " alone");
    for (size_t a = 4; a < 12; ++a) {
      const Layout& layout = surfaces[anchors[q].surface].layout;
      if (layout.at[a] >= 0 && layout.width[a] != 2) return Fail(error, "8-bit texture coordinate indices");
    }
  }
  stats.wallMaterial = surfaces[anchors[0].surface].material;

  // The muzzle (test 125): the Power Beam's cutscene cannon's face when it has one, fitted onto the
  // petals' front edge with no crack between them: each of its outer corners paired with the petals'
  // front corner farthest out within kMuzzleRim degrees of it, the face moved and scaled across the
  // barrel so its outer corners' middle and mean radius are their pairs', and along it so their mean
  // front is, then its outer corners put on their pairs themselves.
  std::vector<FaceTri> face;
  if (!muzzle.empty() && !CutsceneMuzzle(muzzle, front, inner, outer, face, &stats.muzzleWhy)) face.clear();
  if (!face.empty()) {
    double faceOuter = 0;
    for (const FaceTri& t : face) {
      for (const FaceCorner& c : t) faceOuter = std::max(faceOuter, std::hypot(c.p.x, c.p.z));
    }
    std::map<std::tuple<double, double, double>, V3> onto;  // an outer corner's place -> its pair's
    bool paired = true;
    for (const FaceTri& t : face) {
      for (const FaceCorner& c : t) {
        const auto key = std::make_tuple(c.p.x, c.p.y, c.p.z);
        if (!paired || std::hypot(c.p.x, c.p.z) < kMuzzleOuter * faceOuter || onto.count(key) != 0) continue;
        const double degrees = std::atan2(c.p.z, c.p.x) * 180.0 / kPi;
        double best = -1;
        V3 pair;
        for (uint32_t i = 0; i < nfp; ++i) {
          if (pos[i].y < front - kLiveFront || std::find(joints, joints + 4, rigid[i]) == joints + 4) continue;
          double off = std::atan2(pos[i].z, pos[i].x) * 180.0 / kPi - degrees;
          off = std::fabs(off - 360.0 * std::round(off / 360.0));
          const double r = std::hypot(pos[i].x, pos[i].z);
          if (off <= kMuzzleRim && r > best) {
            best = r;
            pair = pos[i];
          }
        }
        paired = best > 0;
        onto[key] = pair;
      }
    }
    if (!paired || onto.size() < 3) {
      face.clear();
      stats.muzzleWhy = "its muzzle face's outer corners don't meet the petals' front corners";
    } else {
      V3 faceMid, petalMid;
      for (const auto& [key, pair] : onto) {
        faceMid = faceMid + V3{std::get<0>(key), std::get<1>(key), std::get<2>(key)} * (1.0 / double(onto.size()));
        petalMid = petalMid + pair * (1.0 / double(onto.size()));
      }
      double faceRadius = 0, petalRadius = 0;
      for (const auto& [key, pair] : onto) {
        faceRadius += std::hypot(std::get<0>(key) - faceMid.x, std::get<2>(key) - faceMid.z);
        petalRadius += std::hypot(pair.x - petalMid.x, pair.z - petalMid.z);
      }
      const double k = petalRadius / faceRadius;
      for (FaceTri& t : face) {
        for (FaceCorner& c : t) {
          const auto it = onto.find(std::make_tuple(c.p.x, c.p.y, c.p.z));
          c.p = it != onto.end() ? it->second
                                 : V3{petalMid.x + (c.p.x - faceMid.x) * k, c.p.y + petalMid.y - faceMid.y,
                                      petalMid.z + (c.p.z - faceMid.z) * k};
        }
      }
      stats.rimCorners = onto.size();
    }
  }
  // Each quarter's lines (kLiveSteps + 1 of them, its last on the next one's first): the bore's front
  // point on each, the face's inner edge there (its corner on the line nearest the axis), else the
  // groove at the petals' front.
  const int per = kLiveSteps + 1;
  std::vector<V3> lineFront(size_t(4 * per));
  for (int pass = 0; pass < 2; ++pass) {
    bool whole = true;
    for (int q = 0; q < 4; ++q) {
      for (int j = 0; j < per; ++j) {
        const double degrees = kPetalFrom[q] + 90.0 * j / kLiveSteps;
        const double angle = degrees * kPi / 180.0;
        V3& p = lineFront[size_t(q * per + j)];
        p = {groove * std::cos(angle), y0, groove * std::sin(angle)};
        double best = 1e30;
        for (const FaceTri& t : face) {
          for (const FaceCorner& c : t) {
            double off = std::atan2(c.p.z, c.p.x) * 180.0 / kPi - degrees;
            off = std::fabs(off - 360.0 * std::round(off / 360.0));
            const double r = std::hypot(c.p.x, c.p.z);
            if (off <= kMuzzleLine && r < best) {
              best = r;
              p = c.p;
            }
          }
        }
        whole = whole && (face.empty() || best < 1e29);
      }
    }
    if (whole) break;
    face.clear();
    stats.muzzleWhy = "its muzzle face has no inner edge on one of the bore's lines";
  }
  const bool copied = !face.empty();
  stats.muzzle = face.size();

  // The bore along each line, from its front point back to y1: its radius growing as the cutscene
  // cannons' bores do (with the copied face), its ribs' tops moved in towards the axis, a rib every
  // kStaticPeriod and kStaticRib of the mean radius high at the fit's scale (test 124's 10 ribs 3.5
  // mm high without it).
  double boreFront = 0, boreY = 0;
  for (const V3& p : lineFront) {
    boreFront += std::hypot(p.x, p.z) / double(lineFront.size());
    boreY += p.y / double(lineFront.size());
  }
  const double widen = copied ? kMuzzleWiden : 0.0;
  const double length = boreY - y1;
  const Fit fit;
  const int ribs = copied ? std::max(2, int(std::lround(length * fit.scale / kStaticPeriod))) : kLiveRibs;
  const double rib = copied ? kStaticRib * (boreFront + widen * length * 0.5) : kLiveRib;
  stats.ribs = size_t(ribs);
  stats.radius = boreFront;
  stats.length = length;
  std::vector<double> ringAt;
  std::vector<bool> ringTop;
  Rings(ribs, ringAt, ringTop);
  const size_t rings = ringAt.size();
  const auto ringPoint = [&](size_t line, size_t i) {
    const V3 p = lineFront[line];
    const double r0 = std::hypot(p.x, p.z);
    const double d = ringAt[i] * (p.y - y1);
    const double r = r0 + widen * d - (ringTop[i] ? rib : 0.0);
    return V3{p.x * r / r0, p.y - d, p.z * r / r0};
  };
  std::vector<V3> newPos, newNrm;
  std::vector<uint32_t> newRuns;  // vertices a petal
  struct Piece {
    uint32_t surface;  // the record's
    size_t at;
    std::vector<std::array<uint32_t, 3>> tris;  // new vertex numbers
  };
  std::vector<Piece> pieces;
  // Each ring's profile normal (radial out, along y), from its two segments.
  std::vector<std::pair<double, double>> profile(rings);
  const auto radiusOf = [&](size_t i) { return boreFront + widen * ringAt[i] * length - (ringTop[i] ? rib : 0.0); };
  const auto yOf = [&](size_t i) { return boreY - ringAt[i] * length; };
  for (size_t i = 0; i < rings; ++i) {
    double nr = 0, ny = 0;
    for (const int side : {-1, 1}) {
      const long j = long(i) + side;
      if (j < 0 || j >= long(rings)) continue;
      const size_t a = side < 0 ? size_t(j) : i, b = side < 0 ? i : size_t(j);
      // The segment from ring a to ring b (going back): its inward normal in (r, y).
      const double dr = radiusOf(b) - radiusOf(a), dy = yOf(b) - yOf(a);
      const double l = std::hypot(dr, dy);
      nr += dy / l;
      ny += -dr / l;
    }
    const double l = std::hypot(nr, ny);
    profile[i] = {nr / l, ny / l};
  }
  // The walls' texture coordinates (every map of the anchor's material). With the copied face (test
  // 125) a fade along their length from a light texel of the material's first texture to a black one
  // beside it, the cap on the black one, as the cutscene cannons' bores fade on their stripe texture.
  // Else (test 124) each ring's those of its petal's outside straight out from the axis at the
  // quarter's middle, at the ring's depth (every map, from the triangle met there), so the barrel's
  // own metal, its panels and their seams carry on inside; the front face the front ring's; where
  // nothing of the petal lies straight out, the anchor's own; and the cap the darkest texel of that
  // first texture (opaque, its neighbours as dark), so the bore ends in shadow, not a lit disc, or the
  // back ring's when that texture can't be read.
  std::vector<uint8_t>& uvs = model.arrays[3];
  const size_t uvCount = Whole(uvs, 8);
  std::vector<std::array<int, 12>> ringUv(4 * rings);
  for (std::array<int, 12>& maps : ringUv) maps.fill(-1);
  int tw = 0, th = 0;
  std::vector<int> lum;
  {
    const std::vector<uint32_t> textures = TexturesOf(set, surfaces[anchors[0].surface].material);
    std::vector<uint8_t> bytes;
    if (textures.empty() || !texture || !texture(textures[0], bytes) || !CmprLuminance(bytes, tw, th, lum)) lum.clear();
  }
  // The petal's outside straight out from the axis at depth y, `degrees` about it: the texture
  // coordinates there (every map of its anchor's material, from the triangle met there) as new ones,
  // put in `maps`; 1 when it met one, 0 when nothing of the petal lies there, -1 for an index out of
  // range.
  const auto outside = [&](int q, double y, double degrees, std::array<int, 12>& maps) {
    const Surface& from = surfaces[anchors[q].surface];
    const double angle = degrees * kPi / 180.0;
    const V3 o{0, y, 0}, out{std::cos(angle), 0, std::sin(angle)};
    const Tri* hit = nullptr;
    double best = 1e30, hu = 0, hv = 0;
    for (const Tri& t : tris) {
      if (surfaces[t.surface].material != from.material || rigid[t.pos[0]] != joints[q] || rigid[t.pos[1]] != joints[q] ||
          rigid[t.pos[2]] != joints[q]) {
        continue;
      }
      double d = 0, u = 0, v = 0;
      if (Ray(o, out, pos[t.pos[0]], pos[t.pos[1]], pos[t.pos[2]], d, u, v) && d < best) {
        best = d;
        hit = &t;
        hu = u;
        hv = v;
      }
    }
    if (hit == nullptr) return 0;
    const uint8_t* bytes = model.surfaces[hit->surface].data();
    const double w[3] = {1.0 - hu - hv, hu, hv};
    for (size_t a = 4; a < 12; ++a) {
      if (from.layout.at[a] < 0) continue;
      double uu = 0, vv = 0;
      for (int k = 0; k < 3; ++k) {
        const uint16_t index = port::ReadBE16(bytes + hit->at[k] + size_t(from.layout.at[a]));
        if (index >= uvCount) return -1;
        uu += w[k] * double(port::ReadBEFloat(uvs.data() + size_t(index) * 8));
        vv += w[k] * double(port::ReadBEFloat(uvs.data() + size_t(index) * 8 + 4));
      }
      maps[a] = int(uvs.size() / 8);
      PutFloat(uvs, uu);
      PutFloat(uvs, vv);
    }
    return 1;
  };
  double fu0 = 0, fv0 = 0, fu1 = 0, fv1 = 0;
  int fadeDark = 0;
  const bool faded = copied && !lum.empty() && FadeTexels(tw, th, lum, fu0, fv0, fu1, fv1, stats.fadeLight, fadeDark);
  if (faded) {
    for (size_t i = 0; i < rings; ++i) {
      // As the cutscene bores' light falls off on their three texels (sampled bilinearly): to kFadeMiddle
      // of the light halfway along, then to black at the back. Each ring is put as far from the light
      // texel towards the black one as gives its luminance there.
      const double s = ringAt[i], light = double(stats.fadeLight);
      const double want = light * (s <= 0.5 ? 1.0 - (1.0 - kFadeMiddle) * 2.0 * s : kFadeMiddle * (2.0 - 2.0 * s));
      const double f = std::clamp((light - want) / (light - double(fadeDark)), 0.0, 1.0);
      const int index = int(uvs.size() / 8);
      PutFloat(uvs, fu0 + (fu1 - fu0) * f);
      PutFloat(uvs, fv0 + (fv1 - fv0) * f);
      for (int q = 0; q < 4; ++q) ringUv[size_t(q) * rings + i].fill(index);
    }
  } else {
    stats.fadeLight = -1;
    for (int q = 0; q < 4; ++q) {
      for (size_t i = 0; i < rings; ++i) {
        const int hit = outside(q, yOf(i), kPetalFrom[q] + 45.0, ringUv[size_t(q) * rings + i]);
        if (hit < 0) return Fail(error, "a texture coordinate index out of range");
        stats.uvHits += size_t(hit);
      }
    }
  }
  ringUv.push_back(ringUv[rings - 1]);
  const size_t capUv = ringUv.size() - 1;
  if (faded) {
    stats.capLuminance = lum[size_t(fv1 * th) * size_t(tw) + size_t(fu1 * tw)];
  } else {
    int dark = 0;
    double du = 0, dv = 0;
    if (!lum.empty() && DarkTexel(tw, th, lum, du, dv, dark)) {
      ringUv[capUv].fill(int(uvs.size() / 8));
      PutFloat(uvs, du);
      PutFloat(uvs, dv);
      stats.capLuminance = dark;
    }
  }
  // Test 126: each petal closed between its shell and the bore. The shell's open edge: the edges of
  // the petal's own triangles (every corner on its joint) one alone uses, corners within kShellWeld
  // one; of their loops the longest, cut to its run off the front (the face closes the front) with
  // the front corner on either end, running from the quarter's first side to its last; its back
  // corners its first and last points at its least depth. The bore's open edge alike: its first line
  // front to back, its back ring, its last line back to front. A wall between the two along each side
  // and across the back, each on vertices of its own (so their corners stay hard), zipped by the share
  // of their depth or angle passed.
  //
  // With the copied face the walls carry its profile on round the shell's edge (the user: "matching
  // the sides with front muzzle", then on the preview "based on the line on the front muzzle, it's not
  // aligned"): along each side's line the face is bands, the edges on the line of its triangles in
  // the quarter, from the bore's front point out past the shell's front corner (the inner band to 3.9
  // cm out, the dark step to 4.1, the ring to 5.4). Each wall is zipped band by band: from the bore to
  // a line along the side as far out from the bore's grooves as the band's outer edge is from the
  // bore's front (from its corner on the face back to the back ring's depth, as the bore widens), on
  // to the next line, the last band out to the shell; across the back, arcs at the back ring's depth
  // between the sides' lines' ends. Each band's vertices take the face's coordinates at its edges (the
  // shell's the last band's at their distance out from the grooves), so its lines carry straight back
  // from the face's. Else (no face, bands that don't run on, a line that wouldn't clear the bore or the
  // shell) the walls are textured as the petal's outside at their depth.
  std::map<std::pair<double, double>, int> plainUv;  // (u, v) -> its ringUv entry, every map alike
  const auto plainEntry = [&](double u, double v) {
    const auto it = plainUv.find({u, v});
    if (it != plainUv.end()) return it->second;
    std::array<int, 12> maps;
    maps.fill(int(uvs.size() / 8));
    PutFloat(uvs, u);
    PutFloat(uvs, v);
    ringUv.push_back(maps);
    return plainUv[{u, v}] = int(ringUv.size() - 1);
  };
  struct Closure {
    std::vector<V3> pos, nrm;
    std::vector<int> uv;  // ringUv entries
    std::vector<std::array<uint32_t, 3>> tris;
  };
  Closure closures[4];
  for (int q = 0; q < 4; ++q) {
    std::map<std::tuple<long long, long long, long long>, uint32_t> weld;
    std::vector<V3> corner;
    const auto idOf = [&](V3 p) {
      const auto key = std::make_tuple(std::llround(p.x / kShellWeld), std::llround(p.y / kShellWeld),
                                       std::llround(p.z / kShellWeld));
      const auto found = weld.emplace(key, uint32_t(corner.size()));
      if (found.second) corner.push_back(p);
      return found.first->second;
    };
    std::map<std::pair<uint32_t, uint32_t>, int> uses;
    for (const Tri& t : tris) {
      if (rigid[t.pos[0]] != joints[q] || rigid[t.pos[1]] != joints[q] || rigid[t.pos[2]] != joints[q]) continue;
      const uint32_t w[3] = {idOf(pos[t.pos[0]]), idOf(pos[t.pos[1]]), idOf(pos[t.pos[2]])};
      if (w[0] == w[1] || w[1] == w[2] || w[2] == w[0]) continue;
      for (int k = 0; k < 3; ++k) ++uses[{std::min(w[k], w[(k + 1) % 3]), std::max(w[k], w[(k + 1) % 3])}];
    }
    std::map<uint32_t, std::vector<uint32_t>> next;
    for (const auto& [edge, n] : uses) {
      if (n != 1) continue;
      next[edge.first].push_back(edge.second);
      next[edge.second].push_back(edge.first);
    }
    const char* why = next.empty() ? "its shell has no open edge" : nullptr;
    for (const auto& [v, to] : next) {
      if (to.size() != 2) why = "its shell's open edge isn't loops";
    }
    std::vector<uint32_t> loop;
    if (why == nullptr) {
      std::set<uint32_t> seen;
      for (const auto& [start, to] : next) {
        if (seen.count(start) != 0) continue;
        std::vector<uint32_t> l{start};
        seen.insert(start);
        uint32_t prev = start, cur = to[0];
        while (cur != start) {
          l.push_back(cur);
          seen.insert(cur);
          const std::vector<uint32_t>& n = next.find(cur)->second;
          const uint32_t step = n[0] == prev ? n[1] : n[0];
          prev = cur;
          cur = step;
        }
        if (l.size() > loop.size()) loop = std::move(l);
      }
    }
    std::vector<V3> shell;
    size_t backA = 0, backB = 0;
    double shellBack = 1e30;
    if (why == nullptr) {
      const size_t n = loop.size();
      const auto isFront = [&](size_t k) { return corner[loop[k % n]].y >= front - kLiveFront; };
      size_t start = 0, runs = 0;
      for (size_t k = 0; k < n; ++k) {
        if (isFront(k) && !isFront(k + 1)) {
          start = k;
          ++runs;
        }
      }
      if (runs != 1) {
        why = "its shell's open edge doesn't leave the front once";
      } else {
        size_t k = start;
        shell.push_back(corner[loop[k % n]]);
        do {
          ++k;
          shell.push_back(corner[loop[k % n]]);
        } while (!isFront(k));
        const auto offset = [&](V3 p) {
          const double off = std::atan2(p.z, p.x) * 180.0 / kPi - (kPetalFrom[q] + 45.0);
          return off - 360.0 * std::round(off / 360.0);
        };
        if (offset(shell.front()) > offset(shell.back())) std::reverse(shell.begin(), shell.end());
        for (const V3& p : shell) shellBack = std::min(shellBack, p.y);
        backA = shell.size();
        for (size_t i = 0; i < shell.size(); ++i) {
          if (shell[i].y > shellBack + kLiveFront) continue;
          backA = std::min(backA, i);
          backB = std::max(backB, i);
        }
        if (backA == 0 || backA > backB || backB + 1 >= shell.size()) why = "its shell's open edge has no back between its sides";
        for (const V3& p : shell) {
          const double depth = std::clamp((boreY - p.y) / length, 0.0, 1.0);
          if (std::hypot(p.x, p.z) < boreFront + widen * depth * length + kLiveInset) {
            why = "its shell's open edge comes inside the bore";
          }
        }
      }
    }
    if (why != nullptr) {
      stats.closedWhy = std::string(kPetals[q]) + ": " + why;
      continue;
    }
    std::vector<V3> bore;
    for (size_t i = 0; i < rings; ++i) bore.push_back(ringPoint(size_t(q * per), i));
    for (int j = 1; j < per; ++j) bore.push_back(ringPoint(size_t(q * per + j), rings - 1));
    for (size_t i = rings - 1; i-- > 0;) bore.push_back(ringPoint(size_t(q * per + per - 1), i));
    const size_t boreA = rings - 1, boreB = rings - 1 + size_t(per - 1);

    Closure& c = closures[q];
    std::map<std::pair<long long, long long>, int> sideUv;  // (depth, angle) -> its ringUv entry
    bool bad = false;
    const auto uvAt = [&](V3 p, double degrees) {
      const double y = std::clamp(p.y, shellBack + kSideDepth, front - kSideDepth);
      const auto key = std::make_pair(std::llround(y / kShellWeld), std::llround(degrees * 10.0));
      const auto it = sideUv.find(key);
      if (it != sideUv.end()) return it->second;
      std::array<int, 12> maps;
      maps.fill(-1);
      bad = bad || outside(q, y, degrees, maps) < 0;
      ringUv.push_back(maps);
      return sideUv[key] = int(ringUv.size() - 1);
    };
    // Each point's share of the way along its edge: by depth, or by angle about the axis.
    const auto along = [&](const std::vector<V3>& edge, bool byAngle) {
      std::vector<double> t{0.0};
      for (size_t i = 0; i + 1 < edge.size(); ++i) {
        double d = std::fabs(edge[i + 1].y - edge[i].y);
        if (byAngle) {
          d = std::atan2(edge[i + 1].z, edge[i + 1].x) - std::atan2(edge[i].z, edge[i].x);
          d = std::fabs(d - 2.0 * kPi * std::round(d / (2.0 * kPi)));
        }
        t.push_back(t.back() + d);
      }
      const double whole = t.back();
      for (double& s : t) s = whole > 1e-12 ? s / whole : 0.0;
      return t;
    };
    // A strip zipped between the points a and b (their ringUv entries aUv, bUv) by the share of their
    // depth or angle passed, facing `facing`, on vertices of its own.
    const auto strip = [&](const std::vector<V3>& a, const std::vector<int>& aUv, const std::vector<V3>& b,
                           const std::vector<int>& bUv, bool byAngle, V3 facing) {
      const uint32_t at = uint32_t(c.pos.size()), bt = at + uint32_t(a.size());
      for (size_t i = 0; i < a.size(); ++i) {
        c.pos.push_back(a[i]);
        c.uv.push_back(aUv[i]);
      }
      for (size_t j = 0; j < b.size(); ++j) {
        c.pos.push_back(b[j]);
        c.uv.push_back(bUv[j]);
      }
      const std::vector<double> ta = along(a, byAngle), tb = along(b, byAngle);
      size_t i = 0, j = 0;
      while (i + 1 < a.size() || j + 1 < b.size()) {
        const bool onA = j + 1 >= b.size() || (i + 1 < a.size() && ta[i + 1] <= tb[j + 1]);
        const uint32_t p = at + uint32_t(i), s = bt + uint32_t(j), d = onA ? p + 1 : s + 1;
        if (onA) {
          ++i;
        } else {
          ++j;
        }
        if (Length(Cross(c.pos[s] - c.pos[p], c.pos[d] - c.pos[p])) < 1e-12) continue;
        c.tris.push_back(Facing(c.pos, p, s, d, facing));
      }
    };
    const auto part = [](const std::vector<V3>& from, size_t a, size_t b) {
      return std::vector<V3>(from.begin() + std::ptrdiff_t(a), from.begin() + std::ptrdiff_t(b) + 1);
    };
    // The walls' edges on the bore and the shell: the first side's front to back, the back's across
    // the quarter, the last side's back to front.
    const std::vector<V3> boreEdge[3] = {part(bore, 0, boreA), part(bore, boreA, boreB), part(bore, boreB, bore.size() - 1)};
    const std::vector<V3> shellEdge[3] = {part(shell, 0, backA), part(shell, backA, backB),
                                          part(shell, backB, shell.size() - 1)};
    const double first = kPetalFrom[q] * kPi / 180.0, last = (kPetalFrom[q] + 90.0) * kPi / 180.0;
    const V3 facing[3] = {{std::sin(first), 0, -std::cos(first)}, {0, -1, 0}, {-std::sin(last), 0, std::cos(last)}};
    const bool byAngle[3] = {false, true, false};
    // A point's share of the way across the quarter (0 on its first line, 1 on its last).
    const auto shareOf = [&](V3 p) {
      double off = std::atan2(p.z, p.x) * 180.0 / kPi - kPetalFrom[q];
      off -= 360.0 * std::floor(off / 360.0);
      if (off > 270.0) off -= 360.0;
      return std::clamp(off / 90.0, 0.0, 1.0);
    };

    // The face's bands along each side's line (0 the quarter's first, 1 its last).
    struct Band {
      double w = 0;                           // its outer edge this far out from the bore's front radius
      double u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // its coordinates at its inner and outer edge
      V3 corner;                              // its outer edge's corner on the face
    };
    const size_t sideLine[2] = {size_t(q * per), size_t(q * per + per - 1)};
    const auto bandsOf = [&](int side) {
      std::vector<Band> bands;
      const double degrees = kPetalFrom[q] + 90.0 * side;
      const V3 from = lineFront[sideLine[side]];
      const double r0 = std::hypot(from.x, from.z);
      const V3 corner = side == 0 ? shell.front() : shell.back();
      const double reach = std::hypot(corner.x, corner.z);
      const auto onLine = [&](const FaceCorner& k) {
        const double off = std::atan2(k.p.z, k.p.x) * 180.0 / kPi - degrees;
        return std::fabs(off - 360.0 * std::round(off / 360.0)) <= kMuzzleLine;
      };
      struct Edge {
        double ra, rb;
        const FaceCorner* a;
        const FaceCorner* b;
      };
      std::vector<Edge> edges;
      for (const FaceTri& t : face) {
        const V3 mid = (t[0].p + t[1].p + t[2].p) * (1.0 / 3.0);
        double angle = std::atan2(mid.z, mid.x) * 180.0 / kPi;
        if (angle < 0) angle += 360.0;
        if (std::min(3, int(angle / 90.0)) != q) continue;
        for (size_t k = 0; k < 3; ++k) {
          const FaceCorner* a = &t[k];
          const FaceCorner* b = &t[(k + 1) % 3];
          if (!onLine(*a) || !onLine(*b)) continue;
          double ra = std::hypot(a->p.x, a->p.z), rb = std::hypot(b->p.x, b->p.z);
          if (ra > rb) {
            std::swap(ra, rb);
            std::swap(a, b);
          }
          if (rb - ra >= kBandLeast) edges.push_back({ra, rb, a, b});
        }
      }
      for (double at = r0; at < reach;) {
        const Edge* next = nullptr;
        for (const Edge& e : edges) {
          if (std::fabs(e.ra - at) <= kBandJoin && (next == nullptr || e.rb > next->rb)) next = &e;
        }
        if (next == nullptr) return std::vector<Band>{};
        bands.push_back({next->rb - r0, next->a->u, next->a->v, next->b->u, next->b->v, next->b->p});
        at = next->rb;
      }
      return bands;
    };
    std::vector<Band> bands[2];
    if (copied) {
      bands[0] = bandsOf(0);
      bands[1] = bandsOf(1);
    }
    const size_t nb = bands[0].size();
    bool banded = nb > 0 && bands[1].size() == nb;
    // The bore's grooves' radius on a side's line at depth y (the bore widening back from its front),
    // a point's distance out from them (between the sides by its share of the quarter), and a band's
    // outer edge's offset at share s.
    const auto grooveAt = [&](int side, double y) {
      const V3 p = lineFront[sideLine[side]];
      return std::hypot(p.x, p.z) + widen * std::max(0.0, p.y - y);
    };
    const auto outFrom = [&](V3 p) {
      const double s = shareOf(p);
      return std::hypot(p.x, p.z) - (grooveAt(0, p.y) * (1.0 - s) + grooveAt(1, p.y) * s);
    };
    const auto wAt = [&](size_t k, double s) { return bands[0][k].w * (1.0 - s) + bands[1][k].w * s; };
    if (banded) {
      // Every line between bands kBandClear clear of the bore's grooves and of the shell.
      for (size_t k = 0; k + 1 < nb; ++k) banded = banded && std::min(bands[0][k].w, bands[1][k].w) >= kBandClear;
      for (const V3& p : shell) {
        if (nb >= 2 && outFrom(p) < wAt(nb - 2, shareOf(p)) + kBandClear) banded = false;
      }
    }
    if (banded) {
      // The lines between the bands along each side, front to back: from the band's corner on the
      // face, then at each later ring's depth, at the corner's angle, the band's offset out from the
      // grooves.
      std::vector<std::vector<V3>> lines[2];
      for (int side = 0; side < 2; ++side) {
        for (size_t k = 0; k + 1 < nb; ++k) {
          const Band& band = bands[side][k];
          const double angle = std::atan2(band.corner.z, band.corner.x);
          std::vector<V3> line{band.corner};
          for (size_t i = 1; i < rings; ++i) {
            const double y = ringPoint(sideLine[side], i).y;
            const double r = grooveAt(side, y) + band.w;
            line.push_back({r * std::cos(angle), y, r * std::sin(angle)});
          }
          lines[side].push_back(std::move(line));
        }
      }
      // The arcs between them across the back: at the back ring's depth from the first side's line's
      // end to the last's, between them on the back ring's lines, as far out from its grooves as the
      // sides' lines are, by the share of the quarter passed.
      std::vector<std::vector<V3>> arcs;
      for (size_t k = 0; k + 1 < nb; ++k) {
        std::vector<V3> arc{lines[0][k].back()};
        for (int j = 1; j + 1 < per; ++j) {
          const V3 p = lineFront[size_t(q * per + j)];
          const double y = ringPoint(size_t(q * per + j), rings - 1).y;
          const double r = std::hypot(p.x, p.z) + widen * (p.y - y) + wAt(k, double(j) / double(per - 1));
          const double angle = std::atan2(p.z, p.x);
          arc.push_back({r * std::cos(angle), y, r * std::sin(angle)});
        }
        arc.push_back(lines[1][k].back());
        arcs.push_back(std::move(arc));
      }
      // Each wall band by band, its edges from the bore out (the last side's run back to front).
      for (int w = 0; w < 3; ++w) {
        const std::vector<Band>& own = bands[w == 2 ? 1 : 0];
        std::vector<std::vector<V3>> edges{boreEdge[w]};
        for (size_t k = 0; k + 1 < nb; ++k) {
          if (w == 1) {
            edges.push_back(arcs[k]);
          } else {
            std::vector<V3> line = lines[w == 2 ? 1 : 0][k];
            if (w == 2) std::reverse(line.begin(), line.end());
            edges.push_back(std::move(line));
          }
        }
        edges.push_back(shellEdge[w]);
        for (size_t k = 0; k < nb; ++k) {
          const std::vector<V3>& a = edges[k];
          const std::vector<V3>& b = edges[k + 1];
          const std::vector<int> aUv(a.size(), plainEntry(own[k].u0, own[k].v0));
          std::vector<int> bUv(b.size(), plainEntry(own[k].u1, own[k].v1));
          if (k + 1 == nb) {
            // The shell's edge: the last band's coordinates at its distance out from the grooves.
            for (size_t j = 0; j < b.size(); ++j) {
              const double s = shareOf(b[j]);
              const double w0 = nb >= 2 ? wAt(nb - 2, s) : 0.0, w1 = wAt(nb - 1, s);
              const double f = std::clamp((outFrom(b[j]) - w0) / std::max(w1 - w0, 1e-9), 0.0, 1.0);
              bUv[j] = plainEntry(own[k].u0 + (own[k].u1 - own[k].u0) * f, own[k].v0 + (own[k].v1 - own[k].v0) * f);
            }
          }
          strip(a, aUv, b, bUv, byAngle[w], facing[w]);
        }
      }
      ++stats.banded;
      stats.bands = nb;
    } else {
      // As the petal's outside at their depth: the sides kSideFace inside the quarter, the back at each
      // point's own angle within it.
      const double degreesOf[3] = {kPetalFrom[q] + kSideFace, -1.0, kPetalFrom[q] + 90.0 - kSideFace};
      for (int w = 0; w < 3; ++w) {
        const auto uvsOf = [&](const std::vector<V3>& edge) {
          std::vector<int> list;
          for (const V3& p : edge) {
            const double at = degreesOf[w] >= 0 ? degreesOf[w]
                                                : kPetalFrom[q] + std::clamp(shareOf(p) * 90.0, kSideFace, 90.0 - kSideFace);
            list.push_back(uvAt(p, at));
          }
          return list;
        };
        strip(boreEdge[w], uvsOf(boreEdge[w]), shellEdge[w], uvsOf(shellEdge[w]), byAngle[w], facing[w]);
      }
    }
    if (bad) return Fail(error, "a texture coordinate index out of range");
    c.nrm.assign(c.pos.size(), V3{});
    for (const auto& t : c.tris) {
      const V3 n = Cross(c.pos[t[1]] - c.pos[t[0]], c.pos[t[2]] - c.pos[t[0]]);
      for (const uint32_t v : t) c.nrm[v] = c.nrm[v] + n;
    }
    ++stats.closed;
    stats.closing += c.tris.size();
  }
  // Test 126: the plug, a disc across kPlugJoint kPlugBack behind the bore's back, on that joint, so the
  // tube's hollow doesn't show between the petals turned apart: its rim the tube's inside at that depth
  // (straight out from the axis every 360 / kPlugSteps degrees, the nearest of the joint's own
  // triangles met there, kPlugInset nearer), its middle on the axis, facing forward, as dark as the cap.
  uint32_t plugJoint = 0;
  std::vector<V3> plugRim;
  const double plugY = y1 - kPlugBack;
  if (const int found = skeleton.Find(kPlugJoint); found < 0) {
    stats.plugWhy = std::string("no joint ") + kPlugJoint;
  } else {
    plugJoint = skeleton.joints[size_t(found)].id;
    for (int k = 0; k < kPlugSteps; ++k) {
      const double angle = 2.0 * kPi * k / kPlugSteps;
      const V3 o{0, plugY, 0}, out{std::cos(angle), 0, std::sin(angle)};
      double best = 1e30;
      for (const Tri& t : tris) {
        if (rigid[t.pos[0]] != plugJoint || rigid[t.pos[1]] != plugJoint || rigid[t.pos[2]] != plugJoint) continue;
        double d = 0, u = 0, v = 0;
        if (Ray(o, out, pos[t.pos[0]], pos[t.pos[1]], pos[t.pos[2]], d, u, v)) best = std::min(best, d);
      }
      if (best > 1e29 || best <= kPlugInset) {
        plugRim.clear();
        stats.plugWhy = std::string(kPlugJoint) + " doesn't go all round at the plug's depth";
        break;
      }
      plugRim.push_back(o + out * (best - kPlugInset));
    }
  }
  // The copied face's own texture coordinates, each pair once.
  std::map<std::pair<double, double>, size_t> faceUv;  // -> its ringUv entry
  for (const FaceTri& t : face) {
    for (const FaceCorner& c : t) {
      if (faceUv.count({c.u, c.v}) != 0) continue;
      std::array<int, 12> maps;
      maps.fill(int(uvs.size() / 8));
      PutFloat(uvs, c.u);
      PutFloat(uvs, c.v);
      faceUv[{c.u, c.v}] = ringUv.size();
      ringUv.push_back(maps);
    }
  }
  if (uvs.size() / 8 > 0x10000) return Fail(error, "too many texture coordinates for 16-bit indices");
  Pad32(uvs);

  // The new vertices, petal by petal: the walls' rings, the front face (the copied one's corners in
  // the petal's quarter, or test 124's inner and outer rings), the cap's middle and rim, the closing
  // walls' (test 126); then the plug's.
  std::vector<int> uvOf;  // each new vertex's coordinates (ringUv)
  for (int q = 0; q < 4; ++q) {
    const uint32_t first = uint32_t(newPos.size());
    for (size_t i = 0; i < rings; ++i) {
      for (int j = 0; j < per; ++j) {
        const V3 p = ringPoint(size_t(q * per + j), i);
        const double r = std::hypot(p.x, p.z);
        newPos.push_back(p);
        newNrm.push_back({profile[i].first * p.x / r, profile[i].second, profile[i].first * p.z / r});
        uvOf.push_back(int(size_t(q) * rings + i));
      }
    }
    Piece facePiece{anchors[q].surface, anchors[q].at, {}};
    if (copied) {
      std::map<std::tuple<double, double, double, double, double, double, double, double>, uint32_t> corners;
      for (const FaceTri& t : face) {
        const V3 mid = (t[0].p + t[1].p + t[2].p) * (1.0 / 3.0);
        double angle = std::atan2(mid.z, mid.x) * 180.0 / kPi;
        if (angle < 0) angle += 360.0;
        if (std::min(3, int(angle / 90.0)) != q) continue;
        std::array<uint32_t, 3> v{};
        V3 facing;
        for (int k = 0; k < 3; ++k) {
          const FaceCorner& c = t[size_t(k)];
          const auto key = std::make_tuple(c.p.x, c.p.y, c.p.z, c.n.x, c.n.y, c.n.z, c.u, c.v);
          auto it = corners.find(key);
          if (it == corners.end()) {
            it = corners.emplace(key, uint32_t(newPos.size())).first;
            newPos.push_back(c.p);
            newNrm.push_back(c.n);
            uvOf.push_back(int(faceUv[{c.u, c.v}]));
          }
          v[size_t(k)] = it->second;
          facing = facing + c.n;
        }
        facePiece.tris.push_back(Facing(newPos, v[0], v[1], v[2], facing));
      }
    } else {
      const uint32_t faceAt = uint32_t(newPos.size());
      for (const double r : {groove, rim}) {
        for (int k = 0; k < per; ++k) {
          const double angle = (kPetalFrom[q] + 90.0 * k / kLiveSteps) * kPi / 180.0;
          newPos.push_back({r * std::cos(angle), y0, r * std::sin(angle)});
          newNrm.push_back({0, 1, 0});
          uvOf.push_back(int(size_t(q) * rings));
        }
      }
      for (int k = 0; k < kLiveSteps; ++k) {
        const uint32_t a = faceAt + uint32_t(k), b = a + 1, c = b + uint32_t(per), d = a + uint32_t(per);
        facePiece.tris.push_back(Facing(newPos, a, b, c, {0, 1, 0}));
        facePiece.tris.push_back(Facing(newPos, a, c, d, {0, 1, 0}));
      }
    }
    const uint32_t middle = uint32_t(newPos.size());
    newPos.push_back({0, y1, 0});
    newNrm.push_back({0, 1, 0});
    uvOf.push_back(int(capUv));
    for (int j = 0; j < per; ++j) {
      newPos.push_back(ringPoint(size_t(q * per + j), rings - 1));
      newNrm.push_back({0, 1, 0});
      uvOf.push_back(int(capUv));
    }
    const Closure& closure = closures[q];
    const uint32_t closeAt = uint32_t(newPos.size());
    for (size_t i = 0; i < closure.pos.size(); ++i) {
      newPos.push_back(closure.pos[i]);
      newNrm.push_back(closure.nrm[i]);
      uvOf.push_back(closure.uv[i]);
    }
    newRuns.push_back(uint32_t(newPos.size()) - first);

    Piece walls{anchors[q].surface, anchors[q].at, {}};
    for (size_t i = 0; i + 1 < rings; ++i) {
      for (int k = 0; k < kLiveSteps; ++k) {
        const uint32_t a = first + uint32_t(i * per + k), b = a + 1, c = b + uint32_t(per), d = a + uint32_t(per);
        const V3 inward = (newPos[a] + newPos[c]) * -0.5;
        const V3 in{inward.x, 0, inward.z};
        walls.tris.push_back(Facing(newPos, a, b, c, in));
        walls.tris.push_back(Facing(newPos, a, c, d, in));
      }
    }
    pieces.push_back(std::move(walls));
    pieces.push_back(std::move(facePiece));
    Piece end{anchors[q].surface, anchors[q].at, {}};
    for (int k = 0; k < kLiveSteps; ++k) {
      end.tris.push_back(Facing(newPos, middle, middle + 1 + uint32_t(k), middle + 2 + uint32_t(k), {0, 1, 0}));
    }
    pieces.push_back(std::move(end));
    Piece closing{anchors[q].surface, anchors[q].at, {}};
    for (const auto& t : closure.tris) closing.tris.push_back({closeAt + t[0], closeAt + t[1], closeAt + t[2]});
    if (!closing.tris.empty()) pieces.push_back(std::move(closing));
  }
  // The plug's (test 126): its middle, then its rim, on kPlugJoint alone (a fifth run).
  if (!plugRim.empty()) {
    const uint32_t middle = uint32_t(newPos.size());
    newPos.push_back({0, plugY, 0});
    for (const V3& p : plugRim) newPos.push_back(p);
    newNrm.resize(newPos.size(), V3{0, 1, 0});
    uvOf.resize(newPos.size(), int(capUv));
    newRuns.push_back(uint32_t(newPos.size()) - middle);
    Piece plug{anchors[0].surface, anchors[0].at, {}};
    const uint32_t n = uint32_t(plugRim.size());
    for (uint32_t k = 0; k < n; ++k) {
      plug.tris.push_back(Facing(newPos, middle, middle + 1 + k, middle + 1 + (k + 1) % n, {0, 1, 0}));
    }
    stats.plug = plug.tris.size();
    pieces.push_back(std::move(plug));
  }
  if (nfp + newPos.size() > 0x10000) return Fail(error, "too many vertices for 16-bit indices");
  stats.vertices = newPos.size();

  // New surfaces, one a material, tagged as the third-person cannon's alone: each record copied
  // from its anchor, its position and normal the new vertex's.
  std::map<uint32_t, std::pair<uint32_t, std::vector<uint8_t>>> byMaterial;  // template surface, records
  std::map<uint32_t, std::vector<V3>> pointsOf;
  for (const Piece& piece : pieces) {
    const Surface& from = surfaces[piece.surface];
    auto& entry = byMaterial[from.material];
    if (entry.second.empty()) entry.first = piece.surface;
    const std::vector<uint8_t>& bytes = model.surfaces[piece.surface];
    for (const auto& tri : piece.tris) {
      for (const uint32_t v : tri) {
        const size_t at = entry.second.size();
        entry.second.insert(entry.second.end(), bytes.begin() + std::ptrdiff_t(piece.at),
                            bytes.begin() + std::ptrdiff_t(piece.at + from.layout.size));
        const uint16_t index = uint16_t(nfp + v);
        port::WriteBE16(entry.second.data() + at, index);
        port::WriteBE16(entry.second.data() + at + size_t(from.layout.at[1]), index);
        for (size_t a = 4; a < 12; ++a) {
          const int uv = ringUv[size_t(uvOf[v])][a];
          if (uv >= 0 && from.layout.at[a] >= 0) port::WriteBE16(entry.second.data() + at + size_t(from.layout.at[a]), uint16_t(uv));
        }
        pointsOf[from.material].push_back(newPos[v]);
      }
      ++stats.triangles;
    }
  }
  for (const auto& [material, entry] : byMaterial) {
    const std::vector<uint8_t>& from = model.surfaces[entry.first];
    const Surface& layoutOf = surfaces[entry.first];
    std::vector<uint8_t> surface(from.begin(), from.begin() + 0x2C);
    surface.resize(0x80, 0);
    const std::vector<V3>& points = pointsOf[material];
    V3 centre;
    for (const V3& p : points) centre = centre + p;
    centre = centre * (1.0 / double(points.size()));
    port::WriteBEFloat(surface.data() + 0x00, float(centre.x));
    port::WriteBEFloat(surface.data() + 0x04, float(centre.y));
    port::WriteBEFloat(surface.data() + 0x08, float(centre.z));
    port::WriteBE32(surface.data() + 0x0C, material);
    port::WriteBE32(surface.data() + 0x14, 0);
    port::WriteBE32(surface.data() + 0x18, 0);
    port::WriteBE32(surface.data() + 0x1C, 0x40);
    port::WriteBEFloat(surface.data() + 0x20, 0.f);  // the normal hint: towards the muzzle
    port::WriteBEFloat(surface.data() + 0x24, 1.f);
    port::WriteBEFloat(surface.data() + 0x28, 0.f);
    for (int a = 0; a < 3; ++a) {
      port::WriteBEFloat(surface.data() + 0x2C + a * 4, 1e30f);
      port::WriteBEFloat(surface.data() + 0x38 + a * 4, -1e30f);
    }
    for (const V3& p : points) Grow(surface.data() + 0x2C, surface.data() + 0x38, p);
    port::WriteBE32(surface.data() + 0x5C, PortVisorMesh::kTag | PortVisorMesh::kThirdPerson);
    std::vector<uint8_t> list;
    PutTriangles(list, layoutOf.vat, entry.second, layoutOf.layout.size);
    SetList(surface, 0x80, std::move(list));
    model.surfaces.push_back(std::move(surface));
    ++stats.surfaces;
  }

  // Positions and normals: the skinned ones, then the new ones petal by petal.
  std::vector<uint8_t> positions(model.arrays[0].begin(), model.arrays[0].begin() + std::ptrdiff_t(size_t(nfp) * 12));
  std::vector<uint8_t> normals(model.arrays[1].begin(), model.arrays[1].begin() + std::ptrdiff_t(size_t(nfp) * normalSize));
  for (size_t i = 0; i < newPos.size(); ++i) {
    PutFloat(positions, newPos[i].x);
    PutFloat(positions, newPos[i].y);
    PutFloat(positions, newPos[i].z);
    PutNormal(normals, Unit(newNrm[i], {0, 1, 0}), shortNormals);
  }
  Pad32(positions);
  Pad32(normals);
  model.arrays[0] = std::move(positions);
  model.arrays[1] = std::move(normals);
  for (const V3& p : newPos) Grow(model.header.data() + 0x0C, model.header.data() + 0x18, p);
  outCmdl = PortEchoesSuits::WriteCmdl(model);

  // The skin: its runs, then each petal's new vertices on it alone, then the plug's on its joint.
  Put32(outCskr, runCount + uint32_t(newRuns.size()));
  outCskr.insert(outCskr.end(), cskr.begin() + 4, cskr.begin() + std::ptrdiff_t(skinEnd));
  for (size_t r = 0; r < newRuns.size(); ++r) {
    Put32(outCskr, 1);
    Put32(outCskr, r < 4 ? joints[r] : plugJoint);
    PutFloat(outCskr, 1.0);
    Put32(outCskr, newRuns[r]);
  }
  const uint32_t vertices = uint32_t(nfp + newPos.size());
  for (const uint32_t word : {0xFFFFFFFFu, vertices, 0xFFFFFFFFu, vertices}) Put32(outCskr, word);
  return true;
}

bool StaticBarrel(const std::vector<uint8_t>& cmdl, std::vector<uint8_t>& outCmdl, BarrelStats& stats, std::string* error) {
  stats = BarrelStats{};
  outCmdl.clear();
  PortEchoesSuits::PrimeCmdl model;
  if (!PortEchoesSuits::ReadCmdl(cmdl, model, error)) return false;
  PortEchoesSuits::MaterialSet set;
  if (model.materialSets.empty() || !PortEchoesSuits::ParseSet(model.materialSets[0], set, error)) {
    return Fail(error, "model has no material set");
  }
  if (model.arrays.size() < 4) return Fail(error, "model has too few arrays");
  const uint32_t flags = port::ReadBE32(model.header.data() + 8);
  const bool shortNormals = (flags & 0x2) != 0;
  const size_t normalSize = shortNormals ? 6 : 12;
  std::vector<Surface> surfaces;
  std::vector<Tri> tris;
  if (!ParseSurfaces(model, set, surfaces, tris, error)) return false;
  const size_t npos = model.arrays[0].size() / 12;
  const auto posOf = [&](uint32_t i) { return ReadV3(model.arrays[0].data() + size_t(i) * 12); };
  bool paired = true;
  for (const Tri& t : tris) {
    for (int k = 0; k < 3; ++k) {
      if (t.pos[k] >= npos) return Fail(error, "a position index out of range");
      if (port::ReadBE16(model.surfaces[t.surface].data() + t.at[k] + size_t(surfaces[t.surface].layout.at[1])) != t.pos[k]) {
        paired = false;
      }
    }
  }

  // The muzzle (the greatest x) and the barrel's axis: the middle of what lies within 1 cm of it
  // (the muzzle's face and the bore's front ring, rings about the axis both).
  double muzzle = -1e30;
  for (const Tri& t : tris) {
    for (const uint32_t p : t.pos) muzzle = std::max(muzzle, posOf(p).x);
  }
  const auto key = [](V3 p) {
    return std::make_tuple(std::llround(p.x * 1e4), std::llround(p.y * 1e4), std::llround(p.z * 1e4));
  };
  double cy = 0, cz = 0;
  {
    std::set<std::tuple<long long, long long, long long>> seen;
    for (const Tri& t : tris) {
      for (const uint32_t i : t.pos) {
        const V3 p = posOf(i);
        if (muzzle - p.x < 0.01 && seen.insert(key(p)).second) {
          cy += p.y;
          cz += p.z;
        }
      }
    }
    if (seen.size() < 8) return Fail(error, "no muzzle");
    cy /= double(seen.size());
    cz /= double(seen.size());
  }

  // The bore: the material with the most area facing the axis near the muzzle; its walls, the
  // triangles of it there facing the axis.
  std::vector<double> facingArea(set.materials.size(), 0.0);
  std::vector<bool> facingAxis(tris.size(), false);
  for (size_t k = 0; k < tris.size(); ++k) {
    const Tri& t = tris[k];
    const V3 a = posOf(t.pos[0]), b = posOf(t.pos[1]), c = posOf(t.pos[2]);
    const V3 n = Cross(b - a, c - a);
    const double len = Length(n);
    if (len < 1e-12) continue;
    const V3 m = (a + b + c) * (1.0 / 3.0);
    const double ry = m.y - cy, rz = m.z - cz, r = std::hypot(ry, rz);
    if (muzzle - m.x > kStaticNear || r > kStaticRadius || r < 1e-6) continue;
    if ((n.y * ry + n.z * rz) / (len * r) < -0.5 && std::fabs(n.x) / len < 0.5) {
      facingAxis[k] = true;
      facingArea[surfaces[t.surface].material] += 0.5 * len;
    }
  }
  const uint32_t bore = uint32_t(std::max_element(facingArea.begin(), facingArea.end()) - facingArea.begin());
  if (facingArea[bore] < kStaticBoreArea) return Fail(error, "no bore");
  stats.wallMaterial = bore;
  {
    bool stripes = false;
    for (const uint32_t texture : TexturesOf(set, bore)) {
      for (const uint32_t known : kStripeTextures) stripes = stripes || texture == known;
    }
    if (!stripes) return Fail(error, "its bore's texture isn't the stripes this knows");
  }
  std::vector<size_t> walls;
  for (size_t k = 0; k < tris.size(); ++k) {
    if (facingAxis[k] && surfaces[tris[k].surface].material == bore) walls.push_back(k);
  }
  const Layout& layout = surfaces[tris[walls[0]].surface].layout;
  for (const size_t k : walls) {
    const Tri& t = tris[k];
    const uint8_t* bytes = model.surfaces[t.surface].data();
    for (int c = 0; c < 3; ++c) {
      int uv = -1;
      for (size_t a = 4; a < 12; ++a) {
        if (layout.at[a] < 0) continue;
        if (layout.width[a] != 2) return Fail(error, "8-bit texture coordinate indices in its bore");
        const int index = port::ReadBE16(bytes + t.at[c] + size_t(layout.at[a]));
        if (uv >= 0 && index != uv) return Fail(error, "its bore's texture coordinates differ by map");
        uv = index;
      }
    }
  }

  // Its lines: the walls' corners by angle about the axis, each line's front to back.
  std::map<std::tuple<long long, long long, long long>, V3> corners;
  for (const size_t k : walls) {
    for (const uint32_t i : tris[k].pos) corners.emplace(key(posOf(i)), posOf(i));
  }
  std::vector<std::pair<double, V3>> byAngle;
  for (const auto& [_, p] : corners) {
    double angle = std::atan2(p.z - cz, p.y - cy) * 180.0 / kPi;
    if (angle < 0) angle += 360.0;
    byAngle.emplace_back(angle, p);
  }
  std::sort(byAngle.begin(), byAngle.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<std::vector<V3>> lines;
  std::vector<double> lineAngle;
  for (size_t i = 0; i < byAngle.size(); ++i) {
    if (i == 0 || byAngle[i].first - byAngle[i - 1].first > kStaticAngle) {
      lines.emplace_back();
      lineAngle.push_back(byAngle[i].first);
    }
    lines.back().push_back(byAngle[i].second);
  }
  if (lines.size() > 1 && lineAngle[0] + 360.0 - byAngle.back().first <= kStaticAngle) {
    lines[0].insert(lines[0].end(), lines.back().begin(), lines.back().end());
    lines.pop_back();
  }
  for (std::vector<V3>& line : lines) {
    std::sort(line.begin(), line.end(), [](V3 a, V3 b) { return a.x > b.x; });
    std::vector<V3> merged;
    for (const V3& p : line) {
      if (merged.empty() || Length(p - merged.back()) > 0.001) merged.push_back(p);
    }
    line = std::move(merged);
  }
  const size_t L = lines.size();
  if (L < 8) return Fail(error, "its bore isn't rings about the axis");
  for (const std::vector<V3>& line : lines) {
    if (line.size() < 2 || std::fabs(line.front().x - lines[0].front().x) > kStaticEnds ||
        std::fabs(line.back().x - lines[0].back().x) > kStaticEnds) {
      return Fail(error, "its bore's lines differ in length");
    }
  }
  // Each wall between two neighbouring lines; the depths each pair's walls cover. A pair covered
  // from the front to the back is whole and is made again; one with an opening in it (the Phazon
  // cannon's four slots) keeps its walls, and the lines beside it stay where they are (no rib
  // moves them), so the new walls meet the kept ones.
  std::vector<bool> whole(L, false), flat(L, false);
  std::vector<bool> inWhole(walls.size(), false);
  {
    std::map<std::tuple<long long, long long, long long>, size_t> lineOf;
    for (size_t j = 0; j < L; ++j) {
      for (const V3& p : lines[j]) lineOf[key(p)] = j;
    }
    std::vector<size_t> pairOf(walls.size());
    std::vector<std::vector<std::pair<double, double>>> cover(L);
    for (size_t w = 0; w < walls.size(); ++w) {
      std::set<size_t> js;
      double lo = 1e30, hi = -1e30;
      for (const uint32_t i : tris[walls[w]].pos) {
        const auto found = lineOf.find(key(posOf(i)));
        if (found == lineOf.end()) return Fail(error, "its bore's walls leave its lines");
        js.insert(found->second);
        lo = std::min(lo, muzzle - posOf(i).x);
        hi = std::max(hi, muzzle - posOf(i).x);
      }
      if (js.size() != 2) return Fail(error, "a wall of its bore isn't between two lines");
      const size_t a = *js.begin(), b = *js.rbegin();
      if (b == a + 1) {
        pairOf[w] = a;
      } else if (a == 0 && b == L - 1) {
        pairOf[w] = b;
      } else {
        return Fail(error, "its bore's walls skip a line");
      }
      cover[pairOf[w]].emplace_back(lo, hi);
    }
    for (size_t j = 0; j < L; ++j) {
      const std::vector<V3>& a = lines[j];
      const std::vector<V3>& b = lines[(j + 1) % L];
      const double first = muzzle - std::max(a.front().x, b.front().x), last = muzzle - std::min(a.back().x, b.back().x);
      std::sort(cover[j].begin(), cover[j].end());
      double reach = first;
      for (const auto& [lo, hi] : cover[j]) {
        if (lo > reach + 0.001) break;
        reach = std::max(reach, hi);
      }
      whole[j] = reach >= last - 0.001;
#ifdef PORT_BARREL_DEBUG
      std::fprintf(stderr, "pair %zu: %zu walls, reach %.4f of %.4f-%.4f%s\n", j, cover[j].size(), reach, first, last, whole[j] ? " whole" : "");
#endif
    }
    for (size_t j = 0; j < L; ++j) flat[j] = !whole[j] || !whole[(j + L - 1) % L];
    for (size_t w = 0; w < walls.size(); ++w) inWhole[w] = whole[pairOf[w]];
  }
  size_t wholePairs = 0;
  for (size_t j = 0; j < L; ++j) wholePairs += whole[j] ? 1 : 0;
  if (wholePairs == 0) return Fail(error, "its bore has no whole wall");
  stats.lines = L;
  stats.kept = size_t(std::count(inWhole.begin(), inWhole.end(), false));

  // The new walls: along each line by its length, ribs moved in towards the axis's point there.
  std::vector<double> lineLength(L, 0.0);
  double length = 0;
  for (size_t j = 0; j < L; ++j) {
    for (size_t k = 0; k + 1 < lines[j].size(); ++k) lineLength[j] += Length(lines[j][k + 1] - lines[j][k]);
    length += lineLength[j] / double(L);
  }
  const auto along = [&](size_t j, double s) {
    const double want = s * lineLength[j];
    const size_t K = lines[j].size();
    double run = 0;
    for (size_t k = 0; k + 1 < K; ++k) {
      const double seg = Length(lines[j][k + 1] - lines[j][k]);
      if (run + seg >= want || k + 2 == K) {
        const double f = seg > 0 ? std::clamp((want - run) / seg, 0.0, 1.0) : 0.0;
        return lines[j][k] + (lines[j][k + 1] - lines[j][k]) * f;
      }
      run += seg;
    }
    return lines[j][0];
  };
  const auto centreAt = [&](double s) {
    V3 c;
    for (size_t j = 0; j < L; ++j) c = c + along(j, s);
    return c * (1.0 / double(L));
  };
  double meanRadius = 0;
  for (size_t j = 0; j < L; ++j) {
    for (const double s : {0.0, 0.5, 1.0}) meanRadius += Length(along(j, s) - centreAt(s)) / double(3 * L);
  }
  const int ribs = std::max(2, int(std::lround(length / kStaticPeriod)));
  const double rib = kStaticRib * meanRadius;
  stats.ribs = size_t(ribs);
  stats.radius = meanRadius;
  stats.length = length;
  std::vector<double> ringAt;
  std::vector<bool> ringTop;
  Rings(ribs, ringAt, ringTop);
  const size_t R = ringAt.size();
  std::vector<V3> newPos(R * L), newNrm(R * L);
  std::vector<V3> centres(R);
  for (size_t i = 0; i < R; ++i) {
    centres[i] = centreAt(ringAt[i]);
    for (size_t j = 0; j < L; ++j) {
      const V3 p = along(j, ringAt[i]);
      newPos[i * L + j] = ringTop[i] && !flat[j] ? p + Unit(centres[i] - p, {0, 0, 0}) * rib : p;
    }
  }
  std::vector<std::array<uint32_t, 3>> newTris;
  for (size_t i = 0; i + 1 < R; ++i) {
    for (size_t j = 0; j < L; ++j) {
      if (!whole[j]) continue;
      const uint32_t a = uint32_t(i * L + j), b = uint32_t(i * L + (j + 1) % L), c = b + uint32_t(L), d = a + uint32_t(L);
      const V3 in = (centres[i] + centres[i + 1]) * 0.5 - (newPos[a] + newPos[c]) * 0.5;
      for (const auto& tri : {Facing(newPos, a, b, c, in), Facing(newPos, a, c, d, in)}) {
        newTris.push_back(tri);
        const V3 n = Cross(newPos[tri[1]] - newPos[tri[0]], newPos[tri[2]] - newPos[tri[0]]);
        for (const uint32_t v : tri) newNrm[v] = newNrm[v] + n;
      }
    }
  }
  const size_t posBase = Whole(model.arrays[0], 12);
  size_t nrmBase = Whole(model.arrays[1], normalSize);
  if (paired) {
    model.arrays[1].resize(posBase * normalSize, 0);
    nrmBase = posBase;
  }
  const size_t uvBase = Whole(model.arrays[3], 8);
  if (posBase + newPos.size() > 0x10000 || nrmBase + newPos.size() > 0x10000 || uvBase + R > 0x10000) {
    return Fail(error, "too many vertices for 16-bit indices");
  }
  for (size_t v = 0; v < newPos.size(); ++v) {
    PutFloat(model.arrays[0], newPos[v].x);
    PutFloat(model.arrays[0], newPos[v].y);
    PutFloat(model.arrays[0], newPos[v].z);
    PutNormal(model.arrays[1], Unit(newNrm[v], {1, 0, 0}), shortNormals);
  }
  for (size_t i = 0; i < R; ++i) {
    PutFloat(model.arrays[3], kRampU0 + (kRampU1 - kRampU0) * ringAt[i]);
    PutFloat(model.arrays[3], kRampV);
  }
  for (const size_t a : {size_t(0), size_t(1), size_t(3)}) Pad32(model.arrays[a]);

  // The walls' surfaces: their other triangles kept (whole primitives as they were), the old walls
  // out, the new ones in the first, each record the first wall's with the new indices.
  std::vector<bool> isWall(tris.size(), false);
  size_t firstWall = tris.size();
  std::set<uint32_t> changed;
  for (size_t w = 0; w < walls.size(); ++w) {
    if (!inWhole[w]) continue;
    isWall[walls[w]] = true;
    changed.insert(tris[walls[w]].surface);
    firstWall = std::min(firstWall, walls[w]);
  }
  std::map<uint32_t, std::vector<size_t>> trisOf;
  for (size_t k = 0; k < tris.size(); ++k) trisOf[tris[k].surface].push_back(k);
  const Tri& model0 = tris[firstWall];
  const std::vector<uint8_t> record(model.surfaces[model0.surface].begin() + std::ptrdiff_t(model0.at[0]),
                                    model.surfaces[model0.surface].begin() + std::ptrdiff_t(model0.at[0] + layout.size));
  for (const uint32_t s : changed) {
    std::vector<uint8_t>& bytes = model.surfaces[s];
    const Surface& surface = surfaces[s];
    std::vector<bool> broken(surface.prims.size(), false);
    for (const size_t k : trisOf[s]) {
      if (isWall[k]) broken[tris[k].prim] = true;
    }
    std::vector<uint8_t> list;
    std::map<uint8_t, std::vector<uint8_t>> loose;
    for (size_t p = 0; p < surface.prims.size(); ++p) {
      if (!broken[p]) {
        list.insert(list.end(), bytes.begin() + std::ptrdiff_t(surface.prims[p].first),
                    bytes.begin() + std::ptrdiff_t(surface.prims[p].second));
      }
    }
    for (const size_t k : trisOf[s]) {
      const Tri& t = tris[k];
      if (!broken[t.prim] || isWall[k]) continue;
      const V3 a = posOf(t.pos[0]), b = posOf(t.pos[1]), c = posOf(t.pos[2]);
      if (Length(Cross(b - a, c - a)) < 1e-12) continue;
      for (int c2 = 0; c2 < 3; ++c2) {
        loose[t.vat].insert(loose[t.vat].end(), bytes.begin() + std::ptrdiff_t(t.at[c2]),
                            bytes.begin() + std::ptrdiff_t(t.at[c2] + surface.layout.size));
      }
    }
    if (s == model0.surface) {
      std::vector<uint8_t>& out = loose[model0.vat];
      for (const auto& tri : newTris) {
        for (const uint32_t v : tri) {
          const size_t at = out.size();
          out.insert(out.end(), record.begin(), record.end());
          port::WriteBE16(out.data() + at, uint16_t(posBase + v));
          port::WriteBE16(out.data() + at + size_t(layout.at[1]), uint16_t(nrmBase + v));
          for (size_t a = 4; a < 12; ++a) {
            if (layout.at[a] >= 0) port::WriteBE16(out.data() + at + size_t(layout.at[a]), uint16_t(uvBase + v / L));
          }
        }
      }
      if (port::ReadBE32(bytes.data() + 0x1C) != 0 && bytes.size() >= 0x44) {
        for (const V3& p : newPos) Grow(bytes.data() + 0x2C, bytes.data() + 0x38, p);
      }
    }
    for (const auto& [vat, records] : loose) PutTriangles(list, vat, records, surface.layout.size);
    SetList(bytes, surface.listAt, std::move(list));
  }
  for (const V3& p : newPos) Grow(model.header.data() + 0x0C, model.header.data() + 0x18, p);
  stats.vertices = newPos.size();
  stats.triangles = newTris.size();
  stats.removed = walls.size() - stats.kept;
  outCmdl = PortEchoesSuits::WriteCmdl(model);
  return true;
}

}  // namespace PortCannonFill
