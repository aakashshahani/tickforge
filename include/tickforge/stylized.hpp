#pragma once
// The statistical fingerprints real markets share ("stylized facts"), computed from a
// series of mid prices sampled at a fixed interval. A simulated market that looks right
// on a chart but gets these wrong is a toy:
//
//   fat tails            big moves are far more common than a bell curve allows
//                        (excess kurtosis well above 0)
//   no linear memory     today's return says almost nothing about the next one
//                        (autocorrelation of returns near 0)
//   volatility clusters  but the SIZE of moves is remembered: calm stretches and busy ones
//                        (autocorrelation of |returns| positive and slow to fade)
#include <cmath>
#include <cstddef>
#include <vector>

namespace tickforge::stylized {

struct Facts {
  std::size_t n = 0;
  double vol_bps = 0;  // standard deviation of a return, in basis points
  double kurtosis = 0;  // excess kurtosis
  double acf_r1 = 0;  // autocorrelation of returns at lag 1
  double acf_abs1 = 0, acf_abs10 = 0, acf_abs30 = 0;  // of |returns|
  double zero_share = 0;  // fraction of intervals where the mid didn't move
};

inline double acf(const std::vector<double>& x, std::size_t lag) {
  if (x.size() <= lag + 1) return 0;
  double mean = 0;
  for (double v : x) mean += v;
  mean /= static_cast<double>(x.size());
  double num = 0, den = 0;
  for (std::size_t i = 0; i < x.size(); ++i) {
    den += (x[i] - mean) * (x[i] - mean);
    if (i >= lag) num += (x[i] - mean) * (x[i - lag] - mean);
  }
  return den > 0 ? num / den : 0;
}

inline Facts facts(const std::vector<double>& mids) {
  Facts f;
  std::vector<double> r, a;
  for (std::size_t i = 1; i < mids.size(); ++i) {
    if (mids[i - 1] <= 0 || mids[i] <= 0) continue;
    const double x = std::log(mids[i] / mids[i - 1]);
    r.push_back(x);
    a.push_back(std::abs(x));
  }
  f.n = r.size();
  if (r.size() < 40) return f;
  double mean = 0;
  for (double v : r) mean += v;
  mean /= static_cast<double>(r.size());
  double m2 = 0, m4 = 0;
  std::size_t zeros = 0;
  for (double v : r) {
    const double d = v - mean;
    m2 += d * d;
    m4 += d * d * d * d;
    zeros += v == 0;
  }
  m2 /= static_cast<double>(r.size());
  m4 /= static_cast<double>(r.size());
  f.vol_bps = std::sqrt(m2) * 1e4;
  f.kurtosis = m2 > 0 ? m4 / (m2 * m2) - 3 : 0;
  f.acf_r1 = acf(r, 1);
  f.acf_abs1 = acf(a, 1);
  f.acf_abs10 = acf(a, 10);
  f.acf_abs30 = acf(a, 30);
  f.zero_share = static_cast<double>(zeros) / static_cast<double>(r.size());
  return f;
}

}  // namespace tickforge::stylized
