#include "pure.hh"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <sys/wait.h>

namespace nixcieval {

void WorkerCostModel::recordAttr(Duration duration) {
    attrTotal_ += duration;
    attrCount_++;
}

void WorkerCostModel::recordFirstResult(Duration delay) {
    // Everything the worker spent beyond an ordinary attribute is what its
    // existence cost: process startup, loading the flake, and forcing the
    // shared evaluation substrate.
    Duration startup = delay - meanAttr();
    if (startup > startupCost_) {
        startupCost_ = startup;
    }
}

WorkerCostModel::Duration WorkerCostModel::rampInterval() const {
    // Zero until a worker has produced a derivation. A warm evaluation can
    // only be recorded on a worker that already produced one, so there is
    // never a mean attribute time to fall back on while this is unset.
    return startupCost_;
}

WorkerCostModel::Duration WorkerCostModel::meanAttr() const {
    if (attrCount_ == 0) {
        return Duration::zero();
    }
    return attrTotal_ / attrCount_;
}

namespace {

// Whether the pool is still small enough to be justified by what the run has
// watched complete. This is the only brake during the opening moments, before
// any derivation has been timed, so it is deliberately the strict one: a flake
// begins by expanding a handful of attribute sets, which complete in
// milliseconds and say nothing about what evaluating it actually costs.
bool withinEvidenceBound(const PoolSizing & sizing) {
    return sizing.poolSize <= sizing.evaluatedDerivations;
}

// Whether the memory left could hold one more worker at its ceiling. Unknown
// headroom does not hold the pool back, so that a machine whose limits cannot
// be read behaves as it did before they were.
bool withinMemoryHeadroom(const PoolSizing & sizing) {
    return !sizing.memoryHeadroomMiB ||
           *sizing.memoryHeadroomMiB >= sizing.workerMemoryMiB;
}

} // namespace

bool spawnPendingOnRamp(const PoolSizing & sizing) {
    return sizing.poolSize > 0 && sizing.poolSize < sizing.maxWorkers &&
           sizing.queued > 0 && sizing.idleWorkers == 0 &&
           // Waiting on the evidence bound is not waiting on the clock: only
           // another result can lift it, and that arrives as worker output.
           withinEvidenceBound(sizing) &&
           // Nor is waiting on memory: it is freed by workers finishing or
           // being recycled, and by neighbours, none of which the clock
           // predicts, so it is looked at again as the loop comes around.
           withinMemoryHeadroom(sizing);
}

std::chrono::steady_clock::duration
timeUntilSpawnAllowed(const PoolSizing & sizing) {
    auto earliest =
        sizing.rampInterval * static_cast<std::int64_t>(sizing.poolSize);
    if (earliest <= sizing.elapsed) {
        return std::chrono::steady_clock::duration::zero();
    }
    return earliest - sizing.elapsed;
}

bool shouldSpawnWorker(const PoolSizing & sizing) {
    if (sizing.poolSize >= sizing.maxWorkers) {
        return false;
    }
    // Nothing has been forked yet, and it takes a worker to discover the
    // attributes that would justify forking more.
    if (sizing.poolSize == 0) {
        return true;
    }
    if (!spawnPendingOnRamp(sizing)) {
        return false;
    }
    return timeUntilSpawnAllowed(sizing) ==
           std::chrono::steady_clock::duration::zero();
}

std::vector<AttrPath> outputDependenciesFor(
    const AttrPath & attr, const std::string & drvPath,
    const std::map<std::string, std::vector<std::string>> & references,
    const std::map<std::string, AttrPath> & drvPathToAttr) {
    // Depth-first walk of this output's derivation closure, collecting the
    // other discovered outputs reached. The visited set makes it linear in the
    // reachable graph and safe against cycles.
    std::set<AttrPath> depAttrs;
    std::set<std::string> visited{drvPath};
    std::vector<std::string> stack{drvPath};

    while (!stack.empty()) {
        std::string current = std::move(stack.back());
        stack.pop_back();

        auto refsIt = references.find(current);
        if (refsIt == references.end()) {
            continue;
        }
        for (const auto & reference : refsIt->second) {
            if (!visited.insert(reference).second) {
                continue;
            }
            auto attrIt = drvPathToAttr.find(reference);
            if (attrIt != drvPathToAttr.end() && attrIt->second != attr) {
                depAttrs.insert(attrIt->second);
            }
            stack.push_back(reference);
        }
    }

    return std::vector<AttrPath>(depAttrs.begin(), depAttrs.end());
}

std::size_t EdgeDiscovery::intern(const std::string & path) {
    auto found = idByPath_.find(path);
    if (found != idByPath_.end()) {
        return found->second;
    }
    std::size_t id = pathById_.size();
    pathById_.push_back(path);
    idByPath_.emplace(path, id);
    return id;
}

std::vector<OutputEdge> EdgeDiscovery::addOutput(const AttrPath & attr,
                                                 const std::string & drvPath) {
    std::size_t pathId = intern(drvPath);
    std::vector<OutputEdge> edges;

    // Two outputs can be the same derivation, in which case the first to be
    // registered names it. A second name for one derivation would otherwise
    // stand in its own closure and depend on itself.
    if (outputByPathId_.emplace(pathId, outputs_.size()).second) {
        outputs_.push_back(attr);
        std::size_t output = outputs_.size() - 1;

        // Walks that already passed through this derivation were waiting to
        // learn it was an output; they know their edge to it now.
        auto reached = reachedBy_.find(pathId);
        if (reached != reachedBy_.end()) {
            for (std::size_t other : reached->second) {
                if (other != output) {
                    edges.push_back({outputs_[other], attr});
                }
            }
        }

        Walk walk;
        walk.output = output;
        walk.stack.push_back(pathId);
        walk.visited.insert(pathId);
        walks_.push_back(std::move(walk));
        reachedBy_[pathId].push_back(output);

        // As far as what is already known allows. An earlier walk may have
        // been through this derivation and learned its references, and nothing
        // will be queried on this walk's behalf for what is already answered,
        // so a walk left standing here would never move again.
        drain(walks_.back(), edges);
    }
    return edges;
}

// Move one walk as far as it can go, which is until it needs the references of
// a path nobody has answered yet. Leaving that path on top of the stack is what
// nextQuery reads, so a walk is never asked about twice and a shared subgraph
// is queried once rather than once per output that contains it.
void EdgeDiscovery::drain(Walk & walk, std::vector<OutputEdge> & edges) {
    while (!walk.stack.empty()) {
        std::size_t node = walk.stack.back();
        auto known = references_.find(node);
        if (known == references_.end()) {
            return; // blocked until this path is answered
        }
        walk.stack.pop_back();
        for (std::size_t reference : known->second) {
            if (!walk.visited.insert(reference).second) {
                continue;
            }
            reachedBy_[reference].push_back(walk.output);
            auto isOutput = outputByPathId_.find(reference);
            if (isOutput != outputByPathId_.end() &&
                isOutput->second != walk.output) {
                edges.push_back(
                    {outputs_[walk.output], outputs_[isOutput->second]});
            }
            walk.stack.push_back(reference);
        }
    }
}

std::optional<std::string> EdgeDiscovery::nextQuery() {
    for (const auto & walk : walks_) {
        if (walk.stack.empty()) {
            continue;
        }
        std::size_t node = walk.stack.back();
        if (references_.count(node) == 0 && outstanding_.insert(node).second) {
            return pathById_[node];
        }
    }
    return std::nullopt;
}

std::vector<OutputEdge>
EdgeDiscovery::provideReferences(const std::string & path,
                                 const std::vector<std::string> & references) {
    std::size_t pathId = intern(path);
    outstanding_.erase(pathId);
    std::vector<std::size_t> referenceIds;
    referenceIds.reserve(references.size());
    for (const auto & reference : references) {
        referenceIds.push_back(intern(reference));
    }
    references_.emplace(pathId, referenceIds);

    std::vector<OutputEdge> edges;
    for (auto & walk : walks_) {
        drain(walk, edges);
    }
    return edges;
}

bool EdgeDiscovery::done() const {
    for (const auto & walk : walks_) {
        if (!walk.stack.empty()) {
            return false;
        }
    }
    return true;
}

std::size_t residentMiBFromStatm(const std::string & statm,
                                 std::size_t pageSizeBytes) {
    // "size resident shared text lib data dt", in pages. The second field is
    // the one that answers how much this process is holding right now.
    std::size_t cursor = statm.find_first_not_of(" \t");
    if (cursor == std::string::npos) {
        return 0;
    }
    std::size_t firstEnd = statm.find_first_of(" \t", cursor);
    if (firstEnd == std::string::npos) {
        return 0;
    }
    std::size_t secondStart = statm.find_first_not_of(" \t", firstEnd);
    if (secondStart == std::string::npos) {
        return 0;
    }
    std::size_t pages = 0;
    bool anyDigits = false;
    for (std::size_t i = secondStart; i < statm.size(); i++) {
        char c = statm[i];
        if (c < '0' || c > '9') {
            break;
        }
        anyDigits = true;
        pages = pages * 10 + static_cast<std::size_t>(c - '0');
    }
    if (!anyDigits) {
        return 0;
    }
    auto bytes = static_cast<std::uint64_t>(pages) *
                 static_cast<std::uint64_t>(pageSizeBytes);
    return static_cast<std::size_t>(bytes / (1024ULL * 1024ULL));
}

bool shouldRetryAfterWorkerDeath(int attemptsSoFar) {
    // Two retries are enough to tell the two cases apart: an attribute that
    // kills whatever evaluates it will have done so three times, while a
    // worker lost to something ambient is very unlikely to be lost three times
    // in a row on the same attribute.
    constexpr int maxAttempts = 2;
    return attemptsSoFar < maxAttempts;
}

namespace {

// Whether 'prefix' is 'path' or an ancestor of it.
bool isPrefixOf(const AttrPath & prefix, const AttrPath & path) {
    return prefix.size() <= path.size() &&
           std::equal(prefix.begin(), prefix.end(), path.begin());
}

} // namespace

bool attrPathSelected(const AttrPath & path,
                      const std::optional<std::vector<AttrPath>> & only,
                      const std::vector<AttrPath> & exclude) {
    for (const auto & excluded : exclude) {
        if (isPrefixOf(excluded, path)) {
            return false;
        }
    }
    if (!only) {
        return true;
    }
    for (const auto & wanted : *only) {
        if (isPrefixOf(path, wanted) || isPrefixOf(wanted, path)) {
            return true;
        }
    }
    return false;
}

const std::vector<std::string> & flakeOutputTypes() {
    static const std::vector<std::string> types = {
        "devShell", "devShells", "formatter", "packages", "checks"};
    return types;
}

AttrPath parseAttrPath(std::string_view text) {
    auto invalid = [&](const std::string & problem) {
        return std::runtime_error("invalid attribute path " +
                                  std::string(text) + ": " + problem);
    };
    AttrPath path;
    std::size_t i = 0;
    while (true) {
        std::string component;
        if (i < text.size() && text[i] == '"') {
            i++;
            bool closed = false;
            while (i < text.size()) {
                char c = text[i++];
                if (c == '"') {
                    closed = true;
                    break;
                }
                if (c != '\\') {
                    component.push_back(c);
                    continue;
                }
                if (i >= text.size()) {
                    throw invalid("it ends inside an escape");
                }
                switch (text[i++]) {
                case '"': component.push_back('"'); break;
                case '\\': component.push_back('\\'); break;
                case 'n': component.push_back('\n'); break;
                case 'r': component.push_back('\r'); break;
                case 't': component.push_back('\t'); break;
                default: throw invalid("it has an unknown escape");
                }
            }
            if (!closed) {
                throw invalid("a quote is not closed");
            }
        } else {
            while (i < text.size() && text[i] != '.') {
                if (text[i] == '"') {
                    throw invalid("a quote is inside a name");
                }
                component.push_back(text[i++]);
            }
            if (component.empty()) {
                throw invalid("it has an empty component");
            }
        }
        path.push_back(std::move(component));
        if (i == text.size()) {
            return path;
        }
        if (text[i] != '.') {
            throw invalid("a quoted component is followed by more than a dot");
        }
        i++;
    }
}

std::string describeWorkerExit(int waitStatus) {
    if (WIFEXITED(waitStatus)) {
        return "exited with status " + std::to_string(WEXITSTATUS(waitStatus));
    }
    if (WIFSIGNALED(waitStatus)) {
        int signal = WTERMSIG(waitStatus);
        const char * abbreviation = sigabbrev_np(signal);
        std::string name = abbreviation ? std::string("SIG") + abbreviation
                                        : "signal " + std::to_string(signal);
        std::string description = "was killed by " + name;
        if (signal == SIGKILL) {
            description += " (as the out-of-memory killer does)";
        }
        return description;
    }
    return "ended with wait status " + std::to_string(waitStatus);
}

std::string workerDeathsError(const std::vector<std::string> & causes) {
    std::string count = std::to_string(causes.size()) + " times";
    bool allAlike = std::all_of(
        causes.begin(), causes.end(),
        [&](const std::string & cause) { return cause == causes.front(); });
    if (allAlike && !causes.empty()) {
        return "evaluation worker " + causes.front() +
               " while evaluating this attribute, " + count;
    }
    std::string message = "evaluation worker died " + count +
                          " while evaluating this attribute: it ";
    for (std::size_t i = 0; i < causes.size(); i++) {
        if (i > 0) {
            message += ", then ";
        }
        message += causes[i];
    }
    return message;
}

std::string truncateForLine(const std::string & message, std::size_t maxBytes) {
    if (message.size() <= maxBytes) {
        return message;
    }
    static const std::string marker = "… (truncated)";
    return message.substr(0, maxBytes) + marker;
}

namespace {

// The unsigned decimal at the start of 'text', after any spaces. Nothing if
// there are no digits there, or the number does not fit.
std::optional<std::uint64_t> leadingNumber(std::string_view text) {
    std::size_t start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    auto [end, error] =
        std::from_chars(text.data() + start, text.data() + text.size(), value);
    if (error != std::errc{} || end == text.data() + start) {
        return std::nullopt;
    }
    return value;
}

// The value of the line that starts with 'key' in a file of "key value"
// lines, such as /proc/meminfo or a cgroup's memory.stat.
std::optional<std::uint64_t> keyedNumber(std::string_view contents,
                                         std::string_view key) {
    std::size_t lineStart = 0;
    while (lineStart < contents.size()) {
        std::size_t lineEnd = contents.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) {
            lineEnd = contents.size();
        }
        std::string_view line = contents.substr(lineStart, lineEnd - lineStart);
        if (line.starts_with(key)) {
            return leadingNumber(line.substr(key.size()));
        }
        lineStart = lineEnd + 1;
    }
    return std::nullopt;
}

constexpr std::uint64_t kBytesPerMiB = 1024ULL * 1024ULL;

} // namespace

