#pragma once
// Pure helpers with no dependency on the Nix libraries, so they can be
// unit-tested on their own (see test/pure_test.cc).

#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nixcieval {

// What a run has learned about the cost of evaluating this flake, used to size
// the worker pool.
//
// A bigger pool is not always better. Every worker process must force the
// flake's shared evaluation substrate (nixpkgs, overlays, package sets) before
// it can answer its first attribute, and because workers do not share an
// evaluator heap, each one repeats that work in full. Past the point where the
// pool can cover the backlog, extra workers therefore buy no wall-clock time
// and cost a full substrate evaluation each.
//
// Both quantities that decide the trade-off are measured as the run proceeds
// rather than assumed, so the model adapts to the flake and the machine.
class WorkerCostModel {
  public:
    using Duration = std::chrono::steady_clock::duration;

    // Record how long a derivation took to evaluate on a worker that had
    // already evaluated one. Only these are timed: recursing into an attribute
    // set is structural rather than real work, and a worker's first derivation
    // carries the startup cost this model exists to expose.
    void recordAttr(Duration duration);

    // Record how long a freshly forked worker took to produce its first
    // derivation, measured from the fork.
    void recordFirstResult(Duration delay);

    // What one more worker is estimated to cost, which is the run time each
    // worker in the pool has to justify (see shouldSpawnWorker). Zero until
    // something has been measured, which lets the pool make its opening moves
    // without waiting on an estimate it does not have yet.
    Duration rampInterval() const;

  private:
    // The mean time an already-warm worker takes over a derivation, or zero if
    // none has been recorded yet.
    Duration meanAttr() const;

    Duration attrTotal_{};
    std::size_t attrCount_ = 0;
    // The largest per-worker startup cost seen so far. Taking the maximum
    // makes the pool grow conservatively: over-estimating a worker's cost only
    // slows growth, while under-estimating it re-creates the oversized pool
    // this model exists to avoid.
    Duration startupCost_{};
};

// The state a decision to grow the worker pool is made from.
struct PoolSizing {
    // Attributes waiting for a worker.
    std::size_t queued = 0;
    // Workers forked so far, whether idle, busy, or still starting up.
    std::size_t poolSize = 0;
    // Workers that could take an attribute right now.
    std::size_t idleWorkers = 0;
    // Attributes that evaluated to a derivation.
    //
    // Only these count as evidence that the pool is worth growing. Counting
    // every result instead would count the walk of the attribute tree, where
    // each step is a symbol lookup costing almost nothing, and a large flake
    // produces thousands of those before the first derivation. The pool would
    // then reach its ceiling before a single derivation had been evaluated or
    // timed, which is the all-at-once startup the ramp exists to prevent.
    std::size_t evaluatedDerivations = 0;
    // The ceiling on the pool, from --workers or the CPU count.
    std::size_t maxWorkers = 1;
    // How long the run has been going.
    std::chrono::steady_clock::duration elapsed{};
    // What one more worker is estimated to cost, from WorkerCostModel.
    std::chrono::steady_clock::duration rampInterval{};
    // How much memory one more worker is expected to need: its ceiling from
    // --max-memory-size, or the largest a worker has been seen to get if that
    // is more, because the ceiling is only checked between attributes.
    std::size_t workerMemoryMiB = 0;
    // How much memory is left before this process's tightest limit, or
    // nothing if that could not be told.
    //
    // Measured afresh rather than derived from the pool, because the memory a
    // pool may use is shared with whatever else runs beside it: on a CI
    // worker that is other evaluations and builds, each of which also sizes
    // itself to the whole machine.
    std::optional<std::size_t> memoryHeadroomMiB;
};

// Whether the pool has a reason to grow and is held back only by the passage
// of time, meaning it will grow once the run has lasted long enough. Lets a
// caller wait exactly that long rather than polling for the moment, so a pool
// held back for any other reason keeps waiting on its workers instead.
bool spawnPendingOnRamp(const PoolSizing & sizing);

