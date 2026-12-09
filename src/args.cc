#include "args.hh"

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

namespace nixcieval {

namespace {

using nlohmann::json;

const char * const USAGE =
    "nix-ci-eval --flake <ref> --system <system> [options]\n"
    "nix-ci-eval --config <file> [options]\n"
    "\n"
    "Discover the buildable outputs of a flake for one system and stream one\n"
    "JSON object per output (packages, checks, devShells, formatter, "
    "devShell).\n"
    "\n"
    "Options:\n"
    "  --flake <ref>                Flake reference to discover (required)\n"
    "  --system <system>            Target system, e.g. x86_64-linux "
    "(required)\n"
    "  --workers <n>                Maximum parallel evaluator processes; the "
    "run\n"
    "                               uses as many as the work justifies "
    "(default: CPU count)\n"
    "  --max-memory-size <MiB>      Per-worker memory ceiling, also what a "
    "new\n"
    "                               worker is assumed to need (default: 4096)\n"
    "  --no-dependencies            Skip the dependency edges between outputs\n"
    "  --no-import-from-derivation  Disallow import-from-derivation\n"
    "  --impure                     Evaluate impurely (default: pure)\n"
    "  --no-shallow                 Fetch a remote git flake's whole history, "
    "which\n"
    "                               a flake reading self.revCount needs\n"
    "  --config <file>              Read the settings of the run from a JSON\n"
    "                               file instead of --flake, --system and the\n"
    "                               --no-*/--impure flags (see the README)\n"
    "  --help, -h                   Show this help\n";

// [check:ref NixCiEvalConfigSchema]
const char * const KEY_FLAKE = "flake";
const char * const KEY_SYSTEM = "system";
const char * const KEY_DEPENDENCIES = "dependencies";
const char * const KEY_IMPORT_FROM_DERIVATION = "import-from-derivation";
const char * const KEY_IMPURE = "impure";
const char * const KEY_SHALLOW = "shallow";
const char * const KEY_ONLY_EVALUATE = "only-evaluate";
const char * const KEY_DO_NOT_EVALUATE = "do-not-evaluate";

// Parse a count that must be at least one. Zero is rejected rather than given
// a second meaning: neither a pool of no workers nor a memory ceiling nothing
// can stay under is a thing to ask for, so a zero is a mistake worth naming.
std::size_t parsePositive(std::string_view flag, const char * value) {
    std::string text(value);
    auto invalid = [&]() {
        return std::runtime_error("invalid number for " + std::string(flag) +
                                  ": " + value);
    };
    // Digits and nothing else. Anything more permissive has to contend with
    // std::stoul, which skips leading whitespace and turns a negation into a
    // huge positive value, so " -1" would arrive here as a worker count of
    // about 1.8e19 and remove the ceiling on the pool entirely.
    if (text.empty()) {
        throw invalid();
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            throw invalid();
        }
    }
    std::size_t parsed = 0;
    auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (ec != std::errc() || end != text.data() + text.size()) {
        throw invalid();
    }
    if (parsed == 0) {
        throw std::runtime_error(std::string(flag) + " must be at least 1");
    }
    return parsed;
}

std::runtime_error configError(const std::string & key,
                               const std::string & problem) {
    return std::runtime_error("invalid config: " + key + ": " + problem);
}

std::string configString(const json & value, const std::string & key) {
    if (!value.is_string()) {
        throw configError(key, "must be a string");
    }
    return value.get<std::string>();
}

bool configBool(const json & value, const std::string & key) {
    if (!value.is_boolean()) {
        throw configError(key, "must be a boolean");
    }
    return value.get<bool>();
}

// A list of attribute paths, each a non-empty list of components. An empty
// path would name the discovery root, which is all or nothing, and neither
// is something a caller means by listing attributes.
std::vector<std::vector<std::string>> configAttrPaths(const json & value,
                                                      const std::string & key) {
    if (!value.is_array()) {
        throw configError(key, "must be a list of attribute paths");
    }
    std::vector<std::vector<std::string>> paths;
    for (const auto & path : value) {
        if (!path.is_array() || path.empty()) {
            throw configError(key,
                              "each attribute path must be a non-empty list of "
                              "strings");
        }
        std::vector<std::string> components;
        for (const auto & component : path) {
            if (!component.is_string()) {
                throw configError(key, "each attribute path component must be "
                                       "a string");
            }
            components.push_back(component.get<std::string>());
        }
        paths.push_back(std::move(components));
    }
    return paths;
}

std::string readFile(const std::string & path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot read config file: " + path);
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

} // namespace

Args parseConfigJson(const std::string & contents) {
    json config;
    try {
        config = json::parse(contents);
    } catch (const json::parse_error & e) {
        throw std::runtime_error(std::string("invalid config: ") + e.what());
    }
    if (!config.is_object()) {
        throw std::runtime_error("invalid config: must be a JSON object");
    }

    Args args;
    bool haveFlake = false;
    bool haveSystem = false;
    for (const auto & [key, value] : config.items()) {
        if (key == KEY_FLAKE) {
            args.flakeRef = configString(value, key);
            haveFlake = true;
        } else if (key == KEY_SYSTEM) {
            args.system = configString(value, key);
            haveSystem = true;
        } else if (key == KEY_DEPENDENCIES) {
            args.dependencies = configBool(value, key);
        } else if (key == KEY_IMPORT_FROM_DERIVATION) {
            args.importFromDerivation = configBool(value, key);
        } else if (key == KEY_IMPURE) {
            args.impure = configBool(value, key);
        } else if (key == KEY_SHALLOW) {
            args.shallow = configBool(value, key);
        } else if (key == KEY_ONLY_EVALUATE) {
            // Null means every output, the same as leaving the key out.
            if (!value.is_null()) {
                args.onlyEvaluate = configAttrPaths(value, key);
            }
        } else if (key == KEY_DO_NOT_EVALUATE) {
            args.doNotEvaluate = configAttrPaths(value, key);
        } else {
            throw configError(key, "unknown key");
        }
    }
    if (!haveFlake) {
        throw configError(KEY_FLAKE, "missing");
    }
    if (!haveSystem) {
        throw configError(KEY_SYSTEM, "missing");
    }
    return args;
}

Args parseArgs(int argc, char ** argv) {
    Args args;
    bool haveFlake = false;
    bool haveSystem = false;
    std::optional<std::string> configFile;
    // The first flag that sets something a config file also sets, so that
    // giving both can name it.
    std::optional<std::string> perRunFlag;

    for (int i = 1; i < argc; i++) {
        std::string_view arg = argv[i];
        auto next = [&](std::string_view flag) -> const char * {
            if (i + 1 >= argc) {
                throw std::runtime_error("missing value for " +
                                         std::string(flag) + "\n\n" + USAGE);
            }
            return argv[++i];
        };
        auto perRun = [&]() {
            if (!perRunFlag) {
                perRunFlag = std::string(arg);
            }
        };

        if (arg == "--flake") {
            args.flakeRef = next(arg);
            haveFlake = true;
            perRun();
        } else if (arg == "--system") {
            args.system = next(arg);
            haveSystem = true;
            perRun();
        } else if (arg == "--workers") {
            args.workers = parsePositive(arg, next(arg));
        } else if (arg == "--max-memory-size") {
            args.maxMemoryMiB = parsePositive(arg, next(arg));
        } else if (arg == "--no-dependencies") {
            args.dependencies = false;
            perRun();
        } else if (arg == "--no-import-from-derivation") {
            args.importFromDerivation = false;
            perRun();
        } else if (arg == "--impure") {
            args.impure = true;
            perRun();
        } else if (arg == "--no-shallow") {
            args.shallow = false;
            perRun();
        } else if (arg == "--config") {
            configFile = next(arg);
        } else if (arg == "--help" || arg == "-h") {
            throw HelpRequested{USAGE};
        } else {
            throw std::runtime_error("unknown argument: " + std::string(arg) +
                                     "\n\n" + USAGE);
        }
    }

    if (configFile) {
        if (perRunFlag) {
            throw std::runtime_error(*perRunFlag +
                                     " cannot be combined with --config, "
                                     "which sets it\n\n" +
                                     std::string(USAGE));
        }
        Args fromConfig = parseConfigJson(readFile(*configFile));
        fromConfig.workers = args.workers;
        fromConfig.maxMemoryMiB = args.maxMemoryMiB;
        return fromConfig;
    }

    if (!haveFlake) {
        throw std::runtime_error("missing required --flake\n\n" +
                                 std::string(USAGE));
    }
    if (!haveSystem) {
        throw std::runtime_error("missing required --system\n\n" +
                                 std::string(USAGE));
    }

    return args;
}

} // namespace nixcieval
