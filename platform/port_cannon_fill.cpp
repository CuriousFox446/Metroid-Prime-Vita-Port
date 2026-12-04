// The first-person arm cannon closed for third person (port_cannon_fill.h): the model work, on bytes
// alone. The disc, the cache and the mods are port_cannon_fill_disc.cpp's.

#include "port_cannon_fill.h"

#include "port_bytes.h"
#include "port_echoes_suits.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <unordered_map>

namespace PortCannonFill {
namespace {

constexpr double kGrid = 0.02;         // the grids' cells, in the gun's units
constexpr double kFront = 0.02;        // how far in front of a mirrored triangle a surface covers it
constexpr double kBehind = 0.008;      // and how far behind it
constexpr int kNeed = 2;               // of a mirrored triangle's 4 samples covered: it is not missing
constexpr double kNear = 0.012;        // a fill this near an opening part's surface rides on that part
constexpr double kClosedShare = 0.03;  // under this much of the area missing: closed already
constexpr int kShells = 60;            // how far the nearest-vertex search looks, in cells
// The first-person eye in the gun's space (the camera's place for the gun at rest): a mirrored
// triangle facing it lands where first person looks, which the model has.
constexpr double kEye[3] = {-0.25, -0.30, 0.35};
// The joints of the parts that open for missiles, on Prime's gun skeleton (CINF 46ED31E0, which
// Echoes' gun and the mods' guns are skinned on too).
constexpr const char* kOpening[] = {"gNozTopLeft_SDK", "gNozTopRight_SDK", "gNozBotLeft_SDK", "gNozBotRight_SDK",
                                    "gRing1_SDK",      "gRing2_SDK",       "gRing3_SDK",       "gCenterExt_SDK"};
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
// About the barrel: x = 0 of the gun's space.
V3 Reflect(V3 a) { return {-a.x, a.y, a.z}; }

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

// Ericson, Real-Time Collision Detection 5.1.5.
V3 ClosestOnTriangle(V3 p, V3 a, V3 b, V3 c) {
  const V3 ab = b - a, ac = c - a, ap = p - a;
  const double d1 = Dot(ab, ap), d2 = Dot(ac, ap);
  if (d1 <= 0 && d2 <= 0) return a;
  const V3 bp = p - b;
  const double d3 = Dot(ab, bp), d4 = Dot(ac, bp);
  if (d3 >= 0 && d4 <= d3) return b;
  const double vc = d1 * d4 - d3 * d2;
  if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
  const V3 cp = p - c;
  const double d5 = Dot(ab, cp), d6 = Dot(ac, cp);
  if (d6 >= 0 && d5 <= d6) return c;
  const double vb = d5 * d2 - d1 * d6;
  if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
  const double va = d3 * d6 - d5 * d4;
  if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
  const double den = 1.0 / (va + vb + vc);
  return a + ab * (vb * den) + ac * (vc * den);
}

int64_t CellOf(double v) { return int64_t(std::floor(v / kGrid)); }
uint64_t CellKey(int64_t x, int64_t y, int64_t z) {
  constexpr int64_t kBias = int64_t(1) << 20;
  return (uint64_t(x + kBias) << 42) | (uint64_t(y + kBias) << 21) | uint64_t(z + kBias);
}

struct Run {
  size_t at = 0, size = 0;  // its weights' bytes in the skin: u32 count, (u32 joint, f32 weight) pairs
  std::vector<uint32_t> joints;
  uint32_t count = 0;
};

struct List {
  uint32_t vaf = 0;
  size_t vertexSize = 0, nrmAt = 0;
  size_t start = 0, end = 0;  // the primitives' bytes in the surface, before the terminator
};

struct Tri {
  uint32_t surface = 0;
  uint8_t format = 0;
  size_t at[3] = {};  // its vertices' bytes in the surface, wound as drawn
  uint32_t pos[3] = {}, nrm[3] = {};
};

struct Fill {
  size_t tri = 0;
  V3 corner[3];  // mirrored and wound back: the source's 0, 2, 1
  V3 centre;
  uint32_t run = 0;  // the skin run it rides on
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
      for (uint32_t w = 0; w < n; ++w) run.joints.push_back(port::ReadBE32(cskr.data() + at + 4 + w * 8));
      run.count = port::ReadBE32(cskr.data() + at + run.size);
      at += run.size + 4;
      total += run.count;
      runs.push_back(std::move(run));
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

