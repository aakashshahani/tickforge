// Command-line numbers for the drills: a value that doesn't parse or is out of range is an
// error with a message, not a zero that crashes something later (a batch size of 0 used to
// end in a division by zero).
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace tickforge::cli {

[[noreturn]] inline void bad(const char* flag, const char* v, const char* want) {
  std::fprintf(stderr, "%s: '%s' is not %s\n", flag, v, want);
  std::exit(2);
}

inline std::uint64_t whole(const char* flag, const char* v, std::uint64_t lo, std::uint64_t hi) {
  char* end = nullptr;
  errno = 0;
  const unsigned long long x = std::strtoull(v, &end, 10);
  if (!*v || *v == '-' || *end || errno || x < lo || x > hi) {
    char want[96];
    std::snprintf(want, sizeof want, "a whole number from %llu to %llu", (unsigned long long)lo,
                  (unsigned long long)hi);
    bad(flag, v, want);
  }
  return x;
}

inline double real(const char* flag, const char* v, double lo, double hi) {
  char* end = nullptr;
  errno = 0;
  const double x = std::strtod(v, &end);
  if (!*v || *end || errno || !(x >= lo && x <= hi)) {
    char want[96];
    std::snprintf(want, sizeof want, "a number from %g to %g", lo, hi);
    bad(flag, v, want);
  }
  return x;
}

}  // namespace tickforge::cli
