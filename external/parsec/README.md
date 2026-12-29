# parsec — two-server secret-sharing primitives

C++ library for secure computation between two servers on shares of a client's data. It provides
Boolean and arithmetic secret sharing, batched AND, comparison, equality and multiplexing,
conversions between the two sharings, oblivious transfer (base, random and IKNP extension),
multiplication-triple generation, and the MPI communication below them. The system calls it only in
`src/mpc/backend.cpp`; some tests and the calibration programs also use it directly.

Source: <https://github.com/uu60/parsecdb>, commit `64566ea7d036`.

- `primitives/include/`, `primitives/src/` — the library, unmodified except for the licence header
  of one bundled file (below).
- `CMakeLists.txt` — written for this artifact; builds the target `parsec`.
- `LICENSE` — parsec's licence notice (Apache License 2.0; full text in [../../LICENSE](../../LICENSE)).

The upstream project also contains a demo database and benchmarks; they are left out.
`primitives/include/third_party/ctpl_stl.h` is the thread pool CTPL, here as its original file with
comments and licence header; the code is the same as in parsec's copy.

Options PrivDex passes at run time (parsed by `Conf::init`):

- `--bmt_method=bmt_fixed` uses one multiplication triple for all ANDs; `src/mpc/backend.cpp` uses
  another one for all arithmetic multiplications. The experiments use it to leave the generation of
  triples out of the times.
- `--bmt_method=bmt_jit`, the default, generates triples by oblivious transfer when they are needed.
- `--disable_multi_thread=true` runs each server single-threaded, as in the experiments.

The optional oneTBB thread pool (`-DPARSEC_WITH_TBB=ON`) changes an enum in a public header; the CMake
target therefore passes the setting on to everything that links parsec.
