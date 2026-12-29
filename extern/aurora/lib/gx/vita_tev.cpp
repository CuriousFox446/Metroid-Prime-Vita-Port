#include "vita_tev.hpp"

#include "../internal.hpp"
#include "shader_info.hpp"

#include <fmt/format.h>
#include <xxhash.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace aurora::gx::vita {
namespace {
constexpr Module Log{"aurora::gx::vita"};
using vita_gl::kProgramCoords;
using vita_gl::kSamplers;
using vita_gl::kTexCoords;

// The constants' slots (vita_gl::kProgramConstants): konst colours, TEV registers, the channels'
// material and ambient colours, the alpha compare's references (and GXSetDstAlpha's constant, in
// its z). Sources name them so, uConst[slot], until pack_constants renumbers them to the ones the
// source reads.
constexpr int kConstKonst = 0;
constexpr int kConstReg = 4;
constexpr int kConstMat0 = 8;
constexpr int kConstAlphaRef = 12;
// Indirect texturing's (Aurora's shader.cpp has them as texcoord_scale, texN_size_bias, ind_mtx): a
// coordinate slot's texel scale (GX's SU scale: its texture's size), a texture slot's size, and the
// indirect matrices, two rows each ((m0.x, m0.y, m1.x, m1.y), (m2.x, m2.y, 2^scaleExp, 0)).
constexpr int kConstTexCoordScale = 13;
constexpr int kConstTexSize = kConstTexCoordScale + kProgramCoords;
constexpr int kConstIndMtx = kConstTexSize + kSamplers;
// GX's fog: its colour, and its A, B and C (x, y, z) as regs.cpp decodes them.
constexpr int kConstFogColor = kConstIndMtx + 2 * MaxIndTexMtxs;
constexpr int kConstFogParams = kConstFogColor + 1;
static_assert(kConstFogParams + 1 == vita_gl::kProgramConstants);

// 0.46.0 test 60: the colour maths in half precision. fragment_body writes these tokens where a
// colour value's type goes, and with_precision makes them half or float (float: the source as
// before, byte for byte). Half is finer than GX's TEV over its whole clamped range (-4 to 4: a step
// of 1/512 at worst against GX's 1/255). The texture coordinates, the indirect stages, the fog's
// division and the alpha test's 8-bit value stay float, and a program with a TEV compare (its
// packed 16- and 24-bit values) stays float whole (half_precision). The Vita's compiler (PC oracle)
// made the particles' program 9 instructions for 12, 5 for 7 without fog, its colour varying half.
//   $C   half / float, a colour value's type ("$C4 tex", "$C3(1.0)")
//   $K1  (half) / nothing: a float constant (uConst) into the colour maths; $K3 (half3), $K4 (half4)
//   $F   (float) / nothing: a colour value into float maths
std::string with_precision(std::string source, bool half) {
  struct Token {
    std::string_view token;
    std::string_view half;
    std::string_view full;
  };
  static constexpr Token kTokens[] = {
      {"$K1", "(half)", ""}, {"$K3", "(half3)", ""}, {"$K4", "(half4)", ""}, {"$F", "(float)", ""}, {"$C", "half", "float"},
  };
  for (const Token& t : kTokens) {
    const std::string_view text = half ? t.half : t.full;
    for (size_t pos = source.find(t.token); pos != std::string::npos; pos = source.find(t.token, pos + text.size())) {
      source.replace(pos, t.token.size(), text);
    }
  }
  return source;
}

// Programs by the hash of their source (an unordered_map's elements stay where they are), and by
// the hash of the GX state they were made from, with that state's family: its hash without the
// lights each channel part sums (tev_program's key with them zero).
std::unordered_map<u64, TevProgram> sPrograms;
struct StateProgram {
  const TevProgram* program = nullptr;
  u64 family = 0;
};
std::unordered_map<u64, StateProgram> sProgramsByState;
// The programs of each family: a material's programs for the light counts it was drawn with
// (tev_stand_in's). FIFO thread, as the maps above.
std::unordered_map<u64, std::vector<const TevProgram*>> sFamilies;

// The TEV register (0 PREV, 1-3 REG0-2) an argument reads, or -1.
int color_register(GXTevColorArg arg) noexcept {
  return arg <= GX_CC_A2 ? static_cast<int>(arg) / 2 : -1;
}
int alpha_register(GXTevAlphaArg arg) noexcept { return arg <= GX_CA_A2 ? static_cast<int>(arg) : -1; }

bool reads_texture(const TevStage& stage) noexcept {
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  const auto texC = [](GXTevColorArg arg) { return arg == GX_CC_TEXC || arg == GX_CC_TEXA; };
  return texC(c.a) || texC(c.b) || texC(c.c) || texC(c.d) || a.a == GX_CA_TEXA || a.b == GX_CA_TEXA ||
         a.c == GX_CA_TEXA || a.d == GX_CA_TEXA;
}

bool reads_raster(const TevStage& stage) noexcept {
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  const auto rasC = [](GXTevColorArg arg) { return arg == GX_CC_RASC || arg == GX_CC_RASA; };
  return rasC(c.a) || rasC(c.b) || rasC(c.c) || rasC(c.d) || a.a == GX_CA_RASA || a.b == GX_CA_RASA ||
         a.c == GX_CA_RASA || a.d == GX_CA_RASA;
}

bool reads_konst(const TevStage& stage) noexcept {
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  return c.a == GX_CC_KONST || c.b == GX_CC_KONST || c.c == GX_CC_KONST || c.d == GX_CC_KONST ||
         a.a == GX_CA_KONST || a.b == GX_CA_KONST || a.c == GX_CA_KONST || a.d == GX_CA_KONST;
}

bool bump_channel(const TevStage& stage) noexcept {
  return stage.channelId == GX_ALPHA_BUMP || stage.channelId == GX_ALPHA_BUMPN;
}

// The indirect stage a TEV stage reads, as Aurora's shader_info.cpp has it (its offset matrix, or
// the bump alpha as its raster colour), or -1.
int indirect_stage(const TevStage& stage) noexcept {
  return stage.indTexStage < g_gxState.numIndStages && (stage.indTexMtxId != GX_ITM_OFF || bump_channel(stage))
             ? static_cast<int>(stage.indTexStage)
             : -1;
}

// A stage with a TEV coordinate of its own (GX's indirect unit): its coordinate offset by an
// indirect stage, wrapped, or added to the previous stage's. Made only in a program that reads an
// indirect stage, as Aurora's shaders do.
bool tev_coord(const TevStage& stage) noexcept {
  return stage.indTexMtxId != GX_ITM_OFF || stage.indTexWrapS != GX_ITW_OFF || stage.indTexWrapT != GX_ITW_OFF ||
         stage.indTexAddPrev;
}

char component(GXTevColorChan chan) noexcept { return "rgba"[chan & 3]; }

std::string swizzle(const TevSwap& swap) {
  return {component(swap.red), component(swap.green), component(swap.blue), component(swap.alpha)};
}

// The lights a channel part (GX_COLOR0, GX_COLOR1, GX_ALPHA0, GX_ALPHA1) sums: those of its mask
// when it is lit, else none.
int light_count(int part) noexcept {
  return g_gxState.colorChannelConfig[part].lightingEnabled
             ? static_cast<int>(g_gxState.colorChannelState[part].lightMask.count())
             : 0;
}

// The lights a program sums for a part summing `count`: rounded up to 1, 2, 4 or 8, the rest dark
// (tev_vertex_rows). Each combination of the four parts' counts is a program of its own: before
// the rollback, exact counts made 17 combinations and 257 lit programs (ef82f19).
int program_lights(int count) noexcept { return count <= 2 ? count : count <= 4 ? 4 : 8; }

// A channel's raster colour (n 0 or 1), as GX lights it: the material colour (the vertex colour
// or the register), times the ambient colour plus the channel's lights, clamped. The vertex
// program sums the lights (vLit, rgb the colour part's, a the alpha part's: lighting_code).
std::string raster(int n) {
  const GXState& s = g_gxState;
  const std::string vertex = n == 0 ? "vRaw" : "$C4(1.0)";
  const std::string mat = fmt::format("uConst[{}]", kConstMat0 + 2 * n);
  const std::string amb = fmt::format("uConst[{}]", kConstMat0 + 2 * n + 1);
  // The vertex colour's part, or a register's (a constant) cast into the colour maths' precision.
  const auto source = [&](GXColorSrc src, const std::string& reg, const char* sw) {
    return src == GX_SRC_VTX ? fmt::format("{}.{}", vertex, sw)
                             : fmt::format("{}{}.{}", std::strlen(sw) == 3 ? "$K3" : "$K1", reg, sw);
  };
  const auto part = [&](int chan, const char* sw) {
    const ColorChannelConfig& cfg = s.colorChannelConfig[chan];
    std::string m = source(cfg.matSrc, mat, sw);
    if (!cfg.lightingEnabled) {
      return m;
    }
    std::string a = source(cfg.ambSrc, amb, sw);
    if (light_count(chan) == 0) {
      return fmt::format("({} * saturate({}))", m, a);
    }
    return fmt::format("({} * saturate({} + vLit{}.{}))", m, a, n, sw);
  };
  return fmt::format("$C4({}, {})", part(GX_COLOR0 + n, "rgb"), part(GX_ALPHA0 + n, "a"));
}

std::string konst_color(GXTevKColorSel sel) {
  const u32 v = sel;
  if (v <= GX_TEV_KCSEL_1_8) {
    return fmt::format("$C3({:.6f})", static_cast<float>(8 - v) / 8.f);
  }
  if (v >= GX_TEV_KCSEL_K0 && v <= GX_TEV_KCSEL_K3) {
    return fmt::format("$K3uConst[{}].rgb", kConstKonst + (v - GX_TEV_KCSEL_K0));
  }
  if (v >= GX_TEV_KCSEL_K0_R && v <= GX_TEV_KCSEL_K3_A) {
    const u32 comp = (v - GX_TEV_KCSEL_K0_R) / 4;
    const u32 reg = (v - GX_TEV_KCSEL_K0_R) % 4;
    return fmt::format("$K3uConst[{}].{}{}{}", kConstKonst + reg, "rgba"[comp], "rgba"[comp], "rgba"[comp]);
  }
  return "$C3(1.0)";
}

std::string konst_alpha(GXTevKAlphaSel sel) {
  const u32 v = sel;
  if (v <= GX_TEV_KASEL_1_8) {
    return fmt::format("{:.6f}", static_cast<float>(8 - v) / 8.f);
  }
  if (v >= GX_TEV_KASEL_K0_R && v <= GX_TEV_KASEL_K3_A) {
    const u32 comp = (v - GX_TEV_KASEL_K0_R) / 4;
    const u32 reg = (v - GX_TEV_KASEL_K0_R) % 4;
    return fmt::format("$K1uConst[{}].{}", kConstKonst + reg, "rgba"[comp]);
  }
  return "1.0";
}

std::string color_arg(GXTevColorArg arg) {
  switch (arg) {
  case GX_CC_CPREV:
    return "R0.rgb";
  case GX_CC_APREV:
    return "R0.aaa";
  case GX_CC_C0:
    return "R1.rgb";
  case GX_CC_A0:
    return "R1.aaa";
  case GX_CC_C1:
    return "R2.rgb";
  case GX_CC_A1:
    return "R2.aaa";
  case GX_CC_C2:
    return "R3.rgb";
  case GX_CC_A2:
    return "R3.aaa";
  case GX_CC_TEXC:
    return "tex.rgb";
  case GX_CC_TEXA:
    return "tex.aaa";
  case GX_CC_RASC:
    return "ras.rgb";
  case GX_CC_RASA:
    return "ras.aaa";
  case GX_CC_ONE:
    return "$C3(1.0)";
  case GX_CC_HALF:
    return "$C3(0.5)";
  case GX_CC_KONST:
    return "konst.rgb";
  default:
    return "$C3(0.0)";
  }
}

std::string alpha_arg(GXTevAlphaArg arg) {
  switch (arg) {
  case GX_CA_APREV:
    return "R0.a";
  case GX_CA_A0:
    return "R1.a";
  case GX_CA_A1:
    return "R2.a";
  case GX_CA_A2:
    return "R3.a";
  case GX_CA_TEXA:
    return "tex.a";
  case GX_CA_RASA:
    return "ras.a";
  case GX_CA_KONST:
    return "konst.a";
  default:
    return "0.0";
  }
}

// A TEV input within [0, 1] already, every component: a texture's, the raster colour's (the material
// colour times the clamped light sum, raster), a konst (8-bit registers and eighths), a constant.
// The registers (previous stages' results, GX's 11-bit signed colours) are not.
bool color_in_range(GXTevColorArg arg) noexcept { return color_register(arg) < 0; }
bool alpha_in_range(GXTevAlphaArg arg) noexcept { return alpha_register(arg) < 0; }

const char* bias(GXTevBias b) noexcept {
  return b == GX_TB_ADDHALF ? " + 0.5" : b == GX_TB_SUBHALF ? " - 0.5" : "";
}

const char* scale(GXTevScale s) noexcept {
  switch (s) {
  case GX_CS_SCALE_2:
    return " * 2.0";
  case GX_CS_SCALE_4:
    return " * 4.0";
  case GX_CS_DIVIDE_2:
    return " * 0.5";
  default:
    return "";
  }
}

// One combiner's result: d +/- lerp(a, b, c), biased, scaled and clamped as GX's are, or a compare
// (d + c where a > b or a == b, by the component or the packed value the mode names). a, b and c
// are 8-bit in GX (clamped to [0, 1]); d and the result are 11-bit signed unless clamped.
// `inRange`: the sum is within [0, 1] without a clamp (fragment_body's in_range_sum), so none is
// made.
std::string combine(const TevOp& op, const std::string& type, const std::string& a, const std::string& b,
                    const std::string& c, const std::string& d, bool alpha, bool inRange = false) {
  const std::string zero = type + "(0.0)";
  if (op.op == GX_TEV_ADD || op.op == GX_TEV_SUB) {
    std::string value = fmt::format("(({} {} lerp({}, {}, {})){}){}", d, op.op == GX_TEV_SUB ? "-" : "+", a, b, c,
                                    bias(op.bias), scale(op.scale));
    if (inRange) {
      return value;
    }
    return op.clamp ? fmt::format("saturate({})", value) : fmt::format("clamp({}, -4.0, 4.0)", value);
  }
  const float epsilon = 0.5f / 255.f;
  const bool equal = (op.op & 1) != 0;
  std::string test;
  switch (op.op) {
  case GX_TEV_COMP_R8_GT:
  case GX_TEV_COMP_R8_EQ:
    test = alpha ? fmt::format("cA.r - cB.r") : fmt::format("{}.r - {}.r", a, b);
    break;
  case GX_TEV_COMP_GR16_GT:
  case GX_TEV_COMP_GR16_EQ:
    test = alpha ? "dot(cA.rg - cB.rg, float2(1.0, 256.0))"
                 : fmt::format("dot({}.rg - {}.rg, float2(1.0, 256.0))", a, b);
    break;
  case GX_TEV_COMP_BGR24_GT:
  case GX_TEV_COMP_BGR24_EQ:
    test = alpha ? "dot(cA.rgb - cB.rgb, float3(1.0, 256.0, 65536.0))"
                 : fmt::format("dot({}.rgb - {}.rgb, float3(1.0, 256.0, 65536.0))", a, b);
    break;
  default: // RGB8 (colour, by component) or A8 (alpha)
    if (equal) {
      return fmt::format("({} + {} * step(abs({} - {}), {}({:.6f})))", d, c, a, b, type, epsilon);
    }
    return fmt::format("({} + {} * step({}({:.6f}), {} - {}))", d, c, type, epsilon, a, b);
  }
  if (equal) {
    return fmt::format("({} + (abs({}) < {:.6f} ? {} : {}))", d, test, epsilon, c, zero);
  }
  return fmt::format("({} + ({} > {:.6f} ? {} : {}))", d, test, epsilon, c, zero);
}

std::string alpha_compare(GXCompare compare, const std::string& ref) {
  switch (compare) {
  case GX_NEVER:
    return "false";
  case GX_LESS:
    return fmt::format("(a8 < {})", ref);
  case GX_EQUAL:
    return fmt::format("(a8 == {})", ref);
  case GX_LEQUAL:
    return fmt::format("(a8 <= {})", ref);
  case GX_GREATER:
    return fmt::format("(a8 > {})", ref);
  case GX_NEQUAL:
    return fmt::format("(a8 != {})", ref);
  case GX_GEQUAL:
    return fmt::format("(a8 >= {})", ref);
  default:
    return "true";
  }
}

// A generator with a post-transform matrix (GX's dual texture matrices).
bool has_post(const TcgConfig& tcg) noexcept { return tcg.postMtx != GX_PTIDENTITY; }

// A generator whose coordinates are projective (sampled with tex2Dproj): a 3x4 matrix's, after a
// post-transform matrix too. A 2x4 one keeps its x and y whatever the post matrix makes of z, as
// Aurora's shaders do (shader.cpp): dividing those by it lost the environment maps (76cab02).
bool projective(const TcgConfig& tcg) noexcept { return tcg.type == GX_TG_MTX3x4; }

const char* coord_type(const TcgConfig& tcg) noexcept { return projective(tcg) ? "float3" : "float2"; }

// A coordinate generator's slot in the layout, or -1.
int slot_of(const TevLayout& layout, u32 id) noexcept {
  for (int c = 0; c < layout.coordCount; ++c) {
    if (layout.coords[c] == id) {
      return c;
    }
  }
  return -1;
}

// A coordinate slot's coordinates in the fragment program (a projective set's divided).
std::string fragment_uv(const TevLayout& layout, int coord) {
  return projective(g_gxState.tcgs[layout.coords[coord]]) ? fmt::format("(vUv{0}.xy / vUv{0}.z)", coord)
                                                          : fmt::format("vUv{}", coord);
}

// An indirect stage's coordinate scale, GX_ITS_1 to GX_ITS_256: 1 / 2^n.
std::string ind_scale(GXIndTexScale scale) {
  return fmt::format("{:.8f}", 1.f / static_cast<float>(1u << std::min<u32>(scale, GX_ITS_256)));
}

// A TEV coordinate's component (texels) wrapped as GX's indirect unit wraps it: modulo 256 to 16,
// or zero (GX_ITW_0), with fmod as Aurora's shaders use WGSL's %.
std::string ind_wrap(GXIndTexWrap wrap, std::string_view value) {
  static constexpr int kSizes[] = {0, 256, 128, 64, 32, 16};
  if (wrap == GX_ITW_OFF) {
    return std::string(value);
  }
  if (wrap >= GX_ITW_0) {
    return "0.0";
  }
  return fmt::format("fmod({}, {}.0)", value, kSizes[wrap]);
}

// The raster colour of a stage on GX_ALPHA_BUMP(N), as Aurora's alpha_bump_sel has it: its indirect
// stage's S, T or U (0-255), the format's low bits masked off (0xF8, 0xE0, 0xF0, 0xF8: kept in
// steps of 8, 32, 16, 8), as 0-1; GX_ALPHA_BUMPN's stretched by 255/248.
std::string bump_alpha(const TevStage& stage) {
  const int ind = indirect_stage(stage);
  if (ind < 0 || stage.indTexAlphaSel == GX_ITBA_OFF || stage.indTexAlphaSel > GX_ITBA_U) {
    return "0.0";
  }
  static constexpr int kSteps[] = {8, 32, 16, 8};
  const int step = kSteps[std::min<u32>(stage.indTexFormat, GX_ITF_3)];
  std::string alpha = fmt::format("(floor(ind{}.{} / {}.0) * {}.0 / 255.0)", ind,
                                  "xyz"[stage.indTexAlphaSel - GX_ITBA_S], step, step);
  return stage.channelId == GX_ALPHA_BUMPN ? fmt::format("({} * (255.0 / 248.0))", alpha) : alpha;
}

// A stage's TEV coordinate (GX's indirect unit, as Aurora's shaders make it): the indirect stage's
// texel, the format's bits and bias, through the matrix to an offset in texels; the stage's own
// coordinate in texels (as it is when nothing offsets or adds to it), wrapped; their sum, or that
// added to the previous stage's. Returns the coordinates the stage samples at ("": its own).
std::string tev_coord_code(const TevLayout& layout, u32 i, std::string& body) {
  const TevStage& stage = g_gxState.tevStages[i];
  const int coord = layout.stageCoord[i];
  const int ind = indirect_stage(stage);
  const bool simple = stage.indTexMtxId == GX_ITM_OFF && !stage.indTexAddPrev;
  std::string offset;
  if (stage.indTexMtxId != GX_ITM_OFF && ind >= 0) {
    static constexpr const char* kShifts[] = {"", " / 8.0", " / 16.0", " / 32.0"};
    const u32 format = std::min<u32>(stage.indTexFormat, GX_ITF_3);
    body += format == GX_ITF_8 ? fmt::format("    float3 ic = ind{};\n", ind)
                               : fmt::format("    float3 ic = floor(ind{}{});\n", ind, kShifts[format]);
    if (const u32 sel = stage.indTexBiasSel; sel != GX_ITB_NONE) {
      body += fmt::format("    ic += float3({}, {}, {}) * {};\n", (sel & 1) != 0 ? "1.0" : "0.0",
                          (sel & 2) != 0 ? "1.0" : "0.0", (sel & 4) != 0 ? "1.0" : "0.0",
                          format == GX_ITF_8 ? "-128.0" : "1.0");
    }
    const u32 mtx = stage.indTexMtxId;
    if (mtx >= GX_ITM_0 && mtx <= GX_ITM_2) {
      // The matrix's two rows: (m0.x, m0.y, m1.x, m1.y) and (m2.x, m2.y, 2^scaleExp, 0).
      const int row = kConstIndMtx + 2 * static_cast<int>(mtx - GX_ITM_0);
      offset = fmt::format("float2(dot(float3(uConst[{0}].xz, uConst[{1}].x), ic), "
                           "dot(float3(uConst[{0}].yw, uConst[{1}].y), ic)) * uConst[{1}].z",
                           row, row + 1);
    } else if (coord >= 0 && ((mtx >= GX_ITM_S0 && mtx <= GX_ITM_S2) || (mtx >= GX_ITM_T0 && mtx <= GX_ITM_T2))) {
      // A dynamic matrix: the stage's coordinate in texels times S or T, scaled.
      const bool dynamicS = mtx <= GX_ITM_S2;
      const int row = kConstIndMtx + 2 * static_cast<int>(mtx - (dynamicS ? GX_ITM_S0 : GX_ITM_T0)) + 1;
      offset = fmt::format("{} * uConst[{}].xy * ic.{} * uConst[{}].z / 256.0", fragment_uv(layout, coord),
                           kConstTexCoordScale + coord, dynamicS ? "x" : "y", row);
    }
  }
  std::string base;
  if (coord >= 0) {
    base = simple ? fragment_uv(layout, coord)
                  : fmt::format("{} * uConst[{}].xy", fragment_uv(layout, coord), kConstTexCoordScale + coord);
    if (stage.indTexWrapS != GX_ITW_OFF || stage.indTexWrapT != GX_ITW_OFF) {
      body += fmt::format("    float2 st = {};\n", base);
      base = fmt::format("float2({}, {})", ind_wrap(stage.indTexWrapS, "st.x"), ind_wrap(stage.indTexWrapT, "st.y"));
    }
  }
  const std::string value = !base.empty() && !offset.empty() ? fmt::format("{} + ({})", base, offset)
                            : !base.empty()                  ? base
                                                             : offset;
  if (value.empty()) {
    return {};
  }
  body += fmt::format("    tevCoord {}= {};\n", stage.indTexAddPrev ? "+" : "", value);
  if (layout.stageMap[i] < 0) {
    return {};
  }
  return simple ? "tevCoord" : fmt::format("(tevCoord / uConst[{}].xy)", kConstTexSize + layout.stageMap[i]);
}

// Whether a program's colour maths are half (with_precision): not where a stage compares (GX's
// packed 16- and 24-bit compares need more than half's 11 bits), nor in an indirect program with fog
// of five stages or more: the Vita's compiler (PC oracle) made those longer in half, 18 of the
// user's programs (66 instructions to 69 on average, where the rest came out 8% shorter), their
// float coordinates' and registers' conversions outweighing what half saved.
bool half_precision(const TevLayout& layout) noexcept {
  const GXState& s = g_gxState;
  const u32 stages = std::min<u32>(s.numTevStages, MaxTevStages);
  if (layout.indirect && s.fog.type != GX_FOG_NONE && stages >= 5) {
    return false;
  }
  for (u32 i = 0; i < stages; ++i) {
    const TevStage& stage = s.tevStages[i];
    for (const TevOp* op : {&stage.colorOp, &stage.alphaOp}) {
      if (op->op != GX_TEV_ADD && op->op != GX_TEV_SUB) {
        return false;
      }
    }
  }
  return true;
}

// The fragment program's body: the stages, then the alpha compare (and, with `constantAlpha`,
// GXSetDstAlpha's constant as the alpha returned: tev_program). Its colour values' types are
// with_precision's tokens.
std::string fragment_body(const TevLayout& layout, bool constantAlpha) {
  const GXState& s = g_gxState;
  std::string body;
  const u32 stages = std::min<u32>(s.numTevStages, MaxTevStages);
  u32 lastOut = 0;
  // A register starts at its value from GX only where something reads it (its constant is then
  // declared); one only written starts at zero.
  bool registerRead[4] = {};
  // A register's colour is within [0, 1]: the last stage writing it clamped it, or its sum is so
  // (the fog then takes it as it is). GX's register values are not.
  bool colorClamped[4] = {};
  if (layout.indirect) {
    // Each indirect stage read, sampled once as Aurora's shaders do: its coordinates in texels (the
    // SU scale), scaled by the stage's scale, back to the texture's [0, 1]; the texel's a, b and g
    // (S, T and U) as 0-255. Then the TEV coordinate the stages make, kept for add-previous.
    for (u32 ind = 0; ind < MaxIndStages; ++ind) {
      const int coord = layout.indCoord[ind];
      const int map = layout.indMap[ind];
      if (coord < 0) {
        continue;
      }
      body += fmt::format("  float3 ind{} = 255.0 * tex2D(uTex{}, {} * uConst[{}].xy * float2({}, {}) / uConst[{}].xy).abg;\n",
                          ind, map, fragment_uv(layout, coord), kConstTexCoordScale + coord,
                          ind_scale(s.indStages[ind].scaleS), ind_scale(s.indStages[ind].scaleT), kConstTexSize + map);
    }
    body += "  float2 tevCoord = float2(0.0);\n";
  }
  for (u32 i = 0; i < stages; ++i) {
    const TevStage& stage = s.tevStages[i];
    for (const GXTevColorArg arg : {stage.colorPass.a, stage.colorPass.b, stage.colorPass.c, stage.colorPass.d}) {
      if (const int reg = color_register(arg); reg >= 0) {
        registerRead[reg] = true;
      }
    }
    for (const GXTevAlphaArg arg : {stage.alphaPass.a, stage.alphaPass.b, stage.alphaPass.c, stage.alphaPass.d}) {
      if (const int reg = alpha_register(arg); reg >= 0) {
        registerRead[reg] = true;
      }
    }
    body += fmt::format("  {{ // stage {}\n", i);
    const std::string uv = layout.indirect && tev_coord(stage) ? tev_coord_code(layout, i, body) : std::string();
    if (layout.stageMap[i] >= 0 && !uv.empty()) {
      body += fmt::format("    $C4 tex = tex2D(uTex{}, {}).{};\n", layout.stageMap[i], uv,
                          swizzle(s.tevSwapTable[stage.tevSwapTex]));
    } else if (layout.stageMap[i] >= 0) {
      const int coord = layout.stageCoord[i];
      const bool proj = projective(s.tcgs[layout.coords[coord]]);
      body += fmt::format("    $C4 tex = {}(uTex{}, vUv{}).{};\n", proj ? "tex2Dproj" : "tex2D",
                          layout.stageMap[i], coord, swizzle(s.tevSwapTable[stage.tevSwapTex]));
    } else if (reads_texture(stage)) {
      body += "    $C4 tex = $C4(0.0);\n";
    }
    if (reads_raster(stage) && bump_channel(stage)) {
      body += fmt::format("    $C4 ras = $C4({});\n", bump_alpha(stage));
    } else if (reads_raster(stage)) {
      int channel = -1;
      switch (stage.channelId) {
      case GX_COLOR0:
      case GX_ALPHA0:
      case GX_COLOR0A0:
        channel = 0;
        break;
      case GX_COLOR1:
      case GX_ALPHA1:
      case GX_COLOR1A1:
        channel = 1;
        break;
      default:
        break;
      }
      if (channel < 0) {
        body += "    $C4 ras = $C4(0.0);\n";
      } else {
        body += fmt::format("    $C4 ras = ({}).{};\n", raster(channel), swizzle(s.tevSwapTable[stage.tevSwapRas]));
      }
    }
    if (reads_konst(stage)) {
      body += fmt::format("    $C4 konst = $C4({}, {});\n", konst_color(stage.kcSel), konst_alpha(stage.kaSel));
    }
    const auto& cp = stage.colorPass;
    const auto& ap = stage.alphaPass;
    // GX takes a, b and c as 8 bits, clamped here, but for an input within [0, 1] already (0.46.0
    // tests 46-47: the particles' program, 14 instructions of 27 were those clamps' and the
    // conversions they make the compiler keep; some 17% of the world's programs').
    const auto clampColor = [](GXTevColorArg arg) {
      return color_in_range(arg) ? color_arg(arg) : fmt::format("saturate({})", color_arg(arg));
    };
    const auto clampAlpha = [](GXTevAlphaArg arg) {
      return alpha_in_range(arg) ? alpha_arg(arg) : fmt::format("saturate({})", alpha_arg(arg));
    };
    body += fmt::format("    $C3 cA = {};\n    $C3 cB = {};\n    $C3 cC = {};\n"
                        "    $C3 cD = {};\n",
                        clampColor(cp.a), clampColor(cp.b), clampColor(cp.c), color_arg(cp.d));
    body += fmt::format("    $C aA = {};\n    $C aB = {};\n    $C aC = {};\n"
                        "    $C aD = {};\n",
                        clampAlpha(ap.a), clampAlpha(ap.b), clampAlpha(ap.c), alpha_arg(ap.d));
    // A sum with no d, bias or scale is the lerp of a, b and c, each within [0, 1] (clamped, or
    // such an input): within [0, 1] itself, no clamp needed.
    const auto in_range_sum = [](const TevOp& op, bool zeroD) {
      return zeroD && op.op == GX_TEV_ADD && op.bias == GX_TB_ZERO && op.scale == GX_CS_SCALE_1;
    };
    const bool colorInRange = in_range_sum(stage.colorOp, cp.d == GX_CC_ZERO);
    const bool alphaInRange = in_range_sum(stage.alphaOp, ap.d == GX_CA_ZERO);
    body += fmt::format("    $C3 color = {};\n",
                        combine(stage.colorOp, "$C3", "cA", "cB", "cC", "cD", false, colorInRange));
    body += fmt::format("    $C alpha = {};\n",
                        combine(stage.alphaOp, "$C", "aA", "aB", "aC", "aD", true, alphaInRange));
    const u32 colorOut = stage.colorOp.outReg & 3;
    const u32 alphaOut = stage.alphaOp.outReg & 3;
    colorClamped[colorOut] = (stage.colorOp.op == GX_TEV_ADD || stage.colorOp.op == GX_TEV_SUB) &&
                             (stage.colorOp.clamp || colorInRange);
    body += fmt::format("    R{}.rgb = color;\n    R{}.a = alpha;\n  }}\n", colorOut, alphaOut);
    lastOut = colorOut;
  }
  const AlphaCompare& compare = s.alphaCompare;
  if (compare.comp0 != GX_ALWAYS || compare.comp1 != GX_ALWAYS) {
    body += fmt::format("  float a8 = floor(saturate($FR{}.a) * 255.0 + 0.5);\n", lastOut);
    const std::string pass0 = alpha_compare(compare.comp0, "uConst[12].x");
    const std::string pass1 = alpha_compare(compare.comp1, "uConst[12].y");
    std::string pass;
    switch (compare.op) {
    case GX_AOP_OR:
      pass = fmt::format("({} || {})", pass0, pass1);
      break;
    case GX_AOP_XOR:
      pass = fmt::format("({} != {})", pass0, pass1);
      break;
    case GX_AOP_XNOR:
      pass = fmt::format("({} == {})", pass0, pass1);
      break;
    default:
      pass = fmt::format("({} && {})", pass0, pass1);
      break;
    }
    body += fmt::format("  if (!{}) {{\n    discard;\n  }}\n", pass);
  }
  if (const GXFogType fogType = s.fog.type; fogType != GX_FOG_NONE) {
    // GX's fog, as Aurora's shaders have it (shader.cpp): from the depth the EFB keeps (the
    // viewport's depth range is in the projection, so GL's window depth is GX's), perspective
    // A / (B - z) or orthographic A * z, less C, clamped, through the type's curve; the colour,
    // clamped as GX's pixel engine takes it, mixed toward the fog's. GX's range adjustment is not
    // applied (the game leaves it off). Since 0.46.0 test 46 the vertex program's two rows make
    // A / (B - z) (or A * z) a quotient of values linear in the position, each exact where
    // interpolated (tev_vertex_rows): one division here, where the window depth took two (the
    // particles' program: 20 instructions to 12).
    body += fmt::format("  float fogF = saturate(vFog.x / vFog.y - uConst[{}].z);\n", kConstFogParams);
    switch (fogType & 0x07) {
    case GX_FOG_PERSP_EXP:
      body += "  float fog = 1.0 - exp2(-8.0 * fogF);\n";
      break;
    case GX_FOG_PERSP_EXP2:
      body += "  float fog = 1.0 - exp2(-8.0 * fogF * fogF);\n";
      break;
    case GX_FOG_PERSP_REVEXP:
      body += "  float fog = exp2(-8.0 * (1.0 - fogF));\n";
      break;
    case GX_FOG_PERSP_REVEXP2:
      body += "  fogF = 1.0 - fogF;\n  float fog = exp2(-8.0 * fogF * fogF);\n";
      break;
    default:
      body += "  float fog = fogF;\n";
      break;
    }
    // The colour unclamped where it is within [0, 1] already, and the fog's factor as its curve
    // leaves it (each curve's is within [0, 1] for fogF's [0, 1]).
    const std::string fogged =
        colorClamped[lastOut] ? fmt::format("R{}.rgb", lastOut) : fmt::format("saturate(R{}.rgb)", lastOut);
    body += fmt::format("  R{0}.rgb = lerp({2}, $K3uConst[{1}].rgb, $K1fog);\n", lastOut, kConstFogColor, fogged);
  }
  if (constantAlpha) {
    // GXSetDstAlpha's constant for the EFB's alpha, where the blending reads no source alpha
    // (vita_draw.cpp, dst_alpha_mode); the alpha test above took TEV's.
    body += fmt::format("  return $C4(R{}.rgb, $K1uConst[{}].z);\n", lastOut, kConstAlphaRef);
  } else {
    body += fmt::format("  return R{};\n", lastOut);
  }
  // The result's register is read at the end (its alpha may be from before the last stage).
  registerRead[lastOut] = true;
  std::string registers;
  for (int reg = 0; reg < 4; ++reg) {
    registers += registerRead[reg] ? fmt::format("  $C4 R{} = $K4uConst[{}];\n", reg, kConstReg + reg)
                                   : fmt::format("  $C4 R{} = $C4(0.0);\n", reg);
  }
  return registers + body;
}

// Renumbers a fragment source's uConst[slot] to the constants it reads, packed in slot order,
// and declares only those: the fewer a program has, the less a draw uploads.
std::string pack_constants(const std::string& source, TevProgram& program) {
  static constexpr std::string_view kTag = "uConst[";
  std::array<int, vita_gl::kProgramConstants> packed;
  packed.fill(-1);
  for (size_t pos = source.find(kTag); pos != std::string::npos; pos = source.find(kTag, pos)) {
    pos += kTag.size();
    const int slot = std::atoi(source.c_str() + pos);
    if (slot >= 0 && slot < vita_gl::kProgramConstants) {
      packed[slot] = 0;
    }
  }
  program.constantCount = 0;
  for (int slot = 0; slot < vita_gl::kProgramConstants; ++slot) {
    if (packed[slot] == 0) {
      packed[slot] = program.constantCount;
      program.constantSlots[program.constantCount++] = static_cast<u8>(slot);
    }
  }
  std::string out;
  out.reserve(source.size());
  size_t last = 0;
  for (size_t pos = source.find(kTag); pos != std::string::npos; pos = source.find(kTag, last)) {
    pos += kTag.size();
    const size_t end = source.find(']', pos);
    out.append(source, last, pos - last);
    out += std::to_string(packed[std::atoi(source.c_str() + pos)]);
    last = end;
  }
  out.append(source, last, std::string::npos);
  return out;
}

// The vertex program's sum of channel part `chan`'s `count` lights (rows from `row`, five a
// light: position, direction, colour, angle and distance attenuation) into `target`, as GX lights
// a vertex and Aurora's shaders do (shader.cpp, lighting_func): `mv` is the view-space position,
// `n` the view-space normal. GX's lights are given in view space.
std::string lighting_code(int chan, int count, int row, const std::string& target) {
  const ColorChannelConfig& cfg = g_gxState.colorChannelConfig[chan];
  const char* sw = chan >= GX_ALPHA0 ? "a" : "rgb";
  std::string code;
  for (int l = 0; l < count; ++l) {
    const int r = row + 5 * l;
    code += fmt::format("  {{ // light {}\n"
                        "    float3 ldir = uVert[{}].xyz - mv;\n"
                        "    float dist2 = dot(ldir, ldir);\n"
                        "    float dist = sqrt(dist2);\n"
                        "    ldir = ldir / dist;\n",
                        l, r);
    switch (cfg.attnFn) {
    case GX_AF_SPOT:
      code += fmt::format("    float cosine = max(0.0, dot(ldir, uVert[{0}].xyz));\n"
                          "    float attn = max(0.0, dot(uVert[{1}].xyz, float3(1.0, cosine, cosine * cosine)) /\n"
                          "                          dot(uVert[{2}].xyz, float3(1.0, dist, dist2)));\n",
                          r + 1, r + 3, r + 4);
      break;
    case GX_AF_SPEC:
      code += fmt::format("    float attn = dot(n, ldir) >= 0.0 ? max(0.0, dot(n, uVert[{0}].xyz)) : 0.0;\n"
                          "    float cosAttn = dot(uVert[{1}].xyz, float3(1.0, attn, attn * attn));\n"
                          "    float distAttn = max(0.0, dot({2}, float3(1.0, attn, attn * attn)));\n"
                          "    attn = max(0.0, cosAttn / distAttn);\n",
                          r + 1, r + 3,
                          cfg.diffFn != GX_DF_NONE ? fmt::format("normalize(uVert[{}].xyz)", r + 4)
                                                   : fmt::format("uVert[{}].xyz", r + 4));
      break;
    default:
      code += "    float attn = 1.0;\n";
      break;
    }
    switch (cfg.diffFn) {
    case GX_DF_SIGN:
      code += "    float diff = dot(ldir, n);\n";
      break;
    case GX_DF_CLAMP:
      code += "    float diff = max(0.0, dot(ldir, n));\n";
      break;
    default:
      code += "    float diff = 1.0;\n";
      break;
    }
    code += fmt::format("    {} += attn * diff * uVert[{}].{};\n  }}\n", target, r + 2, sw);
  }
  return code;
}

// A coordinate generator's source as the vertex program has it, (x, y, z, 1) as GX takes it.
std::string texgen_input(const TcgConfig& tcg, int c) {
  if (tcg.src == GX_TG_POS) {
    return "float4(aPos, 1.0)";
  }
  if (tcg.src == GX_TG_NRM) {
    return "float4(aNrm, 1.0)";
  }
  return fmt::format("float4(aUv{}, 1.0, 1.0)", c);
}

// The vertex program's emboss coordinate in slot `c` (emboss_texgen), as GX makes one and Aurora's
// shaders do (shader.cpp): its source's coordinates plus its light's direction (from the view-space
// position `mv`; the light's position in row `lightRow`) along the vertex's tangent and binormal,
// both through the normal matrix (rows from `nrmRow`) and not normalised: the lava scales its normal
// matrix by its bump scale for this. A vertex here has its normal alone, so the binormal and the
// tangent are made from it as the fluids make theirs (CFluidPlaneRender's GX_NRM_NBT vertices: the
// normal (x, y, z), then (x, z, -y) and (z, y, -x)), the only ones GX_TG_BUMP draws in this game.
std::string emboss_code(const TevLayout& layout, int c, int lightRow, int nrmRow) {
  const TcgConfig& tcg = g_gxState.tcgs[layout.coords[c]];
  const int source = slot_of(layout, tcg.embossSrc);
  const std::string from = projective(g_gxState.tcgs[tcg.embossSrc]) ? fmt::format("(tc{0}.xy / tc{0}.z)", source)
                                                                       : fmt::format("tc{}.xy", source);
  return fmt::format("  {{ // coordinate {0}: coordinate {1}'s, embossed by light {2}\n"
                     "    float3 ldir = normalize(uVert[{3}].xyz - mv);\n"
                     "    float4 bn = float4(aNrm.x, aNrm.z, -aNrm.y, 0.0);\n"
                     "    float4 tn = float4(aNrm.z, aNrm.y, -aNrm.x, 0.0);\n"
                     "    float3 b = float3(dot(uVert[{4}], bn), dot(uVert[{5}], bn), dot(uVert[{6}], bn));\n"
                     "    float3 t = float3(dot(uVert[{4}], tn), dot(uVert[{5}], tn), dot(uVert[{6}], tn));\n"
                     "    vUv{0} = {7} + float2(dot(ldir, t), dot(ldir, b));\n"
                     "  }}\n",
                     c, source, static_cast<int>(tcg.type - GX_TG_BUMP0), lightRow, nrmRow, nrmRow + 1, nrmRow + 2,
                     from);
}

// The program for the current GX state with `layout`: its sources, `info` (all but its Program) and
// the key naming it (its binary on the card too). Made by tev_program, and by the warm-up for the
// material records of the sessions before (tev_warm_up_step), which make none returning
// GXSetDstAlpha's constant (`constantAlpha`: the card keeps those once compiled).
void generate(const TevLayout& layout, TevProgram& info, std::string& vertexSource, std::string& fragmentSource,
              u64& key, bool constantAlpha = false);

// The warm-up (docs/VITA_PHASE2.md). Each material state a program is made for is saved on the card
// (vita_gl::save_material) as the generator reads it; the next session makes those programs again
// with its own generator and compiles any the card lacks in the background from its start
// (tev_warm_up_step): after the generator changed (fog, the light counts), at the title screen
// rather than at each material's first draw. What no stage reads is cleared (the generators and
// descriptor entries no stage names, the indirect stages past the count, unlit parts' light masks,
// the alpha references and a generator's matrix, which are a draw's constants), so materials alike
// save alike.
struct MaterialRecord {
  u32 format = 0;
  u8 numTevStages = 0;
  u8 numIndStages = 0;
  // Test 46's lean bit (its records have it 1); since test 47 every program is made so, and the
  // byte is read by nothing.
  u8 _p1 = 0;
  u8 _p2 = 0;
  GXFogType fogType = GX_FOG_NONE;
  AlphaCompare alphaCompare{};
  std::array<TevSwap, MaxTevSwap> tevSwapTable{};
  std::array<ColorChannelConfig, MaxColorChannels> colorChannelConfig{};
  std::array<u32, MaxColorChannels> lightMasks{};
  std::array<IndStage, MaxIndStages> indStages{};
  std::array<TcgConfig, MaxTexCoord> tcgs{};
  std::array<GXAttrType, GX_VA_TEX7 - GX_VA_TEX0 + 1> texDesc{};
  // Last: a record holds its first numTevStages alone.
  std::array<TevStage, MaxTevStages> tevStages{};
};
static_assert(std::has_unique_object_representations_v<MaterialRecord>);
constexpr size_t kRecordHead = offsetof(MaterialRecord, tevStages);
// Records of another build's layout are skipped, and left out where the list is written again.
constexpr u32 kRecordFormat = 1u << 24 | static_cast<u32>(sizeof(MaterialRecord));

// The current GX state as a record, and its length (its stages past the count left off).
MaterialRecord capture_material(size_t& length) noexcept {
  const GXState& s = g_gxState;
  MaterialRecord r;
  r.format = kRecordFormat;
  r.numTevStages = static_cast<u8>(std::min<u32>(s.numTevStages, MaxTevStages));
  r.numIndStages = static_cast<u8>(std::min<u32>(s.numIndStages, MaxIndStages));
  r.fogType = s.fog.type;
  r.alphaCompare = s.alphaCompare;
  r.alphaCompare.ref0 = 0;
  r.alphaCompare.ref1 = 0;
  r.tevSwapTable = s.tevSwapTable;
  r.colorChannelConfig = s.colorChannelConfig;
  for (u32 part = 0; part < MaxColorChannels; ++part) {
    r.lightMasks[part] = s.colorChannelConfig[part].lightingEnabled
                             ? static_cast<u32>(s.colorChannelState[part].lightMask.to_ulong())
                             : 0;
  }
  u32 usedCoords = 0;
  for (u32 i = 0; i < r.numTevStages; ++i) {
    r.tevStages[i] = s.tevStages[i];
    usedCoords |= s.tevStages[i].texCoordId < MaxTexCoord ? 1u << s.tevStages[i].texCoordId : 0;
  }
  for (u32 i = 0; i < r.numIndStages; ++i) {
    r.indStages[i] = s.indStages[i];
    usedCoords |= s.indStages[i].texCoordId < MaxTexCoord ? 1u << s.indStages[i].texCoordId : 0;
  }
  // An emboss coordinate's source too (one a stage reads itself or not).
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    if ((usedCoords & (1u << i)) != 0 && emboss_texgen(s.tcgs[i]) && s.tcgs[i].embossSrc < MaxTexCoord) {
      usedCoords |= 1u << s.tcgs[i].embossSrc;
    }
  }
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    if ((usedCoords & (1u << i)) == 0) {
      continue;
    }
    r.tcgs[i] = s.tcgs[i];
    r.tcgs[i].mtx = GX_IDENTITY;
    const GXTexGenSrc src = s.tcgs[i].src;
    if (src >= GX_TG_TEX0 && src <= GX_TG_TEX7) {
      r.texDesc[src - GX_TG_TEX0] = s.vtxDesc[GX_VA_TEX0 + (src - GX_TG_TEX0)];
    }
  }
  length = kRecordHead + r.numTevStages * sizeof(TevStage);
  return r;
}

