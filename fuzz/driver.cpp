// A stand-in for libFuzzer, for compilers that don't have it (GCC). It runs a fuzz target
// on every file in the seed directories, then on random mutations of them: bit flips,
// overwritten bytes, interesting values, inserts, deletes, splices. Unlike libFuzzer it
// doesn't steer by coverage, so it's a smoke test; CI runs the real thing with clang.
//
//   fuzz_itch_local CORPUS_DIR [iterations] [seed]
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s CORPUS_DIR [iterations] [seed]\n", argv[0]);
    return 2;
  }
  const long iterations = argc > 2 ? std::atol(argv[2]) : 100'000;
  std::mt19937_64 rng(argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 1);
  std::vector<std::vector<std::uint8_t>> corpus;
  for (const auto& e : std::filesystem::directory_iterator(argv[1])) {
    std::ifstream f(e.path(), std::ios::binary);
    corpus.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  if (corpus.empty()) corpus.emplace_back();
  for (const auto& c : corpus) LLVMFuzzerTestOneInput(c.data(), c.size());

  const std::uint8_t interesting[] = {0, 1, 0x7f, 0x80, 0xff, '0', '9', '.', '-', '"', '{', '}', ':', ','};
  for (long it = 0; it < iterations; ++it) {
    std::vector<std::uint8_t> x = corpus[rng() % corpus.size()];
    const int edits = 1 + static_cast<int>(rng() % 8);
    for (int k = 0; k < edits; ++k) {
      const std::size_t n = x.size();
      switch (rng() % 6) {
        case 0:
          if (n) x[rng() % n] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
          break;
        case 1:
          if (n) x[rng() % n] = static_cast<std::uint8_t>(rng());
          break;
        case 2:
          if (n) x[rng() % n] = interesting[rng() % sizeof interesting];
          break;
        case 3:
          x.insert(x.begin() + static_cast<long>(n ? rng() % n : 0), static_cast<std::uint8_t>(rng()));
          break;
        case 4:
          if (n) x.erase(x.begin() + static_cast<long>(rng() % n));
          break;
        default: {  // splice in a piece of another input
          const auto& y = corpus[rng() % corpus.size()];
          if (y.empty()) break;
          const std::size_t a = rng() % y.size(), len = 1 + rng() % std::min<std::size_t>(64, y.size() - a);
          x.insert(x.begin() + static_cast<long>(n ? rng() % n : 0), y.begin() + static_cast<long>(a),
                   y.begin() + static_cast<long>(a + len));
        }
      }
    }
    LLVMFuzzerTestOneInput(x.data(), x.size());
  }
  std::printf("%ld mutated inputs from %zu seeds: no crash\n", iterations, corpus.size());
  return 0;
}
