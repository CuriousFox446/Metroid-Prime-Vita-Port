// The printf family the port links against, with C99 length modifiers rewritten for
// the Vita's newlib (see vita_printf_format.h). Linked with --wrap for each function
// (CMakeLists.txt), so every caller in the program, the game's own reports included,
// comes through here; formats without those modifiers go to newlib unchanged.
//
// Whatever prints to the log's streams (stdout and stderr) is also caught here, fwrite, fputs
// and the like included (the compiler turns some printf calls into those), and handed to the
// log whole: the streams have no lock (PortLogFile::QueueText). vita_log_text_test.cpp checks it.

#include "vita_printf_format.h"

#include "port_log_file.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(__vita__) // the host test builds this file too
static_assert(sizeof(std::ptrdiff_t) == sizeof(int), "dropping t assumes ptrdiff_t is as wide as int");
static_assert(sizeof(std::intmax_t) == sizeof(long long), "j -> ll assumes intmax_t is long long");
#endif

namespace {
// The format to hand newlib: the original, or the rewritten copy in `storage`.
const char* Fixed(const char* format, std::string& storage) {
  return VitaPrintf::RewriteC99Format(format, storage) ? storage.c_str() : format;
}
} // namespace

extern "C" {
int __real_vfprintf(FILE* stream, const char* format, va_list args);
int __real_vsnprintf(char* buffer, size_t size, const char* format, va_list args);
int __real_vsprintf(char* buffer, const char* format, va_list args);
size_t __real_fwrite(const void* data, size_t size, size_t count, FILE* stream);
int __real_fputs(const char* text, FILE* stream);
int __real_fputc(int c, FILE* stream);
}

namespace {
// A printf to the log: made here first, then handed over in one piece. Apart from the wrapper, so
// that only these calls need the room on the stack.
__attribute__((noinline)) int LogFormatted(const char* format, va_list args) {
  char line[1024];
  va_list again;
  va_copy(again, args);
  const int size = __real_vsnprintf(line, sizeof(line), format, args);
  if (size > 0 && static_cast<size_t>(size) < sizeof(line)) {
    PortLogFile::QueueText(line, static_cast<size_t>(size));
  } else if (size > 0) {
    std::string whole(static_cast<size_t>(size) + 1, '\0');
    __real_vsnprintf(whole.data(), whole.size(), format, again);
    PortLogFile::QueueText(whole.data(), static_cast<size_t>(size));
  }
  va_end(again);
  return size;
}
} // namespace

extern "C" {
__attribute__((used)) int __wrap_vfprintf(FILE* stream, const char* format, va_list args) {
  std::string storage;
  if (PortLogFile::TakesStream(stream)) {
    return LogFormatted(Fixed(format, storage), args);
  }
  return __real_vfprintf(stream, Fixed(format, storage), args);
}

__attribute__((used)) size_t __wrap_fwrite(const void* data, size_t size, size_t count, FILE* stream) {
  if (!PortLogFile::TakesStream(stream)) {
    return __real_fwrite(data, size, count, stream);
  }
  PortLogFile::QueueText(static_cast<const char*>(data), size * count);
  return size == 0 ? 0 : count;
}

__attribute__((used)) int __wrap_fputs(const char* text, FILE* stream) {
  if (!PortLogFile::TakesStream(stream)) {
    return __real_fputs(text, stream);
  }
  PortLogFile::QueueText(text, std::strlen(text));
  return 0;
}

__attribute__((used)) int __wrap_fputc(int c, FILE* stream) {
  if (!PortLogFile::TakesStream(stream)) {
    return __real_fputc(c, stream);
  }
  const char text = static_cast<char>(c);
  PortLogFile::QueueText(&text, 1);
  return static_cast<unsigned char>(c);
}

__attribute__((used)) int __wrap_putc(int c, FILE* stream) { return __wrap_fputc(c, stream); }

__attribute__((used)) int __wrap_putchar(int c) { return __wrap_fputc(c, stdout); }

__attribute__((used)) int __wrap_vprintf(const char* format, va_list args) { return __wrap_vfprintf(stdout, format, args); }

__attribute__((used)) int __wrap_vsnprintf(char* buffer, size_t size, const char* format, va_list args) {
  std::string storage;
  return __real_vsnprintf(buffer, size, Fixed(format, storage), args);
}

__attribute__((used)) int __wrap_vsprintf(char* buffer, const char* format, va_list args) {
  std::string storage;
  return __real_vsprintf(buffer, Fixed(format, storage), args);
}

__attribute__((used)) int __wrap_fprintf(FILE* stream, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = __wrap_vfprintf(stream, format, args);
  va_end(args);
  return result;
}

__attribute__((used)) int __wrap_printf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = __wrap_vfprintf(stdout, format, args);
  va_end(args);
  return result;
}

__attribute__((used)) int __wrap_puts(const char* text) { return __wrap_fprintf(stdout, "%s\n", text); }

__attribute__((used)) int __wrap_snprintf(char* buffer, size_t size, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = __wrap_vsnprintf(buffer, size, format, args);
  va_end(args);
  return result;
}

__attribute__((used)) int __wrap_sprintf(char* buffer, const char* format, ...) {
  va_list args;
  va_start(args, format);
  const int result = __wrap_vsprintf(buffer, format, args);
  va_end(args);
  return result;
}
}
