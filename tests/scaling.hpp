#pragma once
// The one way a `[scaling]` guard measures: the CPU time spent, as a ratio
// between two inputs of the same shape.
//
// Wall time failed these guards on a busy machine with nothing slower in the
// code: a short run fits into one slot of the scheduler and a long one does
// not, so the ratio between them grew with the load.  The time a thread runs
// does not depend on how often it is stopped.
#include <functional>
#include <string>

namespace scaling {

/// Whose CPU time counts.
enum class Clock {
    Thread, ///< The calling thread's.
    /// Every thread's, for work that runs on others (the background indexer).
    /// Nothing else may run in the process meanwhile.
    Process,
};

/// The CPU time spent so far: nanoseconds, or cycles on Windows.  The unit
/// differs, so only compare one cost with another.
double spent(Clock clock);

/// What @p work costs.
template <typename Work> double cost(Work&& work, Clock clock = Clock::Thread) {
    const double before = spent(clock);
    work();
    return spent(clock) - before;
}

/// The cost of one @p large sample over that of @p factor @p small ones, for
/// an input @p factor times as large: 1 when the cost is linear, @p factor when
/// it is quadratic.  A @p factor of 1 compares two inputs that should cost the
/// same.  Each sample does its own setup and returns the cost() of the rest.
///
/// The samples alternate, and each side counts with its cheapest: noise only
/// adds.  Three rounds, then more (15 at most) while the ratio is over
/// @p limit but not over twice that, which no noise explains: a guard that
/// fails does not take minutes to say so.
double ratio(const std::string& name, double limit, int factor,
             const std::function<double()>& small, const std::function<double()>& large);

/// CHECKs that ratio() is under @p limit.
void check(const std::string& name, double limit, int factor, const std::function<double()>& small,
           const std::function<double()>& large);

} // namespace scaling
