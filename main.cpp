#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

static const std::string kDigestPrefix = "sha256:";

std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool hasGlob(const std::string& s) {
    return s.find('*') != std::string::npos || s.find('?') != std::string::npos;
}

std::string shellQuote(const std::string& input) {
    std::string out = "'";
    for (char c : input) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

std::string getDocksmithDir() {
    const char* sudoUser = getenv("SUDO_USER");
    if (sudoUser != nullptr) return std::string("/home/") + sudoUser + "/.docksmith";
    const char* home = getenv("HOME");
    if (!home) throw std::runtime_error("HOME is not set");
    return std::string(home) + "/.docksmith";
}

void ensureDirs() {
    fs::create_directories(getDocksmithDir() + "/images");
    fs::create_directories(getDocksmithDir() + "/layers");
    fs::create_directories(getDocksmithDir() + "/cache");
}

int runSystem(const std::string& cmd) {
    return system(cmd.c_str());
}

std::string captureCommand(const std::string& cmd) {
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) throw std::runtime_error("Failed to execute: " + cmd);
    std::string result;
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) result += buffer;
    pclose(pipe);
    if (!result.empty() && result.back() == '\n') result.pop_back();
    return result;
}

std::string sha256Text(const std::string& input) {
    std::string temp = getDocksmithDir() + "/.temp_hash";
    {
        std::ofstream out(temp, std::ios::binary);
        out << input;
    }
    std::string hash = captureCommand("sha256sum " + shellQuote(temp) + " | awk '{print $1}'");
    fs::remove(temp);
    return hash;
}

std::string sha256File(const std::string& path) {
    return captureCommand("sha256sum " + shellQuote(path) + " | awk '{print $1}'");
}

std::string nowIsoUtc() {
    char buf[sizeof("2026-01-01T00:00:00Z")];
    time_t now = time(nullptr);
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    return std::string(buf);
}

void printHelp() {
    std::cout << "Docksmith - simplified container builder/runtime\n\n";
    std::cout << "Usage:\n";
    std::cout << "  docksmith build -t <name:tag> <context> [--no-cache]\n";
    std::cout << "  docksmith images\n";
    std::cout << "  docksmith rmi <name:tag>\n";
    std::cout << "  docksmith run [-e KEY=VALUE ...] <name:tag> [cmd ...]\n";
}

bool parseNameTag(const std::string& value, std::string& name, std::string& tag) {
    size_t pos = value.find(':');
    if (pos == std::string::npos) {
        name = value;
        tag = "latest";
    } else {
        name = value.substr(0, pos);
        tag = value.substr(pos + 1);
    }
    return !name.empty() && !tag.empty();
}

std::map<std::string, std::string> envListToMap(const json& envList) {
    std::map<std::string, std::string> env;
    if (!envList.is_array()) return env;
    for (const auto& item : envList) {
        std::string kv = item.get<std::string>();
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        env[kv.substr(0, eq)] = kv.substr(eq + 1);
    }
    return env;
}

json envMapToList(const std::map<std::string, std::string>& env) {
    json out = json::array();
    for (const auto& [k, v] : env) out.push_back(k + "=" + v);
    return out;
}

std::string globToRegex(const std::string& pattern) {
    std::string out = "^";
    for (size_t i = 0; i < pattern.size(); ++i) {
        char c = pattern[i];
        if (c == '*') {
            if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
                out += ".*";
                ++i;
            } else {
                out += "[^/]*";
            }
        } else if (c == '?') {
            out += "[^/]";
        } else if (std::string(".^$+()[]{}|\\").find(c) != std::string::npos) {
            out += "\\";
            out += c;
        } else {
            out += c;
        }
    }
    out += "$";
    return out;
}

