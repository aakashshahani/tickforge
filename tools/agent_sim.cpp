// Runs the bot market (agents.hpp) natively and reports two things:
//   - who made and lost money, by kind of trader
//   - the stylized facts of its price series, next to the same numbers for real 2026 data
//
//   agent_sim [--minutes 60] [--seed 1] [--real data/coinbase/*.jsonl.gz --product BTC-USD]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "tickforge/agents.hpp"
#include "tickforge/coinbase.hpp"
#include "tickforge/stylized.hpp"

using namespace tickforge;

namespace {

// samples a recorded market's mid once a second
struct Sampler : coinbase::NullHandler {
  std::string product;
  LevelBook book;
  std::vector<double> mids;
  std::int64_t next = 0;

  void on_message(std::int64_t t) {
    if (!book.has_bid() || !book.has_ask()) return;
    if (!next) next = t;
    while (t >= next) {
      mids.push_back((static_cast<double>(book.best_bid()) + static_cast<double>(book.best_ask())) / 2 / kPriceScale);
      next += 1000;
    }
  }
  void on_snapshot(std::string_view id) {
    if (id == product) book.clear();
  }
  void on_level(std::string_view id, Side s, Price p, Size n) {
    if (id == product) book.set(s, p, n);
  }
};

void row(const char* name, const stylized::Facts& f) {
  std::printf("%-22s %7zu %9.2f %10.1f %9.3f %9.3f %9.3f %9.3f %8.0f%%\n", name, f.n, f.vol_bps, f.kurtosis,
              f.acf_r1, f.acf_abs1, f.acf_abs10, f.acf_abs30, f.zero_share * 100);
}

}  // namespace

int main(int argc, char** argv) {
  agents::Config cfg;
  int minutes = 60;
  std::string product = "BTC-USD";
  std::vector<const char*> real;
  for (int i = 1; i < argc; ++i) {
    const char* k = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!std::strcmp(k, "--minutes")) minutes = std::atoi(v), ++i;
    else if (!std::strcmp(k, "--seed")) cfg.seed = std::strtoull(v, nullptr, 10), ++i;
    else if (!std::strcmp(k, "--product")) product = v, ++i;
    else if (!std::strcmp(k, "--real")) {
      for (++i; i < argc && std::strncmp(argv[i], "--", 2); ++i) real.push_back(argv[i]);
      --i;
    }
  }

  auto m = std::make_unique<agents::Market>(cfg);
  std::vector<double> mids, fairs;
  const auto t0 = std::chrono::steady_clock::now();
  for (int s = 0; s < minutes * 60; ++s) {
    m->advance(1000);
    mids.push_back(m->mid());
    fairs.push_back(m->fair());
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  double gap = 0;
  for (std::size_t i = 0; i < mids.size(); ++i) gap += std::abs(mids[i] - fairs[i]) / fairs[i] * 1e4;
  std::printf("%d simulated minutes in %.2f s (%.0fx real time): %zu trades, price %.2f -> %.2f, fair value %.2f\n",
              minutes, secs, minutes * 60 / secs, m->prints.size(), mids.front(), mids.back(), m->fair());
  std::printf("price vs fair value: %.1f bp apart on average\n\n", gap / static_cast<double>(mids.size()));

  // P&L by kind, marked at the final fair value (what the stock was really worth)
  std::map<int, std::pair<double, std::uint64_t>> by_kind;
  std::map<int, int> count;
  for (const auto& a : m->accounts) {
    if (a.kind == agents::Kind::Player) continue;
    auto& e = by_kind[static_cast<int>(a.kind)];
    e.first += a.pnl(m->fair());
    e.second += a.volume;
    ++count[static_cast<int>(a.kind)];
  }
  std::printf("%-14s %6s %14s %12s %10s\n", "trader", "count", "shares traded", "P&L $", "$/1k shares");
  for (auto& [k, e] : by_kind) {
    std::printf("%-14s %6d %14llu %12.0f %10.2f\n", agents::kind_name(static_cast<agents::Kind>(k)), count[k],
                (unsigned long long)e.second, e.first, e.second ? e.first / e.second * 1000 : 0.0);
  }

  std::printf("\none-second returns     samples   vol bp  kurtosis  acf r(1) acf|r|(1) |r|(10)   |r|(30)  no move\n");
  row("bot market", stylized::facts(mids));
  row("its fair value", stylized::facts(fairs));
  if (!real.empty()) {
    Sampler smp;
    smp.product = product;
    coinbase::Reader<Sampler> reader(smp);
    for (const char* f : real) reader.read_file(f);
    row((product + " (real)").c_str(), stylized::facts(smp.mids));
  }
  return 0;
}
