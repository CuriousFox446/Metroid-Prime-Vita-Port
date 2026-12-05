// The arm cannons' barrels made real (port_cannon_fill.h, 0.46.0 test 124): LiveBarrel and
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

// The static barrel, in the cutscene cannon's space (the barrel along +x, its muzzle at the model's
// greatest x).
constexpr double kStaticNear = 0.3;      // the bore lies within this depth of the muzzle
constexpr double kStaticRadius = 0.08;   // and this radius of its axis
constexpr double kStaticBoreArea = 0.005;  // at least this much of it faces the axis
constexpr double kStaticAngle = 3.0;     // degrees: a wall corner this near a line's angle is on it
constexpr double kStaticEnds = 0.01;     // every line's front and back this near the first's (its rings lean)
constexpr double kStaticPeriod = 0.015;  // a rib's length
constexpr double kStaticRib = 0.0667;    // a rib's height over the bore's mean radius
// The stripe texture of the cutscene cannons' bores (67245693, ped-suit's copy 4272110A): 128 x 64,
// its slanted stripes noisy everywhere (no path through them stays smooth) but its black edge
// (column 117 on). The new walls fade along their length from texel (115, 44), light, through 116 to
// 117, black, on that one row: the light falls off down the barrel with no painted stripe left.
constexpr uint32_t kStripeTextures[] = {0x67245693u, 0x4272110Au};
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

}  // namespace

