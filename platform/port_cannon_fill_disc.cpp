// The first-person arm cannon closed for third person (port_cannon_fill.h): the guns the game will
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
#include <iterator>
#include <memory>

namespace fs = std::filesystem;

namespace PortCannonFill {
namespace {

constexpr uint32_t kCMDL = 0x434D444C;
constexpr uint32_t kCSKR = 0x43534B52;
constexpr uint32_t kCINF = 0x43494E46;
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

}  // namespace

void Collect(std::map<std::pair<uint32_t, uint32_t>, PortMods::LooseResource>& loose) {
  const std::string& user = PortPaths::UserFolder();
  if (user.empty()) {
    return;
  }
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
    const std::string key = "cannon-fill " + std::to_string(kVersion) + " " + PortDisc::Name(PortDisc::Current()) +
                            " " + model.Stamp() + " " + skin.Stamp() + " " + skeleton.Stamp();
    const fs::path dir = PortUtf8::FromUtf8(user) / "generated" / "cannon-fill" / Hex8(gun.cmdl);
    const fs::path modelFile = dir / FileName(kCMDL, gun.cmdl), skinFile = dir / FileName(kCSKR, gun.cskr);
    std::error_code ec;
    const auto serve = [&]() {
      const uintmax_t modelSize = fs::file_size(modelFile, ec);
      if (ec || modelSize == 0) {
        return false;
      }
      const uintmax_t skinSize = fs::file_size(skinFile, ec);
      if (ec || skinSize == 0) {
        return false;
      }
      loose[{kCMDL, gun.cmdl}] = {kCMDL, gun.cmdl, PortUtf8::ToUtf8(modelFile), modelSize, kLayer};
      loose[{kCSKR, gun.cskr}] = {kCSKR, gun.cskr, PortUtf8::ToUtf8(skinFile), skinSize, kLayer};
      return true;
    };
    {
      std::ifstream in(dir / kStampName);
      const std::string stamp = in.is_open() ? port::ReadAllText(in) : std::string();
      if (stamp == key + " made\n" && serve()) {
        PortLog::Write("cannon fill: %s from %s: from the cache in %s\n", gun.what, model.From().c_str(),
                       PortUtf8::ToUtf8(dir).c_str());
        continue;
      }
      if (stamp == key + " closed\n" || stamp == key + " failed\n") {
        PortLog::Write("cannon fill: %s from %s: %s (cached)\n", gun.what, model.From().c_str(),
                       stamp == key + " closed\n" ? "closed already" : "cannot be read");
        continue;
      }
    }

    // Each file goes in whole (written aside, then renamed), and the stamp last, so an interrupted
    // write leaves no stamp and is made again.
    const auto put = [&](const fs::path& file, const void* data, size_t size) {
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
    };
    const auto stampAs = [&](const char* result) {
      const std::string text = key + " " + result + "\n";
      fs::create_directories(dir, ec);
      return put(dir / kStampName, text.data(), text.size());
    };

    std::string why;
    PortDread::PrimeSkeleton bones;
    std::vector<uint8_t> outModel, outSkin;
    Stats stats;
    if (!fetch(model) || !fetch(skin) || !fetch(skeleton)) {
      why = "its model, skin or skeleton is missing";
    } else if (!PortDread::ParseCinf(skeleton.bytes.data(), skeleton.bytes.size(), bones, &why)) {
      why = "its skeleton: " + why;
    } else if (!Mirror(model.bytes, skin.bytes, bones, outModel, outSkin, stats, &why)) {
      why = "its model: " + why;
    }
    fs::remove(dir / kStampName, ec);
    if (!why.empty()) {
      PortLog::Write("cannon fill: %s from %s: %s; left as it is\n", gun.what, model.From().c_str(), why.c_str());
      stampAs("failed");
      continue;
    }
    if (stats.closed) {
      PortLog::Write("cannon fill: %s from %s: closed already (%.1f%% of its area missing); left as it is\n",
                     gun.what, model.From().c_str(), stats.share * 100.0);
      stampAs("closed");
      continue;
    }
    fs::create_directories(dir, ec);
    if (!put(modelFile, outModel.data(), outModel.size()) || !put(skinFile, outSkin.data(), outSkin.size()) ||
        !stampAs("made") || !serve()) {
      PortLog::Write("cannon fill: %s: cannot write %s; left as it is\n", gun.what, PortUtf8::ToUtf8(dir).c_str());
      continue;
    }
    PortLog::Write("cannon fill: %s from %s: %zu of its %zu triangles mirrored in (%.1f%% of its area was "
                   "missing), %zu of them riding on the parts that open, %zu vertices added; made in %s\n",
                   gun.what, model.From().c_str(), stats.added, stats.triangles, stats.share * 100.0, stats.riding,
                   stats.vertices, PortUtf8::ToUtf8(dir).c_str());
  }
}

}  // namespace PortCannonFill
