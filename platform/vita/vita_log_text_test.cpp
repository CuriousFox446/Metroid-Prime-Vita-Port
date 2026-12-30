// Host check of what vita_printf.cpp does with text printed to the log's streams: every way of
// printing hands it over whole, other files are written as ever, and lines printed by several
// threads at once stay in one piece. From this directory, all on one line (the _FORTIFY_SOURCE
// part because glibc's checked printf functions would go round the wrappers):
//   g++ -std=c++20 -O2 -Wall -Wextra -pthread -U_FORTIFY_SOURCE -DPORT_LOG_TEXT_TEST -I../include
//     vita_printf.cpp vita_log_text_test.cpp
//     -Wl,--wrap=printf,--wrap=fprintf,--wrap=vprintf,--wrap=vfprintf,--wrap=vsnprintf,--wrap=vsprintf
//     -Wl,--wrap=fwrite,--wrap=fputs,--wrap=fputc,--wrap=putc,--wrap=puts,--wrap=putchar
//     -o vita_log_text_test && ./vita_log_text_test
// The log itself is a string here; the results are written straight to the terminal.

#include "port_log_file.h"

#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {
std::mutex g_mutex;
std::string g_log;
std::vector<size_t> g_pieces;
int g_failures = 0;

void Say(const std::string& text) {
  if (write(2, text.data(), text.size()) < 0) {
    _exit(2);
  }
}

void Expect(const char* what, const std::string& want, int result, int wantResult) {
  if (g_log != want || g_pieces.size() != (want.empty() ? 0u : 1u) || result != wantResult) {
    Say(std::string("FAIL ") + what + ": \"" + g_log.substr(0, 60) + "\" in " + std::to_string(g_pieces.size()) +
        " pieces, returned " + std::to_string(result) + ", want " + std::to_string(wantResult) + "\n");
    ++g_failures;
  }
  g_log.clear();
  g_pieces.clear();
}

// A way in for va_list, which the vprintf pair takes.
__attribute__((format(printf, 2, 3))) int ByList(std::FILE* stream, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = stream == stdout ? std::vprintf(format, args) : std::vfprintf(stream, format, args);
  va_end(args);
  return result;
}
} // namespace

namespace PortLogFile {
bool TakesStream(const std::FILE* stream) { return stream == stdout || stream == stderr; }
void QueueText(const char* data, size_t size) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (size != 0) {
    g_log.append(data, size);
    g_pieces.push_back(size);
  }
}
} // namespace PortLogFile

int main() {
  const char* volatile word = "word"; // volatile: the compiler must not work the calls out itself
  volatile int number = 7;
  Expect("printf", "a word 7\n", std::printf("a %s %d\n", word, number), 9);
  Expect("fprintf", "[word] 7", std::fprintf(stderr, "[%s] %d", word, number), 8);
  Expect("fprintf of plain text", "plain\n", std::fprintf(stderr, "plain\n") > 0, 1);
  Expect("fprintf of one string", "word", std::fprintf(stderr, "%s", word) >= 0, 1);
  Expect("fprintf of nothing", "", std::fprintf(stderr, "%s", word + 4) >= 0, 1);
  Expect("vprintf", "list 7", ByList(stdout, "list %d", number), 6);
  Expect("vfprintf", "list word", ByList(stderr, "list %s", word), 9);
  Expect("puts", "word\n", std::puts(word) >= 0, 1);
  Expect("fputs", "word", std::fputs(word, stderr) >= 0, 1);
  Expect("fputc", "x", std::fputc('x', stderr), 'x');
  Expect("putc", "\xe9", std::putc(0xe9, stderr), 0xe9);
  Expect("putchar", "z", std::putchar('z'), 'z');
  Expect("fwrite", "word", static_cast<int>(std::fwrite(word, 2, 2, stderr)), 2);
  Expect("fwrite of nothing", "", static_cast<int>(std::fwrite(word, 0, 4, stderr)), 0);
  for (const size_t size : {1022u, 1023u, 1024u, 1025u, 5000u}) { // about the buffer's size
    const std::string text(size, 'q');
    Expect("a long line", text + "\n", std::fprintf(stderr, "%s\n", text.c_str()), static_cast<int>(size) + 1);
  }

  // Another file: as ever, and nothing of it in the log.
  std::FILE* file = std::tmpfile();
  std::fprintf(file, "a %s ", word);
  std::fputs(word, file);
  std::fputc(' ', file);
  std::fwrite(word, 1, 4, file);
  std::rewind(file);
  char back[64] = {};
  const size_t size = std::fread(back, 1, sizeof(back) - 1, file);
  std::fclose(file);
  if (std::string_view(back, size) != "a word word word" || !g_log.empty()) {
    Say(std::string("FAIL another file: \"") + back + "\"\n");
    ++g_failures;
  }

  // Eight threads at once, each in its own words.
  constexpr int kThreads = 8, kLines = 20000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([t] {
      const std::string tail(static_cast<size_t>(20 + t * 190), static_cast<char>('a' + t));
      for (int i = 0; i < kLines; ++i) {
        std::fprintf(i & 1 ? stderr : stdout, "[%d] line %d %s\n", t, i, tail.c_str());
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  std::map<int, int> next;
  size_t lines = 0;
  for (size_t at = 0; at < g_log.size(); ++lines) {
    const size_t end = g_log.find('\n', at);
    const std::string line = g_log.substr(at, end - at);
    at = end == std::string::npos ? g_log.size() : end + 1;
    const int t = line.size() > 1 ? line[1] - '0' : -1;
    const std::string want = t < 0 || t >= kThreads
                                 ? std::string()
                                 : "[" + std::to_string(t) + "] line " + std::to_string(next[t]++) + " " +
                                       std::string(static_cast<size_t>(20 + t * 190), static_cast<char>('a' + t));
    if (line != want) {
      Say("FAIL a mixed line: \"" + line.substr(0, 80) + "\"\n");
      ++g_failures;
      break;
    }
  }
  if (lines != static_cast<size_t>(kThreads) * kLines) {
    Say("FAIL " + std::to_string(lines) + " lines of " + std::to_string(kThreads * kLines) + "\n");
    ++g_failures;
  }
  Say(g_failures == 0 ? "all right: " + std::to_string(lines) + " lines from " + std::to_string(kThreads) +
                            " threads, every one whole\n"
                      : std::to_string(g_failures) + " failures\n");
  return g_failures == 0 ? 0 : 1;
}
