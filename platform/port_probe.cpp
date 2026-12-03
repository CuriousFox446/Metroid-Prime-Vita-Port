// The probe run (0.46.0 test 74). See port_probe.h.
//
// probe.txt holds lines of three kinds, as the Metroid Prime 2 Vita port's does (its
// game/probe_script.hpp, the user's: "We'll do the same thing we're doing for the Metroid Prime 2
// port, a probe.txt"):
//   # a comment                    (a line whose first non-blank character is #)
//   MP_NAME=value                  an environment variable for this run (MP_ and AURORA_ names only),
//                                  set before anything reads it: so the settings' MP_ overrides
//                                  (MP_GODMODE, MP_FPS_CAP...), and MP_PROBE_CONTINUE=<slot>,
//                                  MP_PROBE_WORLD=<MLVL>,<MREA> and MP_PROBE_REVEAL=<0|1> (Reveal map
//                                  held off or on for the whole run; without it, left as it is)
//   [at <n> | after <n>] <step>    a step of the route, run in file order: `at` once the main loop has
//                                  run n ticks since the game began playing (60 a second, through the
//                                  map screen and loads too), `after` n ticks after the step before it
//                                  ran (the first, after the game's first update); with neither, right
//                                  after the one before
// where a step is
//   settle [max]                   wait until the game has played (running, not in a cutscene) 120
//                                  updates in a row since the wait began, or max ticks (3600)
//   probe <label>                  begin a section of the log's [probe] summaries; it ends at the next
//                                  `probe`, at `probe end`, or at a `warp` (its load not in it)
//   quit                           end the run (the console's `quit`)
//   anything else                  a console line (port_console.cpp, `help`: warp, visor, press...), its
//                                  `;` parts each queued, as the console runs its own queue
// A route that waits while the game makes no update for 20 s (a message, a prompt) presses A once.
//
// Each section ends with the [probe] lines of its frames: their times, the game thread's parts, each
// thread's time on a CPU, the GPU's, the draws, the programs built, and what the Vita left out or drew
// otherwise (aurora_probe_totals); the route's end, with a line a section for all of them.

#include "port_probe.h"

#include "port_console.h"
#include "port_debug.h"
#include "port_log.h"
#include "port_profile.h"

#include "MetroidPrime/CGameArea.hpp"
#include "MetroidPrime/CStateManager.hpp"
#include "MetroidPrime/CWorld.hpp"
#include "MetroidPrime/Cameras/CCameraManager.hpp"

#include <aurora/gfx.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace PortProbe {
namespace {

// The file's lines.
struct Setting {
  std::string name, value;
  unsigned line = 0;
};
enum class StepKind { Console, Settle, Section, Quit };
struct Step {
  StepKind kind = StepKind::Console;
  bool absolute = false; // `at`: wait for tick `wait`; else `wait` ticks after the step before
  unsigned wait = 0;
  std::string text; // the console line, the section's label ("" ends one), settle's limit
  unsigned line = 0;
};

std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast< unsigned char >(s.front())))
    s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast< unsigned char >(s.back())))
    s.remove_suffix(1);
  return s;
}

// The first blank-separated word, and the rest after its blanks.
std::string_view TakeWord(std::string_view& s) {
  s = Trim(s);
  size_t end = 0;
  while (end < s.size() && !std::isspace(static_cast< unsigned char >(s[end])))
    ++end;
  const std::string_view word = s.substr(0, end);
  s = Trim(s.substr(end));
  return word;
}

bool ParseCount(std::string_view word, unsigned& out) {
  if (word.empty() || word.size() > 9)
    return false;
  unsigned value = 0;
  for (const char c : word) {
    if (c < '0' || c > '9')
      return false;
    value = value * 10 + unsigned(c - '0');
  }
  out = value;
  return true;
}

bool SettingName(std::string_view name) {
  if (!(name.substr(0, 3) == "MP_" && name.size() > 3) && !(name.substr(0, 7) == "AURORA_" && name.size() > 7))
    return false;
  for (const char c : name) {
    if (!(std::isupper(static_cast< unsigned char >(c)) || std::isdigit(static_cast< unsigned char >(c)) || c == '_'))
      return false;
  }
  return true;
}