  // The parts that open for missiles.
  std::set<uint32_t> opening;
  for (const char* name : kOpening) {
    const int found = skeleton.Find(name);
    if (found >= 0) opening.insert(skeleton.joints[size_t(found)].id);
  }
  std::vector<bool> movingRun(runs.size());
  for (size_t r = 0; r < runs.size(); ++r) {
    movingRun[r] = std::any_of(runs[r].joints.begin(), runs[r].joints.end(),
                               [&](uint32_t joint) { return opening.count(joint) != 0; });
  }
  const auto moving = [&](uint32_t vertex) { return bool(movingRun[runOf[vertex]]); };

  // The triangles as drawn, with their vertices' bytes.
  std::vector<List> lists(model.surfaces.size());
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
    list.start = (0x2C + size_t(extra) + 31) & ~size_t(31);
    if (list.start > surface.size()) return Fail(error, "surface header cut short");
    size_t at = list.start;
    while (at < surface.size() && surface[at] != 0) {
      const uint8_t command = surface[at];
      if (at + 3 > surface.size()) return Fail(error, "display list cut short");
      const uint16_t count = port::ReadBE16(surface.data() + at + 1);
      const size_t verts = at + 3;
      at = verts + size_t(count) * list.vertexSize;
      if (at > surface.size()) return Fail(error, "display list cut short");
      const auto add = [&](int a, int b, int c) {
        Tri t;
        t.surface = s;
        t.format = command & 7;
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
    }
    list.end = at;
  }
  for (const Tri& t : tris) {
    for (int k = 0; k < 3; ++k) {
      if (t.pos[k] >= nfp || t.nrm[k] >= nfp) return Fail(error, "a list draws a vertex the skin does not cover");
    }
  }
  stats.triangles = tris.size();

  // The model's triangles and vertices in grids.
  std::unordered_map<uint64_t, std::vector<uint32_t>> triGrid, vertexGrid;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    const V3 a = pos[tris[k].pos[0]], b = pos[tris[k].pos[1]], c = pos[tris[k].pos[2]];
    const int64_t x0 = CellOf(std::min({a.x, b.x, c.x})), x1 = CellOf(std::max({a.x, b.x, c.x}));
    const int64_t y0 = CellOf(std::min({a.y, b.y, c.y})), y1 = CellOf(std::max({a.y, b.y, c.y}));
    const int64_t z0 = CellOf(std::min({a.z, b.z, c.z})), z1 = CellOf(std::max({a.z, b.z, c.z}));
    for (int64_t x = x0; x <= x1; ++x)
      for (int64_t y = y0; y <= y1; ++y)
        for (int64_t z = z0; z <= z1; ++z) triGrid[CellKey(x, y, z)].push_back(k);
  }
  for (uint32_t i = 0; i < nfp; ++i) vertexGrid[CellKey(CellOf(pos[i].x), CellOf(pos[i].y), CellOf(pos[i].z))].push_back(i);