bool LiveBarrel(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
                const TextureFetch& texture, std::vector<uint8_t>& outCmdl, std::vector<uint8_t>& outCskr, BarrelStats& stats,
                std::string* error) {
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
  const double groove = inner - kLiveInset, crest = groove - kLiveRib, rim = outer - kLiveInset;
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
  stats.ribs = kLiveRibs;
  stats.wallMaterial = surfaces[anchors[0].surface].material;

  // The new vertices, petal by petal: the walls' rings, the front face's inner and outer rings, the
  // cap's middle and rim.
  std::vector<double> ringAt;
  std::vector<bool> ringTop;
  Rings(kLiveRibs, ringAt, ringTop);
  const size_t rings = ringAt.size();
  const int per = kLiveSteps + 1;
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
  const auto radiusOf = [&](size_t i) { return ringTop[i] ? crest : groove; };
  const auto yOf = [&](size_t i) { return y0 + (y1 - y0) * ringAt[i]; };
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
  // The bore's texture coordinates: each ring's those of its petal's outside straight out from the
  // axis at the quarter's middle, at the ring's depth (every map of the anchor's material, from the
  // triangle met there), so the barrel's own metal, its panels and their seams carry on inside; the
  // front face takes the front ring's, the cap the back ring's; where nothing of the petal lies
  // straight out, the anchor's own.
  std::vector<uint8_t>& uvs = model.arrays[3];
  const size_t uvCount = Whole(uvs, 8);
  std::vector<std::array<int, 12>> ringUv(4 * rings);
  for (int q = 0; q < 4; ++q) {
    const Surface& from = surfaces[anchors[q].surface];
    const double mid = (kPetalFrom[q] + 45.0) * kPi / 180.0;
    const V3 out{std::cos(mid), 0, std::sin(mid)};
    for (size_t i = 0; i < rings; ++i) {
      std::array<int, 12>& set = ringUv[size_t(q) * rings + i];
      set.fill(-1);
      const V3 o{0, yOf(i), 0};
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
      if (hit == nullptr) continue;
      ++stats.uvHits;
      const uint8_t* bytes = model.surfaces[hit->surface].data();
      const double w[3] = {1.0 - hu - hv, hu, hv};
      for (size_t a = 4; a < 12; ++a) {
        if (from.layout.at[a] < 0) continue;
        double uu = 0, vv = 0;
        for (int k = 0; k < 3; ++k) {
          const uint16_t index = port::ReadBE16(bytes + hit->at[k] + size_t(from.layout.at[a]));
          if (index >= uvCount) return Fail(error, "a texture coordinate index out of range");
          uu += w[k] * double(port::ReadBEFloat(uvs.data() + size_t(index) * 8));
          vv += w[k] * double(port::ReadBEFloat(uvs.data() + size_t(index) * 8 + 4));
        }
        set[a] = int(uvs.size() / 8);
        PutFloat(uvs, uu);
        PutFloat(uvs, vv);
      }
    }
  }
  // The cap: the darkest texel of the walls' first texture (opaque, its neighbours as dark) in every
  // map, so the bore ends in shadow; the back ring's coordinates when that texture can't be read.
  ringUv.push_back(ringUv[rings - 1]);
  const size_t capUv = ringUv.size() - 1;
  {
    const std::vector<uint32_t> textures = TexturesOf(set, surfaces[anchors[0].surface].material);
    std::vector<uint8_t> bytes;
    std::vector<int> lum;
    int w = 0, h = 0, dark = 0;
    double du = 0, dv = 0;
    if (!textures.empty() && texture && texture(textures[0], bytes) && CmprLuminance(bytes, w, h, lum) &&
        DarkTexel(w, h, lum, du, dv, dark)) {
      ringUv[capUv].fill(int(uvs.size() / 8));
      PutFloat(uvs, du);
      PutFloat(uvs, dv);
      stats.capLuminance = dark;
    }
  }
  if (uvs.size() / 8 > 0x10000) return Fail(error, "too many texture coordinates for 16-bit indices");
  Pad32(uvs);
  std::vector<int> uvOf;  // each new vertex's ring's coordinates (ringUv)
  for (int q = 0; q < 4; ++q) {
    const uint32_t first = uint32_t(newPos.size());
    std::vector<double> cs(per), sn(per);
    for (int k = 0; k < per; ++k) {
      const double angle = (kPetalFrom[q] + 90.0 * k / kLiveSteps) * kPi / 180.0;
      cs[size_t(k)] = std::cos(angle);
      sn[size_t(k)] = std::sin(angle);
    }
    for (size_t i = 0; i < rings; ++i) {
      for (int k = 0; k < per; ++k) {
        const double r = radiusOf(i);
        newPos.push_back({r * cs[size_t(k)], yOf(i), r * sn[size_t(k)]});
        newNrm.push_back({profile[i].first * cs[size_t(k)], profile[i].second, profile[i].first * sn[size_t(k)]});
        uvOf.push_back(int(size_t(q) * rings + i));
      }
    }
    const uint32_t face = uint32_t(newPos.size());
    for (const double r : {groove, rim}) {
      for (int k = 0; k < per; ++k) {
        newPos.push_back({r * cs[size_t(k)], y0, r * sn[size_t(k)]});
        newNrm.push_back({0, 1, 0});
        uvOf.push_back(int(size_t(q) * rings));
      }
    }
    const uint32_t middle = uint32_t(newPos.size());
    newPos.push_back({0, y1, 0});
    newNrm.push_back({0, 1, 0});
    uvOf.push_back(int(capUv));
    for (int k = 0; k < per; ++k) {
      newPos.push_back({groove * cs[size_t(k)], y1, groove * sn[size_t(k)]});
      newNrm.push_back({0, 1, 0});
      uvOf.push_back(int(capUv));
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
    for (int k = 0; k < kLiveSteps; ++k) {
      const uint32_t a = face + uint32_t(k), b = a + 1, c = b + uint32_t(per), d = a + uint32_t(per);
      walls.tris.push_back(Facing(newPos, a, b, c, {0, 1, 0}));
      walls.tris.push_back(Facing(newPos, a, c, d, {0, 1, 0}));
    }
    pieces.push_back(std::move(walls));
    Piece end{anchors[q].surface, anchors[q].at, {}};
    for (int k = 0; k < kLiveSteps; ++k) {
      end.tris.push_back(Facing(newPos, middle, middle + 1 + uint32_t(k), middle + 2 + uint32_t(k), {0, 1, 0}));
    }
    pieces.push_back(std::move(end));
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

  // The skin: its runs, then each petal's new vertices on it alone.
  Put32(outCskr, runCount + 4);
  outCskr.insert(outCskr.end(), cskr.begin() + 4, cskr.begin() + std::ptrdiff_t(skinEnd));
  for (int q = 0; q < 4; ++q) {
    Put32(outCskr, 1);
    Put32(outCskr, joints[q]);
    PutFloat(outCskr, 1.0);
    Put32(outCskr, newRuns[size_t(q)]);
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