std::vector<fs::path> resolveCopySources(const fs::path& context, const std::string& srcExpr) {
    std::vector<fs::path> matches;
    if (srcExpr == ".") {
        matches.push_back(context);
        return matches;
    }

    if (!hasGlob(srcExpr)) {
        fs::path p = context / srcExpr;
        if (!fs::exists(p)) throw std::runtime_error("COPY source not found: " + srcExpr);
        matches.push_back(p);
        return matches;
    }

    std::string pat = srcExpr;
    if (pat.rfind("./", 0) == 0) pat = pat.substr(2);
    std::regex re(globToRegex(pat));
    for (auto it = fs::recursive_directory_iterator(context); it != fs::recursive_directory_iterator(); ++it) {
        fs::path rel = fs::relative(it->path(), context);
        std::string relStr = rel.generic_string();
        if (std::regex_match(relStr, re)) matches.push_back(it->path());
    }

    if (matches.empty()) throw std::runtime_error("COPY glob matched nothing: " + srcExpr);
    std::sort(matches.begin(), matches.end());
    return matches;
}

std::vector<fs::path> listFilesForHash(const fs::path& context, const std::vector<fs::path>& sources) {
    std::set<fs::path> all;
    for (const auto& src : sources) {
        if (fs::is_regular_file(src)) {
            all.insert(fs::relative(src, context));
        } else if (fs::is_directory(src)) {
            for (auto it = fs::recursive_directory_iterator(src); it != fs::recursive_directory_iterator(); ++it) {
                if (fs::is_regular_file(it->path())) all.insert(fs::relative(it->path(), context));
            }
        }
    }
    return std::vector<fs::path>(all.begin(), all.end());
}

std::string copyInputHash(const fs::path& context, const std::string& srcExpr) {
    std::vector<fs::path> srcs = resolveCopySources(context, srcExpr);
    std::vector<fs::path> files = listFilesForHash(context, srcs);
    std::ostringstream oss;
    for (const auto& rel : files) {
        fs::path abs = context / rel;
        oss << rel.generic_string() << '\n' << sha256File(abs.string()) << '\n';
    }
    return sha256Text(oss.str());
}

