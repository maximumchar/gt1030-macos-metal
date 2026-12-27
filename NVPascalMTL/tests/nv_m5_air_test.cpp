#include "../include/NVPascalAir.hpp"
#include "../include/NVPascalVkMetal.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace {

void pushU16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFU));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFU));
}

void pushU32(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFU));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFU));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFU));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFU));
}

void pushU64(std::vector<uint8_t> &v, uint64_t x) {
    pushU32(v, static_cast<uint32_t>(x & 0xFFFFFFFFULL));
    pushU32(v, static_cast<uint32_t>(x >> 32));
}

void pushTagStr(std::vector<uint8_t> &v, const char tag[4], const std::string &s) {
    v.insert(v.end(), tag, tag + 4);
    pushU16(v, static_cast<uint16_t>(s.size() + 1));
    v.insert(v.end(), s.begin(), s.end());
    v.push_back('\0');
}

void pushTagU8(std::vector<uint8_t> &v, const char tag[4], uint8_t val) {
    v.insert(v.end(), tag, tag + 4);
    pushU16(v, 1);
    v.push_back(val);
}

void pushTagU64(std::vector<uint8_t> &v, const char tag[4], uint64_t val) {
    v.insert(v.end(), tag, tag + 4);
    pushU16(v, 8);
    pushU64(v, val);
}

void pushTagOfft(std::vector<uint8_t> &v, uint64_t pubOff, uint64_t privOff, uint64_t bcOff) {
    static const char kTag[4] = {'O', 'F', 'F', 'T'};
    v.insert(v.end(), kTag, kTag + 4);
    pushU16(v, 24);
    pushU64(v, pubOff);
    pushU64(v, privOff);
    pushU64(v, bcOff);
}

struct MtlEntrySpec {
    std::string          name;
    uint8_t              stage;
    std::vector<uint8_t> bc;
};

std::vector<uint8_t> buildMetallib(const std::vector<MtlEntrySpec> &entries) {
    std::vector<uint8_t> funcList;
    pushU32(funcList, static_cast<uint32_t>(entries.size()));

    std::vector<uint8_t> bcBlob;
    for (const auto &e : entries) {
        uint64_t relOff = bcBlob.size();
        bcBlob.insert(bcBlob.end(), e.bc.begin(), e.bc.end());

        std::vector<uint8_t> rec;
        pushU32(rec, 0);
        pushTagStr(rec, "NAME", e.name);
        pushTagU8(rec, "TYPE", e.stage);
        pushTagOfft(rec, 0, 0, relOff);
        pushTagU64(rec, "MDSZ", e.bc.size());
        static const char kEndt[4] = {'E', 'N', 'D', 'T'};
        rec.insert(rec.end(), kEndt, kEndt + 4);
        uint32_t recLen = static_cast<uint32_t>(rec.size());
        rec[0] = static_cast<uint8_t>(recLen & 0xFFU);
        rec[1] = static_cast<uint8_t>((recLen >> 8) & 0xFFU);
        rec[2] = static_cast<uint8_t>((recLen >> 16) & 0xFFU);
        rec[3] = static_cast<uint8_t>((recLen >> 24) & 0xFFU);
        funcList.insert(funcList.end(), rec.begin(), rec.end());
    }

    std::vector<uint8_t> out(88, 0);
    out[0] = 'M'; out[1] = 'T'; out[2] = 'L'; out[3] = 'B';
    out[4] = 1; out[5] = 0;
    out[6] = 2; out[7] = 1;

    uint64_t funcOff = 88ULL;
    uint64_t bcOff   = funcOff + funcList.size();
    uint64_t totalSz = bcOff + bcBlob.size();
    auto writeU64At = [&](size_t off, uint64_t val) {
        for (int i = 0; i < 8; ++i) out[off + i] = static_cast<uint8_t>((val >> (i * 8)) & 0xFFU);
    };
    writeU64At(8, totalSz);
    writeU64At(24, funcOff);
    writeU64At(32, funcList.size());
    writeU64At(72, bcOff);
    writeU64At(80, bcBlob.size());

    out.insert(out.end(), funcList.begin(), funcList.end());
    out.insert(out.end(), bcBlob.begin(), bcBlob.end());
    return out;
}

std::vector<uint8_t> readFileBytes(const char *path) {
    std::ifstream ifs(path, std::ios::binary);
    REQUIRE(ifs.good());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
}

void writeSpvFile(const char *path, const std::vector<uint32_t> &spv) {
    std::ofstream ofs(path, std::ios::binary);
    REQUIRE(ofs.good());
    ofs.write(reinterpret_cast<const char *>(spv.data()),
              static_cast<std::streamsize>(spv.size() * sizeof(uint32_t)));
}

} // namespace

int main(int argc, char **argv) {
    REQUIRE(argc >= 6);
    const char *compBcPath = argv[1];
    const char *vfBcPath   = argv[2];
    const char *compSpvOut = argv[3];
    const char *vertSpvOut = argv[4];
    const char *fragSpvOut = argv[5];

    auto compBc = readFileBytes(compBcPath);
    auto vfBc   = readFileBytes(vfBcPath);

    std::vector<uint8_t> mtlb = buildMetallib({
        {"k_xor",   2 /*compute*/,  compBc},
        {"v_tri",   0 /*vertex*/,   vfBc},
        {"f_green", 1 /*fragment*/, vfBc},
    });

    NvMetallibArchive archive;
    std::string err;
    REQUIRE(nvParseMetallib(mtlb.data(), mtlb.size(), archive, &err));
    REQUIRE(archive.functions.size() == 3);

    auto lib = NvMtlLibrary::createFromMetallib(mtlb.data(), mtlb.size(), &err);
    if (!lib) {
        std::fprintf(stderr, "[FAIL] createFromMetallib: %s\n", err.c_str());
        return 2;
    }

    auto kfn = lib->functionWithName("k_xor");
    auto vfn = lib->functionWithName("v_tri");
    auto ffn = lib->functionWithName("f_green");
    REQUIRE(kfn && !kfn->spirv().empty() && kfn->spirv()[0] == 0x07230203U);
    REQUIRE(vfn && !vfn->spirv().empty() && vfn->spirv()[0] == 0x07230203U);
    REQUIRE(ffn && !ffn->spirv().empty() && ffn->spirv()[0] == 0x07230203U);

    writeSpvFile(compSpvOut, kfn->spirv());
    writeSpvFile(vertSpvOut, vfn->spirv());
    writeSpvFile(fragSpvOut, ffn->spirv());

    std::printf("[PASS] M5 MTLB + AIR -> SPIR-V (3 stages): k_xor=%zu words, v_tri=%zu words, f_green=%zu words\n",
                kfn->spirv().size(), vfn->spirv().size(), ffn->spirv().size());
    return 0;
}