// When the run will have lasted long enough for the pool to grow again, as a
// duration from now. Zero once growing is already allowed. Only meaningful
// while spawnPendingOnRamp holds.
std::chrono::steady_clock::duration
timeUntilSpawnAllowed(const PoolSizing & sizing);

// Whether to fork one more evaluation worker.
//
// Never while the memory left could not hold another worker at its ceiling:
// a worker past the memory there is gets one of the pool's workers, or a
// neighbour's, killed by the out-of-memory killer, which costs far more than
// the worker could have saved. The first worker is the exception, because
// without it the run cannot make progress at all.
//
// The pool grows only while attributes are waiting that no existing worker can
// take, and only while the run has already lasted longer than the workers so
// far have cost to start. Keeping the pool under 'elapsed / rampInterval'
// spends at most about half the run's time on worker startup no matter how
// deep the backlog gets, and it corrects itself: an estimate that starts out
// too cheap and rises as real attributes are measured simply stops the pool
// growing further, rather than leaving it permanently oversized.
//
// Until an evaluation has been timed there is no such estimate, so the pool is
// held to the attributes the run has already seen through. That is what keeps
// a run from committing to a large pool in the moments before it has any idea
// what this flake costs.
bool shouldSpawnWorker(const PoolSizing & sizing);

// An attribute path, the same shape as a job's "attrPath": one component per
// level, so it never has to be parsed back out of a rendered string.
using AttrPath = std::vector<std::string>;

// The dependencies of one discovered output: the other discovered outputs
// reached from its derivation, sorted, de-duplicated and excluding itself.
// Empty when it depends on none of them.
//
// 'references' is the derivation reference graph: each derivation path mapped
// to its direct reference derivation paths (input derivations).
// 'drvPathToAttr' maps every discovered output's derivation path to its
// attribute path; its keys are the set of output derivations to look for in
// this output's closure.
//
// The derivation's transitive closure over 'references' is walked, and the
// other discovered outputs found in it become the dependencies. The walk is
// cycle-safe, and its cost is linear in the reachable graph rather than
// re-deriving the closure from the store.
//
// One output at a time, so a caller can emit each output's edges as they are
// computed instead of accumulating every output's first.
std::vector<AttrPath> outputDependenciesFor(
    const AttrPath & attr, const std::string & drvPath,
    const std::map<std::string, std::vector<std::string>> & references,
    const std::map<std::string, AttrPath> & drvPathToAttr);

// One dependency edge: the output that depends, and the one it depends on.
struct OutputEdge {
    AttrPath from;
    AttrPath to;
};

// Works out which discovered outputs lie in which others' closures, reporting
// each edge as soon as both of its ends are known rather than once an output
// has been walked in full.
//
// An edge is final the moment both of its ends are known, so waiting for the
// rest of an output's closure only delays telling someone a thing that cannot
// change. The two ends can be learned in either order, and both are handled:
// walking A may reach B's derivation before B has been discovered, or B may be
// discovered after several walks have already passed through it.
//
// Knows nothing about a store. It names the path whose references it needs and
// is told the answer, so the traversal can be driven from the coordinator's
// idle time and tested without a store at all.
class EdgeDiscovery {
  public:
    // Register a discovered output. Returns the edges that this makes known,
    // which are those from outputs whose walks already passed through this
    // output's derivation.
    std::vector<OutputEdge> addOutput(const AttrPath & attr,
                                      const std::string & drvPath);

    // The next path whose references are needed, or nothing when every walk is
    // waiting on nothing.
    std::optional<std::string> nextQuery();

    // Answer the path nextQuery named. Returns the edges this answer makes
    // known.
    std::vector<OutputEdge>
    provideReferences(const std::string & path,
                      const std::vector<std::string> & references);

    // Whether every registered output has been walked to exhaustion.
    bool done() const;

  private:
    // One walk per output: what it still has to expand, and what it has seen.
    struct Walk {
        std::size_t output = 0;
        std::vector<std::size_t> stack;
        std::set<std::size_t> visited;
    };