void Parse(std::string_view text, std::vector< Setting >& settings, std::vector< Step >& steps,
           std::vector< std::string >& errors) {
  unsigned number = 0;
  while (!text.empty()) {
    const size_t eol = text.find('\n');
    std::string_view line = text.substr(0, eol);
    text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
    ++number;
    line = Trim(line);
    if (line.empty() || line.front() == '#')
      continue;
    const auto error = [&](const std::string& why) { errors.push_back("line " + std::to_string(number) + ": " + why); };
    // NAME=value (blanks around the = allowed): a setting, if NAME is an MP_ or AURORA_ one.
    size_t nameEnd = 0;
    while (nameEnd < line.size() && (std::isalnum(static_cast< unsigned char >(line[nameEnd])) || line[nameEnd] == '_'))
      ++nameEnd;
    const std::string_view afterName = Trim(line.substr(nameEnd));
    if (nameEnd > 0 && !afterName.empty() && afterName.front() == '=') {
      const std::string_view name = line.substr(0, nameEnd);
      if (!SettingName(name)) {
        error("'" + std::string(name) + "' isn't an MP_ or AURORA_ setting; left out");
        continue;
      }
      settings.push_back({std::string(name), std::string(Trim(afterName.substr(1))), number});
      continue;
    }
    Step step;
    step.line = number;
    std::string_view body = line;
    {
      std::string_view rest = body;
      const std::string_view first = TakeWord(rest);
      if (first == "at" || first == "after") {
        step.absolute = first == "at";
        if (!ParseCount(TakeWord(rest), step.wait)) {
          error("`" + std::string(first) + "` wants a count of ticks; left out");
          continue;
        }
        body = rest;
      }
    }
    std::string_view rest = body;
    const std::string_view word = TakeWord(rest);
    if (word.empty()) {
      error("a time and no step; left out");
      continue;
    }
    if (word == "settle") {
      step.kind = StepKind::Settle;
      step.text = std::string(rest);
      unsigned limit = 0;
      if (!step.text.empty() && !ParseCount(step.text, limit)) {
        error("`settle` takes a count of ticks; left out");
        continue;
      }
    } else if (word == "probe") {
      if (rest.empty()) {
        error("`probe` wants a label (or `end`); left out");
        continue;
      }
      step.kind = StepKind::Section;
      step.text = rest == "end" ? std::string() : std::string(rest);
    } else if (word == "quit") {
      step.kind = StepKind::Quit;
    } else {
      step.kind = StepKind::Console;
      step.text = std::string(Trim(body));
    }
    steps.push_back(std::move(step));
  }
}

// The run's state (the game thread, but for Load at start).
bool sActive = false;
int sContinueSlot = 0;
uint32_t sStartWorld = 0; // MP_PROBE_WORLD's MLVL and MREA
uint32_t sStartArea = 0;
bool sLoadLogged = false;
size_t sNext = 0;
bool sStarted = false;
bool sDone = false;
uint64_t sTicks = 0;      // the main loop's ticks since start
uint64_t sStartTick = 0;  // the tick the route started at (the game's first update)
uint64_t sAnchor = 0;     // the tick the last step ran at
bool sSettling = false;
uint64_t sSettleStart = 0;
// The game's updates: in all, this frame's, and how many in a row were played.
uint64_t sUpdates = 0;
unsigned sUpdatesThisFrame = 0;
unsigned sPlayingStreak = 0;
uint64_t sLastUpdates = 0;
uint64_t sLastUpdateNs = 0; // when the update count last moved
bool sNudged = false;
// 0.46.0 test 119: Reveal map as MP_PROBE_REVEAL holds it for the run (Frame): -1 (no setting)
// leaves it as it is, 0 holds it off, 1 on; whether the first look was logged, and the times it was
// found otherwise and switched back.
int sRevealHold = -1;
bool sRevealNoted = false;
unsigned sRevealSwitches = 0;
// Where the game is (the last update's).
uint32_t sWorld = 0;
int sArea = -1;
uint32_t sMrea = 0;