void copyIntoLayerRoot(const fs::path& context, const std::string& srcExpr, const std::string& dest, const fs::path& layerRoot) {
    std::vector<fs::path> sources = resolveCopySources(context, srcExpr);
    fs::path destRoot = layerRoot;
    if (dest != "/" && dest != ".") {
        if (!dest.empty() && dest[0] == '/') destRoot /= dest.substr(1);
        else destRoot /= dest;
    }
    fs::create_directories(destRoot);

    if (srcExpr == ".") {
        fs::copy(context, destRoot, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        return;
    }

    bool isGlob = hasGlob(srcExpr);
    for (const auto& src : sources) {
        if (!isGlob) {
            if (fs::is_directory(src)) {
                fs::copy(src, destRoot, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
            } else {
                fs::create_directories(destRoot);
                fs::copy_file(src, destRoot / src.filename(), fs::copy_options::overwrite_existing);
            }
            continue;
        }

        fs::path rel = fs::relative(src, context);
        fs::path outPath = destRoot / rel;
        if (fs::is_directory(src)) {
            fs::create_directories(outPath);
            fs::copy(src, outPath, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        } else {
            fs::create_directories(outPath.parent_path());
            fs::copy_file(src, outPath, fs::copy_options::overwrite_existing);
        }
    }
}

json loadManifestFor(const std::string& name, const std::string& tag) {
    fs::path path = fs::path(getDocksmithDir()) / "images" / (name + ".json");
    if (!fs::exists(path)) throw std::runtime_error("Base image not found: " + name + ":" + tag);
    std::ifstream in(path);
    json manifest;
    in >> manifest;
    if (manifest.value("tag", "") != tag) {
        throw std::runtime_error("Tag not found for image: " + name + ":" + tag);
    }
    return manifest;
}

std::string layerPathFromDigest(const std::string& digest) {
    return (fs::path(getDocksmithDir()) / "layers" / digest).string();
}

void extractLayerStack(const json& layers, const fs::path& root) {
    fs::create_directories(root);
    for (const auto& layer : layers) {
        std::string digest = layer.at("digest").get<std::string>();
        std::string tarPath = layerPathFromDigest(digest);
        if (!fs::exists(tarPath)) throw std::runtime_error("Layer file missing: " + digest);
        int rc = runSystem("tar -xf " + shellQuote(tarPath) + " -C " + shellQuote(root.string()) + " 2>/dev/null");
        if (rc != 0) throw std::runtime_error("Failed to extract layer: " + digest);
    }
}

int runIsolated(const fs::path& root, const std::string& workdir, const std::map<std::string, std::string>& envMap, const std::vector<std::string>& cmd) {
    pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("fork failed");

    if (pid == 0) {
        if (chroot(root.c_str()) != 0) {
            std::cerr << "Error: chroot failed: " << strerror(errno) << "\n";
            _exit(127);
        }
        if (chdir(workdir.c_str()) != 0) {
            std::cerr << "Error: chdir failed: " << strerror(errno) << "\n";
            _exit(127);
        }

        clearenv();
        for (const auto& [k, v] : envMap) setenv(k.c_str(), v.c_str(), 1);

        std::vector<char*> argv;
        argv.reserve(cmd.size() + 1);
        for (const auto& c : cmd) argv.push_back(const_cast<char*>(c.c_str()));
        argv.push_back(nullptr);

        execvp(argv[0], argv.data());
        std::cerr << "Error: exec failed: " << strerror(errno) << "\n";
        _exit(127);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) throw std::runtime_error("waitpid failed");
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128;
}

json computeFinalManifest(const std::string& name, const std::string& tag, const std::string& created, const json& config, const json& layers) {
    json manifest = {
        {"name", name},
        {"tag", tag},
        {"digest", ""},
        {"created", created},
        {"config", config},
        {"layers", layers}
    };
    std::string digest = kDigestPrefix + sha256Text(manifest.dump(-1, ' ', false, json::error_handler_t::strict));
    manifest["digest"] = digest;
    return manifest;
}

std::string shortId(const std::string& digest) {
    std::string raw = digest;
    if (raw.rfind(kDigestPrefix, 0) == 0) raw = raw.substr(kDigestPrefix.size());
    return raw.substr(0, std::min<size_t>(12, raw.size()));
}

std::string uniqueTempDir(const std::string& prefix) {
    std::ostringstream oss;
    oss << getDocksmithDir() << "/" << prefix << "_" << getpid() << "_" << time(nullptr);
    return oss.str();
}

json readCacheEntry(const std::string& cachePath) {
    std::ifstream in(cachePath);
    if (!in) return json();
    json entry;
    try {
        in >> entry;
        return entry;
    } catch (...) {
        return json();
    }
}

void writeCacheEntry(const std::string& cachePath, const json& layerEntry) {
    std::ofstream out(cachePath);
    out << layerEntry.dump();
}

int handleBuild(int argc, char* argv[]) {
    bool noCache = false;
    std::string tag;
    std::string context;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-cache") {
            noCache = true;
            continue;
        }
        if (arg == "-t") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -t requires <name:tag>\n";
                return 1;
            }
            tag = argv[++i];
            continue;
        }
        context = arg;
    }

    if (tag.empty() || context.empty()) {
        std::cerr << "Usage: docksmith build -t <name:tag> <context> [--no-cache]\n";
        return 1;
    }

    fs::path ctx(context);
    fs::path docksmithfilePath = ctx / "Docksmithfile";
    if (!fs::exists(docksmithfilePath)) {
        std::cerr << "Error: No Docksmithfile found in context\n";
        return 1;
    }

    std::string imageName, imageTag;
    if (!parseNameTag(tag, imageName, imageTag)) {
        std::cerr << "Error: invalid image tag: " << tag << "\n";
        return 1;
    }

    std::cout << "Building image: " << tag << " from context: " << context << "\n\n";

    json buildLayers = json::array();
    json buildConfig = {{"Env", json::array()}, {"Cmd", json::array()}, {"WorkingDir", "/"}};
    std::map<std::string, std::string> envState;
    std::string baseDigest = "";
    bool hadCacheMiss = false;
    bool sawFrom = false;

    std::ifstream in(docksmithfilePath);
    std::string rawLine;
    int lineNo = 0;
    while (std::getline(in, rawLine)) {
        ++lineNo;
        std::string line = trim(rawLine);
        if (line.empty() || line[0] == '#') continue;
        std::cout << "Step " << lineNo << ": " << line << "\n";

        if (line.rfind("FROM ", 0) == 0) {
            sawFrom = true;
            std::string base = trim(line.substr(5));
            std::string baseName, baseTag;
            if (!parseNameTag(base, baseName, baseTag)) {
                std::cerr << "Error (line " << lineNo << "): invalid FROM value\n";
                return 1;
            }

            if (baseName == "scratch") {
                buildLayers = json::array();
                buildConfig = {{"Env", json::array()}, {"Cmd", json::array()}, {"WorkingDir", "/"}};
                envState.clear();
                baseDigest = "";
                std::cout << "  -> Using empty scratch base image.\n";
                continue;
            }

            try {
                json baseManifest = loadManifestFor(baseName, baseTag);
                buildLayers = baseManifest.value("layers", json::array());
                buildConfig = baseManifest.value("config", buildConfig);
                envState = envListToMap(buildConfig["Env"]);
                if (!buildConfig.contains("WorkingDir")) buildConfig["WorkingDir"] = "/";
                if (!buildConfig.contains("Cmd")) buildConfig["Cmd"] = json::array();
                baseDigest = baseManifest.value("digest", "");
                std::cout << "  -> Loaded base image with " << buildLayers.size() << " layers.\n";
            } catch (const std::exception& ex) {
                std::cerr << "Error (line " << lineNo << "): " << ex.what() << "\n";
                return 1;
            }
            continue;
        }

        if (!sawFrom) {
            std::cerr << "Error (line " << lineNo << "): FROM must be the first instruction\n";
            return 1;
        }

        if (line.rfind("WORKDIR ", 0) == 0) {
            std::string wd = trim(line.substr(8));
            if (wd.empty()) {
                std::cerr << "Error (line " << lineNo << "): WORKDIR path is empty\n";
                return 1;
            }
            buildConfig["WorkingDir"] = wd;
            std::cout << "  -> WorkingDir set\n";
            continue;
        }

        if (line.rfind("ENV ", 0) == 0) {
            std::string kv = trim(line.substr(4));
            size_t eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "Error (line " << lineNo << "): ENV must be KEY=VALUE\n";
                return 1;
            }
            envState[kv.substr(0, eq)] = kv.substr(eq + 1);
            buildConfig["Env"] = envMapToList(envState);
            std::cout << "  -> Env added\n";
            continue;
        }

        if (line.rfind("CMD ", 0) == 0) {
            std::string payload = trim(line.substr(4));
            try {
                json cmd = json::parse(payload);
                if (!cmd.is_array()) throw std::runtime_error("CMD must be JSON array");
                for (const auto& item : cmd) if (!item.is_string()) throw std::runtime_error("CMD entries must be strings");
                buildConfig["Cmd"] = cmd;
                std::cout << "  -> Cmd updated\n";
            } catch (const std::exception& ex) {
                std::cerr << "Error (line " << lineNo << "): invalid CMD - " << ex.what() << "\n";
                return 1;
            }
            continue;
        }

        bool isCopy = line.rfind("COPY ", 0) == 0;
        bool isRun = line.rfind("RUN ", 0) == 0;
        if (!isCopy && !isRun) {
            std::cerr << "Error (line " << lineNo << "): unrecognised instruction\n";
            return 1;
        }

        std::string parentDigest = buildLayers.empty() ? baseDigest : buildLayers.back().value("digest", "");
        std::ostringstream cacheInput;
        cacheInput << parentDigest << "|" << line << "|" << buildConfig.value("WorkingDir", "/");
        for (const auto& [k, v] : envState) cacheInput << "|" << k << "=" << v;

        std::string srcArg;
        std::string dstArg;
        if (isCopy) {
            std::string args = trim(line.substr(5));
            size_t sp = args.find(' ');
            if (sp == std::string::npos) {
                std::cerr << "Error (line " << lineNo << "): COPY requires <src> <dest>\n";
                return 1;
            }
            srcArg = trim(args.substr(0, sp));
            dstArg = trim(args.substr(sp + 1));
            if (srcArg.empty() || dstArg.empty()) {
                std::cerr << "Error (line " << lineNo << "): COPY requires <src> <dest>\n";
                return 1;
            }
            try {
                cacheInput << "|" << copyInputHash(ctx, srcArg);
            } catch (const std::exception& ex) {
                std::cerr << "Error (line " << lineNo << "): " << ex.what() << "\n";
                return 1;
            }
        }

        std::string cacheKey = sha256Text(cacheInput.str());
        std::string cacheFile = (fs::path(getDocksmithDir()) / "cache" / cacheKey).string();

        if (!noCache && !hadCacheMiss && fs::exists(cacheFile)) {
            json entry = readCacheEntry(cacheFile);
            if (entry.is_object() && entry.contains("digest")) {
                std::string digest = entry["digest"].get<std::string>();
                if (fs::exists(layerPathFromDigest(digest))) {
                    buildLayers.push_back(entry);
                    std::cout << "  -> [CACHE HIT] Layer: " << digest << "\n";
                    continue;
                }
            }
        }

        hadCacheMiss = true;
        std::cout << "  -> [CACHE MISS] Executing instruction...\n";

        json layerEntry = {{"digest", ""}, {"size", 0}, {"createdBy", line}};

        if (isCopy) {
            fs::path tempLayer = uniqueTempDir(".temp_layer");
            fs::remove_all(tempLayer);
            fs::create_directories(tempLayer);
            try {
                copyIntoLayerRoot(ctx, srcArg, dstArg, tempLayer);
            } catch (const std::exception& ex) {
                fs::remove_all(tempLayer);
                std::cerr << "Error (line " << lineNo << "): " << ex.what() << "\n";
                return 1;
            }

            std::string tempTar = (fs::path(getDocksmithDir()) / ".temp.tar").string();
            std::string tarCmd = "cd " + shellQuote(tempLayer.string()) + " && tar --mtime='1970-01-01' --sort=name -cf " + shellQuote(tempTar) + " .";
            if (runSystem(tarCmd) != 0) {
                fs::remove_all(tempLayer);
                std::cerr << "Error (line " << lineNo << "): failed to create COPY layer tar\n";
                return 1;
            }
            fs::remove_all(tempLayer);

            std::string digest = kDigestPrefix + sha256File(tempTar);
            std::string finalPath = layerPathFromDigest(digest);
            if (!fs::exists(finalPath)) fs::rename(tempTar, finalPath);
            else fs::remove(tempTar);
            layerEntry["digest"] = digest;
            layerEntry["size"] = static_cast<long long>(fs::file_size(finalPath));
        } else {
            std::string runCmd = trim(line.substr(4));
            fs::path buildRoot = uniqueTempDir(".build_root");
            fs::remove_all(buildRoot);
            fs::create_directories(buildRoot);

            try {
                extractLayerStack(buildLayers, buildRoot);
            } catch (const std::exception& ex) {
                fs::remove_all(buildRoot);
                std::cerr << "Error (line " << lineNo << "): " << ex.what() << "\n";
                return 1;
            }

            std::string workdir = buildConfig.value("WorkingDir", "/");
            fs::create_directories(buildRoot / fs::path(workdir).relative_path());

            if (!fs::exists(buildRoot / "bin" / "sh")) {
                fs::remove_all(buildRoot);
                std::cerr << "Error (line " << lineNo << "): RUN requires /bin/sh in the base image filesystem\n";
                return 1;
            }

            runSystem("touch " + shellQuote((buildRoot / ".docksmith_time").string()));

            std::vector<std::string> cmd = {"/bin/sh", "-c", runCmd};
            int rc = runIsolated(buildRoot, workdir, envState, cmd);
            if (rc != 0) {
                fs::remove_all(buildRoot);
                std::cerr << "Error: RUN command failed with exit code " << rc << "\n";
                return 1;
            }

            std::string tempTar = (fs::path(getDocksmithDir()) / ".temp.tar").string();
            std::string deltaCmd =
                "cd " + shellQuote(buildRoot.string()) +
                " && find . -newer .docksmith_time ! -name .docksmith_time > .changed_files"
                " && if [ -s .changed_files ]; then "
                "tar --no-recursion --mtime='1970-01-01' --sort=name -cf " + shellQuote(tempTar) + " -T .changed_files; "
                "else tar --mtime='1970-01-01' -cf " + shellQuote(tempTar) + " -T /dev/null; fi";
            if (runSystem(deltaCmd) != 0) {
                fs::remove_all(buildRoot);
                std::cerr << "Error (line " << lineNo << "): failed to create RUN layer tar\n";
                return 1;
            }

            fs::remove_all(buildRoot);
            std::string digest = kDigestPrefix + sha256File(tempTar);
            std::string finalPath = layerPathFromDigest(digest);
            if (!fs::exists(finalPath)) fs::rename(tempTar, finalPath);
            else fs::remove(tempTar);
            layerEntry["digest"] = digest;
            layerEntry["size"] = static_cast<long long>(fs::file_size(finalPath));
        }

        buildLayers.push_back(layerEntry);
        std::cout << "  -> Created layer: " << layerEntry["digest"].get<std::string>() << "\n";
        if (!noCache) writeCacheEntry(cacheFile, layerEntry);
    }

    std::string created = nowIsoUtc();
    fs::path existingPath = fs::path(getDocksmithDir()) / "images" / (imageName + ".json");
    if (fs::exists(existingPath) && !hadCacheMiss) {
        try {
            json prev;
            std::ifstream prevIn(existingPath);
            prevIn >> prev;
            if (prev.value("tag", "") == imageTag && prev.contains("created")) created = prev["created"].get<std::string>();
        } catch (...) {
            created = nowIsoUtc();
        }
    }

    json manifest = computeFinalManifest(imageName, imageTag, created, buildConfig, buildLayers);
    std::ofstream out(existingPath);
    out << manifest.dump(4);

    std::cout << "\nSuccessfully built " << imageName << ":" << imageTag << "\n";
    std::cout << "Image Digest: " << manifest["digest"].get<std::string>() << "\n";
    return 0;
}