    void drain(Walk & walk, std::vector<OutputEdge> & edges);

    // Paths are interned so that the per-output visited sets, which together
    // hold one entry per output per node of its closure, cost an integer each
    // rather than a string each.
    std::size_t intern(const std::string & path);

    std::vector<std::string> pathById_;
    std::map<std::string, std::size_t> idByPath_;

    std::vector<AttrPath> outputs_;
    std::map<std::size_t, std::size_t> outputByPathId_;

    // Which outputs' walks have reached a given path, so that an output
    // discovered later can be joined up to the walks that already passed it.
    std::map<std::size_t, std::vector<std::size_t>> reachedBy_;

    std::vector<Walk> walks_;

    // Paths handed out by nextQuery and not yet answered, so the same path is
    // not queried once per walk that wants it.
    std::set<std::size_t> outstanding_;
    std::map<std::size_t, std::vector<std::size_t>> references_;
};

// The resident size in MiB reported by the contents of /proc/self/statm, whose
// second field is the resident page count.
//
// This is what a worker is using now, deliberately not the lifetime peak that
// getrusage reports: a peak never falls, so one expensive attribute would put
// a worker permanently over the memory ceiling and force it to be restarted
// after every subsequent attribute for the rest of the run, re-forcing the
// whole evaluation substrate each time.
//
// Returns 0 if the contents do not have the expected shape, so an unreadable
// or unexpected /proc leaves the ceiling un-triggered rather than recycling
// every worker constantly.
std::size_t residentMiBFromStatm(const std::string & statm,
                                 std::size_t pageSizeBytes);

// MemAvailable from the contents of /proc/meminfo, in MiB: the kernel's
// estimate of what can be allocated without swapping, page cache included.
// Nothing if the contents do not carry it.
std::optional<std::size_t> memAvailableMiB(const std::string & meminfo);

// This process's cgroup v2 path, from the contents of /proc/self/cgroup.
// Nothing if it is not in a cgroup v2 hierarchy.
std::optional<std::string> cgroupV2Path(const std::string & procSelfCgroup);

// A cgroup and each of its ancestors, deepest first, up to and including the
// root. A limit anywhere in that chain binds. The host's real root has no
// limit to read, but the root of a cgroup namespace, which is all a container
// sees, carries the container's.
std::vector<std::string> cgroupAncestry(const std::string & path);

// How much a cgroup can still be charged before its out-of-memory killer
// runs, in MiB, from the contents of its memory.max, memory.current and
// memory.stat. Nothing if it has no limit, or the contents are not as
// expected.
//
// Inactive page cache counts as free, as it does for kubelet's working set:
// the kernel reclaims it before it kills anything, and on a CI worker the
// cgroup's charge is mostly the cache of what has been built, so counting it
// would make a cgroup look full long after its processes have finished.
std::optional<std::size_t> cgroupHeadroomMiB(const std::string & memoryMax,
                                             const std::string & memoryCurrent,
                                             const std::string & memoryStat);

// The headroom left once each worker in the pool has been allowed to grow to
// what a worker is expected to need, from the measured headroom, that need,
// and each worker's resident size, all in MiB.
//
// A worker is forked small and grows as it forces the flake's evaluation
// substrate, so memory that is free while the pool is young is already
// spoken for. Without counting that, every fork in a growing pool sees room
// for one more, and the pool outgrows its memory all at once a little later.
std::size_t unclaimedHeadroomMiB(std::size_t headroomMiB,
                                 std::size_t workerMemoryMiB,
                                 const std::vector<std::size_t> & residentMiBs);

// Whether memory measured this long ago is worth measuring again before
// deciding to grow the pool. A pool that is short of memory would otherwise
// measure it on every pass of the loop, a file per cgroup and per worker
// each time, while what frees memory happens on a far slower scale.
bool shouldRemeasureMemory(std::chrono::steady_clock::duration sinceMeasured);

