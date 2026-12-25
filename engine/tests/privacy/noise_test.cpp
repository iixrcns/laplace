#include "privacy/noise.h"

#include <gtest/gtest.h>

#include <cmath>
#include <map>

namespace ldb::privacy {
namespace {

// Tolerances are ~5 standard errors so the deterministic seeds never flake,
// yet a wrong distribution (e.g. off-by-one scale) fails decisively.

TEST(Rational, Reduces) {
  EXPECT_EQ(Rational::make(10, 4), (Rational{5, 2}));
  EXPECT_EQ(Rational::make(0, 7), (Rational{0, 1}));
}

TEST(LaplaceScale, ExactRational) {
  EXPECT_EQ(*laplace_scale(1, 500'000), (Rational{2, 1}));    // Δ=1, ε=0.5 → 2
  EXPECT_EQ(*laplace_scale(10, 300'000), (Rational{100, 3}));  // Δ=10, ε=0.3 → 100/3
  EXPECT_EQ(*laplace_scale(3, 1'000'000), (Rational{3, 1}));
  EXPECT_FALSE(laplace_scale(1, 0).has_value());
  EXPECT_FALSE(laplace_scale(0, 1).has_value());
  // Huge sensitivity with tiny ε overflows 64 bits → explicit error, never wraparound.
  EXPECT_FALSE(laplace_scale(UINT64_MAX / 2, 1).has_value());
}

TEST(Bernoulli, Frequency) {
  TestRng rng(1);
  constexpr int N = 200'000;
  int hits = 0;
  for (int i = 0; i < N; ++i) hits += bernoulli(rng, 3, 10);
  EXPECT_NEAR(hits / double(N), 0.3, 5 * std::sqrt(0.3 * 0.7 / N));
}

class BernoulliExp : public ::testing::TestWithParam<std::pair<std::uint64_t, std::uint64_t>> {};

TEST_P(BernoulliExp, MatchesExp) {
  const auto [num, den] = GetParam();
  TestRng rng(num * 1000 + den);
  constexpr int N = 200'000;
  int hits = 0;
  for (int i = 0; i < N; ++i) hits += bernoulli_exp(rng, num, den);
  const double p = std::exp(-double(num) / double(den));
  EXPECT_NEAR(hits / double(N), p, 5 * std::sqrt(p * (1 - p) / N) + 1e-9);
}

INSTANTIATE_TEST_SUITE_P(Gammas, BernoulliExp,
                         ::testing::Values(std::pair{0ull, 1ull}, std::pair{1ull, 2ull},
                                           std::pair{1ull, 1ull}, std::pair{7ull, 3ull},
                                           std::pair{5ull, 1ull}, std::pair{999ull, 1000ull}));

class DiscreteLaplace : public ::testing::TestWithParam<Rational> {};

TEST_P(DiscreteLaplace, MeanAndVariance) {
  const Rational scale = GetParam();
  TestRng rng(scale.num * 31 + scale.den);
  constexpr int N = 200'000;
  double sum = 0, sumsq = 0;
  for (int i = 0; i < N; ++i) {
    const double x = double(discrete_laplace(rng, scale));
    sum += x;
    sumsq += x * x;
  }
  const double var = dlap_variance(scale);
  const double mean = sum / N;
  const double sample_var = sumsq / N - mean * mean;
  EXPECT_NEAR(mean, 0.0, 5 * std::sqrt(var / N));
  // Var of the sample variance for DLap ≈ (kurtosis) var²/N; 6× is the Laplace excess.
  EXPECT_NEAR(sample_var / var, 1.0, 5 * std::sqrt(7.0 / N) + 0.01);
}

INSTANTIATE_TEST_SUITE_P(Scales, DiscreteLaplace,
                         ::testing::Values(Rational{1, 1}, Rational{3, 2}, Rational{1, 4},
                                           Rational{10, 1}, Rational{1000, 7}));

TEST(DiscreteLaplace, PmfChiSquared) {
  const Rational scale{2, 1};
  TestRng rng(42);
  constexpr int N = 400'000;
  constexpr int R = 10;  // buckets -R..R, plus two tails
  std::map<int, int> counts;
  for (int i = 0; i < N; ++i) {
    std::int64_t x = discrete_laplace(rng, scale);
    if (x > R) x = R + 1;
    if (x < -R) x = -R - 1;
    ++counts[int(x)];
  }
  const double q = std::exp(-1.0 / scale.to_double());
  const double norm = (1 - q) / (1 + q);
  auto pmf = [&](int x) { return norm * std::pow(q, std::abs(x)); };
  const double tail = std::pow(q, R + 1) / (1 + q);  // P(X > R)
  double chi2 = 0;
  for (int x = -R - 1; x <= R + 1; ++x) {
    const double p = (x > R || x < -R) ? tail : pmf(x);
    const double e = p * N;
    const double d = counts[x] - e;
    chi2 += d * d / e;
  }
  // 23 buckets → 22 dof; 99.9% quantile ≈ 48.3.
  EXPECT_LT(chi2, 48.3);
}

TEST(DiscreteLaplace, ConfidenceIntervalCoverage) {
  const Rational scale{25, 1};
  const std::uint64_t hw = dlap_ci_halfwidth(scale, 0.95);
  TestRng rng(7);
  constexpr int N = 100'000;
  int inside = 0;
  for (int i = 0; i < N; ++i)
    inside += std::abs(discrete_laplace(rng, scale)) <= std::int64_t(hw);
  const double cov = inside / double(N);
  EXPECT_GE(cov, 0.95 - 0.004);
  EXPECT_LE(cov, 0.95 + 0.01);  // tight: not wildly conservative
}

TEST(SecureRng, UniformRangeAndSmoke) {
  SecureRng rng;
  for (int i = 0; i < 1000; ++i) {
    EXPECT_LT(rng.uniform(7), 7u);
    EXPECT_LT(rng.uniform(1ull << 40), 1ull << 40);
  }
  EXPECT_EQ(rng.uniform(1), 0u);
  (void)discrete_laplace(rng, Rational{5, 1});
}

}  // namespace
}  // namespace ldb::privacy