constexpr unsigned kSettleUpdates = 120;
constexpr unsigned kSettleLimit = 3600;
// 0.46.0 test 87: a section's zones and classes listed whole at its end ([szone], [sthink]), from the
// zone profiler's once-a-second reports but its first five: the rooms around streaming in after the
// warp (test 85: TravelToArea's "streaming in", some 4 ms a frame then, gone after).
constexpr uint32_t kSpanSkipWindows = 5;
constexpr uint64_t kStallNs = 20000000000ull;
constexpr uint64_t kLongFrameNs = 250000000ull;
constexpr uint32_t kMaxThreads = 24;

// A section: from its `probe <label>` to the next, `probe end` or the route's end.
struct Section {
  std::string label;
  uint64_t startNs = 0;
  uint64_t lastEndNs = 0;
  uint64_t frames = 0, presented = 0, ticks = 0;
  uint64_t input = 0, tick = 0, wait = 0, draw = 0, idle = 0, endScene = 0, rest = 0;
  uint64_t longFrames = 0, longestNs = 0;
  std::vector< uint32_t > frameUs; // each frame's time, end to end
  AuroraProbeTotals totals{};
  AuroraThreadRun runs[kMaxThreads]{};
  uint32_t runCount = 0;
  uint32_t world = 0;
  int area = -1;
  uint32_t mrea = 0;
};
bool sSectionOpen = false;
uint64_t sLastFrameEndNs = 0;

// The route's summary: a line a section.
struct Summary {
  std::string label;
  double fps = 0, medianMs = 0, mainPct = 0, fifoPct = 0, gpuMs = 0, draws = 0;
  uint64_t leftOut = 0;
};
// The containers, in one object made on first use: Load runs from the Vita's vitaSetup (constructor
// priority 101), before the default-priority static constructors, which would reset namespace-scope
// ones after it had filled them. Not a function-local static either: its guard (__cxa_guard_acquire)
// takes a pthread lock, and pthreads are not up yet then; the lock failed and std::terminate ended
// test 74 at start whenever probe.txt was on the card. A plain pointer, constant-initialized, and new.
struct State {
  std::vector< Step > steps;
  std::vector< std::string > loadLines; // what Load printed, logged again once the log is open
  Section section;
  std::vector< Summary > summaries;
};
State* sState = nullptr;
State& S() {
  if (sState == nullptr)
    sState = new State;
  return *sState;
}

void Log(const std::string& line) { PortLog::Write("[probe] %s\n", line.c_str()); }

std::string Fmt(const char* format, ...) {
  char buffer[2000]; // a log line holds 2 KiB (PortLog::Write)
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  return buffer;
}

double Percentile(std::vector< uint32_t >& values, double p) {
  if (values.empty())
    return 0.0;
  const size_t at = std::min(values.size() - 1, static_cast< size_t >(p * static_cast< double >(values.size() - 1) + 0.5));
  std::nth_element(values.begin(), values.begin() + static_cast< std::ptrdiff_t >(at), values.end());
  return static_cast< double >(values[at]) / 1000.0;
}

uint64_t RunOf(const AuroraThreadRun* runs, uint32_t count, const char* name) {
  for (uint32_t i = 0; i < count; ++i) {
    if (std::strcmp(runs[i].name, name) == 0)
      return runs[i].runUs;
  }
  return 0;
}

void BeginSection(const std::string& label, uint64_t nowNs) {
  S().section = Section{};
  S().section.label = label;
  S().section.startNs = nowNs;
  S().section.lastEndNs = nowNs;
  S().section.frameUs.reserve(4096);
  aurora_probe_totals(&S().section.totals);
  S().section.runCount = aurora_thread_runs(S().section.runs, kMaxThreads);
  S().section.world = sWorld;
  S().section.area = sArea;
  S().section.mrea = sMrea;
  sSectionOpen = true;
  Log(Fmt("section \"%s\" begins at tick %llu: world %08X area %d (MREA %08X)", label.c_str(),
          static_cast< unsigned long long >(sTicks - sStartTick), sWorld, sArea, sMrea));
  PORT_PROFILE_SPAN_BEGIN(kSpanSkipWindows);
}

