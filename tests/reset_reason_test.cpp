// A reset says why, once: one line on stderr and the same in the system
// log, naming the cache and the reason poison() was given. The system log
// is checked on Linux only, where its calls are interposed under glibc's
// names for them.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

// every message given to syslog(3), a line each
static std::string logged;

#ifdef __linux__
static void log_message(const char *format, va_list args) {
  char *message = nullptr;
  if (vasprintf(&message, format, args) >= 0) {
    logged += std::string(message) + "\n";
    free(message);
  }
}
extern "C" __attribute__((visibility("default"))) void
syslog(int /*priority*/, const char *format, ...) {
  va_list args;
  va_start(args, format);
  log_message(format, args);
  va_end(args);
}
// glibc's fortified syslog() calls this under GCC
extern "C" __attribute__((visibility("default"))) void
__syslog_chk(int /*priority*/, int /*flag*/, const char *format, ...) {
  va_list args;
  va_start(args, format);
  log_message(format, args);
  va_end(args);
}
// and this under Clang (<bits/syslog.h>)
extern "C" __attribute__((visibility("default"))) void
__vsyslog_chk(int /*priority*/, int /*flag*/, const char *format,
              va_list args) {
  log_message(format, args);
}
#endif

namespace {

void check(bool ok, const std::string &what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::abort();
  }
}

// what an open of `cache` writes to stderr, captured in the file `out`
auto open_says(const std::string &cache, const std::string &out)
    -> std::string {
  fflush(stderr);
  const int saved = dup(STDERR_FILENO);
  const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  check(saved >= 0 && fd >= 0, "capture stderr");
  dup2(fd, STDERR_FILENO);
  close(fd);
  (void)PackCas::open(cache);
  fflush(stderr);
  dup2(saved, STDERR_FILENO);
  close(saved);
  std::stringstream text;
  text << std::ifstream(out).rdbuf();
  return text.str();
}

void says_why(const std::string &dir, const std::string &why,
              const std::string &reason) {
  const std::string cache = dir + "/cache";
  {
    auto cas = PackCas::open(cache);
    (void)cas->put("lost to the reset");
    cas->sync();
    check(cas->poison(why) == 0, "no mark");
  }
  logged.clear();
  const std::string line =
      "nix-tarmac: resetting the cache " + cache + ": " + reason + "\n";
  const std::string said = open_says(cache, dir + "/stderr");
  check(said == line, "stderr said: " + said);
#ifdef __linux__
  check(logged == line, "the system log got: " + logged);
#endif
  check(!PackCas::open(cache)->has(blake3_hash("lost to the reset")),
        "the marked cache was not reset");
  logged.clear();
  check(open_says(cache, dir + "/stderr").empty() && logged.empty(),
        "an open after the reset said something");
}

} // namespace

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-reset-reason-test");
  alarm(60);
  says_why(dir, "pack truncated",
           "the cache is marked for a reset: pack truncated");
  says_why(dir, "", "the cache is marked for a reset");
  printf("reset reason ok\n");
  return 0;
}
