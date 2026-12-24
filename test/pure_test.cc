// Minimal dependency-free unit tests for the pure helpers. Exits non-zero on
// the first failed assertion so `meson test` reports it.

#include <csignal>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "args.hh"
#include "pure.hh"

namespace {

int failures = 0;

// Parse a command line the way main() would, minus the program name.
nixcieval::Args parse(const std::vector<std::string> & arguments) {
    std::vector<char *> argv;
    std::string program = "nix-ci-eval";
    argv.push_back(program.data());
    std::vector<std::string> owned = arguments;
    for (auto & argument : owned) {
        argv.push_back(argument.data());
    }
    return nixcieval::parseArgs(static_cast<int>(argv.size()), argv.data());
}

// Whether parsing these arguments was rejected.
bool rejects(const std::vector<std::string> & arguments) {
    try {
        parse(arguments);
        return false;
    } catch (const nixcieval::HelpRequested &) {
        return false;
    } catch (const std::exception &) {
        return true;
    }
}

// Whether these arguments asked for the usage text, which is an answer rather
// than a mistake and so must not travel as an error.
bool asksForHelp(const std::vector<std::string> & arguments) {
    try {
        parse(arguments);
        return false;
    } catch (const nixcieval::HelpRequested & help) {
        return !help.usage.empty();
    } catch (const std::exception &) {
        return false;
    }
}

void expectEq(const std::string & what, const std::string & got,
              const std::string & want) {
    if (got != want) {
        failures++;
        fprintf(stderr, "FAIL %s: got \"%s\", want \"%s\"\n", what.c_str(),
                got.c_str(), want.c_str());
    }
}

void expectBool(const std::string & what, bool got, bool want) {
    if (got != want) {
        failures++;
        fprintf(stderr, "FAIL %s: got %s, want %s\n", what.c_str(),
                got ? "true" : "false", want ? "true" : "false");
    }
}

// Render an attribute path with dots, so the assertions below stay readable.
std::string renderPath(const nixcieval::AttrPath & path) {
    std::string out;
    for (const auto & component : path) {
        if (!out.empty()) {
            out += ".";
        }
        out += component;
    }
    return out;
}

// Walk every output the way the coordinator streams them and render the edges
// as "attr:dep,dep;attr:dep" for exact assertions. Outputs with no
// dependencies produce nothing, as they emit no line.
std::string renderDeps(
    const std::vector<std::pair<nixcieval::AttrPath, std::string>> & outputs,
    const std::map<std::string, std::vector<std::string>> & references,
    const std::map<std::string, nixcieval::AttrPath> & drvPathToAttr) {
    std::string out;
    for (const auto & [attr, drvPath] : outputs) {
        auto deps = nixcieval::outputDependenciesFor(attr, drvPath, references,
                                                     drvPathToAttr);
        if (deps.empty()) {
            continue;
        }
        if (!out.empty()) {
            out += ";";
        }
        std::string joined;
        for (const auto & dep : deps) {
            if (!joined.empty()) {
                joined += ",";
            }
            joined += renderPath(dep);
        }
        out += renderPath(attr) + ":" + joined;
    }
    return out;
}

} // namespace