// Swaps a record with the GX state it stands for: in while its program is made, back after.
void swap_material(MaterialRecord& r) noexcept {
  GXState& s = g_gxState;
  std::swap(s.numTevStages, r.numTevStages);
  std::swap(s.numIndStages, r.numIndStages);
  std::swap(s.fog.type, r.fogType);
  std::swap(s.alphaCompare, r.alphaCompare);
  std::swap(s.tevSwapTable, r.tevSwapTable);
  std::swap(s.colorChannelConfig, r.colorChannelConfig);
  for (u32 part = 0; part < MaxColorChannels; ++part) {
    const auto mask = static_cast<u32>(s.colorChannelState[part].lightMask.to_ulong());
    s.colorChannelState[part].lightMask = GX::LightMask{r.lightMasks[part]};
    r.lightMasks[part] = mask;
  }
  std::swap(s.indStages, r.indStages);
  std::swap(s.tcgs, r.tcgs);
  for (size_t n = 0; n < r.texDesc.size(); ++n) {
    std::swap(s.vtxDesc[GX_VA_TEX0 + n], r.texDesc[n]);
  }
  std::swap(s.tevStages, r.tevStages);
}

// A card's list of records: a 32-bit length and the record, again and again, each session's new ones
// added at its end. 0.46.0 test 144: a record is known by what it holds, not by where the one before
// it ended. A Vita that stops while it adds some (a crash, the power, the game closed) leaves one cut
// short, with the next session's behind it. Read from one length to the next, as before, the list
// ended there: the user's gave the same 1,797 records at every start from test 97 on, while each
// session saved the rest again behind them (5 MB by test 142). And the cut one, with the next one's
// first bytes for its last, could have the generator read far outside its tables (94 of 1,500 lists
// cut at a random byte, on the PC): on a Vita most likely a crash at every start.
u32 word_at(const u8* bytes) noexcept {
  u32 value = 0;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

// The length of the record whose length word is at `at`, 0 where no whole record is.
u32 record_at(const std::vector<u8>& list, size_t at) noexcept {
  const size_t left = list.size() - at;
  if (left < sizeof(u32) + kRecordHead) {
    return 0;
  }
  const u8* record = list.data() + at + sizeof(u32);
  const u32 stages = record[offsetof(MaterialRecord, numTevStages)];
  const u32 length = kRecordHead + stages * sizeof(TevStage);
  if (word_at(list.data() + at) != length || word_at(record + offsetof(MaterialRecord, format)) != kRecordFormat ||
      stages > MaxTevStages || record[offsetof(MaterialRecord, numIndStages)] > MaxIndStages ||
      left - sizeof(u32) < length) {
    return 0;
  }
  // GX's enumerators and flags are small. Another record's length and format among them are not, at
  // whatever byte it begins; where only its length is, that is in the last stage's flags.
  for (u32 offset = offsetof(MaterialRecord, fogType); offset < length; offset += sizeof(u32)) {
    if (word_at(record + offset) > 0xFFFF) {
      return 0;
    }
  }
  static_assert(offsetof(TevStage, indTexUseOrigLOD) == sizeof(TevStage) - sizeof(u32));
  for (const u8* stage = record + kRecordHead; stage < record + length; stage += sizeof(TevStage)) {
    if (word_at(stage + offsetof(TevStage, indTexUseOrigLOD)) > 0x0101 ||
        word_at(stage + offsetof(TevStage, tevSwapRas)) >= MaxTevSwap ||
        word_at(stage + offsetof(TevStage, tevSwapTex)) >= MaxTevSwap) {
      return 0;
    }
  }
  return length;
}

// found(where it is past its length word, its length) for each whole record of `list`, in order (it
// may move that one toward the list's start). Returns the bytes that are part of none.
template <typename Found>
size_t each_record(const std::vector<u8>& list, Found&& found) noexcept {
  size_t lost = 0;
  for (size_t at = 0; at < list.size();) {
    if (const u32 length = record_at(list, at); length != 0) {
      found(at + sizeof(u32), length);
      at += sizeof(u32) + length;
    } else {
      ++lost;
      ++at;
    }
  }
  return lost;
}

// The warm-up's progress (FIFO thread): the card's list (vita_gl::take_saved_materials), held till
// the last of its records is made again; where each is in it, and their hashes with those saved
// since, so a record is saved once; the next to make; and for the log the counts and how long
// making them all took from the first step.
struct WarmUp {
  bool indexed = false;
  std::shared_ptr<const std::vector<u8>> list;
  std::vector<std::pair<u32, u32>> records;
  std::unordered_set<u64> saved;
  size_t count = 0;    // the list's records, each once
  size_t repeated = 0; // and what was left out of it
  size_t lostBytes = 0;
  size_t next = 0;
  std::chrono::steady_clock::time_point started{};
  double seconds = -1.0; // all made again in, once they are
  u32 skipped = 0; // another build's, or one no program draws
  u32 known = 0;   // the card had its program, or it was being compiled
  u32 sent = 0;    // compiled ahead of its first draw
  u32 added = 0;   // saved this session
};
WarmUp sWarmUp;

void index_records() noexcept {
  if (sWarmUp.indexed) {
    return;
  }
  sWarmUp.indexed = true;
  std::vector<u8> list = vita_gl::take_saved_materials();
  const size_t size = list.size();
  size_t kept = 0; // so far each whole record once, at the list's start
  sWarmUp.lostBytes = each_record(list, [&list, &kept](size_t at, u32 length) {
    if (!sWarmUp.saved.insert(XXH3_64bits(list.data() + at, length)).second) {
      ++sWarmUp.repeated;
      return;
    }
    std::memmove(list.data() + kept, list.data() + at - sizeof(u32), sizeof(u32) + length);
    sWarmUp.records.emplace_back(static_cast<u32>(kept + sizeof(u32)), length);
    kept += sizeof(u32) + length;
  });
  list.resize(kept);
  sWarmUp.count = sWarmUp.records.size();
  sWarmUp.list = std::make_shared<const std::vector<u8>>(std::move(list));
  if (kept != size) {
    vita_gl::rewrite_materials(sWarmUp.list);
  }
}

// The current material state saved for the warm-up of the sessions after, once.
void save_material() noexcept {
  index_records();
  size_t length = 0;
  const MaterialRecord record = capture_material(length);
  if (!sWarmUp.saved.insert(XXH3_64bits(&record, length)).second) {
    return;
  }
  ++sWarmUp.added;
  vita_gl::save_material(&record, length);
}
} // namespace

