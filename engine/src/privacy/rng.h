#pragma once

#include <cstdint>

namespace ldb::privacy {

// Source of uniform randomness for privacy mechanisms (SPEC §7.4).
class Rng {
 public:
  virtual ~Rng() = default;
  // Uniform integer in [0, n); n must be > 0.
  virtual std::uint64_t uniform(std::uint64_t n) = 0;
  virtual bool bit() { return uniform(2) == 1; }
};

// Cryptographically secure RNG backed by libsodium. Thread-safe.
class SecureRng final : public Rng {
 public:
  SecureRng();
  std::uint64_t uniform(std::uint64_t n) override;
};

// Deterministic xoshiro256**, for tests and benchmarks ONLY. With a predictable generator
// the noise can be subtracted, so never use it in a real mechanism.
class TestRng final : public Rng {
 public:
  explicit TestRng(std::uint64_t seed);
  std::uint64_t uniform(std::uint64_t n) override;

 private:
  std::uint64_t next();
  std::uint64_t s_[4];
};

}  // namespace ldb::privacy
