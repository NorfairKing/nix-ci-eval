#include "coordinator.hh"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <nlohmann/json.hpp>

#include <nix/store/store-api.hh>
#include <nix/store/store-open.hh>
#include <nix/util/signals.hh>

#include "line_io.hh"
#include "nix_eval.hh"
#include "pure.hh"
#include "worker.hh"

namespace nixcieval {

namespace {

using nlohmann::json;

// A worker slot that crashes this many times before ever becoming ready aborts
// the whole run, to bound a startup crash loop (e.g. the flake makes evaluation
// segfault or get OOM-killed).
constexpr int kMaxStartupFailures = 3;

// How deep an attribute path may get before the walk refuses to go further.
// Real outputs sit three levels down (packages.<system>.<name>) and a flake
// that groups them nests a few more, so this is far past anything meaningful
// while still bounding a set that contains itself.
constexpr std::size_t kMaxAttrPathDepth = 12;

// How many reference queries one pass of the loop answers. Small enough that
// servicing a worker is never held up for long, large enough that the walk
// keeps pace with discovery.
constexpr int kEdgeQueriesPerPass = 64;

// An attribute waiting to be evaluated, with how each worker that already died
// holding it died. Carrying those with the work is what lets a retry be
// distinguished from a first attempt after the worker that had it is gone, and
// lets the error for an attribute that kept killing workers say how.
struct PendingAttr {
    std::vector<std::string> path;
    std::vector<std::string> deathCauses;
};

// How long a worker whose output has closed is given to finish exiting before
// it is killed. Its descriptors close as part of its exit, so it is normally
// reapable at once; the bound is for a worker that closed them and went on.
constexpr auto kExitGrace = std::chrono::seconds(1);

// A forked evaluation worker process and the parent-side pipe endpoints. Owns
// the process and the write descriptor; shutdown() (also run by the destructor)
// closes the pipe and reaps the child, so an exception anywhere in the run
// cannot orphan a child or leak a descriptor.
struct Worker {
    pid_t pid = -1;
    int toChildFd = -1; // parent -> child (write)
    std::unique_ptr<LineReader> fromChild;
    bool idle = false;
    // Whether this incarnation has reported "ready" at least once. A worker
    // that dies before its first "ready" crashed during startup.
    bool readySinceFork = false;
    // Consecutive startup crashes for this slot, carried across re-forks.
    int startupFailures = 0;
    // The attribute currently dispatched to this worker, if any. Used to
    // report an error if the worker dies mid-job.
    std::optional<PendingAttr> currentJob;
    // When this incarnation was forked, and when its current attribute was
    // dispatched, so the run can measure what workers and attributes cost.
    std::chrono::steady_clock::time_point forkedAt;
    std::chrono::steady_clock::time_point jobStartedAt;
    // Whether this incarnation has evaluated a derivation. Reaching its first
    // one also pays the worker's startup cost, which is what sizes the pool.
    bool producedADerivation = false;

    Worker() = default;
    ~Worker() { shutdown(); }

    Worker(const Worker &) = delete;
    Worker & operator=(const Worker &) = delete;
    Worker(Worker && other) noexcept { *this = std::move(other); }
    Worker & operator=(Worker && other) noexcept {
        if (this != &other) {
            shutdown();
            pid = other.pid;
            toChildFd = other.toChildFd;
            fromChild = std::move(other.fromChild);
            idle = other.idle;
            readySinceFork = other.readySinceFork;
            startupFailures = other.startupFailures;
            currentJob = std::move(other.currentJob);
            forkedAt = other.forkedAt;
            jobStartedAt = other.jobStartedAt;
            producedADerivation = other.producedADerivation;
            other.pid = -1;
            other.toChildFd = -1;
        }
        return *this;
    }

