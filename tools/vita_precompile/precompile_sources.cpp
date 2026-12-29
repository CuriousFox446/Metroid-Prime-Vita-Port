// PS Vita: the generated programs' sources for the material records a Vita session saved on its
// card (ux0:data/MetroidPrime/shader_cache/materials.bin, vita_programs/ until 0.46.0 test 47), made
// on the PC with this tree's own
// generator (extern/aurora/lib/gx/vita_tev.cpp, tev_record_program), so the Vita's compiler can
// compile them here (precompile.py) rather than on the Vita. Built by build.sh.
//
//   precompile_sources <materials.bin>... <out dir>
//   precompile_sources --self-test [lava|plain [out dir]]
//
// Writes the vertex and fragment programs' sources, each different one once (v<hash>.vcg, f<hash>.fcg),
// and manifest.txt (one line a program: its key as the card names its binary, 16 hex digits, and its
// two sources' names). A material makes the programs the game can ask of it (record_programs), not
// only the one recorded. Materials no program draws, and what is no whole record of this build's
// layout, are counted and left out. --self-test makes a textured, vertex coloured, fogged material's record and
// prints the program it makes again; with `lava`, the bump-mapped lava's (CFluidPlaneCPU::RenderSetup,
// kFT_Lava: an emboss coordinate); with `lava` or `plain` (the first, a particle's shape) and an out
// dir its sources and manifest there too, for precompile.py to compile.

// The generator itself: its records (MaterialRecord) are its own.
#include "gx/vita_tev.cpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

// What the generator links against on the Vita, none of it used here.
namespace aurora {
AuroraConfig g_config{};
void log_internal(AuroraLogLevel, const char*, const char*, unsigned int) noexcept {}
namespace gx {
GXState g_gxState{};
}
namespace vita_gl {
std::shared_ptr<Program> make_program(std::string, std::string, uint64_t) noexcept { return nullptr; }
const std::vector<uint8_t>& saved_materials() noexcept {
  static const std::vector<uint8_t> none;
  return none;
}
void save_material(const void*, size_t) noexcept {}
bool program_known(uint64_t) noexcept { return true; }
bool program_ready(const Program*) noexcept { return false; }
bool warm_up_room() noexcept { return false; }
void warm_up(uint64_t, std::string, std::string) noexcept {}
} // namespace vita_gl
} // namespace aurora

namespace {
bool write_file(const std::filesystem::path& path, const std::string& text) {
  std::ofstream out{path, std::ios::binary};
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return static_cast<bool>(out);
}

// The sources written so far and the programs made of them (manifest.txt).
struct Sources {
  std::filesystem::path dir;
  std::ofstream manifest;
  std::unordered_set<uint64_t> keys;
  std::unordered_set<std::string> names;
  bool ok = true;