int handleImages() {
    fs::path imagesDir = fs::path(getDocksmithDir()) / "images";
    if (!fs::exists(imagesDir)) return 0;

    std::vector<json> manifests;
    for (const auto& entry : fs::directory_iterator(imagesDir)) {
        if (entry.path().extension() != ".json") continue;
        std::ifstream in(entry.path());
        if (!in) continue;
        json m;
        try {
            in >> m;
            manifests.push_back(m);
        } catch (...) {
        }
    }

    std::sort(manifests.begin(), manifests.end(), [](const json& a, const json& b) {
        return a.value("name", "") < b.value("name", "");
    });

    std::cout << std::left << std::setw(20) << "NAME"
              << std::setw(12) << "TAG"
              << std::setw(14) << "IMAGE ID"
              << "CREATED\n";
    for (const auto& m : manifests) {
        std::cout << std::left << std::setw(20) << m.value("name", "")
                  << std::setw(12) << m.value("tag", "")
                  << std::setw(14) << shortId(m.value("digest", ""))
                  << m.value("created", "") << "\n";
    }
    return 0;
}

int handleRmi(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: docksmith rmi <name:tag>\n";
        return 1;
    }
    std::string name, tag;
    if (!parseNameTag(argv[2], name, tag)) {
        std::cerr << "Error: invalid image value\n";
        return 1;
    }

    fs::path manifestPath = fs::path(getDocksmithDir()) / "images" / (name + ".json");
    if (!fs::exists(manifestPath)) {
        std::cerr << "Error: image not found: " << argv[2] << "\n";
        return 1;
    }

    json manifest;
    {
        std::ifstream in(manifestPath);
        in >> manifest;
    }
    if (manifest.value("tag", "") != tag) {
        std::cerr << "Error: image not found: " << argv[2] << "\n";
        return 1;
    }

    if (manifest.contains("layers")) {
        for (const auto& layer : manifest["layers"]) {
            std::string digest = layer.value("digest", "");
            if (digest.empty()) continue;
            fs::path p = fs::path(getDocksmithDir()) / "layers" / digest;
            if (fs::exists(p)) fs::remove(p);
        }
    }
    fs::remove(manifestPath);
    std::cout << "Removed image: " << argv[2] << "\n";
    return 0;
}

