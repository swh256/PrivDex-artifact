# tests/dp/

Tests of the DP noise sampler. No MPI.

- `laplace_test_main.cpp` — `dp_laplace_test`: offsets, signs and means of the one-sided discrete
  Laplace noise; seeded streams equal recorded golden values, so seeded runs are reproducible.
- `rng_mode_test_main.cpp` — `dp_rng_mode_test`: without a seed, noise and share masks come from
  OpenSSL's CSPRNG. A separate program because a process cannot leave seeded mode.
