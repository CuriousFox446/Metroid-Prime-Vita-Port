// The first-person arm cannon closed for third person (port_cannon_fill.h): the model work, on bytes
// alone. The disc, the cache and the mods are port_cannon_fill_disc.cpp's.

#include "port_cannon_fill.h"

#include "port_bytes.h"
#include "port_echoes_suits.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

namespace PortCannonFill {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kPlane = 0.001;        // a corner this near x = 0 lies on the barrel's plane
constexpr double kMatch = 0.0015;       // an outer triangle this near a mirrored one, at every corner, is its match
constexpr double kWeldSame = 0.003;     // a mirrored vertex welds onto one of its own (partnered) weights this near
constexpr double kGrid = 0.01;          // the vertex and triangle grids' cells, in the gun's units
constexpr double kCoverGrid = 0.02;     // the coverage grid's cells
constexpr double kFront = 0.02;         // how far in front of a mirrored triangle a surface covers it
constexpr double kBehind = 0.008;       // and how far behind it
constexpr int kNeed = 2;                // of a mirrored triangle's 4 samples covered: the model has it there
constexpr double kClosedShare = 0.005;  // under this much of the area changed: symmetric already
constexpr double kOffAxis = 0.005;      // a joint farther than this off x = 0 pairs with the one at its mirrored place,
constexpr double kPartnerNear = 0.002;  // which lies this near it (the nozzles' pairs are 0.8 mm off)
// The first-person eye in the gun's space (the camera's place for the gun at rest).
constexpr double kEye[3] = {-0.25, -0.30, 0.35};
// What first person sees of the gun: its depth from the eye at these pitches (degrees down), kViewFov
// degrees high, 16:9, kViewRows rows. A mirrored triangle with any pixel in front of it (by more than
// kViewSlack) would show there; a pixel kViewWiden past an edge (in barycentric units) counts.
constexpr double kPitches[] = {-10.0, 5.0, 20.0, 35.0, 50.0};
constexpr int kViewRows = 540;
constexpr int kViewCols = 960;
constexpr double kViewFov = 55.0;
constexpr double kViewSlack = 0.0005;
constexpr double kViewWiden = 0.02;
constexpr uint32_t kPortBaseMagic = 0x50424958;  // 'PBIX': base indices (CCubeSurface::PortBaseIndices)

bool Fail(std::string* error, const std::string& why) {
  if (error) {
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
// About the barrel: x = 0 of the gun's space.
V3 Reflect(V3 a) { return {-a.x, a.y, a.z}; }

using Corners = std::array<V3, 3>;
V3 FaceNormal(const Corners& p) { return Cross(p[1] - p[0], p[2] - p[0]); }
V3 Centre(const Corners& p) { return (p[0] + p[1] + p[2]) * (1.0 / 3.0); }
const V3 kEyeAt{kEye[0], kEye[1], kEye[2]};
bool FacesEye(const Corners& p) { return Dot(FaceNormal(p), kEyeAt - Centre(p)) > 0; }

V3 ReadV3(const uint8_t* p) {
  return {double(port::ReadBEFloat(p)), double(port::ReadBEFloat(p + 4)), double(port::ReadBEFloat(p + 8))};
}
void PutFloat(std::vector<uint8_t>& out, double value) {
  uint8_t b[4];
  port::WriteBEFloat(b, float(value));
  out.insert(out.end(), b, b + 4);
}
void Put32(std::vector<uint8_t>& out, uint32_t value) {
  uint8_t b[4];
  port::WriteBE32(b, value);
  out.insert(out.end(), b, b + 4);
}
void Put16(std::vector<uint8_t>& out, uint16_t value) {
  uint8_t b[2];
  port::WriteBE16(b, value);
  out.insert(out.end(), b, b + 2);
}
void Pad32(std::vector<uint8_t>& out) { out.resize((out.size() + 31) & ~size_t(31), 0); }

int64_t CellOf(double v, double size) { return int64_t(std::floor(v / size)); }
uint64_t CellKey(int64_t x, int64_t y, int64_t z) {
  constexpr int64_t kBias = int64_t(1) << 20;
  return (uint64_t(x + kBias) << 42) | (uint64_t(y + kBias) << 21) | uint64_t(z + kBias);
}
uint64_t CellKey(V3 p, double size) { return CellKey(CellOf(p.x, size), CellOf(p.y, size), CellOf(p.z, size)); }

// (joint, weight) pairs, by joint.
using Weights = std::vector<std::pair<uint32_t, double>>;

struct Run {
  size_t at = 0, size = 0;  // its weights' bytes in the skin: u32 count, (u32 joint, f32 weight) pairs
  uint32_t count = 0;
  uint32_t own = 0, mirrored = 0;  // its weights and its partners', interned
};

struct Prim {
  size_t start = 0, end = 0;  // its bytes in the surface, its command first
  uint8_t format = 0;
  size_t firstTri = 0, tris = 0;
};

struct List {
  uint32_t vaf = 0;
  size_t vertexSize = 0, nrmAt = 0;
  std::vector<size_t> prims;
};

enum class Side : uint8_t { kPlane, kInner, kOuter, kCrossing };

struct Tri {
  uint32_t surface = 0;
  uint8_t format = 0;
  size_t prim = 0;
  size_t at[3] = {};  // its vertices' bytes in the surface, wound as drawn
  uint32_t pos[3] = {}, nrm[3] = {};
  Side side = Side::kCrossing;
  double area = 0;
  bool degenerate = false;
};

// The first-person eye looking `pitch` degrees down from the barrel's way: a triangle's pixels and depths.
struct View {
  struct Box {
    int x0 = kViewCols, y0 = kViewRows, x1 = -1, y1 = -1;
    bool Empty() const { return x0 > x1 || y0 > y1; }
  };
  V3 f, r, u;
  double scale = 0.5 * kViewRows / std::tan(kViewFov * kPi / 360.0);

  explicit View(double pitch) {
    const double a = pitch * kPi / 180.0;
    f = {0.0, std::cos(a), -std::sin(a)};
    r = Cross(f, {0.0, 0.0, 1.0});
    r = r * (1.0 / Length(r));
    u = Cross(r, f);
  }
  // Its corners on the screen; false when one lies at or behind the eye.
  bool Project(const Corners& p, double x[3], double y[3], double z[3]) const {
    for (int k = 0; k < 3; ++k) {
      const V3 d = p[k] - kEyeAt;
      z[k] = Dot(d, f);
      const double w = std::max(z[k], 1e-3);
      x[k] = kViewCols / 2.0 + scale * Dot(d, r) / w;
      y[k] = kViewRows / 2.0 - scale * Dot(d, u) / w;
    }
    return std::min({z[0], z[1], z[2]}) > 0.01;
  }
  static Box Range(const double x[3], const double y[3]) {
    Box box;
    box.x0 = std::max(0, int(std::min({x[0], x[1], x[2]})));
    box.x1 = std::min(kViewCols - 1, int(std::max({x[0], x[1], x[2]})) + 1);
    box.y0 = std::max(0, int(std::min({y[0], y[1], y[2]})));
    box.y1 = std::min(kViewRows - 1, int(std::max({y[0], y[1], y[2]})) + 1);
    return box;
  }
  void Grow(const Corners& p, Box& box) const {
    double x[3], y[3], z[3];
    if (!Project(p, x, y, z)) {
      return;
    }
    const Box b = Range(x, y);
    box.x0 = std::min(box.x0, b.x0);
    box.y0 = std::min(box.y0, b.y0);
    box.x1 = std::max(box.x1, b.x1);
    box.y1 = std::max(box.y1, b.y1);
  }
  // fn(pixel, depth) for each of its pixels inside `clip`, until it returns true.
  template <class Fn>
  void Raster(const Corners& p, const Box& clip, Fn&& fn) const {
    double x[3], y[3], z[3];
    if (!Project(p, x, y, z)) {
      return;
    }
    const double den = (y[1] - y[2]) * (x[0] - x[2]) + (x[2] - x[1]) * (y[0] - y[2]);
    if (std::fabs(den) < 1e-9) {
      return;
    }
    Box b = Range(x, y);
    b.x0 = std::max(b.x0, clip.x0);
    b.y0 = std::max(b.y0, clip.y0);
    b.x1 = std::min(b.x1, clip.x1);
    b.y1 = std::min(b.y1, clip.y1);
    for (int py = b.y0; py <= b.y1; ++py) {
      for (int px = b.x0; px <= b.x1; ++px) {
        const double w0 = ((y[1] - y[2]) * (px - x[2]) + (x[2] - x[1]) * (py - y[2])) / den;
        const double w1 = ((y[2] - y[0]) * (px - x[2]) + (x[0] - x[2]) * (py - y[2])) / den;
        const double w2 = 1.0 - w0 - w1;
        if (w0 < -kViewWiden || w1 < -kViewWiden || w2 < -kViewWiden) {
          continue;
        }
        if (fn(size_t(py) * kViewCols + size_t(px), w0 * z[0] + w1 * z[1] + w2 * z[2])) {
          return;
        }
      }
    }
  }
};

}  // namespace

bool Mirror(const std::vector<uint8_t>& cmdl, const std::vector<uint8_t>& cskr, const PortDread::PrimeSkeleton& skeleton,
            std::vector<uint8_t>& outCmdl, std::vector<uint8_t>& outCskr, Stats& stats, std::string* error) {
  stats = Stats{};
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
  const size_t normalSize = (flags & 0x2) ? 6 : 12;

  // Each joint's mirror partner: off the axis, the joint at its mirrored place; on it, by name
  // (g<k>_SDK and L_g<k>_SDK, gBase and L_gBase, the gun's two sides), else itself.
  std::unordered_map<uint32_t, uint32_t> partner;
  for (const PortDread::PrimeJoint& joint : skeleton.joints) {
    if (std::fabs(joint.head[0]) <= kOffAxis) continue;
    const V3 want{-double(joint.head[0]), double(joint.head[1]), double(joint.head[2])};
    const PortDread::PrimeJoint* best = nullptr;
    double bestD = 0;
    for (const PortDread::PrimeJoint& other : skeleton.joints) {
      const double d = Length(V3{other.head[0], other.head[1], other.head[2]} - want);
      if (best == nullptr || d < bestD) {
        best = &other;
        bestD = d;
      }
    }
    if (best == nullptr || bestD > kPartnerNear) return Fail(error, "joint " + joint.name + " has no mirror partner");
    partner[joint.id] = best->id;
  }
  for (const PortDread::PrimeJoint& joint : skeleton.joints) {
    if (partner.count(joint.id) != 0) continue;
    const std::string other = joint.name.rfind("L_", 0) == 0 ? joint.name.substr(2) : "L_" + joint.name;
    const int found = joint.name.empty() ? -1 : skeleton.Find(other);
    partner[joint.id] = found >= 0 ? skeleton.joints[size_t(found)].id : joint.id;
  }
  const auto partnerOf = [&](uint32_t joint) {
    const auto it = partner.find(joint);
    return it == partner.end() ? joint : it->second;
  };
  for (const auto& [a, b] : partner) {
    if (partnerOf(b) != a) return Fail(error, "the gun skeleton's joint pairs disagree");
  }

  // The weights, interned, so runs compare by id.
  std::map<Weights, uint32_t> weightIds;
  std::vector<Weights> weightSets;
  const auto intern = [&](Weights w) {
    std::sort(w.begin(), w.end());
    const auto found = weightIds.find(w);
    if (found != weightIds.end()) return found->second;
    const uint32_t id = uint32_t(weightSets.size());
    weightIds.emplace(w, id);
    weightSets.push_back(std::move(w));
    return id;
  };

  // The skin: runs of vertices sharing weights, positions and normals alike.
  std::vector<Run> runs;
  size_t skinEnd = 0;
  uint32_t total = 0;
  {
    if (cskr.size() < 4) return Fail(error, "skin cut short");
    const uint32_t count = port::ReadBE32(cskr.data());
    size_t at = 4;
    for (uint32_t i = 0; i < count; ++i) {
      if (at + 4 > cskr.size()) return Fail(error, "skin cut short");
      const uint32_t n = port::ReadBE32(cskr.data() + at);
      if (n == 0 || n > 64 || at + 8 + size_t(n) * 8 > cskr.size()) return Fail(error, "skin run cut short");
      Run run;
      run.at = at;
      run.size = 4 + size_t(n) * 8;
      Weights own;
      std::map<uint32_t, double> mirrored;
      for (uint32_t w = 0; w < n; ++w) {
        const uint32_t joint = port::ReadBE32(cskr.data() + at + 4 + w * 8);
        const double weight = double(port::ReadBEFloat(cskr.data() + at + 8 + w * 8));
        own.emplace_back(joint, weight);
        mirrored[partnerOf(joint)] += weight;
      }
      run.own = intern(std::move(own));
      run.mirrored = intern(Weights(mirrored.begin(), mirrored.end()));
      run.count = port::ReadBE32(cskr.data() + at + run.size);
      at += run.size + 4;
      total += run.count;
      runs.push_back(run);
    }
    if (at + 16 > cskr.size() || port::ReadBE32(cskr.data() + at) != 0xFFFFFFFFu ||
        port::ReadBE32(cskr.data() + at + 4) != total || port::ReadBE32(cskr.data() + at + 8) != 0xFFFFFFFFu ||
        port::ReadBE32(cskr.data() + at + 12) != total) {
      return Fail(error, "skin footer not as expected");
    }
    skinEnd = at;
  }
  const uint32_t nfp = total;
  if (nfp == 0 || model.arrays[0].size() / 12 < nfp || model.arrays[1].size() / normalSize < nfp) {
    return Fail(error, "skin covers more vertices than the model has");
  }
  std::vector<uint32_t> runOf;
  runOf.reserve(nfp);
  for (uint32_t r = 0; r < runs.size(); ++r) runOf.insert(runOf.end(), runs[r].count, r);
  std::vector<V3> pos(nfp), nrm(nfp);
  for (uint32_t i = 0; i < nfp; ++i) {
    pos[i] = ReadV3(model.arrays[0].data() + size_t(i) * 12);
    if (normalSize == 12) {
      nrm[i] = ReadV3(model.arrays[1].data() + size_t(i) * 12);
    } else {
      const uint8_t* p = model.arrays[1].data() + size_t(i) * 6;
      nrm[i] = {int16_t(port::ReadBE16(p)) / 16384.0, int16_t(port::ReadBE16(p + 2)) / 16384.0,
                int16_t(port::ReadBE16(p + 4)) / 16384.0};
    }
  }
  // A joint and its partner must hold opposite sides, or the mirror's parts would move apart.
  {
    std::map<uint32_t, std::pair<double, size_t>> use;  // the x of its vertices: sum, count
    for (uint32_t i = 0; i < nfp; ++i) {
      for (const auto& [joint, weight] : weightSets[runs[runOf[i]].own]) {
        if (weight > 0) {
          use[joint].first += pos[i].x;
          ++use[joint].second;
        }
      }
    }
    for (const auto& [joint, sum] : use) {
      const uint32_t other = partnerOf(joint);
      const auto found = use.find(other);
      if (other != joint && found != use.end() &&
          (sum.first / double(sum.second)) * (found->second.first / double(found->second.second)) > 0) {
        return Fail(error, "a joint and its mirror partner hold the same side");
      }
    }
  }

  // The triangles as drawn, with their vertices' bytes, and the primitives they come in.
  std::vector<List> lists(model.surfaces.size());
  std::vector<Prim> prims;
  std::vector<Tri> tris;
  for (uint32_t s = 0; s < model.surfaces.size(); ++s) {
    const std::vector<uint8_t>& surface = model.surfaces[s];
    if (surface.size() < 0x2C) return Fail(error, "surface header cut short");
    const uint32_t material = port::ReadBE32(surface.data() + 0x0C);
    if (material >= set.materials.size()) return Fail(error, "surface material out of range");
    const std::vector<uint8_t>& mat = set.materials[material];
    if (mat.size() < 8) return Fail(error, "material cut short");
    const size_t flagsAt = 8 + size_t(port::ReadBE32(mat.data() + 4)) * 4;
    if (flagsAt + 4 > mat.size()) return Fail(error, "material cut short");
    List& list = lists[s];
    list.vaf = port::ReadBE32(mat.data() + flagsAt);
    if (list.vaf >> 24) return Fail(error, "matrix indices in a display list");
    for (int i = 0; i < 11; ++i) {
      const uint32_t mode = (list.vaf >> (2 * i)) & 3;
      if (mode == 1) return Fail(error, "direct vertex attribute");
      if (i == 1) list.nrmAt = list.vertexSize;
      if ((i == 0 || i == 1) && mode != 3) return Fail(error, "position or normal indices not 16-bit");
      list.vertexSize += mode == 0 ? 0 : mode - 1;
    }
    const uint32_t extra = port::ReadBE32(surface.data() + 0x1C);
    if (extra >= 0x40 && surface.size() >= 0x48 && port::ReadBE32(surface.data() + 0x44) == kPortBaseMagic) {
      for (int i = 0; i < 5; ++i) {
        if (surface.size() < 0x4C + size_t(i) * 4 || port::ReadBE32(surface.data() + 0x48 + i * 4) != 0) {
          return Fail(error, "base indices in a surface");
        }
      }
    }
    size_t at = (0x2C + size_t(extra) + 31) & ~size_t(31);
    if (at > surface.size()) return Fail(error, "surface header cut short");
    while (at < surface.size() && surface[at] != 0) {
      const uint8_t command = surface[at];
      if (at + 3 > surface.size()) return Fail(error, "display list cut short");
      const uint16_t count = port::ReadBE16(surface.data() + at + 1);
      const size_t verts = at + 3;
      Prim prim;
      prim.start = at;
      prim.format = command & 7;
      prim.firstTri = tris.size();
      at = verts + size_t(count) * list.vertexSize;
      if (at > surface.size()) return Fail(error, "display list cut short");
      prim.end = at;
      const auto add = [&](int a, int b, int c) {
        Tri t;
        t.surface = s;
        t.format = prim.format;
        t.prim = prims.size();
        const int order[3] = {a, b, c};
        for (int k = 0; k < 3; ++k) {
          t.at[k] = verts + size_t(order[k]) * list.vertexSize;
          t.pos[k] = port::ReadBE16(surface.data() + t.at[k]);
          t.nrm[k] = port::ReadBE16(surface.data() + t.at[k] + list.nrmAt);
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
        return Fail(error, "primitive " + std::to_string(command & 0xF8) + " not supported here");
      }
      prim.tris = tris.size() - prim.firstTri;
      list.prims.push_back(prims.size());
      prims.push_back(prim);
    }
  }
  for (const Tri& t : tris) {
    for (int k = 0; k < 3; ++k) {
      if (t.pos[k] >= nfp || t.nrm[k] >= nfp) return Fail(error, "a list draws a vertex the skin does not cover");
    }
  }
  stats.triangles = tris.size();

  // Each triangle's side of the barrel's plane.
  const auto corners = [&](const Tri& t) { return Corners{pos[t.pos[0]], pos[t.pos[1]], pos[t.pos[2]]}; };
  double areaAll = 0;
  for (Tri& t : tris) {
    const Corners p = corners(t);
    const double length = Length(FaceNormal(p));
    t.area = 0.5 * length;
    t.degenerate = length < 1e-12;
    areaAll += t.area;
    const double lo = std::min({p[0].x, p[1].x, p[2].x}), hi = std::max({p[0].x, p[1].x, p[2].x});
    t.side = std::max(-lo, hi) <= kPlane ? Side::kPlane
             : hi <= kPlane              ? Side::kInner
             : lo >= -kPlane             ? Side::kOuter
                                         : Side::kCrossing;
  }

  // Each inner triangle mirrored (x -> -x, wound back to face out): matched where an outer triangle of
  // the model has a vertex standing for each of its corners (near below), which stays; the rest
  // mirrored in.
  std::unordered_map<uint64_t, std::vector<uint32_t>> outerGrid;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (tris[k].side != Side::kOuter || tris[k].degenerate) continue;
    uint64_t keys[3];
    for (int c = 0; c < 3; ++c) {
      keys[c] = CellKey(pos[tris[k].pos[c]], kGrid);
      if ((c > 0 && keys[c] == keys[0]) || (c > 1 && keys[c] == keys[1])) continue;
      outerGrid[keys[c]].push_back(k);
    }
  }
  const auto mirrorOf = [&](const Tri& t) { return Corners{Reflect(pos[t.pos[0]]), Reflect(pos[t.pos[2]]), Reflect(pos[t.pos[1]])}; };
  // Whether model vertex `w` stands for a mirrored vertex at `q` whose weights are `want` (partnered):
  // within kMatch, or kWeldSame of the same weights, as the mirrored vertices land below, so a cannon
  // mirrored already matches its mirrors.
  const auto near = [&](uint32_t w, V3 q, uint32_t want) {
    const double d = Length(pos[w] - q);
    return d <= kMatch || (d <= kWeldSame && runs[runOf[w]].own == want);
  };
  std::vector<uint32_t> candidates;
  const auto match = [&](const Tri& source) -> int64_t {
    const Corners m = mirrorOf(source);
    const uint32_t want[3] = {runs[runOf[source.pos[0]]].mirrored, runs[runOf[source.pos[2]]].mirrored,
                              runs[runOf[source.pos[1]]].mirrored};
    candidates.clear();
    for (const V3& corner : m) {
      const int64_t cx = CellOf(corner.x, kGrid), cy = CellOf(corner.y, kGrid), cz = CellOf(corner.z, kGrid);
      for (int64_t x = cx - 1; x <= cx + 1; ++x)
        for (int64_t y = cy - 1; y <= cy + 1; ++y)
          for (int64_t z = cz - 1; z <= cz + 1; ++z) {
            const auto cell = outerGrid.find(CellKey(x, y, z));
            if (cell != outerGrid.end()) candidates.insert(candidates.end(), cell->second.begin(), cell->second.end());
          }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    for (const uint32_t k : candidates) {
      const Tri& t = tris[k];
      bool all = true;
      for (int c = 0; c < 3 && all; ++c) {
        all = near(t.pos[0], m[c], want[c]) || near(t.pos[1], m[c], want[c]) || near(t.pos[2], m[c], want[c]);
      }
      if (all) return k;
    }
    return -1;
  };
  std::vector<bool> matched(tris.size()), dropped(tris.size());
  std::vector<uint32_t> unmatched;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (tris[k].side != Side::kInner || tris[k].degenerate) continue;
    const int64_t m = match(tris[k]);
    if (m >= 0) {
      matched[size_t(m)] = true;
    } else {
      unmatched.push_back(k);
    }
  }
  // An outer triangle no mirror matches, facing away from the first-person eye, goes: first person
  // never sees it, and the mirror covers its place.
  double areaRemoved = 0;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (tris[k].side == Side::kOuter && !tris[k].degenerate && !matched[k] && !FacesEye(corners(tris[k]))) {
      dropped[k] = true;
      areaRemoved += tris[k].area;
      ++stats.removed;
    }
  }

  // Each mirrored vertex's place: the mirror of its source, or, within kMatch of a vertex of the
  // triangles kept on the outer half or the plane (within kWeldSame for one of its own partnered
  // weights, those first), that vertex's place exactly, so the mirror meets the model's own without a
  // crack (an outer half a little off the mirror of its inner one).
  std::vector<bool> kept(nfp);
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (dropped[k]) continue;
    for (const uint32_t v : tris[k].pos) {
      if (pos[v].x >= -kPlane) kept[v] = true;
    }
  }
  std::unordered_map<uint64_t, std::vector<uint32_t>> keptGrid;
  for (uint32_t v = 0; v < nfp; ++v) {
    if (kept[v]) keptGrid[CellKey(pos[v], kGrid)].push_back(v);
  }
  std::unordered_map<uint32_t, V3> placed;
  for (const uint32_t k : unmatched) {
    for (const uint32_t v : tris[k].pos) {
      if (placed.count(v) != 0) continue;
      const V3 q = Reflect(pos[v]);
      const uint32_t want = runs[runOf[v]].mirrored;
      bool found = false, bestOther = true;
      double bestD = 0;
      uint32_t best = 0;
      const int64_t cx = CellOf(q.x, kGrid), cy = CellOf(q.y, kGrid), cz = CellOf(q.z, kGrid);
      for (int64_t x = cx - 1; x <= cx + 1; ++x)
        for (int64_t y = cy - 1; y <= cy + 1; ++y)
          for (int64_t z = cz - 1; z <= cz + 1; ++z) {
            const auto cell = keptGrid.find(CellKey(x, y, z));
            if (cell == keptGrid.end()) continue;
            for (const uint32_t w : cell->second) {
              const double d = Length(pos[w] - q);
              const bool other = runs[runOf[w]].own != want;
              if (d > kMatch && (other || d > kWeldSame)) continue;
              if (!found || std::tie(other, d, w) < std::tie(bestOther, bestD, best)) {
                found = true;
                bestOther = other;
                bestD = d;
                best = w;
              }
            }
          }
      placed[v] = found ? pos[best] : q;
      if (found) ++(bestOther ? stats.weldedOther : stats.weldedSame);
    }
  }
  const auto placedOf = [&](const Tri& t) { return Corners{placed[t.pos[0]], placed[t.pos[2]], placed[t.pos[1]]}; };