  // Whether a surface of the model lies along o + u n, from kBehind behind to kFront in front.
  std::vector<uint32_t> seen(tris.size(), 0);
  uint32_t query = 0;
  const auto hits = [&](V3 o, V3 n) {
    ++query;
    const V3 a = o - n * kBehind, b = o + n * kFront;
    const int64_t x0 = CellOf(std::min(a.x, b.x)), x1 = CellOf(std::max(a.x, b.x));
    const int64_t y0 = CellOf(std::min(a.y, b.y)), y1 = CellOf(std::max(a.y, b.y));
    const int64_t z0 = CellOf(std::min(a.z, b.z)), z1 = CellOf(std::max(a.z, b.z));
    for (int64_t x = x0; x <= x1; ++x)
      for (int64_t y = y0; y <= y1; ++y)
        for (int64_t z = z0; z <= z1; ++z) {
          const auto cell = triGrid.find(CellKey(x, y, z));
          if (cell == triGrid.end()) continue;
          for (const uint32_t k : cell->second) {
            if (seen[k] == query) continue;
            seen[k] = query;
            const V3 p0 = pos[tris[k].pos[0]], p1 = pos[tris[k].pos[1]], p2 = pos[tris[k].pos[2]];
            const V3 e1 = p1 - p0, e2 = p2 - p0;
            const V3 pv = Cross(n, e2);
            const double det = Dot(e1, pv);
            if (std::fabs(det) < 1e-12) continue;
            const V3 tv = o - p0;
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

  // Each triangle mirrored: missing where too little of it meets the model.
  const V3 eye{kEye[0], kEye[1], kEye[2]};
  std::vector<Fill> fills;
  double areaAll = 0, areaMissing = 0;
  for (size_t k = 0; k < tris.size(); ++k) {
    Fill f;
    f.tri = k;
    f.corner[0] = Reflect(pos[tris[k].pos[0]]);
    f.corner[1] = Reflect(pos[tris[k].pos[2]]);
    f.corner[2] = Reflect(pos[tris[k].pos[1]]);
    const V3 nv = Cross(f.corner[1] - f.corner[0], f.corner[2] - f.corner[0]);
    const double length = std::sqrt(Dot(nv, nv));
    if (length < 1e-12) continue;
    const V3 n = nv * (1.0 / length);
    const double area = 0.5 * length;
    areaAll += area;
    f.centre = (f.corner[0] + f.corner[1] + f.corner[2]) * (1.0 / 3.0);
    if (Dot(n, eye - f.centre) > 0) continue;
    // Facing the barrel's axis (y, through x = z = 0): inside the gun, which first person can see a
    // little of through its open back and third person never does.
    if (n.x * f.centre.x + n.z * f.centre.z < 0) continue;
    int covered = hits(f.centre, n) ? 1 : 0;
    for (int c = 0; c < 3; ++c) covered += hits(f.centre * 0.5 + f.corner[c] * 0.5, n) ? 1 : 0;
    if (covered < kNeed) {
      fills.push_back(f);
      areaMissing += area;
    }
  }
  stats.share = areaAll > 0 ? areaMissing / areaAll : 0.0;
  if (fills.empty() || stats.share < kClosedShare) {
    stats.closed = true;
    return true;
  }

  // What each fill rides on: the nearest vertex's run, or the opening part's whose surface it lies on.
  std::vector<uint32_t> movingTris, staticVertices;
  for (uint32_t k = 0; k < tris.size(); ++k) {
    if (moving(tris[k].pos[0]) || moving(tris[k].pos[1]) || moving(tris[k].pos[2])) movingTris.push_back(k);
  }
  for (uint32_t i = 0; i < nfp; ++i) {
    if (!moving(i)) staticVertices.push_back(i);
  }
  const auto nearest = [&](V3 p) -> int64_t {
    const int64_t cx = CellOf(p.x), cy = CellOf(p.y), cz = CellOf(p.z);
    int64_t best = -1;
    double bestD = 0;
    for (int64_t r = 0; r < kShells; ++r) {
      for (int64_t x = cx - r; x <= cx + r; ++x)
        for (int64_t y = cy - r; y <= cy + r; ++y)
          for (int64_t z = cz - r; z <= cz + r; ++z) {
            if (std::max({std::llabs(x - cx), std::llabs(y - cy), std::llabs(z - cz)}) != r) continue;
            const auto cell = vertexGrid.find(CellKey(x, y, z));
            if (cell == vertexGrid.end()) continue;
            for (const uint32_t i : cell->second) {
              const double d = Dot(pos[i] - p, pos[i] - p);
              if (best < 0 || d < bestD) {
                best = i;
                bestD = d;
              }
            }
          }
      if (best >= 0 && std::sqrt(bestD) <= double(r) * kGrid) break;
    }
    return best;
  };
  const auto movingSurfaceDistance = [&](V3 p) {
    double best = -1;
    for (const uint32_t k : movingTris) {
      const V3 q = ClosestOnTriangle(p, pos[tris[k].pos[0]], pos[tris[k].pos[1]], pos[tris[k].pos[2]]);
      const double d = Dot(q - p, q - p);
      if (best < 0 || d < best) best = d;
    }
    return best < 0 ? 1e9 : std::sqrt(best);
  };
  const auto closestMovingVertex = [&](V3 p) {
    uint32_t bestTri = movingTris.front();
    double best = -1;
    for (const uint32_t k : movingTris) {
      const V3 q = ClosestOnTriangle(p, pos[tris[k].pos[0]], pos[tris[k].pos[1]], pos[tris[k].pos[2]]);
      const double d = Dot(q - p, q - p);
      if (best < 0 || d < best) {
        best = d;
        bestTri = k;
      }
    }
    std::vector<uint32_t> candidates;
    for (const uint32_t v : tris[bestTri].pos) {
      if (moving(v)) candidates.push_back(v);
    }
    if (candidates.empty()) candidates.assign(std::begin(tris[bestTri].pos), std::end(tris[bestTri].pos));
    uint32_t vertex = candidates.front();
    double vertexD = -1;
    for (const uint32_t v : candidates) {
      const double d = Dot(pos[v] - p, pos[v] - p);
      if (vertexD < 0 || d < vertexD) {
        vertexD = d;
        vertex = v;
      }
    }
    return vertex;
  };
  for (Fill& f : fills) {
    const int64_t b = nearest(f.centre);
    if (b < 0) return Fail(error, "no vertex near a mirrored triangle");
    f.run = runOf[size_t(b)];
    if (movingTris.empty()) continue;
    double corners[3];
    for (int c = 0; c < 3; ++c) corners[c] = movingSurfaceDistance(f.corner[c]);
    std::sort(corners, corners + 3);
    const double dm = std::min(movingSurfaceDistance(f.centre), corners[1]);
    if (dm < kNear) {
      f.run = runOf[closestMovingVertex(f.centre)];
      ++stats.riding;
    } else if (movingRun[f.run]) {
      if (staticVertices.empty()) return Fail(error, "no vertex of the gun stays put");
      uint32_t vertex = staticVertices.front();
      double vertexD = -1;
      for (const uint32_t v : staticVertices) {
        const double d = Dot(pos[v] - f.centre, pos[v] - f.centre);
        if (vertexD < 0 || d < vertexD) {
          vertexD = d;
          vertex = v;
        }
      }
      f.run = runOf[vertex];
    }
  }

  // New vertices by run, one for each source position and normal a run's fills use.
  std::map<uint32_t, std::vector<size_t>> byRun;
  for (size_t i = 0; i < fills.size(); ++i) byRun[fills[i].run].push_back(i);
  std::vector<V3> newPos, newNrm;
  std::vector<std::pair<uint32_t, uint32_t>> newRuns;  // the run whose weights, how many vertices
  std::vector<std::array<uint32_t, 3>> index(fills.size());
  for (const auto& [run, members] : byRun) {
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> made;
    const size_t first = newPos.size();
    for (const size_t i : members) {
      const Tri& t = tris[fills[i].tri];
      const int source[3] = {0, 2, 1};
      for (int c = 0; c < 3; ++c) {
        const std::pair<uint32_t, uint32_t> key{t.pos[source[c]], t.nrm[source[c]]};
        auto found = made.find(key);
        if (found == made.end()) {
          found = made.emplace(key, uint32_t(nfp + newPos.size())).first;
          newPos.push_back(Reflect(pos[key.first]));
          newNrm.push_back(Reflect(nrm[key.second]));
        }
        index[i][c] = found->second;
      }
    }
    newRuns.emplace_back(run, uint32_t(newPos.size() - first));
  }
  if (nfp + newPos.size() > 0x10000) return Fail(error, "too many vertices for 16-bit indices");
  stats.added = fills.size();
  stats.vertices = newPos.size();

  // Each fill in its source's surface: a triangle list of the source's vertices, the positions and
  // normals the new ones.
  std::vector<std::map<uint8_t, std::vector<uint8_t>>> added(model.surfaces.size());
  std::vector<std::vector<V3>> surfacePoints(model.surfaces.size());
  for (size_t i = 0; i < fills.size(); ++i) {
    const Tri& t = tris[fills[i].tri];
    const List& list = lists[t.surface];
    const std::vector<uint8_t>& surface = model.surfaces[t.surface];
    std::vector<uint8_t>& bytes = added[t.surface][t.format];
    const int source[3] = {0, 2, 1};
    for (int c = 0; c < 3; ++c) {
      const size_t at = bytes.size();
      bytes.insert(bytes.end(), surface.begin() + std::ptrdiff_t(t.at[source[c]]),
                   surface.begin() + std::ptrdiff_t(t.at[source[c]] + list.vertexSize));
      port::WriteBE16(bytes.data() + at, uint16_t(index[i][c]));
      port::WriteBE16(bytes.data() + at + list.nrmAt, uint16_t(index[i][c]));
      surfacePoints[t.surface].push_back(fills[i].corner[c]);
    }
  }
  for (size_t s = 0; s < model.surfaces.size(); ++s) {
    if (added[s].empty()) continue;
    std::vector<uint8_t>& surface = model.surfaces[s];
    const List& list = lists[s];
    std::vector<uint8_t> bytes(surface.begin() + std::ptrdiff_t(list.start), surface.begin() + std::ptrdiff_t(list.end));
    for (const auto& [format, records] : added[s]) {
      const size_t triangles = records.size() / (list.vertexSize * 3);
      for (size_t t = 0; t < triangles; t += 21845) {  // at most 65535 vertices a primitive
        const size_t n = std::min<size_t>(21845, triangles - t);
        bytes.push_back(uint8_t(0x90 | format));
        Put16(bytes, uint16_t(n * 3));
        bytes.insert(bytes.end(), records.begin() + std::ptrdiff_t(t * 3 * list.vertexSize),
                     records.begin() + std::ptrdiff_t((t + n) * 3 * list.vertexSize));
      }
    }
    bytes.push_back(0);
    Pad32(bytes);
    if (bytes.size() > 0xFFFF) return Fail(error, "display list too long");
    const uint32_t sizeWord = port::ReadBE32(surface.data() + 0x10);
    surface.resize(list.start);
    surface.insert(surface.end(), bytes.begin(), bytes.end());
    port::WriteBE32(surface.data() + 0x10, (sizeWord & 0xFFFF0000u) | uint32_t(bytes.size()));
    // Its bounds, when it has them (CCubeSurface::GetBounds).
    if (port::ReadBE32(surface.data() + 0x1C) != 0 && surface.size() >= 0x44) {
      for (const V3& p : surfacePoints[s]) {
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

  // The skin: its runs, then one for each run the new vertices ride on.
  Put32(outCskr, uint32_t(runs.size() + newRuns.size()));
  outCskr.insert(outCskr.end(), cskr.begin() + 4, cskr.begin() + std::ptrdiff_t(skinEnd));
  for (const auto& [run, count] : newRuns) {
    outCskr.insert(outCskr.end(), cskr.begin() + std::ptrdiff_t(runs[run].at),
                   cskr.begin() + std::ptrdiff_t(runs[run].at + runs[run].size));
    Put32(outCskr, count);
  }
  const uint32_t vertices = uint32_t(nfp + newPos.size());
  for (const uint32_t word : {0xFFFFFFFFu, vertices, 0xFFFFFFFFu, vertices}) Put32(outCskr, word);
  return true;
}

}  // namespace PortCannonFill