bool tev_enabled() noexcept {
  static const bool enabled = [] {
    const char* value = std::getenv("MP_VITA_TEV");
    return value == nullptr || std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

TevLayout tev_layout() noexcept {
  const GXState& s = g_gxState;
  TevLayout layout;
  layout.stageCoord.fill(-1);
  layout.stageMap.fill(-1);
  layout.indCoord.fill(-1);
  layout.indMap.fill(-1);
  // A coordinate generator's slot (taken at its first use), or -1 where a program cannot make its
  // coordinates (colours, binormals, another generator as the source but an emboss one's: not
  // yet) or the slots are full.
  const auto plain_slot = [&s, &layout](u32 id) -> int {
    if (id >= MaxTexCoord) {
      return -1;
    }
    for (int c = 0; c < layout.coordCount; ++c) {
      if (layout.coords[c] == id) {
        return c;
      }
    }
    const TcgConfig& tcg = s.tcgs[id];
    const bool fromTex = tcg.src >= GX_TG_TEX0 && tcg.src <= GX_TG_TEX7;
    if ((tcg.type != GX_TG_MTX2x4 && tcg.type != GX_TG_MTX3x4) ||
        (!fromTex && tcg.src != GX_TG_POS && tcg.src != GX_TG_NRM) ||
        (fromTex && s.vtxDesc[GX_VA_TEX0 + (tcg.src - GX_TG_TEX0)] == GX_NONE) ||
        (has_post(tcg) && (tcg.postMtx - GX_PTTEXMTX0) / 3 >= MaxPTTexMtx) || layout.coordCount == kProgramCoords) {
      return -1;
    }
    const int slot = layout.coordCount++;
    layout.coords[slot] = static_cast<GXTexCoordID>(id);
    if (!fromTex || slot < kTexCoords) {
      return slot;
    }
    // A set from a vertex attribute needs one of the mesh's sets: it takes the first of those slots
    // made from the position or the normal, which moves to the new slot.
    for (int c = 0; c < kTexCoords; ++c) {
      const TcgConfig& other = s.tcgs[layout.coords[c]];
      if (!emboss_texgen(other) && (other.src == GX_TG_POS || other.src == GX_TG_NRM)) {
        std::swap(layout.coords[c], layout.coords[slot]);
        for (s8& coord : layout.stageCoord) {
          coord = coord == c ? static_cast<s8>(slot) : coord;
        }
        for (s8& coord : layout.indCoord) {
          coord = coord == c ? static_cast<s8>(slot) : coord;
        }
        return c;
      }
    }
    --layout.coordCount;
    return -1;
  };
  // An emboss coordinate (emboss_texgen) takes its source's slot first: one made from the position,
  // the normal or a vertex attribute, not another emboss one. The program makes it after them all.
  const auto coord_slot = [&s, &layout, &plain_slot](u32 id) -> int {
    if (id >= MaxTexCoord || !emboss_texgen(s.tcgs[id])) {
      return plain_slot(id);
    }
    for (int c = 0; c < layout.coordCount; ++c) {
      if (layout.coords[c] == id) {
        return c;
      }
    }
    const u32 source = s.tcgs[id].embossSrc;
    if (source >= MaxTexCoord || emboss_texgen(s.tcgs[source]) || plain_slot(source) < 0 ||
        layout.coordCount == kProgramCoords) {
      return -1;
    }
    const int slot = layout.coordCount++;
    layout.coords[slot] = static_cast<GXTexCoordID>(id);
    return slot;
  };
  const auto map_slot = [&layout](u32 id) -> int {
    if (id >= MaxTextures) {
      return -1;
    }
    for (int m = 0; m < layout.samplerCount; ++m) {
      if (layout.maps[m] == id) {
        return m;
      }
    }
    if (layout.samplerCount == kSamplers) {
      return -1;
    }
    layout.maps[layout.samplerCount] = static_cast<GXTexMapID>(id);
    return layout.samplerCount++;
  };
  const u32 stages = std::min<u32>(s.numTevStages, MaxTevStages);
  for (u32 i = 0; i < stages; ++i) {
    layout.indirect = layout.indirect || indirect_stage(s.tevStages[i]) >= 0;
  }
  for (u32 i = 0; i < stages; ++i) {
    const TevStage& stage = s.tevStages[i];
    // The indirect stage it reads, sampled once for every stage reading it (fragment_body).
    if (const int ind = indirect_stage(stage); ind >= 0 && layout.indCoord[ind] < 0) {
      const int coord = coord_slot(s.indStages[ind].texCoordId);
      const int map = map_slot(s.indStages[ind].texMapId);
      if (coord < 0 || map < 0) {
        return layout;
      }
      layout.indCoord[ind] = static_cast<s8>(coord);
      layout.indMap[ind] = static_cast<s8>(map);
    }
    // Its own coordinate: sampled with, or made into a TEV coordinate (offset, or carried to a later
    // stage that adds to it).
    const bool baseCoord = stage.texCoordId < MaxTexCoord && stage.texMapId < MaxTextures;
    const bool sampled = reads_texture(stage) && baseCoord;
    if (sampled || (layout.indirect && tev_coord(stage) && baseCoord)) {
      const int coord = coord_slot(stage.texCoordId);
      if (coord < 0) {
        return layout;
      }
      layout.stageCoord[i] = static_cast<s8>(coord);
    }
    if (sampled) {
      const int map = map_slot(stage.texMapId);
      if (map < 0) {
        return layout;
      }
      layout.stageMap[i] = static_cast<s8>(map);
    }
  }
  layout.supported = true;
  return layout;
}

const TevProgram* tev_program(const TevLayout& layout, bool constantAlpha, u64* family) noexcept {
  const GXState& s = g_gxState;
  // What the source is made from, hashed: generating it is the costly part, and most materials
  // share a program with another.
  const u32 stages = std::min<u32>(s.numTevStages, MaxTevStages);
  const AlphaCompare& compare = s.alphaCompare;
  // A coordinate set by its generator's type, source (a texture coordinate, the position or the
  // normal), normalisation and whether it has a post-transform matrix; the lights each channel
  // part sums (program_lights); the fog's type; whether it returns GXSetDstAlpha's constant.
  constexpr int kCoordKeys = 4;
  constexpr int kLightKeys = kCoordKeys + kProgramCoords;
  constexpr int kFogKey = kLightKeys + 4;
  constexpr int kAlphaKey = kFogKey + 1;
  u32 fixed[kAlphaKey + 1] = {stages, static_cast<u32>(compare.comp0), static_cast<u32>(compare.comp1),
                              static_cast<u32>(compare.op)};
  fixed[kAlphaKey] = constantAlpha ? 1 : 0;
  for (int c = 0; c < layout.coordCount; ++c) {
    const TcgConfig& tcg = s.tcgs[layout.coords[c]];
    const u32 source = tcg.src == GX_TG_POS ? 1 : tcg.src == GX_TG_NRM ? 2 : 0;
    // An emboss coordinate by its source's slot too.
    const u32 embossed = emboss_texgen(tcg) ? static_cast<u32>(slot_of(layout, tcg.embossSrc) + 1) : 0;
    fixed[kCoordKeys + c] = (static_cast<u32>(tcg.type) + 1) | source << 8 | (tcg.normalize ? 1u : 0u) << 12 |
                            (has_post(tcg) ? 1u : 0u) << 13 | embossed << 16;
  }
  for (int part = 0; part < 4; ++part) {
    fixed[kLightKeys + part] = static_cast<u32>(program_lights(light_count(part)));
  }
  fixed[kFogKey] = static_cast<u32>(s.fog.type);
  // The key of `fixed` and the rest of the state.
  const auto state_key = [&](const u32 (&words)[kAlphaKey + 1]) {
    u64 key = XXH3_64bits(words, sizeof(words));
    key = XXH3_64bits_withSeed(s.tevStages.data(), stages * sizeof(TevStage), key);
    key = XXH3_64bits_withSeed(s.tevSwapTable.data(), sizeof(s.tevSwapTable), key);
    key = XXH3_64bits_withSeed(s.colorChannelConfig.data(), sizeof(s.colorChannelConfig), key);
    // The layout field by field (its padding is not set). The slots each stage samples are the
    // program's; which coordinate generator and texture fill them is not.
    key = XXH3_64bits_withSeed(layout.stageCoord.data(), sizeof(layout.stageCoord), key);
    key = XXH3_64bits_withSeed(layout.stageMap.data(), sizeof(layout.stageMap), key);
    const int counts[2] = {layout.coordCount, layout.samplerCount};
    key = XXH3_64bits_withSeed(counts, sizeof(counts), key);
    // The indirect stages read: their slots and scales (the stages' indirect setup is in theirs).
    key = XXH3_64bits_withSeed(layout.indCoord.data(), sizeof(layout.indCoord), key);
    key = XXH3_64bits_withSeed(layout.indMap.data(), sizeof(layout.indMap), key);
    u32 indScales[MaxIndStages] = {};
    for (u32 ind = 0; ind < MaxIndStages; ++ind) {
      if (layout.indCoord[ind] >= 0) {
        indScales[ind] = static_cast<u32>(s.indStages[ind].scaleS) | static_cast<u32>(s.indStages[ind].scaleT) << 8;
      }
    }
    return XXH3_64bits_withSeed(indScales, sizeof(indScales), key);
  };
  const u64 stateKey = state_key(fixed);
  if (const auto it = sProgramsByState.find(stateKey); it != sProgramsByState.end()) {
    if (family != nullptr) {
      *family = it->second.family;
    }
    return it->second.program;
  }
  // Its family: the same state summing no lights (tev_stand_in).
  u32 unlit[kAlphaKey + 1];
  std::memcpy(unlit, fixed, sizeof(fixed));
  for (int part = 0; part < 4; ++part) {
    unlit[kLightKeys + part] = 0;
  }
  const u64 familyKey = state_key(unlit);
  // A material state new to the session: saved for the next sessions' warm-up (which makes the
  // programs without the constant alpha: generate).
  if (!constantAlpha) {
    save_material();
  }
  TevProgram info;
  std::string vertexSource;
  std::string fragmentSource;
  u64 key = 0;
  generate(layout, info, vertexSource, fragmentSource, key, constantAlpha);
  TevProgram& program = sPrograms[key];
  if (!program.program) {
    // The first indirect programs' sources, for the log (they compile on the Vita alone).
    static int sIndirectLogged = 0;
    if (info.indirect && sIndirectLogged < 2) {
      ++sIndirectLogged;
      Log.info("an indirect program ({} textures, {} coordinate sets):\n-- vertex --\n{}-- fragment --\n{}",
               layout.samplerCount, layout.coordCount, vertexSource, fragmentSource);
    }
    info.program = vita_gl::make_program(std::move(vertexSource), std::move(fragmentSource), key);
    program = std::move(info);
  }
  std::vector<const TevProgram*>& members = sFamilies[familyKey];
  if (std::find(members.begin(), members.end(), &program) == members.end()) {
    members.push_back(&program);
  }
  sProgramsByState.emplace(stateKey, StateProgram{&program, familyKey});
  if (family != nullptr) {
    *family = familyKey;
  }
  return &program;
}

// 0.46.0 test 37. A material's light counts change from draw to draw: a beam's shot or an
// explosion lights the walls it passes (one light more, the next program: program_lights), a
// pirate walks under the room's lights. Each count is a program of its own, and the first draw
// with one waited for it, loaded from the card (some 120 ms each in the Phazon Mines, up to 300) or
// compiled (seconds), drawn fixed-function meanwhile: the walls flat at each shot, the user's
// "flickering" in the Phazon Mines (test 36's log: up to 4,135 draws a report fixed-function while
// waiting). Such a draw takes a linked program of its family instead: one summing at least its
// lights if there is one (the rest dark: the same picture), else the one leaving out the fewest
// (the mask's last ones, for the frames till its own is linked).
const TevProgram* tev_stand_in(u64 family, const TevProgram& program) noexcept {
  const auto it = sFamilies.find(family);
  if (it == sFamilies.end() || it->second.size() < 2) {
    return nullptr;
  }
  int lights[4];
  for (int part = 0; part < 4; ++part) {
    lights[part] = program.lightCounts[part] != 0 ? light_count(part) : 0;
  }
  const TevProgram* best = nullptr;
  int bestMissing = 0;
  int bestDark = 0;
  for (const TevProgram* member : it->second) {
    if (member == &program || !vita_gl::program_ready(member->program.get())) {
      continue;
    }
    int missing = 0;
    int dark = 0;
    for (int part = 0; part < 4; ++part) {
      const int sums = member->lightCounts[part];
      missing += std::max(0, lights[part] - sums);
      dark += std::max(0, sums - lights[part]);
    }
    if (best == nullptr || missing < bestMissing || (missing == bestMissing && dark < bestDark)) {
      best = member;
      bestMissing = missing;
      bestDark = dark;
    }
  }
  return best;
}

namespace {
void generate(const TevLayout& layout, TevProgram& info, std::string& vertexSource, std::string& fragmentSource,
              u64& key, bool constantAlpha) {
  const GXState& s = g_gxState;
  info.indirect = layout.indirect;
  // The colour maths half where nothing compares (with_precision), the colour varyings and the
  // result too: the Vita's compiler kept them float where only the maths were half.
  const bool half = half_precision(layout);
  const char* const colorType = half ? "half" : "float";
  const std::string body = with_precision(pack_constants(fragment_body(layout, constantAlpha), info), half);
  const bool raw = body.find("vRaw") != std::string::npos;
  // The channels whose lights the raster colours take (raster), and so the lights summed.
  bool litChannel[2] = {body.find("vLit0") != std::string::npos, body.find("vLit1") != std::string::npos};
  bool lit = false;
  for (int n = 0; n < 2; ++n) {
    for (const int part : {GX_COLOR0 + n, GX_ALPHA0 + n}) {
      info.lightCounts[part] = static_cast<u8>(litChannel[n] ? program_lights(light_count(part)) : 0);
      lit = lit || info.lightCounts[part] != 0;
    }
  }
  bool normals = lit;
  bool emboss = false;
  for (int c = 0; c < layout.coordCount; ++c) {
    const TcgConfig& tcg = s.tcgs[layout.coords[c]];
    normals = normals || tcg.src == GX_TG_NRM;
    emboss = emboss || emboss_texgen(tcg);
  }
  // An emboss coordinate's tangent and binormal are made from the normal (emboss_code), through the
  // normal matrix, and its light's direction from the view-space position.
  normals = normals || emboss;
  info.matrices = lit || emboss;

  // uVert (vita_gl::kProgramVertexConstants, tev_vertex_rows): the projection times the position
  // matrix; the coordinate sets' matrix rows (and post-transform rows); for lighting the position
  // and normal matrices and the lights.
  std::string fragmentParams;
  std::string vertexParams = "float3 aPos";
  std::string vertexOuts = "float4 out vPos : POSITION";
  std::string vertexBody = "  float4 p = float4(aPos, 1.0);\n"
                           "  vPos = float4(dot(uVert[0], p), dot(uVert[1], p), dot(uVert[2], p), dot(uVert[3], p));\n";
  int row = 4;
  const auto add = [](std::string& list, const std::string& item) {
    list += list.empty() ? item : ", " + item;
  };
  if (raw) {
    add(vertexParams, "float4 aRaw");
    add(vertexOuts, "float4 out vRaw : COLOR");
    vertexBody += "  vRaw = aRaw;\n";
    add(fragmentParams, fmt::format("{}4 vRaw : COLOR", colorType));
  }
  if (normals) {
    add(vertexParams, "float3 aNrm");
  }
  info.rawInput = raw;
  info.normalInput = normals;
  int lightRows[kProgramCoords] = {};
  for (int c = 0; c < layout.coordCount; ++c) {
    // As GX generates a coordinate: the source times the matrix (z 1 after a 2x4 one), normalised
    // when asked, then the post-transform matrix (Aurora's shader.cpp does the same).
    const TcgConfig& tcg = s.tcgs[layout.coords[c]];
    const char* type = coord_type(tcg);
    if (emboss_texgen(tcg)) {
      // Made after every other coordinate and the matrices (emboss_code); its row is its light's
      // position.
      add(vertexOuts, fmt::format("{} out vUv{} : TEXCOORD{}", type, c, c));
      add(fragmentParams, fmt::format("{} vUv{} : TEXCOORD{}", type, c, c));
      lightRows[c] = row++;
      continue;
    }
    if (tcg.src >= GX_TG_TEX0 && tcg.src <= GX_TG_TEX7) {
      add(vertexParams, fmt::format("float2 aUv{}", c));
      info.uvInputs = static_cast<u8>(info.uvInputs | (1u << c));
    }
    add(vertexOuts, fmt::format("{} out vUv{} : TEXCOORD{}", type, c, c));
    vertexBody += fmt::format("  float4 t{} = {};\n", c, texgen_input(tcg, c));
    if (tcg.type == GX_TG_MTX3x4) {
      vertexBody += fmt::format("  float3 tc{0} = float3(dot(uVert[{1}], t{0}), dot(uVert[{2}], t{0}), dot(uVert[{3}], t{0}));\n",
                                c, row, row + 1, row + 2);
      row += 3;
    } else {
      vertexBody += fmt::format("  float3 tc{0} = float3(dot(uVert[{1}], t{0}), dot(uVert[{2}], t{0}), 1.0);\n", c,
                                row, row + 1);
      row += 2;
    }
    if (tcg.normalize) {
      vertexBody += fmt::format("  tc{0} = normalize(tc{0});\n", c);
    }
    if (has_post(tcg)) {
      info.post[c] = true;
      vertexBody += fmt::format("  tc{0} = float3(dot(uVert[{1}], float4(tc{0}, 1.0)), dot(uVert[{2}], float4(tc{0}, 1.0)),\n"
                                "               dot(uVert[{3}], float4(tc{0}, 1.0)));\n",
                                c, row, row + 1, row + 2);
      row += 3;
    }
    vertexBody += fmt::format("  vUv{0} = tc{0}{1};\n", c, projective(tcg) ? "" : ".xy");
    add(fragmentParams, fmt::format("{} vUv{} : TEXCOORD{}", type, c, c));
  }
  if (info.matrices) {
    // The view-space position and normal (a zero normal stays zero), then the emboss coordinates and
    // each lit channel's lights.
    vertexBody += fmt::format("  float3 mv = float3(dot(uVert[{0}], p), dot(uVert[{1}], p), dot(uVert[{2}], p));\n"
                              "  float4 nn = float4(aNrm, 0.0);\n"
                              "  float3 n = float3(dot(uVert[{3}], nn), dot(uVert[{4}], nn), dot(uVert[{5}], nn));\n"
                              "  n = dot(n, n) > 1e-10 ? normalize(n) : n;\n",
                              row, row + 1, row + 2, row + 3, row + 4, row + 5);
    for (int c = 0; c < layout.coordCount; ++c) {
      if (emboss_texgen(s.tcgs[layout.coords[c]])) {
        vertexBody += emboss_code(layout, c, lightRows[c], row + 3);
      }
    }
    row += 6;
    // The lit channels' sums go in the TEXCOORD varyings past the coordinate slots': 5 and 6 with
    // four slots or fewer, where they were, so the programs made before keep their sources.
    const int litVarying = std::max(kTexCoords, layout.coordCount) + 1;
    for (int n = 0; n < 2; ++n) {
      if (!litChannel[n]) {
        continue;
      }
      add(vertexOuts, fmt::format("float4 out vLit{0} : TEXCOORD{1}", n, litVarying + n));
      add(fragmentParams, fmt::format("{2}4 vLit{0} : TEXCOORD{1}", n, litVarying + n, colorType));
      vertexBody += fmt::format("  vLit{} = float4(0.0);\n", n);
      for (const int part : {GX_COLOR0 + n, GX_ALPHA0 + n}) {
        const int count = info.lightCounts[part];
        vertexBody += lighting_code(part, count, row, fmt::format("vLit{}.{}", n, part >= GX_ALPHA0 ? "a" : "rgb"));
        row += 5 * count;
      }
    }
  }
  if (body.find("vFog") != std::string::npos) {
    // The fog's depth fraction's numerator and denominator, from two rows after the rest
    // (tev_vertex_rows), in the TEXCOORD varying the lit sums leave free past the coordinate slots'
    // (4 with four slots or fewer).
    const int fogVarying = std::max(kTexCoords, layout.coordCount);
    add(vertexOuts, fmt::format("float2 out vFog : TEXCOORD{}", fogVarying));
    vertexBody += fmt::format("  vFog = float2(dot(uVert[{}], p), dot(uVert[{}], p));\n", row, row + 1);
    add(fragmentParams, fmt::format("float2 vFog : TEXCOORD{}", fogVarying));
    info.fogRows = true;
    row += 2;
  }
  info.vertexCount = row;
  for (int m = 0; m < layout.samplerCount; ++m) {
    add(fragmentParams, fmt::format("uniform sampler2D uTex{0} : TEXUNIT{0}", m));
  }
  if (info.constantCount != 0) {
    add(fragmentParams, fmt::format("uniform float4 uConst[{}]", info.constantCount));
  }
  const std::string vertexUniforms = fmt::format("uniform float4 uVert[{}]", row);
  vertexSource = fmt::format("void main({}, {}, {}) {{\n{}}}\n", vertexParams, vertexUniforms, vertexOuts, vertexBody);
  fragmentSource = fmt::format("{}4 main({}) : COLOR {{\n{}}}\n", colorType, fragmentParams, body);

  // The key also names the program's binary on the memory card (vita_gl.cpp); the seed changes
  // when what a source compiles to could (the compiler's options, the attribute layout).
  constexpr u64 kBinaryVersion = vita_gl::kProgramBinaryVersion;
  key = XXH3_64bits_withSeed(vertexSource.data(), vertexSource.size(), kBinaryVersion);
  key = XXH3_64bits_withSeed(fragmentSource.data(), fragmentSource.size(), key);
}
} // namespace

void tev_constants(const TevProgram& program, const u8* coordIds, const u8* mapIds,
                   float out[vita_gl::kProgramConstants][4]) noexcept {
  const GXState& s = g_gxState;
  for (int i = 0; i < program.constantCount; ++i) {
    const int slot = program.constantSlots[i];
    float* value = out[i];
    if (slot < kConstReg) {
      std::memcpy(value, &s.kcolors[slot - kConstKonst], sizeof(float[4]));
    } else if (slot < kConstMat0) {
      std::memcpy(value, &s.colorRegs[slot - kConstReg], sizeof(float[4]));
    } else if (slot < kConstAlphaRef) {
      const int n = (slot - kConstMat0) / 2;
      const bool ambient = ((slot - kConstMat0) & 1) != 0;
      const ColorChannelState& color = s.colorChannelState[GX_COLOR0 + n];
      const ColorChannelState& alpha = s.colorChannelState[GX_ALPHA0 + n];
      const auto& rgb = ambient ? color.ambColor : color.matColor;
      value[0] = rgb[0];
      value[1] = rgb[1];
      value[2] = rgb[2];
      value[3] = (ambient ? alpha.ambColor : alpha.matColor)[3];
    } else if (slot == kConstAlphaRef) {
      // The alpha compare's references (0 to 255), and GXSetDstAlpha's constant (0 to 1) for a
      // program returning it.
      value[0] = static_cast<float>(s.alphaCompare.ref0 & 0xFF);
      value[1] = static_cast<float>(s.alphaCompare.ref1 & 0xFF);
      value[2] = s.dstAlpha != UINT32_MAX ? static_cast<float>(s.dstAlpha & 0xFF) / 255.f : 0.f;
      value[3] = 0.f;
    } else if (slot < kConstTexSize) {
      // GX's SU scale holds the size less one (Aurora's texcoord_scale adds it back).
      const TexCoordScale& scale = s.texCoordScales[coordIds[slot - kConstTexCoordScale]];
      value[0] = static_cast<float>(scale.scaleS) + 1.f;
      value[1] = static_cast<float>(scale.scaleT) + 1.f;
      value[2] = 0.f;
      value[3] = 0.f;
    } else if (slot < kConstIndMtx) {
      const GXTexObj_& texture = s.loadedTextures[mapIds[slot - kConstTexSize]];
      value[0] = static_cast<float>(texture.width());
      value[1] = static_cast<float>(texture.height());
      value[2] = 0.f;
      value[3] = 0.f;
    } else if (slot < kConstFogColor) {
      const IndTexMtxInfo& matrix = s.indTexMtxs[(slot - kConstIndMtx) / 2];
      const auto& m = matrix.mtx;
      if (((slot - kConstIndMtx) & 1) == 0) {
        value[0] = m.m0.x;
        value[1] = m.m0.y;
        value[2] = m.m1.x;
        value[3] = m.m1.y;
      } else {
        value[0] = m.m2.x;
        value[1] = m.m2.y;
        value[2] = std::exp2(static_cast<float>(matrix.scaleExp));
        value[3] = 0.f;
      }
    } else if (slot == kConstFogColor) {
      std::memcpy(value, &s.fog.color, sizeof(float[4]));
    } else {
      value[0] = s.fog.a;
      value[1] = s.fog.b;
      value[2] = s.fog.c;
      value[3] = 0.f;
    }
  }
}

namespace {
int tev_light_rows(const TevProgram& program, int row, float (*out)[4]) noexcept;
} // namespace

int tev_vertex_rows(const TevProgram& program, const TcgConfig* const coords[], int coordCount,
                    float (*out)[4]) noexcept {
  static constexpr float kIdentity[12] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
  const GXState& s = g_gxState;
  int row = 4;
  for (int c = 0; c < coordCount; ++c) {
    const TcgConfig& tcg = *coords[c];
    if (emboss_texgen(tcg)) {
      // Its light's position, in view space (a directional light's far off: CGraphics::LoadLight).
      std::memcpy(out[row], &s.lights[tcg.type - GX_TG_BUMP0].pos, sizeof(float[4]));
      ++row;
      continue;
    }
    const float* rows = kIdentity;
    if (tcg.mtx != GX_IDENTITY) {
      // GX numbers the position matrices first, then the texture matrices, three rows apiece.
      const u32 index = static_cast<u32>(tcg.mtx) / 3;
      if (index < MaxPnMtx) {
        rows = reinterpret_cast<const float*>(&s.pnMtx[index].pos);
      } else if (index - MaxPnMtx < MaxTexMtx) {
        rows = reinterpret_cast<const float*>(&s.texMtxs[index - MaxPnMtx]);
      }
    }
    const int count = tcg.type == GX_TG_MTX3x4 ? 3 : 2;
    std::memcpy(out[row], rows, sizeof(float[4]) * count);
    row += count;
    if (program.post[c]) {
      const u32 post = (static_cast<u32>(tcg.postMtx) - GX_PTTEXMTX0) / 3;
      std::memcpy(out[row], post < MaxPTTexMtx ? reinterpret_cast<const float*>(&s.ptTexMtxs[post]) : kIdentity,
                  sizeof(float[12]));
      row += 3;
    }
  }
  if (program.matrices) {
    row = tev_light_rows(program, row, out);
  }
  if (program.fogRows) {
    // The fog (fragment_body, since 0.46.0 test 46): GX's depth fraction A / (B - d), orthographic A * d, of
    // the window depth d = (z / w + 1) / 2, as a quotient of two rows linear in the position, made
    // from the projected position's z and w rows (out[2], out[3]): perspective A*w over
    // (B - 1/2)*w - z/2, orthographic A*(z + w)/2 over w. Each is exact where a triangle's fragment
    // interpolates it, so their quotient there is what the window depth makes.
    const float a = s.fog.a;
    const float b = s.fog.b;
    const bool ortho = (s.fog.type & 0x08) != 0;
    for (int c = 0; c < 4; ++c) {
      const float z = out[2][c];
      const float w = out[3][c];
      out[row][c] = ortho ? 0.5f * a * (z + w) : a * w;
      out[row + 1][c] = ortho ? w : (b - 0.5f) * w - 0.5f * z;
    }
    row += 2;
  }
  return row;
}

namespace {
// The position and normal matrices and the lights' rows from `row` (tev_vertex_rows), and the row past.
int tev_light_rows(const TevProgram& program, int row, float (*out)[4]) noexcept {
  const GXState& s = g_gxState;
  const PnMtx& matrices = s.pnMtx[s.currentPnMtx];
  std::memcpy(out[row], &matrices.pos, sizeof(float[12]));
  std::memcpy(out[row + 3], &matrices.nrm, sizeof(float[12]));
  row += 6;
  // Each lit channel part's lights, in tev_program's order: its mask's, then dark ones up to the
  // program's count (program_lights rounds it up; the mask changing without the program short of
  // it too): black, far off, with both attenuations' first coefficient 1, so every function a
  // light's attenuation can use stays finite (an all-zero light divides zero by zero: NaN, which
  // black does not cancel).
  static constexpr float kDark[20] = {1e5f, 1e5f, 1e5f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f,
                                      0.f,  0.f,  1.f,  0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};
  for (int n = 0; n < 2; ++n) {
    for (const int part : {GX_COLOR0 + n, GX_ALPHA0 + n}) {
      const GX::LightMask& mask = s.colorChannelState[part].lightMask;
      int written = 0;
      for (u32 i = 0; i < GX::MaxLights && written < program.lightCounts[part]; ++i) {
        if (mask.test(i)) {
          static_assert(sizeof(Light) == sizeof(kDark));
          std::memcpy(out[row], &s.lights[i], sizeof(Light));
          row += 5;
          ++written;
        }
      }
      for (; written < program.lightCounts[part]; ++written) {
        std::memcpy(out[row], kDark, sizeof(kDark));
        row += 5;
      }
    }
  }
  return row;
}
} // namespace

size_t tev_program_count() noexcept { return sPrograms.size(); }

size_t tev_indirect_program_count() noexcept {
  size_t count = 0;
  for (const auto& [_, program] : sPrograms) {
    count += program.indirect ? 1 : 0;
  }
  return count;
}

std::vector<u8> tev_capture_material() noexcept {
  size_t length = 0;
  const MaterialRecord record = capture_material(length);
  const auto* bytes = reinterpret_cast<const u8*>(&record);
  return {bytes, bytes + length};
}

bool tev_record_program(const u8* bytes, size_t length, std::string& vertexSource, std::string& fragmentSource,
                        u64& key) noexcept {
  MaterialRecord record;
  if (length < kRecordHead || length > sizeof(record) || (length - kRecordHead) % sizeof(TevStage) != 0) {
    return false;
  }
  std::memcpy(&record, bytes, length);
  if (record.format != kRecordFormat || record.numTevStages != (length - kRecordHead) / sizeof(TevStage) ||
      record.numIndStages > MaxIndStages) {
    return false;
  }
  // The record stands in for GX's state while its program is made; the state is put back after.
  swap_material(record);
  const TevLayout layout = tev_layout();
  if (layout.supported) {
    TevProgram info;
    generate(layout, info, vertexSource, fragmentSource, key);
  }
  swap_material(record);
  return layout.supported;
}

void tev_warm_up_step() noexcept {
  if (!tev_enabled() || sWarmUp.seconds >= 0.0) {
    return;
  }
  index_records();
  // Up to 8 ms a frame, while the render worker has room for more: the card's records are all made
  // again in the first seconds (about 1,600 in 110 frames, during the logos), so every program the
  // card lacks waits at once, a batch the toast counts whole, rather than each found only after the
  // one before compiled (2 ms a frame and one waiting, before: twenty seconds, the count growing by
  // one at a time).
  constexpr auto kBudget = std::chrono::milliseconds(8);
  const auto start = std::chrono::steady_clock::now();
  if (sWarmUp.next == 0) {
    sWarmUp.started = start;
  }
  const std::vector<u8>& bytes = *sWarmUp.list;
  while (sWarmUp.next < sWarmUp.records.size() && std::chrono::steady_clock::now() - start < kBudget &&
         vita_gl::warm_up_room()) {
    const auto [at, length] = sWarmUp.records[sWarmUp.next++];
    std::string vertexSource;
    std::string fragmentSource;
    u64 key = 0;
    if (!tev_record_program(bytes.data() + at, length, vertexSource, fragmentSource, key)) {
      ++sWarmUp.skipped;
    } else if (vita_gl::program_known(key)) {
      ++sWarmUp.known;
    } else {
      ++sWarmUp.sent;
      vita_gl::warm_up(key, std::move(vertexSource), std::move(fragmentSource));
    }
  }
  if (sWarmUp.next == sWarmUp.records.size()) {
    sWarmUp.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - sWarmUp.started).count();
    // Nothing reads the list again: its memory (2 to 5 MB) goes to the game (0.46.0 test 144).
    sWarmUp.list.reset();
    decltype(sWarmUp.records)().swap(sWarmUp.records); // "= {}" would keep its memory
  }
}

void tev_log_warm_up() noexcept {
  const std::string took = sWarmUp.seconds >= 0.0 ? fmt::format(", all in {:.1f} s", sWarmUp.seconds) : "";
  const std::string leftOut = sWarmUp.repeated != 0 || sWarmUp.lostBytes != 0
                                  ? fmt::format(" ({} repeated and {} bytes of no whole one left out)",
                                                sWarmUp.repeated, sWarmUp.lostBytes)
                                  : "";
  Log.info("material records: {} on the card at the start{}, {} saved since; warm-up: {} made again{} ({} on the card "
           "already, {} sent to be compiled, {} of another build or not drawable)",
           sWarmUp.count, leftOut, sWarmUp.added, sWarmUp.next, took, sWarmUp.known, sWarmUp.sent, sWarmUp.skipped);
}
} // namespace aurora::gx::vita
