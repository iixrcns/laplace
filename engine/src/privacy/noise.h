#pragma once

#include <cstdint>

#include "common/result.h"
#include "privacy/rng.h"

namespace ldb::privacy {

// Positive rational number num/den, kept in lowest terms.
struct Rational {
  std::uint64_t num = 0;
  std::uint64_t den = 1;

  static Rational make(std::uint64_t num, std::uint64_t den);
  double to_double() const { return static_cast<double>(num) / static_cast<double>(den); }
  friend bool operator==(const Rational&, const Rational&) = default;
};

// Exact samplers from Canonne, Kamath, Steinke (2020), "The Discrete Gaussian for
// Differential Privacy", Algorithms 1 and 2. No floating point anywhere, please keep it so.

// Bernoulli(num/den); requires num <= den, den > 0.
bool bernoulli(Rng& rng, std::uint64_t num, std::uint64_t den);

// Bernoulli(exp(-num/den)); requires den > 0.
bool bernoulli_exp(Rng& rng, std::uint64_t num, std::uint64_t den);

// Discrete Laplace with scale t: P(X = x) ∝ exp(-|x| / t), x ∈ Z.
std::int64_t discrete_laplace(Rng& rng, Rational scale);

// Scale t = sensitivity / epsilon for epsilon given in micro-units (ε × 10⁶).
Result<Rational> laplace_scale(std::uint64_t sensitivity, std::uint64_t epsilon_micro);

// Half-width of the interval that holds the noise with probability `confidence`: the smallest
// integer x with P(|X| > x) <= 1 - confidence. It uses double, so display only.
std::uint64_t dlap_ci_halfwidth(Rational scale, double confidence = 0.95);

// Variance of DLap(t) = 2e^{-1/t} / (1 - e^{-1/t})^2. Display / tests only.
double dlap_variance(Rational scale);

}  // namespace ldb::privacy