  // Facing away from the first-person eye, a mirror goes in. Facing it, only where the model has
  // nothing (of its centre and the three points halfway to its corners, fewer than kNeed meet a
  // surface within kBehind behind or kFront in front along its normal) and the eye sees none of it:
  // what first person sees stays the model's own.
  std::vector<uint32_t> adds, facing;
  for (const uint32_t k : unmatched) {
    const Corners m = placedOf(tris[k]);
    if (Length(FaceNormal(m)) < 1e-12) continue;
    (FacesEye(m) ? facing : adds).push_back(k);
  }
  std::vector<Corners> cover;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (!dropped[k]) cover.push_back(corners(tris[k]));
  }
  for (const uint32_t k : adds) cover.push_back(placedOf(tris[k]));
  if (!facing.empty()) {
    std::unordered_map<uint64_t, std::vector<uint32_t>> coverGrid;
    for (uint32_t k = 0; k < cover.size(); ++k) {
      const Corners& p = cover[k];
      const int64_t x0 = CellOf(std::min({p[0].x, p[1].x, p[2].x}), kCoverGrid);
      const int64_t x1 = CellOf(std::max({p[0].x, p[1].x, p[2].x}), kCoverGrid);
      const int64_t y0 = CellOf(std::min({p[0].y, p[1].y, p[2].y}), kCoverGrid);
      const int64_t y1 = CellOf(std::max({p[0].y, p[1].y, p[2].y}), kCoverGrid);
      const int64_t z0 = CellOf(std::min({p[0].z, p[1].z, p[2].z}), kCoverGrid);
      const int64_t z1 = CellOf(std::max({p[0].z, p[1].z, p[2].z}), kCoverGrid);
      for (int64_t x = x0; x <= x1; ++x)
        for (int64_t y = y0; y <= y1; ++y)
          for (int64_t z = z0; z <= z1; ++z) coverGrid[CellKey(x, y, z)].push_back(k);
    }
    std::vector<uint32_t> seenAt(cover.size(), 0);
    uint32_t query = 0;
    const auto hits = [&](V3 o, V3 n) {
      ++query;
      const V3 a = o - n * kBehind, b = o + n * kFront;
      const int64_t x0 = CellOf(std::min(a.x, b.x), kCoverGrid), x1 = CellOf(std::max(a.x, b.x), kCoverGrid);
      const int64_t y0 = CellOf(std::min(a.y, b.y), kCoverGrid), y1 = CellOf(std::max(a.y, b.y), kCoverGrid);
      const int64_t z0 = CellOf(std::min(a.z, b.z), kCoverGrid), z1 = CellOf(std::max(a.z, b.z), kCoverGrid);
      for (int64_t x = x0; x <= x1; ++x)
        for (int64_t y = y0; y <= y1; ++y)
          for (int64_t z = z0; z <= z1; ++z) {
            const auto cell = coverGrid.find(CellKey(x, y, z));
            if (cell == coverGrid.end()) continue;
            for (const uint32_t k : cell->second) {
              if (seenAt[k] == query) continue;
              seenAt[k] = query;
              const Corners& p = cover[k];
              const V3 e1 = p[1] - p[0], e2 = p[2] - p[0];
              const V3 pv = Cross(n, e2);
              const double det = Dot(e1, pv);
              if (std::fabs(det) < 1e-12) continue;
              const V3 tv = o - p[0];
              const double u = Dot(tv, pv) / det;
              if (u < 0 || u > 1) continue;
              const V3 qv = Cross(tv, e1);
              const double v = Dot(n, qv) / det;
              if (v < 0 || u + v > 1) continue;
              const double t = Dot(e2, qv) / det;
              if (t >= -kBehind && t <= kFront) return true;
            }
          }
      return false;
    };
    std::vector<uint32_t> open;
    for (const uint32_t k : facing) {
      const Corners m = placedOf(tris[k]);
      const V3 nv = FaceNormal(m);
      const V3 n = nv * (1.0 / Length(nv));
      const V3 centre = Centre(m);
      int covered = hits(centre, n) ? 1 : 0;
      for (const V3& corner : m) covered += hits(centre * 0.5 + corner * 0.5, n) ? 1 : 0;
      if (covered < kNeed) open.push_back(k);
    }
    // What the eye sees: the depth of what faces it (the rest is culled there) of the kept model and the
    // mirrors going in, at each pitch, where the open ones fall; an open one is seen at a pixel in front
    // of it.
    std::vector<bool> seen(open.size());
    if (!open.empty()) {
      std::vector<Corners> front;
      for (const Corners& p : cover) {
        if (FacesEye(p)) front.push_back(p);
      }
      std::vector<float> depth(size_t(kViewRows) * kViewCols);
      for (const double pitch : kPitches) {
        const View view(pitch);
        View::Box box;
        for (size_t j = 0; j < open.size(); ++j) {
          if (!seen[j]) view.Grow(placedOf(tris[open[j]]), box);
        }
        if (box.Empty()) continue;
        std::fill(depth.begin(), depth.end(), 1e30f);
        for (const Corners& p : front) {
          view.Raster(p, box, [&](size_t i, double z) {
            if (z < depth[i]) depth[i] = float(z);
            return false;
          });
        }
        for (size_t j = 0; j < open.size(); ++j) {
          if (seen[j]) continue;
          view.Raster(placedOf(tris[open[j]]), box, [&](size_t i, double z) {
            if (z < double(depth[i]) - kViewSlack) seen[j] = true;
            return bool(seen[j]);
          });
        }
      }
    }
    for (size_t j = 0; j < open.size(); ++j) {
      if (!seen[j]) adds.push_back(open[j]);
    }
  }
  double areaAdded = 0;
  for (const uint32_t k : adds) areaAdded += 0.5 * Length(FaceNormal(placedOf(tris[k])));
  stats.added = adds.size();
  stats.share = areaAll > 0 ? (areaAdded + areaRemoved) / areaAll : 0.0;
  if ((adds.empty() && stats.removed == 0) || stats.share < kClosedShare) {
    stats.closed = true;
    return true;
  }

  // New vertices, one for each source position and normal the mirrors use, grouped by their
  // partnered weights (a run each): the placed position, the mirrored normal.
  std::map<uint32_t, std::set<std::pair<uint32_t, uint32_t>>> byWeights;
  for (const uint32_t k : adds) {
    for (int c = 0; c < 3; ++c) {
      const Tri& t = tris[k];
      byWeights[runs[runOf[t.pos[c]]].mirrored].emplace(t.pos[c], t.nrm[c]);
    }
  }
  std::vector<uint32_t> order;
  for (const auto& entry : byWeights) order.push_back(entry.first);
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return weightSets[a] < weightSets[b]; });
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> made;
  std::vector<V3> newPos, newNrm;
  std::vector<std::pair<uint32_t, uint32_t>> newRuns;  // the weights, how many vertices
  for (const uint32_t weights : order) {
    for (const auto& key : byWeights[weights]) {
      made[key] = uint32_t(nfp + newPos.size());
      newPos.push_back(placed[key.first]);
      newNrm.push_back(Reflect(nrm[key.second]));
    }
    newRuns.emplace_back(weights, uint32_t(byWeights[weights].size()));
  }
  if (nfp + newPos.size() > 0x10000) return Fail(error, "too many vertices for 16-bit indices");
  stats.vertices = newPos.size();

  // Each surface's list: its primitives that lose no triangle as they were, then triangle lists of
  // the kept triangles of those that lose some, and of the mirrors (the source's vertex bytes, the new
  // position and normal).
  std::vector<bool> broken(prims.size());
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (dropped[k]) broken[tris[k].prim] = true;
  }
  std::vector<std::vector<uint32_t>> addsIn(model.surfaces.size());
  for (const uint32_t k : adds) addsIn[tris[k].surface].push_back(k);
  for (uint32_t s = 0; s < model.surfaces.size(); ++s) {
    const List& list = lists[s];
    bool changed = !addsIn[s].empty();
    for (const size_t p : list.prims) changed = changed || broken[p];
    if (!changed) continue;
    std::vector<uint8_t>& surface = model.surfaces[s];
    const auto record = [&](std::vector<uint8_t>& out, const Tri& t, int c) {
      out.insert(out.end(), surface.begin() + std::ptrdiff_t(t.at[c]),
                 surface.begin() + std::ptrdiff_t(t.at[c] + list.vertexSize));
    };
    std::vector<uint8_t> bytes;
    std::map<uint8_t, std::vector<uint8_t>> loose;
    for (const size_t p : list.prims) {
      const Prim& prim = prims[p];
      if (!broken[p]) {
        bytes.insert(bytes.end(), surface.begin() + std::ptrdiff_t(prim.start), surface.begin() + std::ptrdiff_t(prim.end));
        continue;
      }
      for (size_t k = prim.firstTri; k < prim.firstTri + prim.tris; ++k) {
        if (dropped[k] || tris[k].degenerate) continue;
        for (int c = 0; c < 3; ++c) record(loose[prim.format], tris[k], c);
      }
    }
    std::vector<V3> points;
    for (const uint32_t k : addsIn[s]) {
      const Tri& t = tris[k];
      std::vector<uint8_t>& out = loose[t.format];
      const Corners m = placedOf(t);
      const int source[3] = {0, 2, 1};
      for (int c = 0; c < 3; ++c) {
        const size_t at = out.size();
        record(out, t, source[c]);
        const uint32_t index = made.at({t.pos[source[c]], t.nrm[source[c]]});
        port::WriteBE16(out.data() + at, uint16_t(index));
        port::WriteBE16(out.data() + at + list.nrmAt, uint16_t(index));
        points.push_back(m[c]);
      }
    }
    for (const auto& [format, records] : loose) {
      const size_t triangles = records.size() / (list.vertexSize * 3);
      for (size_t t = 0; t < triangles; t += 21845) {  // at most 65535 vertices a primitive
        const size_t n = std::min<size_t>(21845, triangles - t);
        bytes.push_back(uint8_t(0x90 | format));
        Put16(bytes, uint16_t(n * 3));
        bytes.insert(bytes.end(), records.begin() + std::ptrdiff_t(t * 3 * list.vertexSize),
                     records.begin() + std::ptrdiff_t((t + n) * 3 * list.vertexSize));
      }
    }
    if (bytes.empty()) {
      // Every triangle taken out: one empty triangle keeps a list in it.
      for (const size_t p : list.prims) {
        if (prims[p].tris == 0) continue;
        bytes.push_back(uint8_t(0x90 | prims[p].format));
        Put16(bytes, 3);
        for (int c = 0; c < 3; ++c) record(bytes, tris[prims[p].firstTri], 0);
        break;
      }
    }
    bytes.push_back(0);
    Pad32(bytes);
    const size_t start = (0x2C + size_t(port::ReadBE32(surface.data() + 0x1C)) + 31) & ~size_t(31);
    const uint32_t sizeWord = port::ReadBE32(surface.data() + 0x10);
    surface.resize(start);
    surface.insert(surface.end(), bytes.begin(), bytes.end());
    port::WriteBE32(surface.data() + 0x10, (sizeWord & 0x80000000u) | uint32_t(bytes.size()));
    // Its bounds, when it has them (CCubeSurface::GetBounds).
    if (port::ReadBE32(surface.data() + 0x1C) != 0 && surface.size() >= 0x44) {
      for (const V3& p : points) {
        const double v[3] = {p.x, p.y, p.z};
        for (int a = 0; a < 3; ++a) {
          uint8_t* lo = surface.data() + 0x2C + a * 4;
          uint8_t* hi = surface.data() + 0x38 + a * 4;
          if (v[a] < port::ReadBEFloat(lo)) port::WriteBEFloat(lo, float(v[a]));
          if (v[a] > port::ReadBEFloat(hi)) port::WriteBEFloat(hi, float(v[a]));
        }
      }
    }
  }

  // Positions and normals: the skinned ones, then the new ones by run.
  std::vector<uint8_t> positions(model.arrays[0].begin(), model.arrays[0].begin() + std::ptrdiff_t(size_t(nfp) * 12));
  std::vector<uint8_t> normals(model.arrays[1].begin(),
                               model.arrays[1].begin() + std::ptrdiff_t(size_t(nfp) * normalSize));
  for (size_t i = 0; i < newPos.size(); ++i) {
    PutFloat(positions, newPos[i].x);
    PutFloat(positions, newPos[i].y);
    PutFloat(positions, newPos[i].z);
    if (normalSize == 12) {
      PutFloat(normals, newNrm[i].x);
      PutFloat(normals, newNrm[i].y);
      PutFloat(normals, newNrm[i].z);
    } else {
      for (const double c : {newNrm[i].x, newNrm[i].y, newNrm[i].z}) {
        Put16(normals, uint16_t(int16_t(std::lround(std::clamp(c * 16384.0, -32768.0, 32767.0)))));
      }
    }
  }
  Pad32(positions);
  Pad32(normals);
  model.arrays[0] = std::move(positions);
  model.arrays[1] = std::move(normals);
  // The model's bounds.
  for (const V3& p : newPos) {
    const double v[3] = {p.x, p.y, p.z};
    for (int a = 0; a < 3; ++a) {
      uint8_t* lo = model.header.data() + 0x0C + a * 4;
      uint8_t* hi = model.header.data() + 0x18 + a * 4;
      if (v[a] < port::ReadBEFloat(lo)) port::WriteBEFloat(lo, float(v[a]));
      if (v[a] > port::ReadBEFloat(hi)) port::WriteBEFloat(hi, float(v[a]));
    }
  }
  outCmdl = PortEchoesSuits::WriteCmdl(model);

  // The skin: its runs, then one for each set of partnered weights the new vertices take.
  Put32(outCskr, uint32_t(runs.size() + newRuns.size()));
  outCskr.insert(outCskr.end(), cskr.begin() + 4, cskr.begin() + std::ptrdiff_t(skinEnd));
  for (const auto& [weights, count] : newRuns) {
    const Weights& w = weightSets[weights];
    Put32(outCskr, uint32_t(w.size()));
    for (const auto& [joint, weight] : w) {
      Put32(outCskr, joint);
      PutFloat(outCskr, weight);
    }
    Put32(outCskr, count);
  }
  const uint32_t vertices = uint32_t(nfp + newPos.size());
  for (const uint32_t word : {0xFFFFFFFFu, vertices, 0xFFFFFFFFu, vertices}) Put32(outCskr, word);
  return true;
}

}  // namespace PortCannonFill