std::optional<std::size_t> memAvailableMiB(const std::string & meminfo) {
    auto kibibytes = keyedNumber(meminfo, "MemAvailable:");
    if (!kibibytes) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(*kibibytes / 1024);
}

std::optional<std::string> cgroupV2Path(const std::string & procSelfCgroup) {
    // The unified hierarchy is the one with hierarchy ID 0 and no
    // controllers: "0::<path>".
    static const std::string prefix = "0::";
    std::string_view contents = procSelfCgroup;
    std::size_t lineStart = 0;
    while (lineStart < contents.size()) {
        std::size_t lineEnd = contents.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) {
            lineEnd = contents.size();
        }
        std::string_view line = contents.substr(lineStart, lineEnd - lineStart);
        if (line.starts_with(prefix)) {
            return std::string(line.substr(prefix.size()));
        }
        lineStart = lineEnd + 1;
    }
    return std::nullopt;
}

std::vector<std::string> cgroupAncestry(const std::string & path) {
    std::vector<std::string> ancestry;
    std::string current = path;
    while (!current.empty() && current != "/") {
        ancestry.push_back(current);
        std::size_t slash = current.find_last_of('/');
        if (slash == std::string::npos) {
            return ancestry;
        }
        current = current.substr(0, slash);
    }
    ancestry.push_back("/");
    return ancestry;
}

