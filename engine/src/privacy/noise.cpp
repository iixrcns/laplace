#include "privacy/noise.h"

#include <sodium.h>

#include <cmath>
#include <cstdlib>
#include <limits>
#include <numeric>

namespace ldb::privacy {

// RNGs

SecureRng::SecureRng() {
  if (sodium_init() < 0) std::abort();  // no secure randomness → refuse to run
}

std::uint64_t SecureRng::uniform(std::uint64_t n) {
  if (n <= 1) return 0;
  if (n <= std::numeric_limits<std::uint32_t>::max())
    return randombytes_uniform(static_cast<std::uint32_t>(n));
  // Plain modulo would be biased, so reject and draw again.
  const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max() -
                              std::numeric_limits<std::uint64_t>::max() % n;
  std::uint64_t x;
  do {
    randombytes_buf(&x, sizeof x);
  } while (x >= limit);
  return x % n;
}

namespace {
std::uint64_t splitmix64(std::uint64_t& x) {
  std::uint64_t z = (x += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}
std::uint64_t rotl(std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
}  // namespace

TestRng::TestRng(std::uint64_t seed) {
  for (auto& s : s_) s = splitmix64(seed);
}

std::uint64_t TestRng::next() {
  const std::uint64_t result = rotl(s_[1] * 5, 7) * 9;
  const std::uint64_t t = s_[1] << 17;
  s_[2] ^= s_[0];
  s_[3] ^= s_[1];
  s_[1] ^= s_[2];
  s_[0] ^= s_[3];
  s_[2] ^= t;
  s_[3] = rotl(s_[3], 45);
  return result;
}

std::uint64_t TestRng::uniform(std::uint64_t n) {
  if (n <= 1) return 0;
  const std::uint64_t limit = std::numeric_limits<std::uint64_t>::max() -
                              std::numeric_limits<std::uint64_t>::max() % n;
  std::uint64_t x;
  do x = next();
  while (x >= limit);
  return x % n;
}

// Rational

Rational Rational::make(std::uint64_t num, std::uint64_t den) {
  const std::uint64_t g = std::gcd(num, den);
  return g == 0 ? Rational{0, 1} : Rational{num / g, den / g};
}

// Exact samplers

bool bernoulli(Rng& rng, std::uint64_t num, std::uint64_t den) {
  return rng.uniform(den) < num;
}

bool bernoulli_exp(Rng& rng, std::uint64_t num, std::uint64_t den) {
  if (num > den) {
    // exp(-γ) = exp(-1)^⌊γ⌋ · exp(-(γ - ⌊γ⌋))
    for (std::uint64_t i = num / den; i > 0; --i)
      if (!bernoulli_exp(rng, 1, 1)) return false;
    return bernoulli_exp(rng, num % den, den);
  }
  // γ ∈ [0, 1]: K ← 1; while Bernoulli(γ/K) do K ← K+1; return K odd.
  // Bernoulli(γ/K) is drawn as Bernoulli(γ) ∧ Bernoulli(1/K) to avoid den·K overflow.
  std::uint64_t k = 1;
  while (bernoulli(rng, num, den) && bernoulli(rng, 1, k)) ++k;
  return (k & 1) == 1;
}

std::int64_t discrete_laplace(Rng& rng, Rational scale) {
  // CKS Algorithm 2 with t = scale.num, s = scale.den: DLap(t/s).
  const std::uint64_t t = scale.num;
  const std::uint64_t s = scale.den;
  for (;;) {
    const std::uint64_t u = rng.uniform(t);
    if (!bernoulli_exp(rng, u, t)) continue;
    std::uint64_t v = 0;
    while (bernoulli_exp(rng, 1, 1)) ++v;
    // X = U + t·V. You will never see this overflow, but stay correct anyway.
    unsigned __int128 x = static_cast<unsigned __int128>(t) * v + u;
    unsigned __int128 y = x / s;
    if (y > static_cast<unsigned __int128>(std::numeric_limits<std::int64_t>::max())) continue;
    const bool negative = rng.bit();
    if (negative && y == 0) continue;
    const auto yi = static_cast<std::int64_t>(y);
    return negative ? -yi : yi;
  }
}

Result<Rational> laplace_scale(std::uint64_t sensitivity, std::uint64_t epsilon_micro) {
  if (epsilon_micro == 0) return err(Code::InvalidArgument, "epsilon must be positive");
  if (sensitivity == 0) return err(Code::InvalidArgument, "sensitivity must be positive");
  unsigned __int128 num = static_cast<unsigned __int128>(sensitivity) * 1'000'000u;
  // gcd(num, epsilon_micro) via Euclid on 128 bits; result fits in 64 bits.
  unsigned __int128 a = num, b = epsilon_micro;
  while (b != 0) {
    const unsigned __int128 r = a % b;
    a = b;
    b = r;
  }
  const auto g = static_cast<std::uint64_t>(a);
  num /= g;
  const std::uint64_t den = epsilon_micro / g;
  if (num > std::numeric_limits<std::uint64_t>::max())
    return err(Code::InvalidArgument, "noise scale overflow",
               "narrow the column bounds or increase epsilon");
  return Rational::make(static_cast<std::uint64_t>(num), den);
}

double dlap_variance(Rational scale) {
  const double q = std::exp(-1.0 / scale.to_double());
  return 2.0 * q / ((1.0 - q) * (1.0 - q));
}

std::uint64_t dlap_ci_halfwidth(Rational scale, double confidence) {
  // P(|X| > x) = 2 q^{x+1} / (1 + q), q = e^{-1/t}.
  const double t = scale.to_double();
  const double q = std::exp(-1.0 / t);
  const double alpha = 1.0 - confidence;
  // Solve 2 q^{x+1}/(1+q) <= alpha  →  x >= ln(alpha(1+q)/2)/ln q - 1.
  const double x = std::log(alpha * (1.0 + q) / 2.0) / std::log(q) - 1.0;
  return x <= 0 ? 0 : static_cast<std::uint64_t>(std::ceil(x));
}

}  // namespace ldb::privacy
