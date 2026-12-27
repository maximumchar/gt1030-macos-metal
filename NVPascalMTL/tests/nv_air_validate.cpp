#include "../include/NVPascalAir.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::vector<uint8_t> readFile(const char *path, std::string &err) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.good()) {
        err = std::string("failed to open ") + path;
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
}

const char *stageName(NvAirStage s) {
    switch (s) {
    case NvAirStage::Vertex:     return "vertex";
    case NvAirStage::Fragment:   return "fragment";
    case NvAirStage::Compute:    return "compute";
    case NvAirStage::Visible:    return "visible";
    case NvAirStage::Stitchable: return "stitchable";
    default:                     return "unknown";
    }
}

bool runSpirvVal(const std::string &spirvValPath, const std::string &spvPath, std::string &output) {
    std::string cmd = spirvValPath + " --target-env vulkan1.3 \"" + spvPath + "\" 2>&1";
    FILE *pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        output = "popen failed for spirv-val";
        return false;
    }
    output.clear();
    char buf[512];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) {
        output += buf;
    }
    int status = pclose(pipe);
    return status == 0;
}

} // namespace

int main(int argc, char **argv) {
    std::string spirvValPath = "/opt/homebrew/bin/spirv-val";
    std::string fnFilter;
    std::vector<std::string> files;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--spirv-val" && i + 1 < argc) {
            spirvValPath = argv[++i];
        } else if (arg == "--fn" && i + 1 < argc) {
            fnFilter = argv[++i];
        } else if (arg == "-h" || arg == "--help") {
            std::fprintf(stderr, "Usage: %s [--spirv-val <path>] [--fn <substring>] <file1.metallib> ...\n", argv[0]);
            return 0;
        } else {
            files.push_back(std::move(arg));
        }
    }

    if (files.empty()) {
        std::fprintf(stderr, "Usage: %s [--spirv-val <path>] [--fn <substring>] <file1.metallib> ...\n", argv[0]);
        return 2;
    }

    std::string tmpPath = "/tmp/nv_air_validate_" + std::to_string(getpid()) + ".spv";
    size_t grandPass = 0;
    size_t grandTotal = 0;
    size_t grandFail = 0;

    for (const auto &file : files) {
        std::string readErr;
        auto bytes = readFile(file.c_str(), readErr);
        if (bytes.empty()) {
            std::fprintf(stderr, "[ERROR] %s: %s\n", file.c_str(), readErr.c_str());
            ++grandFail;
            continue;
        }

        NvMetallibArchive archive;
        std::string parseErr;
        if (!nvParseMetallib(bytes.data(), bytes.size(), archive, &parseErr, true)) {
            std::fprintf(stderr, "[ERROR] %s: nvParseMetallib failed: %s\n", file.c_str(), parseErr.c_str());
            ++grandFail;
            continue;
        }

        size_t filePass = 0;
        size_t fileTotal = 0;
        size_t fileFail = 0;
        size_t countVisible = 0;
        size_t countStitch = 0;
        size_t countOther = 0;

        std::printf("=== %s (%zu archive entries) ===\n", file.c_str(), archive.functions.size());

        for (const auto &fn : archive.functions) {
            if (!fnFilter.empty() && fn.name.find(fnFilter) == std::string::npos) {
                continue;
            }
            if (fn.stage == NvAirStage::Visible) {
                ++countVisible;
                continue;
            }
            if (fn.stage == NvAirStage::Stitchable) {
                ++countStitch;
                continue;
            }
            if (fn.stage != NvAirStage::Vertex &&
                fn.stage != NvAirStage::Fragment &&
                fn.stage != NvAirStage::Compute) {
                ++countOther;
                continue;
            }

            ++fileTotal;
            NvAirEntryOptions opts;
            opts.entryName = fn.name;
            opts.stage = fn.stage;

            std::vector<uint32_t> spv;
            std::string trErr;
            if (!nvTranslateAirBitcodeToSpirv(fn.bitcode.data(), fn.bitcode.size(), opts, spv, &trErr)) {
                ++fileFail;
                std::printf("  [FAIL-TRANS] %-48s (%s): %s\n",
                            fn.name.c_str(), stageName(fn.stage), trErr.c_str());
                continue;
            }

            {
                std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
                if (!ofs.good()) {
                    std::fprintf(stderr, "[ERROR] cannot write temp file %s\n", tmpPath.c_str());
                    unlink(tmpPath.c_str());
                    return 2;
                }
                ofs.write(reinterpret_cast<const char *>(spv.data()),
                          static_cast<std::streamsize>(spv.size() * sizeof(uint32_t)));
            }

            std::string valOut;
            if (!runSpirvVal(spirvValPath, tmpPath, valOut)) {
                ++fileFail;
                std::printf("  [FAIL-VAL]   %-48s (%s, %zu words):\n",
                            fn.name.c_str(), stageName(fn.stage), spv.size());
                // Print diagnostic indented
                size_t pos = 0;
                while (pos < valOut.size()) {
                    size_t nl = valOut.find('\n', pos);
                    std::string line = (nl == std::string::npos) ? valOut.substr(pos) : valOut.substr(pos, nl - pos);
                    if (!line.empty()) std::printf("               %s\n", line.c_str());
                    if (nl == std::string::npos) break;
                    pos = nl + 1;
                }
                continue;
            }

            ++filePass;
        }

        grandPass += filePass;
        grandTotal += fileTotal;
        grandFail += fileFail;
        std::printf("SUMMARY %s: %zu/%zu PASS, %zu FAIL (skipped visible=%zu stitchable=%zu other=%zu)\n\n",
                    file.c_str(), filePass, fileTotal, fileFail, countVisible, countStitch, countOther);
    }

    unlink(tmpPath.c_str());
    std::printf("TOTAL: %zu/%zu PASS, %zu FAIL\n", grandPass, grandTotal, grandFail);
    return grandFail == 0 ? 0 : 1;
}