int main() {
    using namespace nixcieval;

    {
        // Drive an EdgeDiscovery to exhaustion against a fixed graph, adding
        // the outputs in the given order, and render the edges in the order
        // they were reported as "from->to,from->to".
        auto runDiscovery =
            [](const std::vector<std::pair<AttrPath, std::string>> & outputs,
               const std::map<std::string, std::vector<std::string>> & graph) {
                EdgeDiscovery discovery;
                std::string out;
                auto record = [&](const std::vector<OutputEdge> & edges) {
                    for (const auto & edge : edges) {
                        if (!out.empty()) {
                            out += ",";
                        }
                        out +=
                            renderPath(edge.from) + "->" + renderPath(edge.to);
                    }
                };
                for (const auto & [attr, drvPath] : outputs) {
                    record(discovery.addOutput(attr, drvPath));
                }
                while (auto query = discovery.nextQuery()) {
                    auto found = graph.find(*query);
                    record(discovery.provideReferences(
                        *query, found == graph.end()
                                    ? std::vector<std::string>{}
                                    : found->second));
                }
                return out;
            };

        std::map<std::string, std::vector<std::string>> graph = {
            {"/a.drv", {"/b.drv", "/lib.drv"}},
            {"/b.drv", {"/c.drv"}},
            {"/c.drv", {}},
            {"/lib.drv", {}},
        };

        // a depends on b directly and c through it; b depends on c. The edges
        // are the same however the outputs happen to be discovered, which is
        // what lets each one be reported the moment it is known.
        expectEq("edges found walking forwards",
                 runDiscovery({{AttrPath{"a"}, "/a.drv"},
                               {AttrPath{"b"}, "/b.drv"},
                               {AttrPath{"c"}, "/c.drv"}},
                              graph),
                 "a->b,a->c,b->c");
        expectEq("the same edges when the outputs arrive in reverse",
                 runDiscovery({{AttrPath{"c"}, "/c.drv"},
                               {AttrPath{"b"}, "/b.drv"},
                               {AttrPath{"a"}, "/a.drv"}},
                              graph),
                 "b->c,a->b,a->c");

        // An output discovered after the walks have already passed through its
        // derivation still gets its edges: that is the case that would be lost
        // by only looking forwards.
        expectEq("an output discovered late is still joined up",
                 runDiscovery(
                     {{AttrPath{"a"}, "/a.drv"}, {AttrPath{"lib"}, "/lib.drv"}},
                     graph),
                 "a->lib");

        // A cycle must not loop forever, and neither end depends on itself.
        std::map<std::string, std::vector<std::string>> cyclic = {
            {"/x.drv", {"/y.drv"}},
            {"/y.drv", {"/x.drv"}},
        };
        expectEq(
            "a cycle terminates",
            runDiscovery({{AttrPath{"x"}, "/x.drv"}, {AttrPath{"y"}, "/y.drv"}},
                         cyclic),
            "x->y,y->x");

        // Two attributes that are the same derivation: the second is not a
        // separate node, so neither stands in its own closure.
        expectEq("an aliased derivation reports no edge",
                 runDiscovery(
                     {{AttrPath{"one"}, "/c.drv"}, {AttrPath{"two"}, "/c.drv"}},
                     graph),
                 "");

        // Nothing to depend on at all.
        expectEq("an output with no discovered dependencies reports none",
                 runDiscovery({{AttrPath{"solo"}, "/lib.drv"}}, graph), "");
    }

    {
        // The point of the whole exercise: an edge is reported before the
        // walk that found it has finished, so a consumer hears about it as
        // soon as it is true rather than once everything is known.
        EdgeDiscovery discovery;
        std::map<std::string, std::vector<std::string>> deep = {
            {"/top.drv", {"/dep.drv"}},
            {"/dep.drv", {"/n1.drv"}},
            {"/n1.drv", {"/n2.drv"}},
            {"/n2.drv", {"/n3.drv"}},
            {"/n3.drv", {}},
        };
        discovery.addOutput(AttrPath{"top"}, "/top.drv");
        discovery.addOutput(AttrPath{"dep"}, "/dep.drv");

        // Answer only the first path. That is enough to know top->dep, while
        // most of top's closure is still unwalked.
        auto query = discovery.nextQuery();
        expectBool("the first query is asked", query.has_value(), true);
        auto edges = discovery.provideReferences(*query, deep.at(*query));
        expectBool("the edge is known before the walk finishes",
                   edges.size() == 1, true);
        expectBool("and the walk is indeed unfinished", discovery.done(),
                   false);
    }

    {
        // An output can be discovered after another output's walk has already
        // passed through its derivation and run dry. The walk that starts for
        // it then begins on a path whose references are already known, so no
        // query can move it along, and only draining it on the spot finishes
        // it. Leave it stuck and the caller is left with a discovery that is
        // never done and never has anything to ask, which is a spin rather
        // than a wait.
        EdgeDiscovery discovery;
        discovery.addOutput(AttrPath{"top"}, "/top.drv");
        while (auto query = discovery.nextQuery()) {
            discovery.provideReferences(
                *query, *query == "/top.drv"
                            ? std::vector<std::string>{"/dep.drv"}
                            : std::vector<std::string>{});
        }
        expectBool("the first walk runs dry", discovery.done(), true);

        auto edges = discovery.addOutput(AttrPath{"dep"}, "/dep.drv");
        expectEq("the edge to the late output is reported",
                 edges.size() == 1 ? renderPath(edges[0].from) + "->" +
                                         renderPath(edges[0].to)
                                   : "",
                 "top->dep");
        expectBool("and its own walk needs nothing to finish",
                   discovery.nextQuery().has_value(), false);
        expectBool("so the discovery is done", discovery.done(), true);
    }

    {
        // /proc/self/statm is "size resident shared ..." in pages, and it is
        // the second field that says what is held right now.
        expectBool("resident pages are read from the second field",
                   residentMiBFromStatm("100 512 7 1 0 9 0", 4096) == 2, true);
        expectBool("a short page is scaled by the page size",
                   residentMiBFromStatm("100 256 7", 4096) == 1, true);
        expectBool("leading whitespace is tolerated",
                   residentMiBFromStatm("  100 512 7", 4096) == 2, true);
        // An unreadable or unexpected /proc must leave the ceiling alone
        // rather than recycle every worker after every attribute.
        expectBool("empty contents read as zero",
                   residentMiBFromStatm("", 4096) == 0, true);
        expectBool("a single field reads as zero",
                   residentMiBFromStatm("100", 4096) == 0, true);
        expectBool("a non-numeric second field reads as zero",
                   residentMiBFromStatm("100 abc 7", 4096) == 0, true);
    }

    {
        // A worker dying is not evidence that the attribute it held is
        // broken, so the attribute goes back for another worker; an attribute
        // that keeps killing workers eventually stops.
        expectBool("a first death is retried", shouldRetryAfterWorkerDeath(0),
                   true);
        expectBool("a second death is retried", shouldRetryAfterWorkerDeath(1),
                   true);
        expectBool("a third death is not", shouldRetryAfterWorkerDeath(2),
                   false);
        expectBool("further deaths are not", shouldRetryAfterWorkerDeath(9),
                   false);
    }

    {
        // Real wait statuses, from real children, rather than hand-assembled
        // bit patterns that only restate the macros being tested.
        auto statusOfChildThat = [](auto && body) {
            pid_t pid = fork();
            if (pid == 0) {
                body();
                _exit(0);
            }
            int status = 0;
            waitpid(pid, &status, 0);
            return status;
        };
        expectEq("a worker that exits says with what status",
                 describeWorkerExit(statusOfChildThat([] { _exit(3); })),
                 "exited with status 3");
        expectEq("a SIGKILLed worker names the likely culprit",
                 describeWorkerExit(statusOfChildThat([] { raise(SIGKILL); })),
                 "was killed by SIGKILL (as the out-of-memory killer does)");
        expectEq("a crashed worker names its signal",
                 describeWorkerExit(statusOfChildThat([] { raise(SIGSEGV); })),
                 "was killed by SIGSEGV");

        expectEq(
            "deaths of one kind are counted",
            workerDeathsError({"exited with status 3", "exited with status 3",
                               "exited with status 3"}),
            "evaluation worker exited with status 3 while evaluating "
            "this attribute, 3 times");
        expectEq("deaths of different kinds are each reported",
                 workerDeathsError(
                     {"was killed by SIGSEGV", "exited with status 3"}),
                 "evaluation worker died 2 times while evaluating this "
                 "attribute: it was killed by SIGSEGV, then exited with "
                 "status 3");
    }

    {
        using MiB = std::optional<std::size_t>;

        expectBool("MemAvailable is read in MiB",
                   memAvailableMiB("MemTotal:       33554432 kB\n"
                                   "MemFree:         1048576 kB\n"
                                   "MemAvailable:    2097152 kB\n") ==
                       MiB(2048),
                   true);
        expectBool("a meminfo without MemAvailable says nothing",
                   memAvailableMiB("MemTotal: 33554432 kB\n") == std::nullopt,
                   true);

        expectBool(
            "the cgroup v2 path is read",
            cgroupV2Path("0::/nix.slice/nix-ci-staging.slice/"
                         "nix-ci-staging-worker@1.service\n") ==
                std::optional<std::string>("/nix.slice/nix-ci-staging.slice/"
                                           "nix-ci-staging-worker@1.service"),
            true);
        expectBool("a cgroup v1 hierarchy is not read as v2",
                   cgroupV2Path("12:memory:/user.slice\n") == std::nullopt,
                   true);
        expectBool("the ancestry runs from the cgroup up to the root",
                   cgroupAncestry("/a.slice/b.slice/c.service") ==
                       std::vector<std::string>{"/a.slice/b.slice/c.service",
                                                "/a.slice/b.slice", "/a.slice",
                                                "/"},
                   true);
        // In a private cgroup namespace, as a container on cgroup v2 gets by
        // default, the process sits at the root of what it can see, and the
        // container's limit is on that root.
        expectBool("a namespace root is checked for a limit",
                   cgroupAncestry("/") == std::vector<std::string>{"/"}, true);

        // 8 GiB limit, 6 GiB charged of which 1 GiB is reclaimable cache.
        expectBool("headroom counts inactive page cache as free",
                   cgroupHeadroomMiB("8589934592\n", "6442450944\n",
                                     "anon 5368709120\n"
                                     "file 1073741824\n"
                                     "inactive_file 1073741824\n") == MiB(3072),
                   true);
        expectBool("an unlimited cgroup has no headroom to speak of",
                   cgroupHeadroomMiB("max\n", "6442450944\n",
                                     "inactive_file 0\n") == std::nullopt,
                   true);
        expectBool("a cgroup over its limit has no headroom",
                   cgroupHeadroomMiB("1073741824\n", "2147483648\n",
                                     "inactive_file 0\n") == MiB(0),
                   true);

        // A worker is forked small and grows to its ceiling as it evaluates,
        // so memory that looks free while it is young is already spoken for.
        expectEq(
            "growing workers' remaining growth is not headroom",
            std::to_string(unclaimedHeadroomMiB(16384, 4096, {1000, 3000})),
            std::to_string(16384 - 3096 - 1096));
        expectEq("a worker past its ceiling claims nothing more",
                 std::to_string(unclaimedHeadroomMiB(16384, 4096, {5000})),
                 "16384");
        expectEq("claims beyond the headroom leave none",
                 std::to_string(unclaimedHeadroomMiB(4096, 4096, {0, 0})), "0");
    }

    {
        expectEq("a short message is left alone", truncateForLine("hello", 64),
                 "hello");
        expectEq("a message exactly at the limit is left alone",
                 truncateForLine("12345", 5), "12345");
        // The reason has to survive; only the flood is cut.
        expectEq("an oversized message is cut and marked",
                 truncateForLine("123456789", 4), "1234… (truncated)");
    }

    {
        // A depends directly on hello, which is also a discovered output; the
        // unrelated node "zzz" and hello's own (non-output) input are ignored.
        std::vector<std::pair<AttrPath, std::string>> outputs = {
            {AttrPath{"packages", "hello"}, "/nix/store/aaa.drv"},
            {AttrPath{"packages", "world"}, "/nix/store/bbb.drv"},
            {AttrPath{"devShells", "default"}, "/nix/store/ccc.drv"},
        };
        std::map<std::string, AttrPath> drvToAttr = {
            {"/nix/store/aaa.drv", AttrPath{"packages", "hello"}},
            {"/nix/store/bbb.drv", AttrPath{"packages", "world"}},
            {"/nix/store/ccc.drv", AttrPath{"devShells", "default"}},
        };
        std::map<std::string, std::vector<std::string>> references = {
            {"/nix/store/ccc.drv",
             {"/nix/store/aaa.drv", "/nix/store/zzz.drv"}},
            {"/nix/store/aaa.drv", {"/nix/store/lib.drv"}},
            {"/nix/store/bbb.drv", {}},
        };
        expectEq("direct dependency, non-outputs ignored",
                 renderDeps(outputs, references, drvToAttr),
                 "devShells.default:packages.hello");
    }
    {
        // a -> b -> c: a depends on b (direct) and c (transitive); b on c.
        std::vector<std::pair<AttrPath, std::string>> outputs = {
            {AttrPath{"a"}, "/nix/store/da.drv"},
            {AttrPath{"b"}, "/nix/store/db.drv"},
            {AttrPath{"c"}, "/nix/store/dc.drv"},
        };
        std::map<std::string, AttrPath> drvToAttr = {
            {"/nix/store/da.drv", AttrPath{"a"}},
            {"/nix/store/db.drv", AttrPath{"b"}},
            {"/nix/store/dc.drv", AttrPath{"c"}},
        };
        std::map<std::string, std::vector<std::string>> references = {
            {"/nix/store/da.drv", {"/nix/store/db.drv"}},
            {"/nix/store/db.drv", {"/nix/store/dc.drv"}},
            {"/nix/store/dc.drv", {}},
        };
        expectEq("transitive dependencies, sorted",
                 renderDeps(outputs, references, drvToAttr), "a:b,c;b:c");
    }
    {
        // A dependency cycle must not loop forever.
        std::vector<std::pair<AttrPath, std::string>> outputs = {
            {AttrPath{"a"}, "/nix/store/da.drv"},
            {AttrPath{"b"}, "/nix/store/db.drv"},
        };
        std::map<std::string, AttrPath> drvToAttr = {
            {"/nix/store/da.drv", AttrPath{"a"}},
            {"/nix/store/db.drv", AttrPath{"b"}},
        };
        std::map<std::string, std::vector<std::string>> references = {
            {"/nix/store/da.drv", {"/nix/store/db.drv"}},
            {"/nix/store/db.drv", {"/nix/store/da.drv"}},
        };
        expectEq("cycles are handled",
                 renderDeps(outputs, references, drvToAttr), "a:b;b:a");
    }
    {
        // Two attributes are the same derivation (an alias). Neither must be
        // reported as depending on the other or on itself.
        std::vector<std::pair<AttrPath, std::string>> outputs = {
            {AttrPath{"packages", "default"}, "/nix/store/shared.drv"},
            {AttrPath{"packages", "hello"}, "/nix/store/shared.drv"},
        };
        std::map<std::string, AttrPath> drvToAttr = {
            {"/nix/store/shared.drv", AttrPath{"packages", "default"}},
        };
        std::map<std::string, std::vector<std::string>> references = {
            {"/nix/store/shared.drv", {}},
        };
        expectEq("aliased derivation has no self dependency",
                 renderDeps(outputs, references, drvToAttr), "");
    }

    {
        using namespace std::chrono_literals;

        // A pool with an idle worker, an empty queue, or no headroom left has
        // no reason to grow, however long ago it last grew.
        auto busyBacklog = [] {
            PoolSizing sizing;
            sizing.queued = 10;
            sizing.poolSize = 2;
            sizing.idleWorkers = 0;
            sizing.evaluatedDerivations = 20;
            sizing.maxWorkers = 8;
            sizing.elapsed = 10s;
            sizing.rampInterval = 1s;
            return sizing;
        };

        // On NixCI staging, three evaluations shared one 32 GiB cgroup and
        // each grew its pool to the CPU count, until the out-of-memory killer
        // started taking their workers.
        expectBool("a pool without memory for another worker does not grow",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.workerMemoryMiB = 4096;
                       sizing.memoryHeadroomMiB = 4095;
                       return sizing;
                   }()),
                   false);
        expectBool("a pool waiting on memory is not waiting on the clock",
                   spawnPendingOnRamp([&] {
                       auto sizing = busyBacklog();
                       sizing.workerMemoryMiB = 4096;
                       sizing.memoryHeadroomMiB = 0;
                       return sizing;
                   }()),
                   false);
        // Measuring reads a file per cgroup and per worker, and a pool that
        // is short of memory would otherwise measure on every pass.
        expectBool("memory just measured is not measured again",
                   shouldRemeasureMemory(0ms), false);
        expectBool("memory measured a moment ago is not measured again",
                   shouldRemeasureMemory(249ms), false);
        expectBool("memory measured a while ago is measured again",
                   shouldRemeasureMemory(250ms), true);

        // On NixCI staging, two evaluations shared one 30 GiB cgroup, and
        // each grew its pool on seeing the same free memory. Once their
        // workers filled it, the kernel evicted the page cache of every
        // process in it, and the CI worker running them stopped answering
        // for minutes.
        expectBool("a pool whose memory is running out stops a worker",
                   shouldShedWorker(2, kShedReserveMiB - 1), true);
        expectBool("a pool with memory to spare keeps its workers",
                   shouldShedWorker(2, kShedReserveMiB), false);
        expectBool("the last worker is kept however short memory is",
                   shouldShedWorker(1, 0), false);
        expectBool("unknown headroom stops no worker",
                   shouldShedWorker(2, std::nullopt), false);
        expectBool("a pool with memory for another worker grows",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.workerMemoryMiB = 4096;
                       sizing.memoryHeadroomMiB = 4096;
                       return sizing;
                   }()),
                   true);
        expectBool("unknown headroom does not hold the pool back",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.workerMemoryMiB = 4096;
                       sizing.memoryHeadroomMiB = std::nullopt;
                       return sizing;
                   }()),
                   true);
        expectBool("the first worker is forked whatever the headroom",
                   shouldSpawnWorker([] {
                       PoolSizing sizing;
                       sizing.poolSize = 0;
                       sizing.maxWorkers = 8;
                       sizing.workerMemoryMiB = 4096;
                       sizing.memoryHeadroomMiB = 0;
                       return sizing;
                   }()),
                   true);

        expectBool("first worker is forked without waiting",
                   shouldSpawnWorker([] {
                       PoolSizing sizing;
                       sizing.poolSize = 0;
                       sizing.maxWorkers = 8;
                       return sizing;
                   }()),
                   true);
        expectBool("a backlog no worker can take grows the pool",
                   shouldSpawnWorker(busyBacklog()), true);
        expectBool("an idle worker takes the work instead of a new one",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.idleWorkers = 1;
                       return sizing;
                   }()),
                   false);
        expectBool("an empty queue does not grow the pool",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.queued = 0;
                       return sizing;
                   }()),
                   false);
        expectBool("the pool never exceeds its maximum", shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 8;
                       return sizing;
                   }()),
                   false);
        expectBool("a run shorter than the pool has cost does not grow it",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 6;
                       sizing.rampInterval = 2s;
                       return sizing; // 6 workers at 2s each, only 10s elapsed
                   }()),
                   false);
        expectBool("a run that outlasts the pool's cost grows it",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 4;
                       sizing.rampInterval = 2s;
                       return sizing; // 4 workers at 2s each, 10s elapsed
                   }()),
                   true);
        expectBool("the pool does not outrun the work seen through",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 3;
                       sizing.evaluatedDerivations = 2;
                       return sizing;
                   }()),
                   false);
        expectBool("each completed attribute earns at most one worker",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 2;
                       sizing.evaluatedDerivations = 2;
                       return sizing;
                   }()),
                   true);
        expectBool("an untimed run still grows as results come in",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 2;
                       sizing.evaluatedDerivations = 3;
                       sizing.rampInterval = 0s; // nothing timed yet
                       return sizing;
                   }()),
                   true);
        expectBool("a rising cost estimate stalls an already-grown pool",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 20;
                       sizing.maxWorkers = 64;
                       sizing.rampInterval = 2s;
                       return sizing;
                   }()),
                   false);
        expectBool("a maxed-out pool is not waiting on the ramp",
                   spawnPendingOnRamp([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 8;
                       return sizing;
                   }()),
                   false);
        expectBool("a rate-limited pool is waiting on the ramp",
                   spawnPendingOnRamp(busyBacklog()), true);
        // Walking the attribute tree produces thousands of results before the
        // first derivation, each one a symbol lookup costing almost nothing.
        // If those counted as evidence the pool would reach its ceiling before
        // anything had been evaluated or timed, which is the all-at-once
        // startup the ramp exists to prevent.
        expectBool("a huge backlog with nothing evaluated cannot grow the pool",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.queued = 10000;
                       sizing.poolSize = 1;
                       sizing.evaluatedDerivations = 0;
                       return sizing;
                   }()),
                   false);
        expectBool("the first derivation lets the pool grow",
                   shouldSpawnWorker([&] {
                       auto sizing = busyBacklog();
                       sizing.queued = 10000;
                       sizing.poolSize = 1;
                       sizing.evaluatedDerivations = 1;
                       return sizing;
                   }()),
                   true);
        // Only a result can lift the evidence bound, so a caller told it is
        // waiting on the clock would spin instead of waiting for its workers.
        expectBool("a pool short of evidence is not waiting on the ramp",
                   spawnPendingOnRamp([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 3;
                       sizing.evaluatedDerivations = 2;
                       return sizing;
                   }()),
                   false);
        expectBool("the wait is until the run outlasts the pool's cost",
                   timeUntilSpawnAllowed([&] {
                       auto sizing = busyBacklog();
                       sizing.poolSize = 6;
                       sizing.rampInterval = 2s;
                       return sizing;
                   }()) == std::chrono::seconds(2),
                   true);
        expectBool("no wait once growing is already allowed",
                   timeUntilSpawnAllowed(busyBacklog()) ==
                       std::chrono::steady_clock::duration::zero(),
                   true);

        // A worker's startup cost is what its first attribute took beyond an
        // ordinary one, so the ramp slows down as expensive workers are seen.
        WorkerCostModel model;
        expectBool("nothing measured yet leaves the pool free to move",
                   model.rampInterval() == WorkerCostModel::Duration::zero(),
                   true);
        // The first worker has no warm one to compare against, so all of its
        // time to a first derivation counts as what a worker costs.
        model.recordFirstResult(3s);
        expectBool("a first worker's whole delay is its startup cost",
                   model.rampInterval() == std::chrono::seconds(3), true);
        model.recordAttr(1s);
        model.recordAttr(1s);
        model.recordFirstResult(5s);
        expectBool("startup cost is the excess over a warm evaluation",
                   model.rampInterval() == std::chrono::seconds(4), true);
        model.recordFirstResult(1s);
        expectBool("a cheaper worker does not lower the estimate",
                   model.rampInterval() == std::chrono::seconds(4), true);
    }

    {
        std::vector<std::string> required = {"--flake", ".", "--system",
                                             "x86_64-linux"};
        auto withFlags = [&](const std::vector<std::string> & extra) {
            auto arguments = required;
            arguments.insert(arguments.end(), extra.begin(), extra.end());
            return arguments;
        };

        expectBool("dependency edges are reported unless declined",
                   parse(required).dependencies, true);
        expectBool("--no-dependencies declines them",
                   parse(withFlags({"--no-dependencies"})).dependencies, false);
        expectBool("import-from-derivation is allowed unless declined",
                   parse(required).importFromDerivation, true);
        expectBool("--no-import-from-derivation forbids it",
                   parse(withFlags({"--no-import-from-derivation"}))
                       .importFromDerivation,
                   false);
        expectBool("a remote git ref is fetched shallow unless declined",
                   parse(required).shallow, true);
        expectBool("--no-shallow asks for the whole history",
                   parse(withFlags({"--no-shallow"})).shallow, false);
        expectBool("no --workers leaves the ceiling to the machine",
                   parse(required).workers.has_value(), false);
        expectBool("--workers sets the ceiling",
                   parse(withFlags({"--workers", "6"})).workers ==
                       std::optional<std::size_t>(6),
                   true);

        // A zero is a mistake, not a second meaning for either flag.
        // Asking for the usage text is answered, not refused, so that --help
        // can succeed on stdout instead of being reported as a failure.
        expectBool("--help asks for the usage text", asksForHelp({"--help"}),
                   true);
        expectBool("-h asks for the usage text", asksForHelp({"-h"}), true);
        expectBool("--help is not an error", rejects({"--help"}), false);

        expectBool("--workers 0 is rejected",
                   rejects(withFlags({"--workers", "0"})), true);
        expectBool("--max-memory-size 0 is rejected",
                   rejects(withFlags({"--max-memory-size", "0"})), true);
        expectBool("a negative count is rejected",
                   rejects(withFlags({"--workers", "-1"})), true);
        // Leading whitespace used to hide a negation, which then wrapped to
        // about 1.8e19 and left the pool with no ceiling at all.
        expectBool("a negative count behind whitespace is rejected",
                   rejects(withFlags({"--workers", " -1"})), true);
        expectBool("a count behind whitespace is rejected",
                   rejects(withFlags({"--workers", " 4"})), true);
        expectBool("an explicitly signed count is rejected",
                   rejects(withFlags({"--workers", "+4"})), true);
        expectBool("a negative memory ceiling behind whitespace is rejected",
                   rejects(withFlags({"--max-memory-size", " -1"})), true);
        expectBool("a non-numeric count is rejected",
                   rejects(withFlags({"--workers", "six"})), true);
        expectBool("trailing characters are rejected",
                   rejects(withFlags({"--workers", "6x"})), true);
        expectBool("--flake is required", rejects({"--system", "x86_64-linux"}),
                   true);
        expectBool("--system is required", rejects({"--flake", "."}), true);
        expectBool("an unknown flag is rejected",
                   rejects(withFlags({"--log-format", "internal-json"})), true);

        using Paths = std::vector<AttrPath>;
        expectBool("without --only-evaluate every output is evaluated",
                   parse(required).onlyEvaluate == std::nullopt, true);
        expectBool(
            "each --only-evaluate adds a path",
            parse(withFlags({"--only-evaluate", "packages.x86_64-linux.a",
                             "--only-evaluate", "formatter.x86_64-linux"}))
                    .onlyEvaluate ==
                std::optional<Paths>(Paths{{"packages", "x86_64-linux", "a"},
                                           {"formatter", "x86_64-linux"}}),
            true);
        expectBool("without --do-not-evaluate nothing is left out",
                   parse(required).doNotEvaluate.empty(), true);
        expectBool(
            "each --do-not-evaluate adds a path",
            parse(withFlags({"--do-not-evaluate", "checks.x86_64-linux.slow",
                             "--do-not-evaluate",
                             "packages.x86_64-linux.\"a.b\""}))
                    .doNotEvaluate ==
                Paths{{"checks", "x86_64-linux", "slow"},
                      {"packages", "x86_64-linux", "a.b"}},
            true);
        expectBool("an invalid attribute path is rejected",
                   rejects(withFlags({"--only-evaluate", "packages..a"})),
                   true);
        expectBool("--only-evaluate needs a value",
                   rejects(withFlags({"--only-evaluate"})), true);
    }

    {
        // Whether parsing this attribute path was rejected.
        auto pathRejects = [](const std::string & text) {
            try {
                parseAttrPath(text);
                return false;
            } catch (const std::exception &) {
                return true;
            }
        };

        expectBool("plain components are split at dots",
                   parseAttrPath("packages.x86_64-linux.hello") ==
                       AttrPath{"packages", "x86_64-linux", "hello"},
                   true);
        expectBool("a single component is a path",
                   parseAttrPath("packages") == AttrPath{"packages"}, true);
        expectBool("a quoted component keeps its dots",
                   parseAttrPath("packages.x86_64-linux.\"foo.bar\"") ==
                       AttrPath{"packages", "x86_64-linux", "foo.bar"},
                   true);
        expectBool("a quoted component can be followed by more",
                   parseAttrPath("\"a.b\".c") == AttrPath{"a.b", "c"}, true);
        expectBool("escapes in a quoted component are decoded",
                   parseAttrPath("\"q\\\"b\\\\n\\nr\\rt\\t\"") ==
                       AttrPath{"q\"b\\n\nr\rt\t"},
                   true);
        expectBool("an empty quoted component is a name",
                   parseAttrPath("a.\"\"") == AttrPath{"a", ""}, true);

        expectBool("an empty path is rejected", pathRejects(""), true);
        expectBool("an empty component is rejected", pathRejects("a..b"),
                   true);
        expectBool("a leading dot is rejected", pathRejects(".a"), true);
        expectBool("a trailing dot is rejected", pathRejects("a."), true);
        expectBool("an unclosed quote is rejected", pathRejects("a.\"b"),
                   true);
        expectBool("a quote inside a name is rejected", pathRejects("a\"b\""),
                   true);
        expectBool("text after a closing quote is rejected",
                   pathRejects("\"a\"b"), true);
        expectBool("an unknown escape is rejected", pathRejects("\"a\\x\""),
                   true);
        expectBool("a path ending inside an escape is rejected",
                   pathRejects("\"a\\"), true);
    }

    {
        const std::optional<std::vector<AttrPath>> everything;
        const std::optional<std::vector<AttrPath>> onlyFoo =
            std::vector<AttrPath>{{"packages", "x86_64-linux", "foo"}};
        const std::vector<AttrPath> none;
        const std::vector<AttrPath> excludeBar = {
            {"packages", "x86_64-linux", "bar"}};

        expectBool("without restrictions everything is walked",
                   attrPathSelected({"checks", "x86_64-linux", "a"}, everything,
                                    none),
                   true);
        expectBool("the way to a wanted attribute is walked",
                   attrPathSelected({"packages"}, onlyFoo, none), true);
        expectBool("the system level on the way is walked",
                   attrPathSelected({"packages", "x86_64-linux"}, onlyFoo,
                                    none),
                   true);
        expectBool("a wanted attribute is walked",
                   attrPathSelected({"packages", "x86_64-linux", "foo"},
                                    onlyFoo, none),
                   true);
        expectBool("what is nested below a wanted attribute is walked",
                   attrPathSelected({"packages", "x86_64-linux", "foo", "bar"},
                                    onlyFoo, none),
                   true);
        expectBool("a sibling of a wanted attribute is not walked",
                   attrPathSelected({"packages", "x86_64-linux", "food"},
                                    onlyFoo, none),
                   false);
        expectBool("another output type is not walked",
                   attrPathSelected({"checks"}, onlyFoo, none), false);
        expectBool("nothing is walked when nothing is wanted",
                   attrPathSelected({"packages"}, std::vector<AttrPath>{},
                                    none),
                   false);
        expectBool("an excluded attribute is not walked",
                   attrPathSelected({"packages", "x86_64-linux", "bar"},
                                    everything, excludeBar),
                   false);
        expectBool("what is nested below an excluded attribute is not walked",
                   attrPathSelected({"packages", "x86_64-linux", "bar", "baz"},
                                    everything, excludeBar),
                   false);
        expectBool("the way to an excluded attribute is still walked",
                   attrPathSelected({"packages", "x86_64-linux"}, everything,
                                    excludeBar),
                   true);
        expectBool("exclusion wins over a wanted attribute",
                   attrPathSelected({"packages", "x86_64-linux", "foo"},
                                    onlyFoo,
                                    {{"packages", "x86_64-linux", "foo"}}),
                   false);
    }

    if (failures > 0) {
        fprintf(stderr, "%d assertion(s) failed\n", failures);
        return 1;
    }
    printf("all pure-helper assertions passed\n");
    return 0;
}