  explicit Sources(const char* outDir) : dir{outDir} {
    std::filesystem::create_directories(dir);
    manifest.open(dir / "manifest.txt");
  }
  std::string source(char stage, const std::string& text) {
    std::string name = fmt::format("{}{:016x}", stage, XXH3_64bits(text.data(), text.size()));
    if (names.insert(name).second) {
      ok = write_file(dir / fmt::format("{}.{}cg", name, stage), text) && ok;
    }
    return name;
  }
  void add(uint64_t key, const std::string& vertexSource, const std::string& fragmentSource) {
    if (keys.insert(key).second) {
      manifest << fmt::format("{:016x} {} {}\n", key, source('v', vertexSource), source('f', fragmentSource));
      ok = static_cast<bool>(manifest) && ok;
    }
  }
};

// A card's list (a u32 length, then the record, again and again) into `records`, each different one
// once. A record is known by its length and format, not by where the one before it ended: a Vita that
// stops while it writes leaves one cut short, or zeros, and the sessions after add theirs behind it (the
// user's list, by its logs: 1,797 records read at every start since 0.46.0 test 97, of 5 MB by test 142).
struct RecordCounts {
  size_t read = 0;
  size_t lostBytes = 0; // part of no whole record of this build's layout
};
void read_records(const std::string& bytes, std::set<std::string>& records, RecordCounts& counts) {
  using namespace aurora::gx;
  // The length of the record whose length word is at `at`, 0 where there is none.
  const auto length_at = [&bytes](size_t at) -> size_t {
    if (bytes.size() - at < sizeof(u32) + vita::kRecordHead) {
      return 0;
    }
    u32 words[2];
    std::memcpy(words, bytes.data() + at, sizeof(words));
    const size_t stages = static_cast<u8>(bytes[at + sizeof(u32) + offsetof(vita::MaterialRecord, numTevStages)]);
    const size_t length = vita::kRecordHead + stages * sizeof(TevStage);
    return words[0] == length && words[1] == vita::kRecordFormat && stages <= MaxTevStages &&
                   length <= bytes.size() - at - sizeof(u32)
               ? length
               : 0;
  };
  size_t at = 0;
  while (at < bytes.size()) {
    const size_t length = length_at(at);
    const size_t end = length != 0 ? at + sizeof(u32) + length : bytes.size();
    size_t next = at + 1;
    while (next < end && length_at(next) == 0) {
      ++next;
    }
    if (length != 0 && next == end) {
      records.insert(bytes.substr(at + sizeof(u32), length));
      ++counts.read;
    } else { // none, or cut short: another begins inside it
      counts.lostBytes += next - at;
    }
    at = next;
  }
}

// The programs the game can ask of a recorded material: its own; that returning GXSetDstAlpha's
// constant, which the Vita doesn't record (the morph ball's shadow, the Phazon Beam, Samus in the
// pause screen); and its own in each fog the game sets, with each count of lights a program is made
// for (program_lights) on either channel. As the game gives them: a model's lights are channel 0's,
// but the one casting a shadow, alone on channel 1 (CWorldShadow); a fluid's are channel 1's; and a
// channel without a light is switched off (CGX::SetChanCtrl). Till 0.46.0 test 143 the recorded ones
// alone were made: of the 326 programs a tester's Vita had compiled past the pack, 110 returned the
// constant and 47 were known materials in another fog or light.
void record_programs(const std::string& bytes, Sources& out) {
  using namespace aurora::gx;
  vita::MaterialRecord recorded;
  std::memcpy(&recorded, bytes.data(), bytes.size());
  const auto make = [&out](vita::MaterialRecord record, bool constantAlpha) {
    vita::swap_material(record);
    if (const vita::TevLayout layout = vita::tev_layout(); layout.supported) {
      vita::TevProgram info;
      std::string vertexSource;
      std::string fragmentSource;
      uint64_t key = 0;
      vita::generate(layout, info, vertexSource, fragmentSource, key, constantAlpha);
      out.add(key, vertexSource, fragmentSource);
    }
    vita::swap_material(record);
  };
  make(recorded, false);
  make(recorded, true);
  // A channel the game never lights has no diffuse function.
  const auto can_light = [&recorded](GXChannelID part) {
    return recorded.colorChannelConfig[part].lightingEnabled || recorded.colorChannelConfig[part].diffFn != GX_DF_NONE;
  };
  const bool vary0 = can_light(GX_COLOR0) && std::popcount(recorded.lightMasks[GX_COLOR1]) <= 1;
  const bool vary1 = can_light(GX_COLOR1) && !recorded.colorChannelConfig[GX_COLOR0].lightingEnabled;
  for (const GXFogType fog : {GX_FOG_NONE, GX_FOG_PERSP_LIN, GX_FOG_PERSP_EXP}) {
    vita::MaterialRecord inFog = recorded;
    inFog.fogType = fog;
    make(inFog, false);
    for (const auto& [part, vary] : {std::pair{GX_COLOR0, vary0}, std::pair{GX_COLOR1, vary1}}) {
      for (const u32 lights : {0x0u, 0x1u, 0x3u, 0xFu, 0xFFu}) {
        if (vary) {
          vita::MaterialRecord record = inFog;
          record.colorChannelConfig[part].lightingEnabled = lights != 0;
          record.lightMasks[part] = lights;
          make(record, false);
        }
      }
    }
  }
}

// The bump-mapped lava's state as CFluidPlaneCPU::RenderSetup leaves it (kFT_Lava with a bump map):
// three textures from the position, the bump map from the position and again through an emboss
// coordinate (GX_TG_BUMP3 from set 3), the emboss difference in register 0 scaling the colour.
void lava_state(aurora::gx::GXState& s) {
  using namespace aurora::gx;
  s.numTevStages = 6;
  s.numTexGens = 5;
  s.numChans = 2;
  const auto stage = [&s](int i, TevPass<GXTevColorArg, GX_CC_ZERO> color, GXTexCoordID coord, GXTexMapID map,
                          GXChannelID channel) -> TevStage& {
    TevStage& st = s.tevStages[i];
    st.colorPass = color;
    st.texCoordId = coord;
    st.texMapId = map;
    st.channelId = channel;
    return st;
  };
  stage(0, {GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_RASC}, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0).kcSel =
      GX_TEV_KCSEL_K0;
  stage(1, {GX_CC_ZERO, GX_CC_TEXC, GX_CC_CPREV, GX_CC_RASC}, GX_TEXCOORD1, GX_TEXMAP1, GX_COLOR0A0);
  stage(2, {GX_CC_ZERO, GX_CC_TEXC, GX_CC_ONE, GX_CC_CPREV}, GX_TEXCOORD2, GX_TEXMAP2, GX_COLOR_NULL);
  TevStage& half = stage(3, {GX_CC_ZERO, GX_CC_TEXC, GX_CC_ONE, GX_CC_HALF}, GX_TEXCOORD3, GX_TEXMAP3, GX_COLOR_NULL);
  half.colorOp.clamp = false;
  half.colorOp.outReg = GX_TEVREG0;
  TevStage& sub = stage(4, {GX_CC_ZERO, GX_CC_TEXC, GX_CC_ONE, GX_CC_C0}, GX_TEXCOORD4, GX_TEXMAP3, GX_COLOR_NULL);
  sub.colorOp.op = GX_TEV_SUB;
  sub.colorOp.outReg = GX_TEVREG0;
  TevStage& last = stage(5, {GX_CC_ZERO, GX_CC_CPREV, GX_CC_C0, GX_CC_ZERO}, GX_TEXCOORD_NULL, GX_TEXMAP_NULL,
                         GX_COLOR_NULL);
  last.colorOp.scale = GX_CS_SCALE_2;
  last.alphaPass = {GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST};
  last.kaSel = GX_TEV_KASEL_K0_A;
  for (int i = 0; i < 4; ++i) {
    s.tcgs[i].type = GX_TG_MTX2x4;
    s.tcgs[i].src = GX_TG_POS;
  }
  // As GXSetTexCoordGen2 writes an emboss generator: its src GX_TG_TEX0 (row 5), read from set 3.
  s.tcgs[4].type = GX_TG_BUMP3;
  s.tcgs[4].src = GX_TG_TEX0;
  s.tcgs[4].embossSrc = 3;
  // Channel 0 lit by no light (its raster colour black), channel 1 by the bump light (no stage
  // reads it).
  for (const int part : {GX_COLOR0, GX_ALPHA0, GX_COLOR1, GX_ALPHA1}) {
    ColorChannelConfig& cfg = s.colorChannelConfig[part];
    cfg.lightingEnabled = true;
    cfg.matSrc = part == GX_COLOR0 || part == GX_ALPHA0 ? GX_SRC_VTX : GX_SRC_REG;
    cfg.ambSrc = GX_SRC_REG;
    cfg.diffFn = GX_DF_CLAMP;
    cfg.attnFn = GX_AF_SPOT;
  }
  s.colorChannelState[GX_COLOR1].lightMask.set(3);
  s.colorChannelState[GX_ALPHA1].lightMask.set(3);
}

int self_test(bool lava, const char* outDir) {
  using namespace aurora::gx;
  GXState& s = g_gxState;
  if (lava) {
    lava_state(s);
  } else {
    s.numTevStages = 1;
    TevStage& stage = s.tevStages[0];
    stage.colorPass = {GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO};
    stage.alphaPass = {GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA, GX_CA_ZERO};
    stage.texCoordId = GX_TEXCOORD0;
    stage.texMapId = GX_TEXMAP0;
    stage.channelId = GX_COLOR0A0;
    s.tcgs[0].type = GX_TG_MTX2x4;
    s.tcgs[0].src = GX_TG_TEX0;
    s.vtxDesc[GX_VA_TEX0] = GX_DIRECT;
    s.colorChannelConfig[GX_COLOR0].matSrc = GX_SRC_VTX;
    s.colorChannelConfig[GX_ALPHA0].matSrc = GX_SRC_VTX;
    s.fog.type = GX_FOG_PERSP_LIN;
  }
  const std::vector<uint8_t> record = vita::tev_capture_material();
  // What the record stands in for is put back after: clear it, so a match shows the record made it.
  s = GXState{};
  std::string vertexSource;
  std::string fragmentSource;
  uint64_t key = 0;
  if (!vita::tev_record_program(record.data(), record.size(), vertexSource, fragmentSource, key)) {
    std::fprintf(stderr, "the record made no program\n");
    return 1;
  }
  std::printf("record %zu bytes, key %016llx\n-- vertex --\n%s-- fragment --\n%s", record.size(),
              static_cast<unsigned long long>(key), vertexSource.c_str(), fragmentSource.c_str());
  if (outDir != nullptr) {
    Sources out{outDir};
    out.add(key, vertexSource, fragmentSource);
    if (!out.ok) {
      std::fprintf(stderr, "cannot write the sources to %s\n", outDir);
      return 1;
    }
  }
  return s.numTevStages == 0 && s.fog.type == GX_FOG_NONE ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--self-test") == 0) {
    const bool lava = argc >= 3 && std::strcmp(argv[2], "lava") == 0;
    const bool plain = argc >= 3 && std::strcmp(argv[2], "plain") == 0;
    if (argc > (lava || plain ? 4 : 2)) {
      std::fprintf(stderr, "usage: %s --self-test [lava|plain [out dir]]\n", argv[0]);
      return 2;
    }
    return self_test(lava, (lava || plain) && argc == 4 ? argv[3] : nullptr);
  }
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <materials.bin>... <out dir> | --self-test [lava|plain [out dir]]\n", argv[0]);
    return 2;
  }
  std::set<std::string> records;
  RecordCounts counts;
  for (int i = 1; i < argc - 1; ++i) {
    std::ifstream in{argv[i], std::ios::binary};
    if (!in) {
      std::fprintf(stderr, "cannot read %s\n", argv[i]);
      return 1;
    }
    const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    read_records(bytes, records, counts);
  }

  Sources out{argv[argc - 1]};
  std::unordered_set<uint64_t> recorded;
  size_t skipped = 0;
  for (const std::string& record : records) {
    std::string vertexSource;
    std::string fragmentSource;
    uint64_t key = 0;
    if (!aurora::gx::vita::tev_record_program(reinterpret_cast<const uint8_t*>(record.data()), record.size(),
                                              vertexSource, fragmentSource, key)) {
      ++skipped;
      continue;
    }
    recorded.insert(key);
    record_programs(record, out);
  }
  std::printf("%zu records, %zu different (%zu not drawable), %zu bytes of no whole one: %zu programs, %zu with their "
              "other lights, fogs and constant alpha, of %zu sources\n",
              counts.read, records.size(), skipped, counts.lostBytes, recorded.size(), out.keys.size(),
              out.names.size());
  if (!out.ok) {
    std::fprintf(stderr, "cannot write the sources to %s\n", argv[argc - 1]);
  }
  return out.ok ? 0 : 1;
}
