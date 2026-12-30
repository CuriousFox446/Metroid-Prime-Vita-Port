// The arm cannons made whole (port_cannon_fill.h): the first-person guns closed for third person and
// given barrels, and the cutscene and pause screen cannons' bores ribbed. The models the game will
// load, each from the mod that serves it or the disc, made once into
// <user folder>/generated/cannon-fill/<model id>/ under a stamp of the generator version, the disc and
// its sources, so a later boot only checks the sources and reads the files.

#include "port_cannon_fill.h"

#include "port_disc.h"
#include "port_disc_reader.h"
#include "port_echoes_suits_mod.h"
#include "port_hash.h"
#include "port_log.h"
#include "port_paths.h"
#include "port_strings.h"
#include "port_utf8_path.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>

namespace fs = std::filesystem;

namespace PortCannonFill {
namespace {

constexpr uint32_t kCMDL = 0x434D444C;
constexpr uint32_t kCSKR = 0x43534B52;
constexpr uint32_t kCINF = 0x43494E46;
constexpr uint32_t kTXTR = 0x54585452;
// The Power Beam's cutscene cannon (CinematicGunPower): its bore ribbed (StaticBarrel), and since test
// 125 its muzzle the first-person guns' (LiveBarrel).
constexpr uint32_t kPowerCutsceneCannon = 0xE88D10E1u;
constexpr const char* kStampName = "stamp.txt";
constexpr const char* kLayer = "generated";

std::string Hex8(uint32_t id) {
  char text[12];
  std::snprintf(text, sizeof(text), "%08X", id);
  return text;
}

std::string FileName(uint32_t type, uint32_t id) {
  return Hex8(id) + "." + std::string{char(type >> 24), char(type >> 16), char(type >> 8), char(type)};
}

// The type and id a source's stamp names (its first word, as FileName writes it).
bool Named(const std::string& stamp, uint32_t& type, uint32_t& id) {
  if (stamp.size() < 13 || stamp[8] != '.') {
    return false;
  }
  id = 0;
  for (size_t i = 0; i < 8; ++i) {
    const char c = stamp[i];
    const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (digit < 0) {
      return false;
    }
    id = (id << 4) | uint32_t(digit);
  }
  type = 0;
  for (size_t i = 9; i < 13; ++i) {
    type = (type << 8) | uint8_t(stamp[i]);
  }
  return true;
}

bool ReadHost(const std::string& path, std::vector<uint8_t>& out) {
  std::ifstream in(PortUtf8::FromUtf8(path), std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return !in.bad();
}

// A resource as the game would load it: a mod's file (read at once, its CRC in the stamp) or the
// disc's (read only when the cannon is made).
struct Source {
  uint32_t type = 0, id = 0;
  const PortMods::LooseResource* loose = nullptr;
  std::vector<uint8_t> bytes;
  bool read = false;

  std::string Stamp() const {
    if (loose == nullptr) {
      return FileName(type, id) + " disc";
    }
    char text[64];
    std::snprintf(text, sizeof(text), " %zu %08X", bytes.size(), port::Crc32(bytes.data(), bytes.size()));
    return FileName(type, id) + " " + loose->mod + text;
  }
  std::string From() const { return loose == nullptr ? std::string("the disc") : loose->mod; }
};

// One model's folder, generated/cannon-fill/<model id>/: its files go in whole (written aside, then
// renamed) and its stamp last, so an interrupted write leaves no stamp and is made again. The stamp
// is "<key> <result>" ("made", or "unchanged" when nothing is served), then "uses <source's stamp>"
// for each further source the result was made from (the barrel's cap texture), which a later boot
// checks against what serves it then.
struct Folder {
  fs::path dir;
  std::string key;

  // The result stamped for this key, "" when the stamp is for another key, cut short or absent;
  // the further sources in `uses`.
  std::string Stamped(std::vector<std::string>& uses) const {
    std::ifstream in(dir / kStampName);
    if (!in.is_open()) {
      return {};
    }
    const std::string text = port::ReadAllText(in);
    std::string result;
    for (size_t at = 0; at < text.size();) {
      const size_t end = text.find('\n', at);
      if (end == std::string::npos) {
        return {};
      }
      const std::string line = text.substr(at, end - at);
      if (at == 0) {
        if (line.size() <= key.size() || line.compare(0, key.size(), key) != 0 || line[key.size()] != ' ') {
          return {};
        }
        result = line.substr(key.size() + 1);
      } else if (line.compare(0, 5, "uses ") == 0) {
        uses.push_back(line.substr(5));
      } else {
        return {};
      }
      at = end + 1;
    }
    return result;
  }

  bool Put(const fs::path& file, const void* data, size_t size) const {
    std::error_code ec;
    fs::path temporary = file;
    temporary += ".tmp";
    {
      std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
      out.write(static_cast<const char*>(data), std::streamsize(size));
      out.close();
      if (!out) {
        fs::remove(temporary, ec);
        return false;
      }
    }
    fs::rename(temporary, file, ec);
    if (ec) {
      fs::remove(temporary, ec);
      return false;
    }
    return true;
  }

  bool StampAs(const char* result, const std::vector<std::string>& uses = {}) const {
    std::string text = key + " " + result + "\n";
    for (const std::string& use : uses) {
      text += "uses " + use + "\n";
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    return Put(dir / kStampName, text.data(), text.size());
  }

  void Unstamp() const {
    std::error_code ec;
    fs::remove(dir / kStampName, ec);
  }
};

}  // namespace

void Collect(std::map<std::pair<uint32_t, uint32_t>, PortMods::LooseResource>& loose) {
  const std::string& user = PortPaths::UserFolder();
  if (user.empty()) {
    return;
  }
  std::unique_ptr<PortDiscReader> disc;
  const auto fetch = [&](Source& source) {
    if (source.read) {
      return true;
    }
    if (source.loose != nullptr) {
      source.read = ReadHost(source.loose->hostPath, source.bytes);
    } else {
      if (!disc) {
        disc = std::make_unique<PortDiscReader>();
        disc->Index();
      }
      source.read = disc->Read(source.type, source.id, source.bytes);
    }
    return source.read;
  };
  const auto find = [&](uint32_t type, uint32_t id) {
    Source source;
    source.type = type;
    source.id = id;
    const auto it = loose.find({type, id});
    source.loose = it != loose.end() ? &it->second : nullptr;
    return source;
  };
  // Whether each further source a stamp names is served as it was then.
  const auto hold = [&](const std::vector<std::string>& uses) {
    for (const std::string& use : uses) {
      uint32_t type = 0, id = 0;
      if (!Named(use, type, id)) {
        return false;
      }
      Source source = find(type, id);
      if ((source.loose != nullptr && !fetch(source)) || source.Stamp() != use) {
        return false;
      }
    }
    return true;
  };
  const auto folderOf = [&](uint32_t cmdl, const std::string& sources) {
    return Folder{PortUtf8::FromUtf8(user) / "generated" / "cannon-fill" / Hex8(cmdl),
                  "cannon-fill " + std::to_string(kVersion) + " " + PortDisc::Name(PortDisc::Current()) + " " + sources};
  };
  // Serves a folder's files in place of their sources; false (serving none) when one is missing.
  const auto serve = [&](const Folder& folder, std::initializer_list<std::pair<uint32_t, uint32_t>> files) {
    std::vector<PortMods::LooseResource> found;
    for (const auto& file : files) {
      const fs::path path = folder.dir / FileName(file.first, file.second);
      std::error_code ec;
      const uintmax_t size = fs::file_size(path, ec);
      if (ec || size == 0) {
        return false;
      }
      found.push_back({file.first, file.second, PortUtf8::ToUtf8(path), size, kLayer});
    }
    for (const PortMods::LooseResource& resource : found) {
      loose[{resource.type, resource.id}] = resource;
    }
    return true;
  };
  // A texture as the game would load it, for LiveBarrel; its source's stamp goes in `uses`.
  std::vector<std::string> uses;
  const TextureFetch texture = [&](uint32_t id, std::vector<uint8_t>& out) {
    Source source = find(kTXTR, id);
    if (!fetch(source)) {
      return false;
    }
    uses.push_back(source.Stamp());
    out = std::move(source.bytes);
    return true;
  };

  // The first-person guns: their right half the mirror of their left (Mirror), then a barrel
  // (LiveBarrel) in what that made, or in the model as it is when Mirror finds it symmetric already
  // or cannot read it.
  struct Gun {
    const char* what;
    uint32_t cmdl, cskr;
    bool variant;  // served only by mods (echoes-suits' Echoes cannon, or a mod over it)
  };
  const PortEchoesSuits::Gun& arm = PortEchoesSuits::kGuns[0];
  const Gun guns[] = {
      {"Prime's arm cannon", arm.cmdl, arm.cskr, false},
      {"the Echoes arm cannon", PortEchoesSuits::Cannon(arm.cmdl), PortEchoesSuits::Cannon(arm.cskr), true},
  };
  for (const Gun& gun : guns) {
    Source model = find(kCMDL, gun.cmdl), skin = find(kCSKR, gun.cskr);
    if (gun.variant && (model.loose == nullptr || skin.loose == nullptr)) {
      continue;
    }
    Source skeleton = find(kCINF, PortEchoesSuits::kGunCinf);
    bool unreadable = false;
    for (Source* source : {&model, &skin, &skeleton}) {
      if (source->loose != nullptr && !fetch(*source)) {
        PortLog::Write("cannon fill: %s: cannot read %s from %s; left as it is\n", gun.what,
                       FileName(source->type, source->id).c_str(), source->From().c_str());
        unreadable = true;
        break;
      }
    }
    if (unreadable) {
      continue;
    }
    const Folder folder = folderOf(gun.cmdl, model.Stamp() + " " + skin.Stamp() + " " + skeleton.Stamp());
    {
      std::vector<std::string> stampedUses;
      const std::string stamped = folder.Stamped(stampedUses);
      const std::string from = model.From(); // before serve, which puts its own files in the model's place
      if (stamped == "made" && hold(stampedUses) && serve(folder, {{kCMDL, gun.cmdl}, {kCSKR, gun.cskr}})) {
        PortLog::Write("cannon fill: %s from %s: from the cache in %s\n", gun.what, from.c_str(),
                       PortUtf8::ToUtf8(folder.dir).c_str());
        continue;
      }
      if (stamped == "unchanged") {
        PortLog::Write("cannon fill: %s from %s: left as it is (cached)\n", gun.what, model.From().c_str());
        continue;
      }
    }
    folder.Unstamp();

    std::string why;
    PortDread::PrimeSkeleton bones;
    if (!fetch(model) || !fetch(skin) || !fetch(skeleton)) {
      why = "its model, skin or skeleton is missing";
    } else if (!PortDread::ParseCinf(skeleton.bytes.data(), skeleton.bytes.size(), bones, &why)) {
      why = "its skeleton: " + why;
    }
    if (!why.empty()) {
      PortLog::Write("cannon fill: %s from %s: %s; left as it is\n", gun.what, model.From().c_str(), why.c_str());
      folder.StampAs("unchanged");
      continue;
    }
    std::vector<uint8_t> mirrorModel, mirrorSkin;
    Stats stats;
    const bool mirrored = Mirror(model.bytes, skin.bytes, bones, mirrorModel, mirrorSkin, stats, &why) && !stats.closed;
    if (mirrored) {
      PortLog::Write("cannon fill: %s from %s: its right half made the mirror of its left: %zu triangles mirrored "
                     "in, %zu of its %zu taken out (%.1f%% of its area changed), %zu vertices added (%zu placed on "
                     "its own of the same weights, %zu of others)\n",
                     gun.what, model.From().c_str(), stats.added, stats.removed, stats.triangles, stats.share * 100.0,
                     stats.vertices, stats.weldedSame, stats.weldedOther);
    } else if (why.empty()) {
      PortLog::Write("cannon fill: %s from %s: symmetric already (%.1f%% of its area would change)\n", gun.what,
                     model.From().c_str(), stats.share * 100.0);
    } else {
      PortLog::Write("cannon fill: %s from %s: its right half left as it is: %s\n", gun.what, model.From().c_str(),
                     why.c_str());
    }
    std::vector<uint8_t> barrelModel, barrelSkin;
    BarrelStats barrel;
    std::string barrelWhy;
    uses.clear();
    // Its muzzle the Power Beam's cutscene cannon's (test 125), as the game would load that.
    Source muzzle = find(kCMDL, kPowerCutsceneCannon);
    const bool haveMuzzle = fetch(muzzle);
    if (haveMuzzle) {
      uses.push_back(muzzle.Stamp());
    }
    const std::vector<uint8_t> noMuzzle;
    const bool barrelled = LiveBarrel(mirrored ? mirrorModel : model.bytes, mirrored ? mirrorSkin : skin.bytes, bones,
                                      texture, haveMuzzle ? muzzle.bytes : noMuzzle, barrelModel, barrelSkin, barrel,
                                      &barrelWhy);
    if (barrelled) {
      char face[200];
      if (barrel.muzzle != 0) {
        std::snprintf(face, sizeof(face), "its muzzle the Power Beam's cutscene cannon's (%zu triangles, %zu outer corners "
                                          "on the petals' front corners), the bore %.1f mm across at its front",
                      barrel.muzzle, barrel.rimCorners, barrel.radius * 2000.0);
      } else {
        std::snprintf(face, sizeof(face), "its own flat muzzle face (the Power Beam's cutscene cannon: %s)",
                      haveMuzzle ? barrel.muzzleWhy.c_str() : "not to be had");
      }
      char walls[120];
      if (barrel.fadeLight >= 0) {
        std::snprintf(walls, sizeof(walls), "its walls fading from a texel of %d to black", barrel.fadeLight);
      } else {
        std::snprintf(walls, sizeof(walls), "%zu rings textured from the petals", barrel.uvHits);
      }
      char closed[200];
      char closedAs[64] = "";
      if (barrel.banded != 0) {
        std::snprintf(closedAs, sizeof(closedAs), "; %zu in the face's %zu bands", barrel.banded, barrel.bands);
      }
      if (barrel.closed == 4) {
        std::snprintf(closed, sizeof(closed), "the petals closed (%zu triangles%s)", barrel.closing, closedAs);
      } else {
        std::snprintf(closed, sizeof(closed), "%zu of the petals closed (%zu triangles%s; %s)", barrel.closed,
                      barrel.closing, closedAs, barrel.closedWhy.c_str());
      }
      char plug[160];
      if (barrel.plug != 0) {
        std::snprintf(plug, sizeof(plug), "a plug in the centre tube (%zu triangles)", barrel.plug);
      } else {
        std::snprintf(plug, sizeof(plug), "no plug (%s)", barrel.plugWhy.c_str());
      }
      PortLog::Write("cannon fill: %s from %s: a barrel in its nozzle: %zu ribs, %zu triangles and %zu vertices "
                     "added (the petals' front at %.3f, their edge %.1f-%.1f mm out; %s; %s; the cap's texel %d; %s; "
                     "%s)\n",
                     gun.what, model.From().c_str(), barrel.ribs, barrel.triangles, barrel.vertices, barrel.front,
                     barrel.inner * 1000.0, barrel.outer * 1000.0, face, walls, barrel.capLuminance, closed, plug);
    } else {
      PortLog::Write("cannon fill: %s from %s: no barrel: %s\n", gun.what, model.From().c_str(), barrelWhy.c_str());
    }
    if (!mirrored && !barrelled) {
      PortLog::Write("cannon fill: %s from %s: left as it is\n", gun.what, model.From().c_str());
      folder.StampAs("unchanged");
      continue;
    }
    const std::vector<uint8_t>& outModel = barrelled ? barrelModel : mirrorModel;
    const std::vector<uint8_t>& outSkin = barrelled ? barrelSkin : mirrorSkin;
    std::error_code ec;
    fs::create_directories(folder.dir, ec);
    if (!folder.Put(folder.dir / FileName(kCMDL, gun.cmdl), outModel.data(), outModel.size()) ||
        !folder.Put(folder.dir / FileName(kCSKR, gun.cskr), outSkin.data(), outSkin.size()) ||
        !folder.StampAs("made", barrelled ? uses : std::vector<std::string>{}) ||
        !serve(folder, {{kCMDL, gun.cmdl}, {kCSKR, gun.cskr}})) {
      PortLog::Write("cannon fill: %s: cannot write %s; left as it is\n", gun.what, PortUtf8::ToUtf8(folder.dir).c_str());
      continue;
    }
    PortLog::Write("cannon fill: %s: made in %s\n", gun.what, PortUtf8::ToUtf8(folder.dir).c_str());
  }

  // The cutscene cannons (CinematicGun*), the Morph Ball transitions' and the pause screen's
  // (CMDL_Inv*Beam): their bores ribbed (StaticBarrel). Those from the cache counted in one line.
  struct Still {
    const char* what;
    uint32_t cmdl;
    bool echoes = false;  // the Echoes mod's (PortEchoesSuits::BodyCannonId): none without it
  };
  static const Still stills[] = {
      {"the Power Beam's cutscene cannon", kPowerCutsceneCannon},  {"the Ice Beam's cutscene cannon", 0x87D38E46u},
      {"the Wave Beam's cutscene cannon", 0x5596BE79u},   {"the Plasma Beam's cutscene cannon", 0x1B4938AEu},
      {"the Phazon Beam's cutscene cannon", 0xAE89AB8Cu}, {"the Morph Ball transitions' cannon", 0x6A05C799u},
      {"the pause screen's Power Beam", 0x18B4FE9Du},     {"the pause screen's Ice Beam", 0xA54B81F9u},
      {"the pause screen's Wave Beam", 0x4808FE38u},      {"the pause screen's Plasma Beam", 0xE1232206u},
      // Echoes' own, each for the cutscene and the pause screen both (its Morph Ball one has no bore).
      {"Echoes' Power Beam cannon on the body", PortEchoesSuits::BodyCannonId(0, false), true},
      {"Echoes' Dark Beam cannon on the body", PortEchoesSuits::BodyCannonId(1, false), true},
      {"Echoes' Light Beam cannon on the body", PortEchoesSuits::BodyCannonId(2, false), true},
      {"Echoes' Annihilator Beam cannon on the body", PortEchoesSuits::BodyCannonId(3, false), true},
      {"Echoes' cannon on the body, the original Ice Beam's", PortEchoesSuits::BodyCannonId(1, true), true},
      {"Echoes' cannon on the body, the original Wave Beam's", PortEchoesSuits::BodyCannonId(2, true), true},
      {"Echoes' cannon on the body, the original Plasma Beam's", PortEchoesSuits::BodyCannonId(3, true), true},
  };
  size_t cachedMade = 0, cachedUnchanged = 0;
  for (const Still& still : stills) {
    Source model = find(kCMDL, still.cmdl);
    if (still.echoes && model.loose == nullptr) {
      continue;
    }
    if (model.loose != nullptr && !fetch(model)) {
      PortLog::Write("cannon fill: %s: cannot read %s from %s; left as it is\n", still.what,
                     FileName(kCMDL, still.cmdl).c_str(), model.From().c_str());
      continue;
    }
    const Folder folder = folderOf(still.cmdl, model.Stamp());
    {
      std::vector<std::string> stampedUses;
      const std::string stamped = folder.Stamped(stampedUses);
      if (stamped == "made" && hold(stampedUses) && serve(folder, {{kCMDL, still.cmdl}})) {
        ++cachedMade;
        continue;
      }
      if (stamped == "unchanged") {
        ++cachedUnchanged;
        continue;
      }
    }
    folder.Unstamp();
    const std::string from = model.From();  // for the log: serve() puts the made file in this one's place
    std::string why;
    std::vector<uint8_t> out;
    BarrelStats stats;
    if (!fetch(model)) {
      why = "its model is missing";
    } else if (!StaticBarrel(model.bytes, out, stats, &why)) {
      why = "its model: " + why;
    }
    if (!why.empty()) {
      PortLog::Write("cannon fill: %s from %s: %s; left as it is\n", still.what, model.From().c_str(), why.c_str());
      folder.StampAs("unchanged");
      continue;
    }
    std::error_code ec;
    fs::create_directories(folder.dir, ec);
    if (!folder.Put(folder.dir / FileName(kCMDL, still.cmdl), out.data(), out.size()) || !folder.StampAs("made") ||
        !serve(folder, {{kCMDL, still.cmdl}})) {
      PortLog::Write("cannon fill: %s: cannot write %s; left as it is\n", still.what,
                     PortUtf8::ToUtf8(folder.dir).c_str());
      continue;
    }
    PortLog::Write("cannon fill: %s from %s: its bore ribbed: %zu ribs along its %zu lines (%.1f cm long, %.1f cm "
                   "across), %zu walls out, %zu triangles and %zu vertices in; made in %s\n",
                   still.what, from.c_str(), stats.ribs, stats.lines, stats.length * 100.0,
                   stats.radius * 200.0, stats.removed, stats.triangles, stats.vertices,
                   PortUtf8::ToUtf8(folder.dir).c_str());
  }
  if (cachedMade + cachedUnchanged != 0) {
    PortLog::Write("cannon fill: the cutscene and pause screen cannons: %zu ribbed from the cache, %zu left as they "
                   "are (cached)\n",
                   cachedMade, cachedUnchanged);
  }
}

}  // namespace PortCannonFill