std::optional<std::size_t> cgroupHeadroomMiB(const std::string & memoryMax,
                                             const std::string & memoryCurrent,
                                             const std::string & memoryStat) {
    auto limit = leadingNumber(memoryMax);
    auto charged = leadingNumber(memoryCurrent);
    if (!limit || !charged) {
        return std::nullopt;
    }
    std::uint64_t reclaimable =
        keyedNumber(memoryStat, "inactive_file ").value_or(0);
    std::uint64_t workingSet =
        *charged > reclaimable ? *charged - reclaimable : 0;
    if (workingSet >= *limit) {
        return 0;
    }
    return static_cast<std::size_t>((*limit - workingSet) / kBytesPerMiB);
}

std::size_t
unclaimedHeadroomMiB(std::size_t headroomMiB, std::size_t workerMemoryMiB,
                     const std::vector<std::size_t> & residentMiBs) {
    std::size_t claimed = 0;
    for (std::size_t resident : residentMiBs) {
        if (resident < workerMemoryMiB) {
            claimed += workerMemoryMiB - resident;
        }
    }
    return claimed >= headroomMiB ? 0 : headroomMiB - claimed;
}

bool shouldShedWorker(std::size_t poolSize,
                      std::optional<std::size_t> headroomMiB) {
    return poolSize > 1 && headroomMiB && *headroomMiB < kShedReserveMiB;
}

bool shouldRemeasureMemory(std::chrono::steady_clock::duration sinceMeasured) {
    return sinceMeasured >= std::chrono::milliseconds(250);
}

} // namespace nixcieval