    // Close the pipe to the worker and wait for it to exit. Idempotent.
    void shutdown() {
        if (toChildFd >= 0) {
            close(toChildFd);
            toChildFd = -1;
        }
        fromChild.reset();
        if (pid > 0) {
            int status = 0;
            // Retrying is what keeps the child from being left a zombie for
            // the rest of the run when a signal lands mid-wait.
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            pid = -1;
        }
    }
};

// Reap a worker whose output has closed and say how it ended, worded as
// describeWorkerExit words it.
std::string reapExitedWorker(Worker & worker) {
    if (worker.pid <= 0) {
        return "exited unexpectedly";
    }
    auto deadline = std::chrono::steady_clock::now() + kExitGrace;
    while (true) {
        int status = 0;
        pid_t reaped = waitpid(worker.pid, &status, WNOHANG);
        if (reaped == worker.pid) {
            worker.pid = -1;
            return describeWorkerExit(status);
        }
        if (reaped < 0 && errno != EINTR) {
            return "exited unexpectedly";
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // Leaves the pid for the caller to kill and reap.
            return "closed its output without exiting";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Fork one worker process. The child runs the evaluation loop and never
// returns; the parent keeps the pipe endpoints. 'inheritedFds' are the
// parent-side pipe descriptors of the other workers, which the child must
// close so it does not keep their pipes open.
Worker forkWorker(const Args & args, const std::vector<int> & inheritedFds) {
    int toChild[2];
    int fromChild[2];
    if (pipe(toChild) != 0) {
        throw std::runtime_error(std::string("pipe failed: ") +
                                 std::strerror(errno));
    }
    if (pipe(fromChild) != 0) {
        close(toChild[0]);
        close(toChild[1]);
        throw std::runtime_error(std::string("pipe failed: ") +
                                 std::strerror(errno));
    }

    pid_t parentPid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        close(toChild[0]);
        close(toChild[1]);
        close(fromChild[0]);
        close(fromChild[1]);
        throw std::runtime_error(std::string("fork failed: ") +
                                 std::strerror(errno));
    }
    if (pid == 0) {
        // Child.
        //
        // Die with the coordinator. Without this a worker whose parent was
        // killed keeps evaluating, holding a core and its whole heap, long
        // after the caller believes the run is over. The getppid check closes
        // the window where the parent died before prctl was reached.
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parentPid) {
            _Exit(1);
        }
        // Nix blocks SIGINT, SIGTERM and friends and services them on a thread
        // of its own. A forked child inherits the mask but not the thread, so
        // leaving it in place would give the worker signals it has blocked and
        // nothing to act on them, and nothing short of SIGKILL could stop it.
        sigset_t empty;
        sigemptyset(&empty);
        pthread_sigmask(SIG_SETMASK, &empty, nullptr);
        // Keep a closed pipe a write error rather than a death, as it is in
        // the coordinator.
        signal(SIGPIPE, SIG_IGN);
        close(toChild[1]);
        close(fromChild[0]);
        for (int fd : inheritedFds) {
            close(fd);
        }
        runWorker(args, fromChild[1], toChild[0]);
        // runWorker never returns.
    }

    // Parent.
    close(toChild[0]);
    close(fromChild[1]);
    Worker worker;
    worker.pid = pid;
    worker.toChildFd = toChild[1];
    worker.fromChild = std::make_unique<LineReader>(fromChild[0]);
    worker.forkedAt = std::chrono::steady_clock::now();
    return worker;
}

// Emit one public NDJSON line, tagged with what kind of line it is so that a
// consumer dispatches on the tag rather than guessing from which fields happen
// to be present. Replaces the internal protocol tag, which is not the same
// vocabulary. Consumes its argument to avoid copying the (potentially large)
// record.
void emit(const char * type, json && line) {
    line.erase("t");
    line["type"] = type;
    std::string rendered = dumpLossy(line);
    rendered.push_back('\n');
    // A consumer that has gone away, or a full disk, must not look like a
    // flake with nothing in it. Unwritten output is the one failure this tool
    // cannot report through its output, so it says so on stderr and stops.
    // Workers die with the coordinator, so exiting here strands nothing.
    if (fwrite(rendered.data(), 1, rendered.size(), stdout) !=
            rendered.size() ||
        fflush(stdout) != 0) {
        fprintf(stderr, "nix-ci-eval: cannot write results: %s\n",
                std::strerror(errno));
        std::_Exit(1);
    }
}

std::optional<std::string> readSmallFile(const std::string & path) {
    std::ifstream file(path);
    if (!file) {
        return std::nullopt;
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

// How much memory is left before the tightest of this process's limits: the
// machine's, and each one up its cgroup ancestry. Nothing if none of them can
// be read.
//
// Inside a cgroup namespace only the cgroups below its root are visible, so a
// limit above them is missed; the machine's MemAvailable still bounds it.
std::optional<std::size_t> readMemoryHeadroomMiB() {
    std::optional<std::size_t> tightest;
    auto consider = [&](std::optional<std::size_t> headroom) {
        if (headroom && (!tightest || *headroom < *tightest)) {
            tightest = headroom;
        }
    };
    if (auto meminfo = readSmallFile("/proc/meminfo")) {
        consider(memAvailableMiB(*meminfo));
    }
    auto procSelfCgroup = readSmallFile("/proc/self/cgroup");
    auto path = procSelfCgroup ? cgroupV2Path(*procSelfCgroup) : std::nullopt;
    if (path) {
        for (const auto & cgroup : cgroupAncestry(*path)) {
            std::string dir = "/sys/fs/cgroup" + cgroup;
            auto max = readSmallFile(dir + "/memory.max");
            auto current = readSmallFile(dir + "/memory.current");
            auto stat = readSmallFile(dir + "/memory.stat");
            if (max && current && stat) {
                consider(cgroupHeadroomMiB(*max, *current, *stat));
            }
        }
    }
    return tightest;
}

// A process's resident size in MiB, or 0 if it cannot be read, which makes
// the process claim its full ceiling rather than none of it.
std::size_t residentMiBOf(pid_t pid) {
    auto statm = readSmallFile("/proc/" + std::to_string(pid) + "/statm");
    long pageSize = sysconf(_SC_PAGESIZE);
    if (!statm || pageSize <= 0) {
        return 0;
    }
    return residentMiBFromStatm(*statm, static_cast<std::size_t>(pageSize));
}

// The ceiling on the worker pool. How many of these are actually forked is
// decided during the run by shouldSpawnWorker.
std::size_t maxWorkerCount(const Args & args) {
    if (args.workers) {
        return *args.workers;
    }
    unsigned hardware = std::thread::hardware_concurrency();
    return hardware == 0 ? 1 : hardware;
}

// Report the edges an EdgeDiscovery has just worked out, one line per
// depending attribute.
//
// An attribute can appear in several dependency lines over a run: an edge is
// reported as soon as both of its ends are known, rather than held back until
// everything that attribute depends on has been found. A consumer therefore
// merges the lines for an attribute rather than taking the last one as its
// answer.
void emitEdges(const std::vector<OutputEdge> & edges) {
    std::map<AttrPath, std::vector<AttrPath>> byFrom;
    for (const auto & edge : edges) {
        byFrom[edge.from].push_back(edge.to);
    }
    for (auto & [from, to] : byFrom) {
        json line;
        line["attrPath"] = from;
        line["dependencies"] = std::move(to);
        emit("dependency", std::move(line));
    }
}

} // namespace

int runCoordinator(const Args & args) {
    initNixRuntime(args);

    std::size_t maxWorkers = maxWorkerCount(args);
    // A deque rather than a vector: the poll loop and the crash handler both
    // hold Worker references across a fork, and growing a deque leaves those
    // references valid.
    std::deque<Worker> workers;

    // The parent-side pipe descriptors of every live worker, so a newly forked
    // child can close the ones that are not its own.
    auto liveFdsExcept = [&](const Worker * skip) {
        std::vector<int> fds;
        for (const auto & worker : workers) {
            if (&worker == skip) {
                continue;
            }
            if (worker.toChildFd >= 0) {
                fds.push_back(worker.toChildFd);
            }
            if (worker.fromChild) {
                fds.push_back(worker.fromChild->fd());
            }
        }
        return fds;
    };

    std::deque<PendingAttr> todo;
    todo.push_back(PendingAttr{}); // the discovery root
    std::size_t active = 0;

    WorkerCostModel costModel;
    std::size_t evaluatedDerivations = 0;
    auto runStartedAt = std::chrono::steady_clock::now();

    // The largest a worker has been seen to get in this run. A worker checks
    // its ceiling only between attributes, so one attribute can take it well
    // past it, and how far is a property of the flake.
    std::size_t largestWorkerMiB = 0;
    // The headroom that last held the pool back, until the pool next grows,
    // so that the wait for memory is not mistaken for a wait on the clock.
    std::optional<std::size_t> blockingHeadroomMiB;
    // When the headroom that is holding the pool back was measured.
    std::chrono::steady_clock::time_point blockedSince;

    // The pool state as the sizing policy sees it right now.
    auto poolSizing = [&]() {
        PoolSizing sizing;
        sizing.queued = todo.size();
        sizing.poolSize = workers.size();
        sizing.idleWorkers = static_cast<std::size_t>(
            std::count_if(workers.begin(), workers.end(),
                          [](const Worker & worker) { return worker.idle; }));
        sizing.evaluatedDerivations = evaluatedDerivations;
        sizing.maxWorkers = maxWorkers;
        sizing.elapsed = std::chrono::steady_clock::now() - runStartedAt;
        sizing.rampInterval = costModel.rampInterval();
        sizing.workerMemoryMiB = std::max(args.maxMemoryMiB, largestWorkerMiB);
        sizing.memoryHeadroomMiB = blockingHeadroomMiB;
        return sizing;
    };

    // Measure the memory left for one more worker. Kept out of poolSizing
    // because it reads a file per cgroup and per worker, and is only needed at
    // the moment the pool would otherwise grow, rather than on every pass.
    auto measureMemory = [&](PoolSizing & sizing) {
        std::vector<std::size_t> residentMiBs;
        for (const auto & worker : workers) {
            if (worker.pid > 0) {
                residentMiBs.push_back(residentMiBOf(worker.pid));
                largestWorkerMiB =
                    std::max(largestWorkerMiB, residentMiBs.back());
            }
        }
        sizing.workerMemoryMiB = std::max(args.maxMemoryMiB, largestWorkerMiB);
        sizing.memoryHeadroomMiB = std::nullopt;
        if (auto headroom = readMemoryHeadroomMiB()) {
            sizing.memoryHeadroomMiB = unclaimedHeadroomMiB(
                *headroom, sizing.workerMemoryMiB, residentMiBs);
        }
    };

    auto growPool = [&]() {
        auto sizing = poolSizing();
        // Everything but memory first, with whatever headroom held the pool
        // back last time left out, so that only a fresh measurement decides.
        sizing.memoryHeadroomMiB = std::nullopt;
        if (!shouldSpawnWorker(sizing)) {
            return;
        }
        auto now = std::chrono::steady_clock::now();
        if (blockingHeadroomMiB && !shouldRemeasureMemory(now - blockedSince)) {
            return;
        }
        measureMemory(sizing);
        if (!shouldSpawnWorker(sizing)) {
            blockingHeadroomMiB = sizing.memoryHeadroomMiB;
            blockedSince = now;
            return;
        }
        blockingHeadroomMiB = std::nullopt;
        workers.push_back(forkWorker(args, liveFdsExcept(nullptr)));
    };

    // When memory was last looked at for running short.
    auto shortageCheckedAt = std::chrono::steady_clock::now();

    // Stop the largest worker if memory is running short, handing its
    // attribute to another, and keep the pool from growing back.
    //
    // The largest, because freeing the most memory at once is what keeps the
    // processes under the same limit from stalling, at the cost of the
    // progress it made on its attribute.
    //
    // The ceiling comes down with the pool because whatever filled the
    // memory, a neighbour or this pool's own workers, is usually still
    // there. Growing back would be judged on a measurement taken right after
    // the shed, which shows the room this worker leaves as free.
    auto shedIfMemoryShort = [&]() {
        auto now = std::chrono::steady_clock::now();
        if (workers.size() <= 1 ||
            !shouldRemeasureMemory(now - shortageCheckedAt)) {
            return;
        }
        shortageCheckedAt = now;
        if (!shouldShedWorker(workers.size(), readMemoryHeadroomMiB())) {
            return;
        }
        auto largest = workers.end();
        std::size_t largestMiB = 0;
        for (auto it = workers.begin(); it != workers.end(); ++it) {
            if (it->pid <= 0) {
                continue;
            }
            std::size_t resident = residentMiBOf(it->pid);
            if (largest == workers.end() || resident > largestMiB) {
                largest = it;
                largestMiB = resident;
            }
        }
        if (largest == workers.end()) {
            return;
        }
        largestWorkerMiB = std::max(largestWorkerMiB, largestMiB);
        if (largest->currentJob) {
            // Not a death: the attribute did nothing to deserve one, so it
            // keeps the retries it has.
            todo.push_front(std::move(*largest->currentJob));
            largest->currentJob.reset();
            if (active > 0) {
                active--;
            }
        }
        kill(largest->pid, SIGKILL);
        // Erasing reaps it, so its memory is free before the pool next
        // measures.
        workers.erase(largest);
        maxWorkers = workers.size();
        fprintf(stderr,
                "nix-ci-eval: memory is running short, so stopped an "
                "evaluation worker of %zu MiB, leaving at most %zu\n",
                largestMiB, maxWorkers);
    };

    // (attr, drvPath) of every kept output, for optional dependency discovery.
    // Edges are worked out as the run goes, in the coordinator time that is
    // otherwise spent waiting on workers, so each one is reported as soon as
    // both of its ends are known.
    EdgeDiscovery edgeDiscovery;
    // Cleared if the store turns out to be unreadable, so the run reports what
    // it can rather than stopping.
    bool wantEdges = args.dependencies;
    // Opened on first use and only when edges are wanted, so a run that does
    // not ask for them never opens a store at all.
    std::shared_ptr<nix::Store> edgeStore;
    bool fatal = false;
    std::string fatalMessage;

    // Every worker reports the inputs it sees arrive, so several can report
    // the same one.
    std::set<std::string> emittedInputs;
    auto emitInput = [&](std::string storePath) {
        if (emittedInputs.insert(storePath).second) {
            emit("input", json{{"storePath", std::move(storePath)}});
        }
    };

    auto dispatch = [&]() {
        for (auto & worker : workers) {
            if (todo.empty()) {
                break;
            }
            if (!worker.idle) {
                continue;
            }
            auto pending = std::move(todo.front());
            todo.pop_front();
            json request;
            request["do"] = pending.path;
            worker.idle = false;
            worker.currentJob = std::move(pending);
            worker.jobStartedAt = std::chrono::steady_clock::now();
            active++;
            writeLine(worker.toChildFd, dumpLossy(request));
        }
    };

    auto handleLine = [&](Worker & worker, const std::string & raw) {
        json message = json::parse(raw);
        std::string kind = message.at("t");

        if (kind == "ready") {
            worker.idle = true;
            worker.readySinceFork = true;
            return;
        }
        if (kind == "restart") {
            worker.shutdown();
            worker = forkWorker(args, liveFdsExcept(&worker));
            return;
        }
        if (kind == "fatal") {
            fatal = true;
            fatalMessage = message.value("error", "worker failed");
            return;
        }
        if (kind == "inputs") {
            for (auto & storePath :
                 message.at("storePaths").get<std::vector<std::string>>()) {
                emitInput(std::move(storePath));
            }
            return;
        }

        // A job result: the dispatched attribute is done. Time it only if it
        // answers something actually dispatched, so a stray result cannot pass
        // an unset start time off as an enormous evaluation and stall the pool.
        auto now = std::chrono::steady_clock::now();
        if (kind == "job") {
            evaluatedDerivations++;
        }
        if (kind == "job" && worker.currentJob) {
            if (worker.producedADerivation) {
                costModel.recordAttr(now - worker.jobStartedAt);
            } else {
                // A worker's first derivation also paid for loading the flake
                // and forcing the shared evaluation substrate, which together
                // are what another worker would cost. Timing only later ones
                // as ordinary work is what keeps that cost visible: a pool
                // that starts up all at once has no warm worker to compare
                // against, and averaging the two together would hide it.
                costModel.recordFirstResult(now - worker.forkedAt);
                worker.producedADerivation = true;
            }
        }
        worker.currentJob.reset();
        if (active > 0) {
            active--;
        }

        if (kind == "children") {
            auto base = message.at("attrPath").get<std::vector<std::string>>();
            if (base.size() >= kMaxAttrPathDepth) {
                // An attribute set that contains itself, directly or through a
                // flake that re-exports its own outputs, would otherwise be
                // walked forever: every level looks like new work, so the
                // queue never empties and the same derivation is reported
                // under endlessly lengthening paths. Depth is the one bound
                // that holds whatever shape the cycle takes.
                nlohmann::json tooDeep;
                tooDeep["attrPath"] = base;
                tooDeep["error"] =
                    "attribute path is nested more than " +
                    std::to_string(kMaxAttrPathDepth) +
                    " levels deep; refusing to recurse further, which usually "
                    "means an attribute set contains itself";
                emit("error", std::move(tooDeep));
                return;
            }
            for (const auto & child :
                 message.at("children").get<std::vector<std::string>>()) {
                auto childPath = base;
                childPath.push_back(child);
                if (!attrPathSelected(childPath, args.onlyEvaluate,
                                      args.doNotEvaluate)) {
                    continue;
                }
                todo.push_back(PendingAttr{std::move(childPath), {}});
            }
            return;
        }
        if (kind == "ignore") {
            return;
        }
        if (kind == "error") {
            emit("error", std::move(message));
            return;
        }
        if (kind == "job") {
            auto attrPath =
                message.at("attrPath").get<std::vector<std::string>>();
            auto drvPath = message.at("drvPath").get<std::string>();
            // The job goes out before the edges its arrival makes known,
            // because those edges name it: a consumer told to order a build
            // against an attribute it has not been told about yet has nothing
            // to attach the edge to, and drops it.
            emit("job", std::move(message));
            if (wantEdges) {
                emitEdges(edgeDiscovery.addOutput(attrPath, drvPath));
            }
            return;
        }
    };

    // Handle a worker that died or produced unusable output: report its
    // in-flight attribute as an error, then either re-fork it or, if it keeps
    // crashing before ever becoming ready, abort the whole run.
    auto handleWorkerDeath = [&](Worker & worker, const std::string & reason) {
        if (worker.currentJob) {
            int attemptsSoFar =
                static_cast<int>(worker.currentJob->deathCauses.size());
            worker.currentJob->deathCauses.push_back(reason);
            if (shouldRetryAfterWorkerDeath(attemptsSoFar)) {
                auto retry = std::move(*worker.currentJob);
                // To the front: whatever killed the worker is more likely to
                // be reproduced while the run still looks the way it did, and
                // finding out sooner keeps a doomed attribute from being
                // retried at the very end of an otherwise finished run.
                todo.push_front(std::move(retry));
            } else {
                json err;
                err["attrPath"] = worker.currentJob->path;
                err["error"] =
                    workerDeathsError(worker.currentJob->deathCauses);
                emit("error", std::move(err));
            }
            worker.currentJob.reset();
            if (active > 0) {
                active--;
            }
        }

        int failures = worker.readySinceFork ? 0 : worker.startupFailures + 1;
        if (failures >= kMaxStartupFailures) {
            fatal = true;
            fatalMessage =
                "an evaluation worker repeatedly crashed during startup; the "
                "last one " +
                reason;
            return;
        }

        if (worker.pid > 0) {
            // Ensure the worker is really gone so shutdown() cannot block.
            kill(worker.pid, SIGKILL);
        }
        worker.shutdown();
        worker = forkWorker(args, liveFdsExcept(&worker));
        worker.startupFailures = failures;
    };

    // How long to wait for worker output before reconsidering the pool size.
    //
    // Never waits indefinitely: a termination signal is consumed by Nix's
    // signal-handler thread rather than interrupting poll(), so the loop has to
    // come back around on its own to notice it. This bound is what makes the
    // tool answer a SIGTERM while its workers are busy. It also keeps the ramp
    // wait, which is measured and could in principle be enormous, from
    // overflowing the int poll() takes.
    const int maxPollMs = 1000;
    auto pollTimeoutMs = [&]() -> int {
        auto sizing = poolSizing();
        if (!spawnPendingOnRamp(sizing)) {
            return maxPollMs;
        }
        auto remaining = timeUntilSpawnAllowed(sizing);
        auto millis =
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
        // Round a sub-millisecond wait up rather than down: truncating it to
        // zero would spin on poll() until the clock caught up.
        if (remaining > std::chrono::steady_clock::duration::zero() &&
            millis == std::chrono::milliseconds::zero()) {
            return 1;
        }
        if (millis.count() >= maxPollMs) {
            return maxPollMs;
        }
        return static_cast<int>(millis.count());
    };

    // Answer a bounded number of reference queries, so the loop keeps
    // servicing workers rather than disappearing into a closure walk. The
    // coordinator is idle most of a run, waiting on evaluation, which is the
    // time this uses.
    auto stepEdges = [&](int budget) {
        if (!wantEdges) {
            return;
        }
        for (int i = 0; i < budget; i++) {
            auto query = edgeDiscovery.nextQuery();
            if (!query) {
                return;
            }
            if (!edgeStore) {
                try {
                    edgeStore = nix::openStore();
                } catch (const std::exception & e) {
                    // Without a store there are no edges to report. Say so
                    // once, rather than leaving a consumer to read their
                    // absence as "this flake has none".
                    fprintf(stderr,
                            "nix-ci-eval: cannot read dependencies: %s\n",
                            e.what());
                    wantEdges = false;
                    return;
                }
            }
            std::vector<std::string> references;
            try {
                auto info =
                    edgeStore->queryPathInfo(edgeStore->parseStorePath(*query));
                references.reserve(info->references.size());
                for (const auto & reference : info->references) {
                    references.push_back(edgeStore->printStorePath(reference));
                }
            } catch (const std::exception &) {
                // A path that cannot be queried is a leaf.
            }
            emitEdges(edgeDiscovery.provideReferences(*query, references));
        }
    };

    while (true) {
        // Nix.s signal-handler thread turns SIGINT and SIGTERM into this flag
        // rather than letting them reach us directly, so asking is the only
        // way to find out. Without it the tool runs to completion no matter
        // what its caller sends, which for anything running under a timeout
        // means being escalated to SIGKILL and leaving workers behind.
        if (nix::isInterrupted()) {
            fatal = true;
            fatalMessage = "interrupted";
            break;
        }
        shedIfMemoryShort();
        growPool();
        dispatch();
        stepEdges(kEdgeQueriesPerPass);
        if (todo.empty() && active == 0) {
            break;
        }

        std::vector<pollfd> pollfds;
        std::vector<Worker *> pollWorkers;
        for (auto & worker : workers) {
            if (worker.fromChild) {
                pollfds.push_back({worker.fromChild->fd(), POLLIN, 0});
                pollWorkers.push_back(&worker);
            }
        }

        int ready = poll(pollfds.data(), pollfds.size(), pollTimeoutMs());
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("poll failed: ") +
                                     std::strerror(errno));
        }
        if (ready == 0) {
            // Timed out waiting for the ramp; go around to grow the pool.
            continue;
        }

        for (std::size_t i = 0; i < pollfds.size(); i++) {
            if ((pollfds[i].revents &
                 (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) {
                continue;
            }
            Worker * worker = pollWorkers[i];
            do {
                std::string line;
                try {
                    line = worker->fromChild->readLine();
                } catch (const LineTooLong &) {
                    handleWorkerDeath(*worker, "produced an oversized message");
                    break;
                }
                if (line.empty()) {
                    handleWorkerDeath(*worker, reapExitedWorker(*worker));
                    break;
                }
                try {
                    handleLine(*worker, line);
                } catch (const std::exception &) {
                    // A malformed or partial line means the worker crashed
                    // mid-write; treat it like an unexpected exit.
                    handleWorkerDeath(*worker, "produced malformed output");
                    break;
                }
                if (fatal) {
                    break;
                }
            } while (worker->fromChild && worker->fromChild->hasBufferedLine());
        }

        if (fatal) {
            break;
        }
    }

    for (auto & worker : workers) {
        if (worker.toChildFd >= 0) {
            writeLine(worker.toChildFd, R"({"exit":true})");
        }
    }
    // A worker may still be mid-evaluation and will not read the exit command
    // until it finishes, so shutdown()'s blocking waitpid would wait out a
    // whole evaluation. That is not only the fatal path: the pool can have
    // grown a worker that is still loading the flake while the others drained
    // the queue, and waiting for it would hold every result back for no
    // reason. Workers keep nothing that needs flushing, so kill them all.
    for (auto & worker : workers) {
        if (worker.pid > 0) {
            kill(worker.pid, SIGKILL);
        }
    }
    for (auto & worker : workers) {
        worker.shutdown();
    }

    if (fatal) {
        fprintf(stderr, "nix-ci-eval: %s\n", fatalMessage.c_str());
        return 1;
    }

    // Whatever the interleaved passes did not get to. Most of the walk is
    // usually already done by here, since it ran in the time the coordinator
    // spent waiting on workers.
    while (wantEdges && !edgeDiscovery.done()) {
        stepEdges(1024);
    }

    // Any a worker fetched without living to report it.
    for (auto & storePath : fetchedInputs(args)) {
        emitInput(std::move(storePath));
    }

    // Say that the stream is complete, as its last act.
    //
    // Nothing else can say it. An output with no dependencies emits no edge,
    // and --no-dependencies emits none at all, so a consumer cannot tell a
    // finished run from one whose output was cut off partway: both simply
    // stop. Reaching this line is the only proof that everything the run was
    // going to report has been reported.
    emit("done", json::object());

    return 0;
}

} // namespace nixcieval