void EndSection(uint64_t nowNs) {
  if (!sSectionOpen)
    return;
  sSectionOpen = false;
  Section& s = S().section;
  const char* label = s.label.c_str();
  const double seconds = std::max(static_cast< double >(s.lastEndNs - s.startNs) / 1e9, 1e-3);
  const double f = s.frames != 0 ? static_cast< double >(s.frames) : 1.0;
  const auto ms = [f](uint64_t ns) { return static_cast< double >(ns) / 1e6 / f; };
  const double median = Percentile(s.frameUs, 0.5);
  const double p90 = Percentile(s.frameUs, 0.9);
  const double p99 = Percentile(s.frameUs, 0.99);
  Log(Fmt("%s: %.1f s, %llu frames (%.1f a second), a frame's time: median %.1f ms, 90%% %.1f, 99%% %.1f, the "
          "longest %.1f; %.2f ticks a frame (%.1f a second); %llu frames of 250 ms or more",
          label, seconds, static_cast< unsigned long long >(s.frames), static_cast< double >(s.frames) / seconds, median,
          p90, p99, static_cast< double >(s.longestNs) / 1e6, static_cast< double >(s.ticks) / f,
          static_cast< double >(s.ticks) / seconds, static_cast< unsigned long long >(s.longFrames)));
  Log(Fmt("%s: the game thread a frame: input and events %.1f ms, ticks %.1f, waiting for the render worker %.1f, "
          "drawing %.1f, the loader %.1f, ending the scene %.1f, the rest %.1f (frame pacing among it)",
          label, ms(s.input), ms(s.tick), ms(s.wait), ms(s.draw), ms(s.idle), ms(s.endScene), ms(s.rest)));
  // Each thread's time on a CPU, the most first.
  AuroraThreadRun now[kMaxThreads]{};
  const uint32_t nowCount = aurora_thread_runs(now, kMaxThreads);
  std::vector< std::pair< double, std::string > > busy;
  double mainPct = 0, fifoPct = 0;
  for (uint32_t i = 0; i < nowCount; ++i) {
    const uint64_t before = RunOf(s.runs, s.runCount, now[i].name);
    const double pct = now[i].runUs > before ? 100.0 * static_cast< double >(now[i].runUs - before) / 1e6 / seconds : 0.0;
    if (std::strcmp(now[i].name, "Main thread") == 0)
      mainPct = pct;
    if (std::strcmp(now[i].name, "Aurora FIFO processor") == 0)
      fifoPct = pct;
    if (pct >= 1.0)
      busy.emplace_back(pct, now[i].name);
  }
  std::sort(busy.begin(), busy.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string threads;
  for (const auto& [pct, name] : busy)
    threads += Fmt("%s%s %.0f%%", threads.empty() ? "" : ", ", name.c_str(), pct);
  AuroraProbeTotals t{};
  aurora_probe_totals(&t);
  const AuroraProbeTotals& b = s.totals;
  const uint64_t presents = t.presents - b.presents;
  const double pf = presents != 0 ? static_cast< double >(presents) : 1.0;
  const double gpuMs = static_cast< double >(t.gpuBusyUs - b.gpuBusyUs) / 1000.0 / pf;
  const double gpuPct = 100.0 * static_cast< double >(t.gpuBusyUs - b.gpuBusyUs) / 1e6 / seconds;
  Log(Fmt("%s: on a CPU: %s; the GPU busy %.1f ms a frame (%.0f%% of the time)", label,
          threads.empty() ? "(no thread names on this platform)" : threads.c_str(), gpuMs, gpuPct));
  const uint64_t draws = t.draws - b.draws;
  const double perDraw = draws != 0 ? 100.0 / static_cast< double >(draws) : 0.0;
  uint64_t pacing[5];
  uint64_t paced = 0;
  for (size_t i = 0; i < 5; ++i) {
    pacing[i] = t.pacing[i] - b.pacing[i];
    paced += pacing[i];
  }
  const auto share = [paced](uint64_t n) { return paced != 0 ? 100.0 * static_cast< double >(n) / paced : 0.0; };
  Log(Fmt("%s: a frame %.0f draws (%.1f%% with their programs, %.1f%% with another light count's), %.1f immediate; "
          "presents vblanks apart: 1 %.0f%%, 2 %.0f%%, 3 %.0f%%, 4 %.0f%%, 5 or more %.0f%%; programs: %llu built "
          "(%llu read from the card, %llu from the pack, %.0f ms compiling), %llu failed; EFB copies %.1f a frame",
          label, static_cast< double >(draws) / pf, static_cast< double >(t.programDraws - b.programDraws) * perDraw,
          static_cast< double >(t.standIns - b.standIns) * perDraw,
          static_cast< double >(t.immediateDraws - b.immediateDraws) / pf, share(pacing[0]), share(pacing[1]),
          share(pacing[2]), share(pacing[3]), share(pacing[4]),
          static_cast< unsigned long long >(t.programsBuilt - b.programsBuilt),
          static_cast< unsigned long long >(t.programsLoaded - b.programsLoaded),
          static_cast< unsigned long long >(t.programsFromPack - b.programsFromPack), t.compileMs - b.compileMs,
          static_cast< unsigned long long >(t.programsFailed - b.programsFailed),
          static_cast< double >(t.copies - b.copies) / pf));
  // What the Vita left out or drew otherwise: the nonzero ones, in all over the section.
  std::string lost;
  const auto add = [&lost](uint64_t n, const char* what) {
    if (n != 0)
      lost += Fmt("%s%llu %s", lost.empty() ? "" : "; ", static_cast< unsigned long long >(n), what);
  };
  add(t.leftOutWaiting - b.leftOutWaiting, "draws left out while their program was on its way");
  add(t.fixedWaiting - b.fixedWaiting, "drawn fixed-function while their program was on its way");
  add(t.noTevMaterials - b.noTevMaterials, "materials no program can draw (fixed-function, without TEV)");
  add(t.indirectFixed - b.indirectFixed, "materials with an indirect texture (water, heat haze) left fixed-function");
  add(t.texturesWithoutCopy - b.texturesWithoutCopy, "draws' textures left out for want of a Vita copy");
  add(t.copyBlack - b.copyBlack, "materials given black for an EFB copy not made");
  add(t.copiesOverLimit - b.copiesOverLimit, "EFB copies past a frame's limit (not made)");
  add(t.depthCopies - b.depthCopies, "depth copies (not made: black)");
  add(t.copiesWaiting - b.copiesWaiting, "EFB copies not made while the copy program was built");
  add(t.linesNarrowed - b.linesNarrowed, "lines GX drew wider than a pixel, drawn a pixel wide");
  add(t.points - b.points, "point draws");
  add(t.immediateUndecodable - b.immediateUndecodable, "immediate draws not decodable");
  add(t.listsUndrawable - b.listsUndrawable, "display list calls not drawable");
  add(t.callsUndecodable - b.callsUndecodable, "list calls with their positions made each frame, not decodable");
  add(t.alphaRejected - b.alphaRejected, "draws whose alpha test rejects every pixel (drawn for nothing)");
  Log(std::string(label) + ": left out or drawn otherwise: " + (lost.empty() ? std::string("nothing") : lost));
  PORT_PROFILE_SPAN_END(label, [](const char* line) { PortLog::Write("%s", line); });
  Summary summary;
  summary.label = s.label;
  summary.fps = static_cast< double >(s.frames) / seconds;
  summary.medianMs = median;
  summary.mainPct = mainPct;
  summary.fifoPct = fifoPct;
  summary.gpuMs = gpuMs;
  summary.draws = static_cast< double >(draws) / pf;
  summary.leftOut = (t.leftOutWaiting - b.leftOutWaiting) + (t.fixedWaiting - b.fixedWaiting) +
                    (t.noTevMaterials - b.noTevMaterials) + (t.texturesWithoutCopy - b.texturesWithoutCopy) +
                    (t.copiesOverLimit - b.copiesOverLimit) + (t.listsUndrawable - b.listsUndrawable);
  S().summaries.push_back(std::move(summary));
  (void)nowNs;
}

void LogSummary() {
  if (S().summaries.empty())
    return;
  Log("the route's sections: FPS, a frame's median ms, the game thread's and the FIFO processor's CPU %, the GPU's "
      "ms a frame, draws a frame, draws left out or drawn otherwise in all:");
  for (const Summary& s : S().summaries) {
    Log(Fmt("  %-40s %5.1f FPS %6.1f ms  game %3.0f%%  FIFO %3.0f%%  GPU %5.1f ms  %5.0f draws  %llu", s.label.c_str(),
            s.fps, s.medianMs, s.mainPct, s.fifoPct, s.gpuMs, s.draws, static_cast< unsigned long long >(s.leftOut)));
  }
}

// The route's steps that are due at this frame (the game thread).
void Advance(uint64_t nowNs) {
  if (sDone || S().steps.empty())
    return;
  if (!sStarted) {
    if (sUpdates == 0)
      return; // nothing before the game's first update
    sStarted = true;
    sStartTick = sTicks;
    sAnchor = sTicks;
    sLastUpdates = sUpdates;
    sLastUpdateNs = nowNs;
    Log(Fmt("the route starts: %zu steps", S().steps.size()));
  }
  // A game that stopped updating (a message, a prompt): A, once, after 20 s.
  if (sUpdates != sLastUpdates) {
    sLastUpdates = sUpdates;
    sLastUpdateNs = nowNs;
    sNudged = false;
  } else if (!sNudged && nowNs - sLastUpdateNs >= kStallNs) {
    sNudged = true;
    Log(Fmt("tick %llu: the game has made no update for %.0f s (a message or a prompt?); pressing A",
            static_cast< unsigned long long >(sTicks - sStartTick), static_cast< double >(nowNs - sLastUpdateNs) / 1e9));
    PortConsoleRun("press a 10");
  }
  while (sNext < S().steps.size()) {
    const Step& step = S().steps[sNext];
    const uint64_t due = step.absolute ? sStartTick + step.wait : sAnchor + step.wait;
    if (sTicks < due)
      return;
    if (step.kind == StepKind::Settle) {
      const unsigned limit = step.text.empty() ? kSettleLimit : static_cast< unsigned >(std::strtoul(step.text.c_str(), nullptr, 10));
      if (!sSettling) {
        sSettling = true;
        sSettleStart = sTicks;
        sPlayingStreak = 0; // a streak from before the wait (before a warp queued just now) doesn't count
      }
      // And the console idle: a warp queued before the wait has finished (in its new world) first.
      const bool settled = sPlayingStreak >= kSettleUpdates && PortConsoleIdle();
      if (!settled && sTicks - sSettleStart < limit)
        return;
      if (!settled) {
        Log(Fmt("line %u: not settled after %u ticks; going on", step.line, limit));
      } else {
        Log(Fmt("tick %llu: settled (line %u) in world %08X area %d (MREA %08X)",
                static_cast< unsigned long long >(sTicks - sStartTick), step.line, sWorld, sArea, sMrea));
      }
      sSettling = false;
    } else if (step.kind == StepKind::Section) {
      EndSection(nowNs);
      if (!step.text.empty())
        BeginSection(step.text, nowNs);
    } else if (step.kind == StepKind::Quit) {
      EndSection(nowNs);
      LogSummary();
      Log(Fmt("tick %llu: quit", static_cast< unsigned long long >(sTicks - sStartTick)));
      if (!PortConsoleRun("quit"))
        Log("the console's queue is full; the quit is left out");
      sDone = true;
      sNext = S().steps.size();
      return;
    } else {
      // Each `;` part a line of its own: the console runs its queue in order.
      size_t from = 0;
      for (;;) {
        const size_t sep = step.text.find(';', from);
        const std::string part(Trim(std::string_view(step.text).substr(from, sep == std::string::npos ? std::string::npos : sep - from)));
        if (!part.empty()) {
          // A warp leaves the room: an open section ends there, so its load and the next room's
          // settling are never part of it.
          if (sSectionOpen && part.compare(0, 4, "warp") == 0)
            EndSection(nowNs);
          Log(Fmt("tick %llu: %s", static_cast< unsigned long long >(sTicks - sStartTick), part.c_str()));
          if (!PortConsoleRun(part))
            Log(Fmt("the console's queue is full; left out: %s", part.c_str()));
        }
        if (sep == std::string::npos)
          break;
        from = sep + 1;
      }
    }
    sAnchor = sTicks;
    ++sNext;
  }
  if (sNext >= S().steps.size() && !sDone) {
    EndSection(nowNs);
    LogSummary();
    Log(Fmt("the route is done at tick %llu", static_cast< unsigned long long >(sTicks - sStartTick)));
    sDone = true;
  }
}

} // namespace