int handleRun(int argc, char* argv[]) {
    std::map<std::string, std::string> overrides;
    std::string image;
    std::vector<std::string> cmdOverride;

    int i = 2;
    for (; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-e") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -e requires KEY=VALUE\n";
                return 1;
            }
            std::string kv = argv[++i];
            size_t eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "Error: -e requires KEY=VALUE\n";
                return 1;
            }
            overrides[kv.substr(0, eq)] = kv.substr(eq + 1);
            continue;
        }
        image = arg;
        ++i;
        for (; i < argc; ++i) cmdOverride.push_back(argv[i]);
        break;
    }

    if (image.empty()) {
        std::cerr << "Usage: docksmith run [-e KEY=VALUE ...] <name:tag> [cmd ...]\n";
        return 1;
    }

    std::string name, tag;
    if (!parseNameTag(image, name, tag)) {
        std::cerr << "Error: invalid image value\n";
        return 1;
    }

    json manifest;
    try {
        manifest = loadManifestFor(name, tag);
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }

    std::vector<std::string> cmd;
    if (!cmdOverride.empty()) {
        cmd = cmdOverride;
    } else {
        json imageCmd = manifest["config"].value("Cmd", json::array());
        if (!imageCmd.is_array() || imageCmd.empty()) {
            std::cerr << "Error: no CMD in image and no runtime command provided\n";
            return 1;
        }
        for (const auto& c : imageCmd) cmd.push_back(c.get<std::string>());
    }

    std::map<std::string, std::string> env = envListToMap(manifest["config"].value("Env", json::array()));
    for (const auto& [k, v] : overrides) env[k] = v;
    if (env.find("PATH") == env.end()) env["PATH"] = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

    std::string workdir = manifest["config"].value("WorkingDir", "/");

    fs::path runRoot = uniqueTempDir(".run_root");
    fs::remove_all(runRoot);
    fs::create_directories(runRoot);
    try {
        extractLayerStack(manifest.value("layers", json::array()), runRoot);
    } catch (const std::exception& ex) {
        fs::remove_all(runRoot);
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
    fs::create_directories(runRoot / fs::path(workdir).relative_path());

    int code = runIsolated(runRoot, workdir, env, cmd);
    fs::remove_all(runRoot);
    std::cout << "Container exited with code " << code << "\n";
    return code;
}

int main(int argc, char* argv[]) {
    try {
        if (argc < 2) {
            printHelp();
            return 1;
        }
        ensureDirs();

        std::string command = argv[1];
        if (command == "build") return handleBuild(argc, argv);
        if (command == "images") return handleImages();
        if (command == "rmi") return handleRmi(argc, argv);
        if (command == "run") return handleRun(argc, argv);

        std::cerr << "Unknown command: " << command << "\n";
        printHelp();
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
}