// How little memory may be left before the tightest limit before the pool
// gives some back (see shouldShedWorker).
//
// It has to cover what workers allocate before memory is next measured, and
// leave page cache for the code of every process under the same limit.
// Once that cache is evicted, every process under the limit stalls reading
// its own code back from disk. That includes whatever runs this tool and is
// expected to keep answering while it does.
inline constexpr std::size_t kShedReserveMiB = 2048;

// Whether to stop one of the pool's workers because the memory left, from
// readMemoryHeadroomMiB, has fallen below kShedReserveMiB.
//
// Holding back growth is not enough on its own. A worker grows long after it
// is forked, and a neighbour under the same limit, such as another
// evaluation sizing its own pool from the same free memory, grows without
// asking. Both can grow their pools on seeing the same free memory, and then
// neither is in a position to finish. The kernel does not kill anything
// until it has evicted all the page cache it can, and by then every process
// under the limit is stalled.
//
// The last worker is kept, because without it the run cannot make progress
// at all. Unknown headroom stops nothing, as it holds nothing back.
bool shouldShedWorker(std::size_t poolSize,
                      std::optional<std::size_t> headroomMiB);

// Shorten a message that is about to be put on a line, so that a flake cannot
// make one arbitrarily large. A message longer than 'maxBytes' is cut and
// marked, rather than dropped, so the reason a job failed survives.
std::string truncateForLine(const std::string & message, std::size_t maxBytes);

// Whether an attribute whose worker died holding it is worth handing to
// another worker, given how many have already died on it.
//
// A worker dies for reasons that have nothing to do with the attribute: the
// kernel's OOM killer picks a process, not a guilty one. Reporting the
// attribute as failing to evaluate on the strength of that would put a bogus
// error in the output, and a different one on every run. Retrying on a fresh
// worker separates "this attribute is broken", which fails every time, from
// "this worker died", which does not. The bound is what stops an attribute
// that really does kill workers from doing it forever.
bool shouldRetryAfterWorkerDeath(int attemptsSoFar);

// Whether the walk should go into an attribute path, given the paths to
// evaluate only (absent for every output) and the paths never to evaluate.
//
// With 'only', a path is walked when it leads to one of them or lies below
// one: the walk has to pass through packages.<system> to reach
// packages.<system>.foo, and foo may be a set whose outputs lie further down.
// Nothing outside them is walked, which is what saves evaluating it.
//
// A path at or below one of 'exclude' is never walked, whatever 'only' says.
//
// Deciding this before an attribute is queued, rather than filtering what is
// reported, is the point: a skipped attribute is never forced.
bool attrPathSelected(const AttrPath & path,
                      const std::optional<std::vector<AttrPath>> & only,
                      const std::vector<AttrPath> & exclude);

// The flake output types that are discovered, in the order they are walked.
//
// This is the order NixCI creates runs in.
// Checks come last because a check usually depends on a package, and rarely
// the other way around, so walking packages first means a check's dependency
// edges are known as soon as the check itself is reported.
const std::vector<std::string> & flakeOutputTypes();

// The attribute path a command-line argument names, written as Nix writes one:
// components separated by dots, and a component that is not a plain name in
// double quotes, with \", \\, \n, \r and \t escaped inside them.
// packages.x86_64-linux."foo.bar" is three components, the last "foo.bar".
//
// Throws std::runtime_error on anything else, rather than guessing at what a
// stray quote or an empty component was meant to say.
AttrPath parseAttrPath(std::string_view text);

// How a worker process ended, from the status waitpid gave for it, worded to
// follow "evaluation worker".
//
// SIGKILL is singled out because it is what the kernel's out-of-memory killer
// sends, which is by far the most common way a worker dies, and which nothing
// else in the worker's own output would ever reveal.
std::string describeWorkerExit(int waitStatus);

// The error for an attribute that has killed every worker it was given, from
// how each of them died in turn, each worded as describeWorkerExit words it.
std::string workerDeathsError(const std::vector<std::string> & causes);

} // namespace nixcieval