void Load(const std::string& userDir) {
  std::string path = userDir;
  if (!path.empty() && path.back() != '/' && path.back() != ':')
    path += '/';
  path += "probe.txt";
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr)
    return;
  std::string text;
  char buffer[4096];
  for (;;) {
    const size_t n = std::fread(buffer, 1, sizeof(buffer), file);
    text.append(buffer, n);
    if (n < sizeof(buffer))
      break;
  }
  std::fclose(file);
  // A text editor's UTF-8 byte order mark (Notepad's) would make the first line a step.
  if (text.compare(0, 3, "\xEF\xBB\xBF") == 0)
    text.erase(0, 3);
  sActive = true;
  std::vector< Setting > settings;
  std::vector< std::string > errors;
  Parse(text, settings, S().steps, errors);
  const auto say = [](const std::string& line) {
    std::fprintf(stderr, "[probe] %s\n", line.c_str());
    S().loadLines.push_back(line);
  };
  say(Fmt("%s: a probe run, %zu settings and %zu route steps (rename or remove the file to play normally; this "
          "run saves no settings and no quick resume state)",
          path.c_str(), settings.size(), S().steps.size()));
  for (const std::string& error : errors)
    say("probe.txt " + error);
  for (const Setting& s : settings) {
#ifdef _WIN32
    _putenv_s(s.name.c_str(), s.value.c_str());
#else
    setenv(s.name.c_str(), s.value.c_str(), 1);
#endif
    say(s.name + "=" + s.value);
    if (s.name == "MP_PROBE_CONTINUE") {
      const int slot = std::atoi(s.value.c_str());
      sContinueSlot = slot >= 1 && slot <= 3 ? slot : 0;
    } else if (s.name == "MP_PROBE_WORLD") {
      // <MLVL>,<MREA> in hex.
      char* end = nullptr;
      const unsigned long world = std::strtoul(s.value.c_str(), &end, 16);
      if (end != nullptr && *end == ',') {
        const unsigned long area = std::strtoul(end + 1, nullptr, 16);
        sStartWorld = static_cast< uint32_t >(world);
        sStartArea = static_cast< uint32_t >(area);
      } else {
        say("MP_PROBE_WORLD wants <MLVL>,<MREA> in hex; left out");
      }
    } else if (s.name == "MP_PROBE_REVEAL") {
      // 0.46.0 test 119: 1 holds Reveal map on for the whole run, 0 off (Frame).
      if (s.value == "0" || s.value == "1")
        sRevealHold = s.value == "1" ? 1 : 0;
      else
        say("MP_PROBE_REVEAL wants 0 or 1; left out");
    }
  }
}

