#pragma once

#include <cstddef>
#include <functional>

namespace privdex::advisor
{

/// Worker count for the advisor's parallel sections: the last positive value
/// passed to set_advisor_threads, else min(hardware_concurrency, 32).
[[nodiscard]] int advisor_threads();

/// Override the worker count (0 restores the default). The advisor CLI wires
/// --threads here; tests pin 1 vs N to assert bit-identical results.
void set_advisor_threads(int n);

/// Run fn(0), ..., fn(n-1) across advisor_threads() worker threads and block
/// until every item finished. Items are claimed from an atomic counter, so
/// the item -> thread assignment is nondeterministic: fn must be thread-safe
/// and the overall result must not depend on execution order. fn never runs
/// on the calling thread (workers install thread-local catalog overlays; the
/// caller's view of Catalog::instance() stays untouched). The first
/// exception thrown by any item stops further claims and is rethrown on the
/// caller after all workers joined.
void parallel_for(size_t n, const std::function<void(size_t)>& fn);

} // namespace privdex::advisor