bool Active() { return sActive; }

int ContinueSlot() { return sContinueSlot; }

bool StartWorld(uint32_t& world, uint32_t& area) {
  if (sStartWorld == 0)
    return false;
  world = sStartWorld;
  area = sStartArea;
  return true;
}

void GameUpdate(const CStateManager& mgr) {
  if (!sActive)
    return;
  ++sUpdates;
  ++sUpdatesThisFrame;
  const CCameraManager* camera = mgr.GetCameraManager();
  const bool playing = mgr.GetGameState() == CStateManager::kGS_Running && mgr.GetPlayer() != nullptr &&
                       (camera == nullptr || !camera->IsInCinematicCamera());
  sPlayingStreak = playing ? sPlayingStreak + 1 : 0;
  if (const CWorld* world = mgr.GetWorld()) {
    sWorld = static_cast< uint32_t >(world->IGetWorldAssetId());
    const TAreaId area = world->IGetCurrentAreaId();
    sArea = area.Value();
    if (sArea >= 0) {
      if (const IGameArea* ga = world->IGetAreaAlways(area))
        sMrea = static_cast< uint32_t >(ga->IGetAreaAssetId());
    }
  }
}

void Frame(const FrameTimes& times) {
  if (!sActive)
    return;
  if (!sLoadLogged) {
    // The log opens after Load: what it read, again there.
    sLoadLogged = true;
    for (const std::string& line : S().loadLines)
      Log(line);
  }
  sTicks += times.ticks;
  // 0.46.0 test 119: Reveal map held as MP_PROBE_REVEAL says for the whole run. docs/probe.txt holds
  // it on, so the map screen and the minimap draw every area as a well-explored game's do; off, the
  // run's new game's map holds only the rooms it warped to and costs less than a player's (test 118
  // held it off, wrongly). Switched back whenever it is found otherwise; the first look and the first
  // 8 switches logged. Original Experience keeps Reveal map off whatever its setting, so with that on
  // it isn't held on (logged once). Without the setting the run leaves it as it is.
  if (sRevealHold >= 0) {
    const bool want = sRevealHold != 0;
    const unsigned long long tick = static_cast< unsigned long long >(sTicks - sStartTick);
    if (want && PortDebug::OriginalExperience()) {
      if (!sRevealNoted) {
        sRevealNoted = true;
        Log(Fmt("tick %llu: Original Experience is on, which keeps Reveal map off; not held on", tick));
      }
    } else {
      const bool was = PortDebug::RevealMap();
      if (was != want)
        PortDebug::SetRevealMap(want);
      if (!sRevealNoted) {
        sRevealNoted = true;
        Log(Fmt("tick %llu: Reveal map held %s for the run (MP_PROBE_REVEAL); it was %s", tick,
                want ? "on" : "off", was ? "on" : "off"));
      } else if (was != want && ++sRevealSwitches <= 8) {
        Log(Fmt("tick %llu: Reveal map was %s; switched %s for the run (%u)", tick, was ? "on" : "off",
                want ? "on" : "off", sRevealSwitches));
      }
    }
  }
  // A frame that ran ticks the game didn't update in (a load, a pause, the menus) breaks the streak.
  if (times.ticks > sUpdatesThisFrame)
    sPlayingStreak = 0;
  sUpdatesThisFrame = 0;
  if (sSectionOpen) {
    Section& s = S().section;
    ++s.frames;
    s.ticks += times.ticks;
    s.input += times.input - times.start;
    s.tick += times.tick - times.input;
    if (times.presented) {
      ++s.presented;
      s.wait += times.beginScene - times.tick;
      s.draw += times.draw - times.beginScene;
      s.idle += times.idle - times.draw;
      s.endScene += times.endScene - times.idle;
      s.rest += times.end - times.endScene;
    } else {
      s.rest += times.end - times.tick;
    }
    const uint64_t frameNs = sLastFrameEndNs != 0 && times.end > sLastFrameEndNs ? times.end - sLastFrameEndNs : 0;
    if (frameNs != 0) {
      s.frameUs.push_back(static_cast< uint32_t >(std::min< uint64_t >(frameNs / 1000, 0xFFFFFFFFu)));
      if (frameNs >= kLongFrameNs)
        ++s.longFrames;
      s.longestNs = std::max(s.longestNs, frameNs);
    }
    s.lastEndNs = times.end;
  }
  sLastFrameEndNs = times.end;
  Advance(times.end);
}

} // namespace PortProbe
