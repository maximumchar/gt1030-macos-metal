#include "NVPascalAir.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace {

inline uint16_t rd16le(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd32le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t rd64le(const uint8_t *p) {
    return static_cast<uint64_t>(rd32le(p)) |
           (static_cast<uint64_t>(rd32le(p + 4)) << 32);
}

// ============================================================================
// LLVM Bitstream Reader
// ============================================================================

enum class AbbrevOpKind : uint8_t {
    Literal = 0,
    Fixed   = 1,
    VBR     = 2,
    Array   = 3,
    Char6   = 4,
    Blob    = 5,
};

struct AbbrevOp {
    AbbrevOpKind kind {AbbrevOpKind::Literal};
    uint64_t     val {0};
};

struct AbbrevDef {
    std::vector<AbbrevOp> ops;
};

class BitstreamCursor {
public:
    BitstreamCursor(const uint8_t *data, size_t size, size_t byteStart)
        : data_(data), size_(size), bitPos_(byteStart * 8ULL) {}

    bool atEnd() const { return bitPos_ >= size_ * 8ULL; }

    bool readBits(uint32_t n, uint64_t &out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (n > 64 || bitPos_ + n > size_ * 8ULL) {
            return false;
        }
        uint64_t val = 0;
        for (uint32_t i = 0; i < n; ++i) {
            size_t bIdx = (bitPos_ + i) >> 3;
            size_t bOff = (bitPos_ + i) & 7ULL;
            uint64_t bit = (data_[bIdx] >> bOff) & 1ULL;
            val |= (bit << i);
        }
        bitPos_ += n;
        out = val;
        return true;
    }

    bool readVbr(uint32_t width, uint64_t &out) {
        if (width < 2 || width > 32) {
            return false;
        }
        uint64_t res = 0;
        uint32_t shift = 0;
        uint64_t mask = (1ULL << (width - 1U)) - 1ULL;
        uint64_t cont = 1ULL << (width - 1U);
        while (true) {
            uint64_t piece = 0;
            if (!readBits(width, piece)) return false;
            res |= (piece & mask) << shift;
            if ((piece & cont) == 0ULL) break;
            shift += (width - 1U);
            if (shift >= 64U) return false;
        }
        out = res;
        return true;
    }

    void align32() {
        size_t rem = bitPos_ & 31ULL;
        if (rem != 0ULL) bitPos_ += (32ULL - rem);
    }

    bool skipWords32(uint64_t numWords) {
        align32();
        size_t next = bitPos_ + static_cast<size_t>(numWords) * 32ULL;
        if (next > size_ * 8ULL) return false;
        bitPos_ = next;
        return true;
    }

    bool readBytes(size_t count, std::vector<uint8_t> &out) {
        size_t bytePos = bitPos_ / 8ULL;
        if (bytePos + count > size_) return false;
        out.assign(data_ + bytePos, data_ + bytePos + count);
        bitPos_ += count * 8ULL;
        return true;
    }

    char decodeChar6(uint64_t v) {
        static const char kTbl[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
        return (v < 64ULL) ? kTbl[v] : '?';
    }

private:
    const uint8_t *data_;
    size_t         size_;
    size_t         bitPos_;
};

// ============================================================================
// Parsed LLVM IR Subset
// ============================================================================

enum class LlvmTypeKind : uint8_t {
    Void,
    Int,
    Float,
    Ptr,
    Vector,
    Array,
    Struct,
    Function,
    Label,
    Metadata,
    Other,
};

struct LlvmType {
    LlvmTypeKind          kind {LlvmTypeKind::Other};
    uint32_t              bits {0};
    uint32_t              elemType {0};
    uint32_t              numElems {0};
    uint32_t              addrSpace {0};
    uint32_t              retType {0};
    bool                  isPacked {false};
    std::vector<uint32_t> paramTypes;
};

struct LlvmGlobalVar {
    uint32_t valueId {0};
    uint32_t typeId {0}; // pointer or pointee typeId depending on opaque ptrs
    uint32_t initValId {0}; // 0 if undef/none, else valId+1
    uint32_t addrSpace {0};
    bool     isConst {false};
};

struct LlvmConst {
    uint32_t              valueId {0};
    uint32_t              typeId {0};
    bool                  isInt {false};
    bool                  isFloat {false};
    bool                  isNull {false};
    bool                  isUndef {false};
    uint64_t              intVal {0};
    bool                  isCastAlias {false};
    uint32_t              castSrcId {0};
    std::vector<uint32_t> dataWords;
    std::vector<uint32_t> aggElems; // value IDs for CST_CODE_AGGREGATE / GEP
};

struct LlvmInst {
    uint32_t              valueId {0};
    uint32_t              opcode {0}; // FunctionCodes
    uint32_t              typeId {0};
    uint32_t              subOp {0};
    uint32_t              bbIdx {0};
    uint32_t              extra {0}; // e.g. sourceElemType for GEP, calleeValId for CALL
    std::vector<uint32_t> ops;
};

enum class AirParamKind : uint8_t {
    Unknown = 0,
    Buffer,
    TextureSample,
    TextureRead,
    TextureWrite,
    Sampler,
    VertexInput,
    VertexId,
    InstanceId,
    FbFetch,
    StageIn,
    Position,
    VertexOutput,
    FragmentOutput,
    ThreadPosInGrid,
    ThreadPosInGroup,
    GroupPosInGrid,
    ThreadsPerGroup,
};

struct AirParamMeta {
    AirParamKind kind {AirParamKind::Unknown};
    uint32_t     argIndex {0};
    uint32_t     locationIndex {0};
    uint32_t     locationGlobalValId {0};
    uint32_t     fcPredGlobalValId {0};
    uint32_t     addrSpace {0};
    std::string  typeName;
};

struct AirOutputMeta {
    AirParamKind kind {AirParamKind::Unknown};
    uint32_t     locationIndex {0};
    std::string  typeName;
};

struct LlvmMetadataItem {
    enum class Kind : uint8_t { Null, String, Value, Node };
    Kind                  kind {Kind::Null};
    std::string           str;
    uint32_t              typeId {0};
    uint32_t              valueId {0};
    std::vector<uint32_t> elems; // 0 = null, else 1 + mdIdx
};

struct LlvmFunction {
    std::string           name;
    uint32_t              valueId {0};
    uint32_t              typeId {0};
    bool                  isProto {false};
    uint32_t              strtabOff {0};
    uint32_t              strtabLen {0};
    uint32_t              firstArgValId {0};
    uint32_t              firstConstValId {0};
    uint32_t              numBlocks {1};
    std::vector<LlvmConst> consts;
    std::vector<LlvmInst>  insts;
    std::vector<AirParamMeta>  airParams;
    std::vector<AirOutputMeta> airOutputs;
    std::unordered_map<uint32_t, std::string> valNames;
};

struct AirFuncConstMeta {
    uint32_t    initGlobalValId {0};
    std::string typeName;
    std::string name;
    uint32_t    index {0};
};

struct ParsedBitcodeModule {
    uint32_t                  version {0};
    uint32_t                  nextModValId {0};
    std::string               strtab;
    std::vector<LlvmType>     types;
    std::vector<LlvmGlobalVar> globals;
    std::vector<LlvmConst>    modConsts;
    std::vector<LlvmFunction> functions;
    std::vector<AirFuncConstMeta> funcConsts;
    std::vector<LlvmMetadataItem> mdItems;
    std::unordered_map<std::string, std::vector<uint32_t>> namedMd;
};

constexpr uint32_t kBlockInfoId       = 0;
constexpr uint32_t kModuleBlockId     = 8;
constexpr uint32_t kConstantsBlockId  = 11;
constexpr uint32_t kFunctionBlockId   = 12;
constexpr uint32_t kValueSymtabId     = 14;
constexpr uint32_t kMetadataBlockId   = 15;
constexpr uint32_t kTypeBlockIdNew    = 17;
constexpr uint32_t kStrtabBlockId     = 23;

uint64_t decodeSignedVbr(uint64_t v) {
    return (v & 1ULL) ? static_cast<uint64_t>(-static_cast<int64_t>(v >> 1)) : (v >> 1);
}

bool readRecordWithAbbrev(BitstreamCursor &cur,
                          uint32_t abbrevId,
                          const std::vector<AbbrevDef> &abbrevs,
                          uint32_t &codeOut,
                          std::vector<uint64_t> &opsOut,
                          std::vector<uint8_t> *blobOut = nullptr) {
    opsOut.clear();
    if (blobOut) blobOut->clear();

    if (abbrevId == 3U) {
        uint64_t code = 0, numOps = 0;
        if (!cur.readVbr(6, code) || !cur.readVbr(6, numOps)) return false;
        codeOut = static_cast<uint32_t>(code);
        for (uint64_t i = 0; i < numOps; ++i) {
            uint64_t op = 0;
            if (!cur.readVbr(6, op)) return false;
            opsOut.push_back(op);
        }
        return true;
    }

    uint32_t idx = abbrevId - 4U;
    if (idx >= abbrevs.size()) return false;
    const AbbrevDef &def = abbrevs[idx];
    std::vector<uint64_t> fields;
    for (size_t i = 0; i < def.ops.size(); ++i) {
        const AbbrevOp &op = def.ops[i];
        if (op.kind == AbbrevOpKind::Literal) {
            fields.push_back(op.val);
        } else if (op.kind == AbbrevOpKind::Fixed) {
            uint64_t v = 0;
            if (!cur.readBits(static_cast<uint32_t>(op.val), v)) return false;
            fields.push_back(v);
        } else if (op.kind == AbbrevOpKind::VBR) {
            uint64_t v = 0;
            if (!cur.readVbr(static_cast<uint32_t>(op.val), v)) return false;
            fields.push_back(v);
        } else if (op.kind == AbbrevOpKind::Char6) {
            uint64_t v = 0;
            if (!cur.readBits(6, v)) return false;
            fields.push_back(static_cast<uint64_t>(cur.decodeChar6(v)));
        } else if (op.kind == AbbrevOpKind::Array) {
            if (i + 1 >= def.ops.size()) return false;
            const AbbrevOp &eltOp = def.ops[++i];
            uint64_t count = 0;
            if (!cur.readVbr(6, count)) return false;
            for (uint64_t j = 0; j < count; ++j) {
                uint64_t v = 0;
                if (eltOp.kind == AbbrevOpKind::Fixed) {
                    if (!cur.readBits(static_cast<uint32_t>(eltOp.val), v)) return false;
                } else if (eltOp.kind == AbbrevOpKind::VBR) {
                    if (!cur.readVbr(static_cast<uint32_t>(eltOp.val), v)) return false;
                } else if (eltOp.kind == AbbrevOpKind::Char6) {
                    if (!cur.readBits(6, v)) return false;
                    v = static_cast<uint64_t>(cur.decodeChar6(v));
                } else {
                    return false;
                }
                fields.push_back(v);
            }
        } else if (op.kind == AbbrevOpKind::Blob) {
            uint64_t len = 0;
            if (!cur.readVbr(6, len)) return false;
            cur.align32();
            std::vector<uint8_t> tmp;
            if (!cur.readBytes(static_cast<size_t>(len), tmp)) return false;
            cur.align32();
            if (blobOut) *blobOut = std::move(tmp);
        }
    }

    if (fields.empty()) return false;
    codeOut = static_cast<uint32_t>(fields[0]);
    for (size_t i = 1; i < fields.size(); ++i) opsOut.push_back(fields[i]);
    return true;
}

bool readDefineAbbrev(BitstreamCursor &cur, AbbrevDef &out) {
    uint64_t numOps = 0;
    if (!cur.readVbr(5, numOps)) return false;
    out.ops.clear();
    for (uint64_t i = 0; i < numOps; ++i) {
        uint64_t isLit = 0;
        if (!cur.readBits(1, isLit)) return false;
        if (isLit) {
            uint64_t val = 0;
            if (!cur.readVbr(8, val)) return false;
            out.ops.push_back({AbbrevOpKind::Literal, val});
        } else {
            uint64_t enc = 0;
            if (!cur.readBits(3, enc)) return false;
            AbbrevOp op;
            op.kind = static_cast<AbbrevOpKind>(enc);
            if (op.kind == AbbrevOpKind::Fixed || op.kind == AbbrevOpKind::VBR) {
                if (!cur.readVbr(5, op.val)) return false;
            }
            out.ops.push_back(op);
        }
    }
    return true;
}

class BitcodeParser {
public:
    BitcodeParser(const uint8_t *data, size_t size) : data_(data), size_(size) {}

    bool parse(ParsedBitcodeModule &mod, std::string *errOut) {
        if (size_ < 4 || data_[0] != 0x42 || data_[1] != 0x43 || data_[2] != 0xC0 || data_[3] != 0xDE) {
            if (errOut) *errOut = "Missing LLVM bitcode magic (BC 0xC0 0xDE)";
            return false;
        }
        BitstreamCursor cur(data_, size_, 4);
        std::vector<AbbrevDef> topAbbrevs;
        while (!cur.atEnd()) {
            uint64_t id = 0;
            if (!cur.readBits(2, id)) break;
            if (id == 0) {
                cur.align32();
                break;
            }
            if (id != 1) {
                if (errOut) *errOut = "Unexpected top-level bitstream entry";
                return false;
            }
            if (!enterSubblock(cur, mod, topAbbrevs, 0)) {
                if (errOut) *errOut = "Failed parsing top-level bitcode block";
                return false;
            }
        }

        if (!mod.strtab.empty()) {
            for (auto &fn : mod.functions) {
                if (fn.name.empty() && fn.strtabLen > 0 &&
                    static_cast<size_t>(fn.strtabOff) + fn.strtabLen <= mod.strtab.size()) {
                    fn.name = mod.strtab.substr(fn.strtabOff, fn.strtabLen);
                }
            }
        }
        extractAirMetadata(mod);
        return true;
    }

private:
    const uint8_t *data_;
    size_t         size_;
    std::unordered_map<uint32_t, std::vector<AbbrevDef>> blockInfoAbbrevs_;
    size_t nextFnBodyIdx_ {0};
    std::string pendingNamedMd_;

    bool enterSubblock(BitstreamCursor &cur,
                       ParsedBitcodeModule &mod,
                       std::vector<AbbrevDef> & /*parentAbbrevs*/,
                       uint32_t parentBlockId) {
        uint64_t blockId = 0, codeLen = 0, numWords = 0;
        if (!cur.readVbr(8, blockId) || !cur.readVbr(4, codeLen)) return false;
        cur.align32();
        if (!cur.readBits(32, numWords)) return false;

        uint32_t bid = static_cast<uint32_t>(blockId);
        if (bid != kBlockInfoId && bid != kModuleBlockId && bid != kTypeBlockIdNew &&
            bid != kConstantsBlockId && bid != kFunctionBlockId &&
            bid != kValueSymtabId && bid != kMetadataBlockId && bid != kStrtabBlockId) {
            return cur.skipWords32(numWords);
        }

        std::vector<AbbrevDef> abbrevs;
        auto itInfo = blockInfoAbbrevs_.find(bid);
        if (itInfo != blockInfoAbbrevs_.end()) abbrevs = itInfo->second;

        uint32_t curBlockInfoTarget = 0;
        uint32_t curConstTypeId = 0;
        LlvmFunction *curFn = nullptr;
        uint32_t nextValId = 0;
        uint32_t curBB = 0;

        if (bid == kFunctionBlockId) {
            while (nextFnBodyIdx_ < mod.functions.size() && mod.functions[nextFnBodyIdx_].isProto) {
                nextFnBodyIdx_++;
            }
            if (nextFnBodyIdx_ < mod.functions.size()) {
                curFn = &mod.functions[nextFnBodyIdx_++];
                uint32_t paramCount = 0;
                if (curFn->typeId < mod.types.size() && mod.types[curFn->typeId].kind == LlvmTypeKind::Function) {
                    paramCount = static_cast<uint32_t>(mod.types[curFn->typeId].paramTypes.size());
                }
                curFn->firstArgValId   = mod.nextModValId;
                curFn->firstConstValId = curFn->firstArgValId + paramCount;
                nextValId = curFn->firstConstValId;
            }
        }

        std::vector<uint64_t> ops;
        std::vector<uint8_t> blob;
        while (!cur.atEnd()) {
            uint64_t abbrevId = 0;
            if (!cur.readBits(static_cast<uint32_t>(codeLen), abbrevId)) return false;
            if (abbrevId == 0) {
                cur.align32();
                return true;
            }
            if (abbrevId == 1) {
                if (bid == kFunctionBlockId) {
                    if (!enterFunctionChild(cur, mod, curFn, nextValId)) return false;
                } else {
                    if (!enterSubblock(cur, mod, abbrevs, bid)) return false;
                }
                continue;
            }
            if (abbrevId == 2) {
                AbbrevDef def;
                if (!readDefineAbbrev(cur, def)) return false;
                if (bid == kBlockInfoId) {
                    blockInfoAbbrevs_[curBlockInfoTarget].push_back(std::move(def));
                } else {
                    abbrevs.push_back(std::move(def));
                }
                continue;
            }

            uint32_t code = 0;
            if (!readRecordWithAbbrev(cur, static_cast<uint32_t>(abbrevId), abbrevs, code, ops, &blob)) return false;

            if (bid == kBlockInfoId) {
                if (code == 1 && !ops.empty()) curBlockInfoTarget = static_cast<uint32_t>(ops[0]);
            } else if (bid == kStrtabBlockId) {
                if (code == 1 && !blob.empty()) {
                    mod.strtab.assign(reinterpret_cast<const char *>(blob.data()), blob.size());
                }
            } else if (bid == kModuleBlockId) {
                if (code == 1 && !ops.empty()) {
                    mod.version = static_cast<uint32_t>(ops[0]);
                } else if (code == 7) { // GLOBALVAR
                    LlvmGlobalVar gv;
                    gv.valueId = mod.nextModValId++;
                    size_t idx = (mod.version >= 2) ? 2U : 0U;
                    if (ops.size() > idx + 3U) {
                        gv.typeId    = static_cast<uint32_t>(ops[idx]);
                        uint64_t rawTy = ops[idx + 1U];
                        gv.isConst   = (rawTy & 1U) != 0;
                        gv.addrSpace = static_cast<uint32_t>(rawTy >> 2);
                        gv.initValId = static_cast<uint32_t>(ops[idx + 2U]);
                    }
                    mod.globals.push_back(gv);
                } else if (code == 8) { // FUNCTION
                    LlvmFunction fn;
                    fn.valueId = mod.nextModValId++;
                    if (mod.version >= 2 && ops.size() >= 5) {
                        fn.strtabOff = static_cast<uint32_t>(ops[0]);
                        fn.strtabLen = static_cast<uint32_t>(ops[1]);
                        fn.typeId    = static_cast<uint32_t>(ops[2]);
                        fn.isProto   = (ops[4] != 0);
                    } else if (ops.size() >= 3) {
                        fn.typeId  = static_cast<uint32_t>(ops[0]);
                        fn.isProto = (ops[2] != 0);
                    }
                    mod.functions.push_back(std::move(fn));
                } else if (code == 9 || code == 14 || code == 18) { // ALIAS_OLD / ALIAS / IFUNC
                    mod.nextModValId++;
                }
            } else if (bid == kTypeBlockIdNew) {
                handleTypeRecord(code, ops, mod);
            } else if (bid == kMetadataBlockId) {
                handleMetadataRecord(code, ops, blob, mod);
            } else if (bid == kConstantsBlockId) {
                if (parentBlockId == kModuleBlockId || !curFn) {
                    handleConstantRecord(code, ops, curConstTypeId, nullptr, &mod, mod.nextModValId);
                } else {
                    handleConstantRecord(code, ops, curConstTypeId, curFn, nullptr, nextValId);
                }
            } else if (bid == kFunctionBlockId && curFn) {
                handleFunctionRecord(code, ops, mod, *curFn, nextValId, curBB);
            }
        }
        return false;
    }

    bool enterFunctionChild(BitstreamCursor &cur,
                            ParsedBitcodeModule &mod,
                            LlvmFunction *curFn,
                            uint32_t &nextValId) {
        uint64_t blockId = 0, codeLen = 0, numWords = 0;
        if (!cur.readVbr(8, blockId) || !cur.readVbr(4, codeLen)) return false;
        cur.align32();
        if (!cur.readBits(32, numWords)) return false;

        uint32_t bid = static_cast<uint32_t>(blockId);
        if (bid != kConstantsBlockId && bid != kValueSymtabId) {
            return cur.skipWords32(numWords);
        }

        std::vector<AbbrevDef> abbrevs;
        auto itInfo = blockInfoAbbrevs_.find(bid);
        if (itInfo != blockInfoAbbrevs_.end()) abbrevs = itInfo->second;

        uint32_t curConstTypeId = 0;
        std::vector<uint64_t> ops;
        std::vector<uint8_t> blob;
        while (!cur.atEnd()) {
            uint64_t abbrevId = 0;
            if (!cur.readBits(static_cast<uint32_t>(codeLen), abbrevId)) return false;
            if (abbrevId == 0) {
                cur.align32();
                return true;
            }
            if (abbrevId == 1) {
                if (!enterSubblock(cur, mod, abbrevs, bid)) return false;
                continue;
            }
            if (abbrevId == 2) {
                AbbrevDef def;
                if (!readDefineAbbrev(cur, def)) return false;
                abbrevs.push_back(std::move(def));
                continue;
            }
            uint32_t code = 0;
            if (!readRecordWithAbbrev(cur, static_cast<uint32_t>(abbrevId), abbrevs, code, ops, &blob)) return false;
            if (bid == kConstantsBlockId && curFn) {
                handleConstantRecord(code, ops, curConstTypeId, curFn, nullptr, nextValId);
            } else if (bid == kValueSymtabId && curFn && code == 1 && ops.size() >= 2) {
                uint32_t vid = static_cast<uint32_t>(ops[0]);
                std::string name;
                for (size_t i = 1; i < ops.size(); ++i) name.push_back(static_cast<char>(ops[i]));
                curFn->valNames[vid] = std::move(name);
            }
        }
        return false;
    }

    void handleTypeRecord(uint32_t code, const std::vector<uint64_t> &ops, ParsedBitcodeModule &mod) {
        if (code == 1) return; // NUMENTRY
        if (code == 19) return; // STRUCT_NAME (does not create a type table entry)
        LlvmType t;
        if (code == 2) t.kind = LlvmTypeKind::Void;
        else if (code == 3) { t.kind = LlvmTypeKind::Float; t.bits = 32; }
        else if (code == 4) { t.kind = LlvmTypeKind::Float; t.bits = 64; }
        else if (code == 5) { t.kind = LlvmTypeKind::Label; }
        else if (code == 7 && !ops.empty()) { t.kind = LlvmTypeKind::Int; t.bits = static_cast<uint32_t>(ops[0]); }
        else if (code == 8 && !ops.empty()) {
            t.kind      = LlvmTypeKind::Ptr;
            t.elemType  = static_cast<uint32_t>(ops[0]);
            t.addrSpace = (ops.size() >= 2) ? static_cast<uint32_t>(ops[1]) : 0;
        } else if (code == 9 && ops.size() >= 3) { // FUNCTION_OLD
            t.kind    = LlvmTypeKind::Function;
            t.retType = static_cast<uint32_t>(ops[2]);
            for (size_t i = 3; i < ops.size(); ++i) t.paramTypes.push_back(static_cast<uint32_t>(ops[i]));
        } else if (code == 10) { t.kind = LlvmTypeKind::Float; t.bits = 16; } // HALF
        else if (code == 11 && ops.size() >= 2) {
            t.kind     = LlvmTypeKind::Array;
            t.numElems = static_cast<uint32_t>(ops[0]);
            t.elemType = static_cast<uint32_t>(ops[1]);
        } else if (code == 12 && ops.size() >= 2) {
            t.kind     = LlvmTypeKind::Vector;
            t.numElems = static_cast<uint32_t>(ops[0]);
            t.elemType = static_cast<uint32_t>(ops[1]);
        } else if (code == 16) { t.kind = LlvmTypeKind::Metadata; }
        else if ((code == 18 || code == 20) && !ops.empty()) {
            t.kind     = LlvmTypeKind::Struct;
            t.isPacked = (ops[0] != 0);
            for (size_t i = 1; i < ops.size(); ++i) t.paramTypes.push_back(static_cast<uint32_t>(ops[i]));
        } else if (code == 21 && ops.size() >= 2) {
            t.kind    = LlvmTypeKind::Function;
            t.retType = static_cast<uint32_t>(ops[1]);
            for (size_t i = 2; i < ops.size(); ++i) t.paramTypes.push_back(static_cast<uint32_t>(ops[i]));
        } else if (code == 25) {
            t.kind      = LlvmTypeKind::Ptr;
            t.addrSpace = ops.empty() ? 0 : static_cast<uint32_t>(ops[0]);
        }
        mod.types.push_back(std::move(t));
    }

    void handleConstantRecord(uint32_t code,
                              const std::vector<uint64_t> &ops,
                              uint32_t &curConstTypeId,
                              LlvmFunction *fn,
                              ParsedBitcodeModule *modConstsTarget,
                              uint32_t &nextValId) {
        if (code == 1 && !ops.empty()) {
            curConstTypeId = static_cast<uint32_t>(ops[0]);
            return;
        }
        LlvmConst c;
        c.valueId = nextValId;
        c.typeId  = curConstTypeId;
        if (code == 2) {
            c.isNull = true;
        } else if (code == 3 || code == 26) { // UNDEF / POISON
            c.isUndef = true;
        } else if (code == 4 && !ops.empty()) {
            c.isInt  = true;
            c.intVal = decodeSignedVbr(ops[0]);
        } else if (code == 6 && !ops.empty()) {
            c.isFloat = true;
            c.intVal  = ops[0];
        } else if (code == 7) { // AGGREGATE
            for (uint64_t v : ops) c.aggElems.push_back(static_cast<uint32_t>(v));
        } else if (code == 11 && ops.size() >= 3) { // CST_CODE_CE_CAST: [opcode, opty, opValId]
            c.isCastAlias = true;
            c.castSrcId   = static_cast<uint32_t>(ops[2]);
        } else if (code == 22) { // CST_CODE_DATA
            for (uint64_t w : ops) c.dataWords.push_back(static_cast<uint32_t>(w));
        }
        if (fn) {
            fn->consts.push_back(std::move(c));
        } else if (modConstsTarget) {
            modConstsTarget->modConsts.push_back(std::move(c));
        }
        nextValId++;
    }

    void handleMetadataRecord(uint32_t code,
                              const std::vector<uint64_t> &ops,
                              const std::vector<uint8_t> &blob,
                              ParsedBitcodeModule &mod) {
        if (code == 35 && ops.size() >= 2 && !blob.empty()) { // METADATA_STRINGS
            uint32_t count  = static_cast<uint32_t>(ops[0]);
            size_t   off    = static_cast<size_t>(ops[1]);
            if (off <= blob.size()) {
                BitstreamCursor lenCur(blob.data(), off, 0);
                size_t strPos = off;
                for (uint32_t i = 0; i < count; ++i) {
                    uint64_t slen64 = 0;
                    if (!lenCur.readVbr(6, slen64)) break;
                    size_t slen = static_cast<size_t>(slen64);
                    if (strPos + slen > blob.size()) break;
                    LlvmMetadataItem item;
                    item.kind = LlvmMetadataItem::Kind::String;
                    item.str.assign(reinterpret_cast<const char *>(blob.data() + strPos), slen);
                    strPos += slen;
                    mod.mdItems.push_back(std::move(item));
                }
            }
        } else if (code == 1) { // METADATA_STRING_OLD
            LlvmMetadataItem item;
            item.kind = LlvmMetadataItem::Kind::String;
            for (uint64_t ch : ops) item.str.push_back(static_cast<char>(ch));
            mod.mdItems.push_back(std::move(item));
        } else if (code == 2 && ops.size() >= 2) { // METADATA_VALUE
            LlvmMetadataItem item;
            item.kind    = LlvmMetadataItem::Kind::Value;
            item.typeId  = static_cast<uint32_t>(ops[0]);
            item.valueId = static_cast<uint32_t>(ops[1]);
            mod.mdItems.push_back(std::move(item));
        } else if (code == 3 || code == 5) { // NODE / DISTINCT_NODE
            LlvmMetadataItem item;
            item.kind = LlvmMetadataItem::Kind::Node;
            for (uint64_t v : ops) item.elems.push_back(static_cast<uint32_t>(v));
            mod.mdItems.push_back(std::move(item));
        } else if (code == 4) { // METADATA_NAME
            pendingNamedMd_.clear();
            for (uint64_t ch : ops) pendingNamedMd_.push_back(static_cast<char>(ch));
        } else if (code == 10) { // METADATA_NAMED_NODE
            std::vector<uint32_t> nodes;
            for (uint64_t v : ops) nodes.push_back(static_cast<uint32_t>(v));
            if (!pendingNamedMd_.empty()) {
                mod.namedMd[pendingNamedMd_] = std::move(nodes);
                pendingNamedMd_.clear();
            }
        }
    }

    void extractAirMetadata(ParsedBitcodeModule &mod) {
        auto getItem = [&](uint32_t oneBasedIdx) -> const LlvmMetadataItem * {
            if (oneBasedIdx == 0 || oneBasedIdx > mod.mdItems.size()) return nullptr;
            return &mod.mdItems[oneBasedIdx - 1U];
        };
        auto findConstInt = [&](const LlvmMetadataItem *it, uint32_t &outVal) -> bool {
            if (!it || it->kind != LlvmMetadataItem::Kind::Value) return false;
            uint32_t vid = it->valueId;
            for (size_t i = 0; i < mod.modConsts.size(); ++i) {
                const auto &mc = mod.modConsts[i];
                uint32_t mcVid = (mc.valueId != 0U) ? mc.valueId : static_cast<uint32_t>(mod.globals.size() + mod.functions.size() + i);
                if (mcVid == vid) {
                    if (mc.isInt) { outVal = static_cast<uint32_t>(mc.intVal); return true; }
                    if (mc.isNull) { outVal = 0U; return true; }
                    return false;
                }
            }
            return false;
        };

        const char *stageNames[] = {"air.kernel", "air.vertex", "air.fragment", "air.ci", "air.visible"};
        for (const char *sn : stageNames) {
            auto itNamed = mod.namedMd.find(sn);
            if (itNamed == mod.namedMd.end()) continue;
            for (uint32_t rootMdIdx : itNamed->second) {
                if (rootMdIdx >= mod.mdItems.size()) continue;
                const auto &root = mod.mdItems[rootMdIdx];
                if (root.kind != LlvmMetadataItem::Kind::Node || root.elems.empty()) continue;
                const LlvmMetadataItem *fnValMd = getItem(root.elems[0]);
                if (!fnValMd || fnValMd->kind != LlvmMetadataItem::Kind::Value) continue;
                LlvmFunction *target = nullptr;
                for (auto &fn : mod.functions) {
                    if (!fn.isProto && fn.valueId == fnValMd->valueId) {
                        target = &fn;
                        break;
                    }
                }
                if (!target) continue;

                // Outputs node (elem 1)
                if (root.elems.size() >= 2) {
                    if (const auto *outsNode = getItem(root.elems[1])) {
                        uint32_t nextVOutLoc = 0;
                        uint32_t nextRtLoc   = 0;
                        for (uint32_t outMdRef : outsNode->elems) {
                            const auto *om = getItem(outMdRef);
                            if (!om || om->kind != LlvmMetadataItem::Kind::Node) continue;
                            AirOutputMeta aom;
                            uint32_t explicitLoc = UINT32_MAX;
                            for (size_t k = 0; k < om->elems.size(); ++k) {
                                const auto *sub = getItem(om->elems[k]);
                                if (!sub || sub->kind != LlvmMetadataItem::Kind::String) continue;
                                if (sub->str == "air.position") aom.kind = AirParamKind::Position;
                                else if (sub->str == "air.vertex_output") aom.kind = AirParamKind::VertexOutput;
                                else if (sub->str == "air.render_target" || sub->str == "air.color" ||
                                         sub->str == "air.visible_output" || sub->str == "air.ci_builtin") {
                                    aom.kind = AirParamKind::FragmentOutput;
                                } else if (sub->str == "air.location_index" && k + 1 < om->elems.size()) {
                                    uint32_t loc = 0;
                                    if (findConstInt(getItem(om->elems[k + 1]), loc)) explicitLoc = loc;
                                } else if (sub->str == "air.arg_type_name" && k + 1 < om->elems.size()) {
                                    if (const auto *tn = getItem(om->elems[k + 1])) aom.typeName = tn->str;
                                }
                            }
                            if (aom.kind == AirParamKind::VertexOutput) {
                                aom.locationIndex = (explicitLoc != UINT32_MAX) ? explicitLoc : nextVOutLoc++;
                            } else if (aom.kind == AirParamKind::FragmentOutput) {
                                aom.locationIndex = (explicitLoc != UINT32_MAX) ? explicitLoc : nextRtLoc++;
                            }
                            if (aom.kind != AirParamKind::Unknown) target->airOutputs.push_back(std::move(aom));
                        }
                    }
                }

                // Inputs node (elem 2)
                if (root.elems.size() >= 3) {
                    if (const auto *insNode = getItem(root.elems[2])) {
                        uint32_t nextInLoc  = 0U;
                        uint32_t nextTexLoc = 0U;
                        uint32_t nextSmpLoc = 0U;
                        uint32_t nextBufLoc = 0U;
                        for (uint32_t inMdRef : insNode->elems) {
                            const auto *pm = getItem(inMdRef);
                            if (!pm || pm->kind != LlvmMetadataItem::Kind::Node || pm->elems.empty()) continue;
                            AirParamMeta apm;
                            uint32_t explicitInLoc = UINT32_MAX;
                            uint32_t argIdx = 0;
                            if (findConstInt(getItem(pm->elems[0]), argIdx)) apm.argIndex = argIdx;
                            for (size_t k = 1; k < pm->elems.size(); ++k) {
                                const auto *sub = getItem(pm->elems[k]);
                                if (!sub || sub->kind != LlvmMetadataItem::Kind::String) continue;
                                if (sub->str == "air.buffer" || sub->str == "air.ci_pointer") apm.kind = AirParamKind::Buffer;
                                else if (sub->str == "air.texture" || sub->str == "air.ci_texture") apm.kind = AirParamKind::TextureSample;
                                else if (sub->str == "air.write" && apm.kind == AirParamKind::TextureSample) apm.kind = AirParamKind::TextureWrite;
                                else if (sub->str == "air.read" && apm.kind == AirParamKind::TextureSample) apm.kind = AirParamKind::TextureRead;
                                else if (sub->str == "air.sampler" || sub->str == "air.ci_sampler") apm.kind = AirParamKind::Sampler;
                                else if (sub->str == "air.vertex_input" || sub->str == "air.fragment_input" ||
                                         sub->str == "air.visible_input" || sub->str == "air.ci_builtin") {
                                    apm.kind = AirParamKind::VertexInput;
                                } else if (sub->str == "air.vertex_id") apm.kind = AirParamKind::VertexId;
                                else if (sub->str == "air.instance_id") apm.kind = AirParamKind::InstanceId;
                                else if (sub->str == "air.position") apm.kind = AirParamKind::Position;
                                else if (sub->str == "air.render_target" || sub->str == "air.color") apm.kind = AirParamKind::FbFetch;
                                else if (sub->str == "air.stage_in") apm.kind = AirParamKind::StageIn;
                                else if (sub->str == "air.thread_position_in_grid") apm.kind = AirParamKind::ThreadPosInGrid;
                                else if (sub->str == "air.thread_position_in_threadgroup") apm.kind = AirParamKind::ThreadPosInGroup;
                                else if (sub->str == "air.threadgroup_position_in_grid") apm.kind = AirParamKind::GroupPosInGrid;
                                else if (sub->str == "air.threads_per_threadgroup") apm.kind = AirParamKind::ThreadsPerGroup;
                                else if (sub->str == "air.location_index" && k + 1 < pm->elems.size()) {
                                    uint32_t loc = 0;
                                    const auto *locMd = getItem(pm->elems[k + 1]);
                                    if (findConstInt(locMd, loc)) {
                                        apm.locationIndex = loc;
                                        explicitInLoc = loc;
                                    } else if (locMd && locMd->kind == LlvmMetadataItem::Kind::Value) {
                                        apm.locationGlobalValId = locMd->valueId;
                                    }
                                } else if (sub->str == "air.function_constant" && k + 1 < pm->elems.size()) {
                                    const auto *fcNode = getItem(pm->elems[k + 1]);
                                    if (fcNode && fcNode->kind == LlvmMetadataItem::Kind::Node && !fcNode->elems.empty()) {
                                        const auto *predMd = getItem(fcNode->elems[0]);
                                        if (predMd && predMd->kind == LlvmMetadataItem::Kind::Value) {
                                            apm.fcPredGlobalValId = predMd->valueId;
                                        }
                                    }
                                } else if (sub->str == "air.address_space" && k + 1 < pm->elems.size()) {
                                    uint32_t as = 0;
                                    if (findConstInt(getItem(pm->elems[k + 1]), as)) apm.addrSpace = as;
                                } else if (sub->str == "air.arg_type_name" && k + 1 < pm->elems.size()) {
                                    if (const auto *tn = getItem(pm->elems[k + 1])) apm.typeName = tn->str;
                                }
                            }
                            if (apm.kind == AirParamKind::VertexInput || apm.kind == AirParamKind::StageIn) {
                                if (explicitInLoc == UINT32_MAX) apm.locationIndex = nextInLoc++;
                                else if (explicitInLoc >= nextInLoc) nextInLoc = explicitInLoc + 1U;
                            } else if (apm.kind == AirParamKind::TextureSample ||
                                       apm.kind == AirParamKind::TextureRead ||
                                       apm.kind == AirParamKind::TextureWrite) {
                                if (explicitInLoc == UINT32_MAX) apm.locationIndex = nextTexLoc++;
                                else if (explicitInLoc >= nextTexLoc) nextTexLoc = explicitInLoc + 1U;
                            } else if (apm.kind == AirParamKind::Sampler) {
                                if (explicitInLoc == UINT32_MAX) apm.locationIndex = nextSmpLoc++;
                                else if (explicitInLoc >= nextSmpLoc) nextSmpLoc = explicitInLoc + 1U;
                            } else if (apm.kind == AirParamKind::Buffer) {
                                if (explicitInLoc == UINT32_MAX) apm.locationIndex = nextBufLoc++;
                                else if (explicitInLoc >= nextBufLoc) nextBufLoc = explicitInLoc + 1U;
                            }
                            if (apm.kind != AirParamKind::Unknown) target->airParams.push_back(std::move(apm));
                        }
                    }
                }
            }
        }

        auto itFc = mod.namedMd.find("air.function_constants");
        if (itFc != mod.namedMd.end()) {
            for (uint32_t rootMdIdx : itFc->second) {
                if (rootMdIdx >= mod.mdItems.size()) continue;
                const auto &root = mod.mdItems[rootMdIdx];
                if (root.kind != LlvmMetadataItem::Kind::Node || root.elems.size() < 4) continue;
                const LlvmMetadataItem *gvMd = getItem(root.elems[0]);
                const LlvmMetadataItem *tyMd = getItem(root.elems[1]);
                const LlvmMetadataItem *nmMd = getItem(root.elems[2]);
                const LlvmMetadataItem *ixMd = getItem(root.elems[3]);
                if (!gvMd || gvMd->kind != LlvmMetadataItem::Kind::Value) continue;
                AirFuncConstMeta fcm;
                fcm.initGlobalValId = gvMd->valueId;
                if (tyMd && tyMd->kind == LlvmMetadataItem::Kind::String) fcm.typeName = tyMd->str;
                if (nmMd && nmMd->kind == LlvmMetadataItem::Kind::String) fcm.name     = nmMd->str;
                uint32_t idxVal = 0;
                if (findConstInt(ixMd, idxVal)) fcm.index = idxVal;
                mod.funcConsts.push_back(std::move(fcm));
            }
        }
    }

    uint32_t resolveRelId(uint32_t curId, uint64_t rel) {
        return (rel <= curId) ? static_cast<uint32_t>(curId - rel) : 0U;
    }

    uint32_t resolveSignedRelId(uint32_t curId, uint64_t enc) {
        int64_t delta = static_cast<int64_t>(decodeSignedVbr(enc));
        int64_t id = static_cast<int64_t>(curId) - delta;
        return (id >= 0) ? static_cast<uint32_t>(id) : 0U;
    }

    void handleFunctionRecord(uint32_t code,
                              const std::vector<uint64_t> &ops,
                              const ParsedBitcodeModule &mod,
                              LlvmFunction &fn,
                              uint32_t &nextValId,
                              uint32_t &curBB) {
        if (code == 1 && !ops.empty()) { // DECLAREBLOCKS
            fn.numBlocks = std::max<uint32_t>(1U, static_cast<uint32_t>(ops[0]));
            return;
        }
        LlvmInst inst;
        inst.bbIdx = curBB;
        if (code == 2 && ops.size() >= 3) { // BINOP
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]), resolveRelId(inst.valueId, ops[1]) };
            inst.subOp   = static_cast<uint32_t>(ops[2]);
            fn.insts.push_back(std::move(inst));
        } else if (code == 56 && ops.size() >= 2) { // UNOP (FNeg = subOp 0)
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]) };
            inst.subOp   = static_cast<uint32_t>(ops[1]);
            fn.insts.push_back(std::move(inst));
        } else if (code == 3 && ops.size() >= 3) { // CAST
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]) };
            inst.typeId  = static_cast<uint32_t>(ops[1]);
            inst.subOp   = static_cast<uint32_t>(ops[2]);
            fn.insts.push_back(std::move(inst));
        } else if ((code == 5 || code == 29) && ops.size() >= 3) { // SELECT / VSELECT
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = {
                resolveRelId(inst.valueId, ops[0]),
                resolveRelId(inst.valueId, ops[1]),
                resolveRelId(inst.valueId, ops[2]),
            };
            fn.insts.push_back(std::move(inst));
        } else if (code == 6 && ops.size() >= 2) { // EXTRACTELT
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]), resolveRelId(inst.valueId, ops[1]) };
            fn.insts.push_back(std::move(inst));
        } else if (code == 7 && ops.size() >= 3) { // INSERTELT
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = {
                resolveRelId(inst.valueId, ops[0]),
                resolveRelId(inst.valueId, ops[1]),
                resolveRelId(inst.valueId, ops[2]),
            };
            fn.insts.push_back(std::move(inst));
        } else if (code == 8 && ops.size() >= 3) { // SHUFFLEVEC
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = {
                resolveRelId(inst.valueId, ops[0]),
                resolveRelId(inst.valueId, ops[1]),
                resolveRelId(inst.valueId, ops[2]),
            };
            fn.insts.push_back(std::move(inst));
        } else if ((code == 9 || code == 28) && ops.size() >= 3) { // CMP / CMP2
            inst.valueId = nextValId++;
            inst.opcode  = 28;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]), resolveRelId(inst.valueId, ops[1]) };
            inst.subOp   = static_cast<uint32_t>(ops[2]);
            fn.insts.push_back(std::move(inst));
        } else if (code == 10) { // RET
            inst.opcode = code;
            if (!ops.empty()) inst.ops.push_back(resolveRelId(nextValId, ops[0]));
            fn.insts.push_back(std::move(inst));
            curBB++;
        } else if (code == 11 && !ops.empty()) { // BR
            inst.opcode = code;
            if (ops.size() >= 3) {
                inst.ops = {
                    static_cast<uint32_t>(ops[0]), // trueBB
                    static_cast<uint32_t>(ops[1]), // falseBB
                    resolveRelId(nextValId, ops[2]),
                };
            } else {
                inst.ops = { static_cast<uint32_t>(ops[0]) }; // targetBB
            }
            fn.insts.push_back(std::move(inst));
            curBB++;
        } else if (code == 12 && ops.size() >= 3 && ((ops.size() - 3U) % 2U) == 0U) { // SWITCH: [opty, cond_rel, defaultBB, (constValId_abs, targetBB)...]
            inst.opcode = code;
            inst.typeId = static_cast<uint32_t>(ops[0]);
            inst.extra  = static_cast<uint32_t>(ops[2]); // defaultBB
            inst.ops.push_back(resolveRelId(nextValId, ops[1])); // cond
            for (size_t i = 3; i + 1 < ops.size(); i += 2) {
                inst.ops.push_back(static_cast<uint32_t>(ops[i]));      // caseConstValId (abs)
                inst.ops.push_back(static_cast<uint32_t>(ops[i + 1U])); // targetBB
            }
            fn.insts.push_back(std::move(inst));
            curBB++;
        } else if (code == 12 || code == 15 || code == 31 || code == 39) { // SWITCH (malformed) / UNREACHABLE / RESUME
            inst.opcode = code;
            fn.insts.push_back(std::move(inst));
            curBB++;
        } else if (code == 16 && ops.size() >= 3) { // PHI: [ty, val0, bb0, val1, bb1, ...]
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.typeId  = static_cast<uint32_t>(ops[0]);
            for (size_t i = 1; i + 1 < ops.size(); i += 2) {
                inst.ops.push_back(resolveSignedRelId(inst.valueId, ops[i]));
                inst.ops.push_back(static_cast<uint32_t>(ops[i + 1]));
            }
            fn.insts.push_back(std::move(inst));
        } else if (code == 19 && ops.size() >= 3) { // ALLOCA: [instty, opty, op, align]
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.typeId  = static_cast<uint32_t>(ops[0]);
            fn.insts.push_back(std::move(inst));
        } else if (code == 20 && ops.size() >= 2) { // LOAD
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops     = { resolveRelId(inst.valueId, ops[0]) };
            inst.typeId  = static_cast<uint32_t>(ops[1]);
            fn.insts.push_back(std::move(inst));
        } else if (code == 43 && ops.size() >= 4) { // GEP: [inbounds, srcElemTy, basePtr, idx0...]
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.typeId  = static_cast<uint32_t>(ops[1]); // source element type
            for (size_t i = 2; i < ops.size(); ++i) {
                inst.ops.push_back(resolveRelId(inst.valueId, ops[i]));
            }
            fn.insts.push_back(std::move(inst));
        } else if ((code == 4 || code == 30) && ops.size() >= 2) { // GEP_OLD
            inst.valueId = nextValId++;
            inst.opcode  = 43;
            for (size_t i = 0; i < ops.size(); ++i) {
                inst.ops.push_back(resolveRelId(inst.valueId, ops[i]));
            }
            fn.insts.push_back(std::move(inst));
        } else if (code == 44 && ops.size() >= 3) { // STORE: [ptr, val, align...] or [ptr, val]
            inst.opcode = code;
            inst.ops    = { resolveRelId(nextValId, ops[0]), resolveRelId(nextValId, ops[1]) };
            fn.insts.push_back(std::move(inst));
        } else if (code == 24 && ops.size() >= 2) { // STORE_OLD
            inst.opcode = 44;
            inst.ops    = { resolveRelId(nextValId, ops[0]), resolveRelId(nextValId, ops[1]) };
            fn.insts.push_back(std::move(inst));
        } else if (code == 26 && ops.size() >= 2) { // EXTRACTVAL: [agg, idx0...]
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops.push_back(resolveRelId(inst.valueId, ops[0]));
            for (size_t i = 1; i < ops.size(); ++i) inst.ops.push_back(static_cast<uint32_t>(ops[i]));
            fn.insts.push_back(std::move(inst));
        } else if (code == 27 && ops.size() >= 3) { // INSERTVAL: [agg, elt, idx0...]
            inst.valueId = nextValId++;
            inst.opcode  = code;
            inst.ops.push_back(resolveRelId(inst.valueId, ops[0]));
            inst.ops.push_back(resolveRelId(inst.valueId, ops[1]));
            for (size_t i = 2; i < ops.size(); ++i) inst.ops.push_back(static_cast<uint32_t>(ops[i]));
            fn.insts.push_back(std::move(inst));
        } else if (code == 34 && ops.size() >= 3) { // CALL
            uint64_t ccFlags = ops[1];
            size_t idx = 2U;
            if (ccFlags & (1ULL << 17)) idx++; // HasFMF
            uint32_t fnTyId = 0;
            bool hasFnTy = false;
            if (ccFlags & (1ULL << 15)) {
                if (idx < ops.size()) fnTyId = static_cast<uint32_t>(ops[idx++]);
                hasFnTy = true;
            }
            uint32_t calleeId = (idx < ops.size()) ? resolveRelId(nextValId, ops[idx++]) : 0U;
            bool isVoid = false;
            if (hasFnTy && fnTyId < mod.types.size() && mod.types[fnTyId].kind == LlvmTypeKind::Function) {
                uint32_t rt = mod.types[fnTyId].retType;
                if (rt < mod.types.size() && mod.types[rt].kind == LlvmTypeKind::Void) isVoid = true;
                inst.typeId = rt;
            } else {
                for (const auto &cand : mod.functions) {
                    if (cand.valueId == calleeId && cand.typeId < mod.types.size()) {
                        uint32_t rt = mod.types[cand.typeId].retType;
                        if (rt < mod.types.size() && mod.types[rt].kind == LlvmTypeKind::Void) isVoid = true;
                        inst.typeId = rt;
                        break;
                    }
                }
            }
            inst.opcode  = code;
            inst.extra   = calleeId;
            if (!isVoid) inst.valueId = nextValId++;
            uint32_t refBase = isVoid ? nextValId : inst.valueId;
            for (; idx < ops.size(); ++idx) {
                inst.ops.push_back(resolveRelId(refBase, ops[idx]));
            }
            fn.insts.push_back(std::move(inst));
        } else if (code == 23 || code == 37 || code == 38 || code == 41 || code == 46 || code == 58 || code == 59) {
            nextValId++;
        }
    }
};

// ============================================================================
// SPIR-V Module Builder
// ============================================================================

class SpirvBuilder {
public:
    uint32_t allocId() { return nextId_++; }

    void emit(spv::Op op, const std::vector<uint32_t> &words, std::vector<uint32_t> &sec) {
        uint32_t wc = static_cast<uint32_t>(1U + words.size());
        sec.push_back((wc << 16) | static_cast<uint32_t>(op));
        sec.insert(sec.end(), words.begin(), words.end());
    }

    void emitString(const std::string &s, std::vector<uint32_t> &out) {
        size_t len = s.size() + 1;
        size_t words = (len + 3) / 4;
        for (size_t w = 0; w < words; ++w) {
            uint32_t word = 0;
            for (size_t b = 0; b < 4; ++b) {
                size_t idx = w * 4 + b;
                uint8_t ch = (idx < s.size()) ? static_cast<uint8_t>(s[idx]) : 0;
                word |= (static_cast<uint32_t>(ch) << (b * 8));
            }
            out.push_back(word);
        }
    }

    std::vector<uint32_t> finalize() {
        std::vector<uint32_t> out;
        out.push_back(spv::MagicNumber);
        out.push_back(0x00010000U); // SPIR-V 1.0
        out.push_back(0x00000000U);
        out.push_back(nextId_);
        out.push_back(0U);

        auto append = [&](const std::vector<uint32_t> &s) {
            out.insert(out.end(), s.begin(), s.end());
        };
        append(caps);
        append(exts);
        append(extImports);
        append(memModel);
        append(entryPoints);
        append(execModes);
        append(debugNames);
        append(decorations);
        append(typesConstsVars);
        append(functions);
        return out;
    }

    std::vector<uint32_t> caps;
    std::vector<uint32_t> exts;
    std::vector<uint32_t> extImports;
    std::vector<uint32_t> memModel;
    std::vector<uint32_t> entryPoints;
    std::vector<uint32_t> execModes;
    std::vector<uint32_t> debugNames;
    std::vector<uint32_t> decorations;
    std::vector<uint32_t> typesConstsVars;
    std::vector<uint32_t> functions;

private:
    uint32_t nextId_ {1};
};

} // namespace

inline uint32_t rd32be(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool nvParseMetallib(const uint8_t *data,
                     size_t size,
                     NvMetallibArchive &out,
                     std::string *errOut,
                     bool copyBitcode) {
    out = NvMetallibArchive{};
    if (!data || size < 88U) {
        if (errOut) *errOut = "Metallib buffer too small";
        return false;
    }

    out.sliceOffset = 0;
    out.sliceSize   = size;

    // Unwrap Mach-O universal/fat metallib (0xCAFEBABE, e.g. QuartzCore default.metallib)
    if (data[0] == 0xCA && data[1] == 0xFE && data[2] == 0xBA && data[3] == 0xBE) {
        uint32_t nfat = rd32be(data + 4);
        if (nfat == 0U || nfat > 64U || 8ULL + static_cast<uint64_t>(nfat) * 20ULL > size) {
            if (errOut) *errOut = "Invalid fat metallib header";
            return false;
        }
        bool foundSlice = false;
        for (uint32_t i = 0; i < nfat; ++i) {
            const uint8_t *arch = data + 8U + i * 20U;
            uint32_t off = rd32be(arch + 8U);
            uint32_t sz  = rd32be(arch + 12U);
            if (off < size && sz >= 88U &&
                static_cast<uint64_t>(off) + static_cast<uint64_t>(sz) <= size &&
                data[off] == 'M' && data[off + 1] == 'T' &&
                data[off + 2] == 'L' && data[off + 3] == 'B') {
                data += off;
                size  = sz;
                out.sliceOffset = off;
                out.sliceSize   = sz;
                foundSlice = true;
                break;
            }
        }
        if (!foundSlice) {
            if (errOut) *errOut = "No MTLB slice inside fat metallib";
            return false;
        }
    }

    if (data[0] != 'M' || data[1] != 'T' || data[2] != 'L' || data[3] != 'B') {
        if (errOut) *errOut = "Invalid MTLB magic";
        return false;
    }

    out.targetPlatform = rd16le(data + 4);
    out.fileVersion    = rd16le(data + 6);

    uint64_t funcListOff = rd64le(data + 24);
    uint64_t funcListLen = rd64le(data + 32);
    uint64_t bitcodeOff  = rd64le(data + 72);
    uint64_t bitcodeLen  = rd64le(data + 80);

    if (funcListOff + funcListLen > size || funcListLen < 4U ||
        bitcodeOff + bitcodeLen > size) {
        if (errOut) *errOut = "Metallib header section offsets out of bounds";
        return false;
    }

    size_t pos = static_cast<size_t>(funcListOff);
    uint32_t funcCount = rd32le(data + pos);
    pos += 4U;

    size_t listEnd = static_cast<size_t>(funcListOff + funcListLen);
    for (uint32_t f = 0; f < funcCount && pos + 4U <= listEnd; ++f) {
        uint32_t recLen = rd32le(data + pos);
        if (recLen < 4U || pos + recLen > listEnd) break;

        size_t tpos = pos + 4U;
        size_t recEnd = pos + recLen;
        NvMetallibFunction fn;
        uint64_t fnRelBcOff = 0;

        while (tpos + 4U <= recEnd) {
            char tag[5] = {
                static_cast<char>(data[tpos + 0]),
                static_cast<char>(data[tpos + 1]),
                static_cast<char>(data[tpos + 2]),
                static_cast<char>(data[tpos + 3]),
                '\0'
            };
            tpos += 4U;
            if (std::strcmp(tag, "ENDT") == 0) break;
            if (tpos + 2U > recEnd) break;
            uint16_t tlen = rd16le(data + tpos);
            tpos += 2U;
            if (tpos + tlen > recEnd) break;

            if (std::strcmp(tag, "NAME") == 0 && tlen > 0U) {
                size_t slen = tlen;
                if (data[tpos + slen - 1] == '\0') --slen;
                fn.name.assign(reinterpret_cast<const char *>(data + tpos), slen);
            } else if (std::strcmp(tag, "TYPE") == 0 && tlen >= 1U) {
                uint8_t st = data[tpos];
                if (st == 0U) fn.stage = NvAirStage::Vertex;
                else if (st == 1U) fn.stage = NvAirStage::Fragment;
                else if (st == 2U) fn.stage = NvAirStage::Compute;
                else if (st == 4U) fn.stage = NvAirStage::Visible;
                else if (st == 5U) fn.stage = NvAirStage::Stitchable;
                else fn.stage = NvAirStage::Unknown;
            } else if (std::strcmp(tag, "OFFT") == 0 && tlen >= 24U) {
                fnRelBcOff = rd64le(data + tpos + 16U);
            } else if (std::strcmp(tag, "MDSZ") == 0 && tlen >= 8U) {
                fn.bitcodeSize = rd64le(data + tpos);
            }
            tpos += tlen;
        }

        if (fn.bitcodeSize == 0U && bitcodeLen >= fnRelBcOff) {
            fn.bitcodeSize = bitcodeLen - fnRelBcOff;
        }
        fn.bitcodeOffset = bitcodeOff + fnRelBcOff;
        if (copyBitcode && fn.bitcodeOffset + fn.bitcodeSize <= size && fn.bitcodeSize >= 4U) {
            fn.bitcode.assign(data + fn.bitcodeOffset, data + fn.bitcodeOffset + fn.bitcodeSize);
        }
        out.functions.push_back(std::move(fn));
        pos += recLen;
    }

    return !out.functions.empty();
}

namespace {

struct SpvTypeKey {
    uint8_t  kind; // 0=void,1=bool,2=uint,3=float,4=vec,5=struct2(v4f32,uint)
    uint32_t elemSpvTy;
    uint32_t count;
    bool operator==(const SpvTypeKey &o) const {
        return kind == o.kind && elemSpvTy == o.elemSpvTy && count == o.count;
    }
};

struct SpvPtrInfo {
    uint32_t baseVar {0};          // SSBO BufferBlock var or Private/Function/Workgroup var
    uint32_t wordOffset {0};       // linear uint32 index (0 = c0)
    uint32_t pointeeType {0};      // LLVM typeId if known
    bool     isLocalVar {false};
    bool     isWorkgroup {false};
    uint32_t subWordByteOff {0};   // constant byte offset (0..3) within 32-bit word
    uint32_t byteOffSpv {0};       // dynamic byte offset (0..3) when hasDynamicByteOff
    bool     hasDynamicByteOff {false};
};

} // namespace

namespace {

bool translateParsedModuleToSpirv(ParsedBitcodeModule &mod,
                                  const NvAirEntryOptions &optsIn,
                                  std::vector<uint32_t> &spirvOut,
                                  std::string *errOut) {
    spirvOut.clear();
    if (optsIn.stage == NvAirStage::Unknown) {
        if (errOut) *errOut = "Unsupported AIR shader stage";
        return false;
    }
    NvAirEntryOptions opts = optsIn;
    if (opts.stage == NvAirStage::Visible || opts.stage == NvAirStage::Stitchable) {
        opts.stage = NvAirStage::Fragment;
    }

    LlvmFunction *targetFn = nullptr;
    for (auto &fn : mod.functions) {
        if (fn.isProto) continue;
        if (opts.entryName.empty() || fn.name == opts.entryName) {
            targetFn = &fn;
            break;
        }
    }
    if (!targetFn) {
        for (auto &fn : mod.functions) {
            if (!fn.isProto) {
                targetFn = &fn;
                break;
            }
        }
    }
    if (!targetFn) {
        if (errOut) *errOut = "No non-prototype LLVM function found in bitcode";
        return false;
    }

    SpirvBuilder spv;
    spv.emit(spv::OpCapability, {spv::CapabilityShader}, spv.caps);
    const uint32_t glslExt = spv.allocId();
    {
        std::vector<uint32_t> w = {glslExt};
        spv.emitString("GLSL.std.450", w);
        spv.emit(spv::OpExtInstImport, w, spv.extImports);
    }
    spv.emit(spv::OpMemoryModel, {spv::AddressingModelLogical, spv::MemoryModelGLSL450}, spv.memModel);

    const uint32_t voidTy  = spv.allocId();
    const uint32_t boolTy  = spv.allocId();
    const uint32_t fnTy    = spv.allocId();
    const uint32_t uintTy  = spv.allocId();
    const uint32_t f32Ty   = spv.allocId();
    const uint32_t v2f32Ty = spv.allocId();
    const uint32_t v3f32Ty = spv.allocId();
    const uint32_t v4f32Ty = spv.allocId();
    const uint32_t v2u32Ty = spv.allocId();
    const uint32_t v3u32Ty = spv.allocId();
    const uint32_t v4u32Ty = spv.allocId();
    const uint32_t v2bTy   = spv.allocId();
    const uint32_t v3bTy   = spv.allocId();
    const uint32_t v4bTy   = spv.allocId();
    const uint32_t mainId  = spv.allocId();

    spv.emit(spv::OpTypeVoid, {voidTy}, spv.typesConstsVars);
    spv.emit(spv::OpTypeBool, {boolTy}, spv.typesConstsVars);
    spv.emit(spv::OpTypeFunction, {fnTy, voidTy}, spv.typesConstsVars);
    spv.emit(spv::OpTypeInt, {uintTy, 32, 0}, spv.typesConstsVars);
    spv.emit(spv::OpTypeFloat, {f32Ty, 32}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v2f32Ty, f32Ty, 2}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v3f32Ty, f32Ty, 3}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v4f32Ty, f32Ty, 4}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v2u32Ty, uintTy, 2}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v3u32Ty, uintTy, 3}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v4u32Ty, uintTy, 4}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v2bTy, boolTy, 2}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v3bTy, boolTy, 3}, spv.typesConstsVars);
    spv.emit(spv::OpTypeVector, {v4bTy, boolTy, 4}, spv.typesConstsVars);

    const uint32_t c0Id = spv.allocId();
    const uint32_t c1Id = spv.allocId();
    const uint32_t f0Id = spv.allocId();
    const uint32_t f1Id = spv.allocId();
    spv.emit(spv::OpConstant, {uintTy, c0Id, 0U}, spv.typesConstsVars);
    spv.emit(spv::OpConstant, {uintTy, c1Id, 1U}, spv.typesConstsVars);
    spv.emit(spv::OpConstant, {f32Ty, f0Id, 0x00000000U}, spv.typesConstsVars);
    spv.emit(spv::OpConstant, {f32Ty, f1Id, 0x3F800000U}, spv.typesConstsVars);

    auto getVecType = [&](uint32_t scalarSpvTy, uint32_t n) -> uint32_t {
        if (scalarSpvTy == f32Ty) {
            if (n == 2) return v2f32Ty;
            if (n == 3) return v3f32Ty;
            if (n == 4) return v4f32Ty;
        } else if (scalarSpvTy == uintTy) {
            if (n == 2) return v2u32Ty;
            if (n == 3) return v3u32Ty;
            if (n == 4) return v4u32Ty;
        } else if (scalarSpvTy == boolTy) {
            if (n == 2) return v2bTy;
            if (n == 3) return v3bTy;
            if (n == 4) return v4bTy;
        }
        return scalarSpvTy;
    };

    auto getElemTypeAndCount = [&](uint32_t spvTy, uint32_t &outScalar, uint32_t &outCount) {
        if (spvTy == f32Ty)       { outScalar = f32Ty; outCount = 1; }
        else if (spvTy == v2f32Ty){ outScalar = f32Ty; outCount = 2; }
        else if (spvTy == v3f32Ty){ outScalar = f32Ty; outCount = 3; }
        else if (spvTy == v4f32Ty){ outScalar = f32Ty; outCount = 4; }
        else if (spvTy == uintTy) { outScalar = uintTy; outCount = 1; }
        else if (spvTy == v2u32Ty){ outScalar = uintTy; outCount = 2; }
        else if (spvTy == v3u32Ty){ outScalar = uintTy; outCount = 3; }
        else if (spvTy == v4u32Ty){ outScalar = uintTy; outCount = 4; }
        else if (spvTy == boolTy) { outScalar = boolTy; outCount = 1; }
        else if (spvTy == v2bTy)  { outScalar = boolTy; outCount = 2; }
        else if (spvTy == v3bTy)  { outScalar = boolTy; outCount = 3; }
        else if (spvTy == v4bTy)  { outScalar = boolTy; outCount = 4; }
        else                      { outScalar = spvTy; outCount = 1; }
    };

    auto isFloatSpvType = [&](uint32_t spvTy) {
        return spvTy == f32Ty || spvTy == v2f32Ty || spvTy == v3f32Ty || spvTy == v4f32Ty;
    };
    auto isIntSpvType = [&](uint32_t spvTy) {
        return spvTy == uintTy || spvTy == v2u32Ty || spvTy == v3u32Ty || spvTy == v4u32Ty;
    };
    auto isBoolSpvType = [&](uint32_t spvTy) {
        return spvTy == boolTy || spvTy == v2bTy || spvTy == v3bTy || spvTy == v4bTy;
    };

    // Map an LLVM type ID to its canonical SPIR-V scalar/vector/struct type
    std::unordered_map<uint32_t, uint32_t> llvmStructSpvTy;
    std::unordered_map<uint32_t, std::vector<uint32_t>> structFieldSpvTys;
    std::function<uint32_t(uint32_t)> llvmTypeToSpv = [&](uint32_t tid) -> uint32_t {
        if (tid >= mod.types.size()) return uintTy;
        const LlvmType &t = mod.types[tid];
        if (t.kind == LlvmTypeKind::Void) return voidTy;
        if (t.kind == LlvmTypeKind::Float) return f32Ty; // promotes f16/f64 to f32
        if (t.kind == LlvmTypeKind::Int) return (t.bits == 1U) ? boolTy : uintTy;
        if (t.kind == LlvmTypeKind::Vector) {
            return getVecType(llvmTypeToSpv(t.elemType), std::min<uint32_t>(4U, std::max<uint32_t>(2U, t.numElems)));
        }
        if (t.kind == LlvmTypeKind::Struct) {
            auto it = llvmStructSpvTy.find(tid);
            if (it != llvmStructSpvTy.end()) return it->second;
            std::vector<uint32_t> fields;
            for (uint32_t ft : t.paramTypes) {
                uint32_t st = llvmTypeToSpv(ft);
                if (st == voidTy) st = uintTy;
                fields.push_back(st);
            }
            if (fields.empty()) fields.push_back(uintTy);
            uint32_t sid = spv.allocId();
            std::vector<uint32_t> w = {sid};
            w.insert(w.end(), fields.begin(), fields.end());
            spv.emit(spv::OpTypeStruct, w, spv.typesConstsVars);
            llvmStructSpvTy[tid]   = sid;
            structFieldSpvTys[sid] = std::move(fields);
            return sid;
        }
        if (t.kind == LlvmTypeKind::Array && t.numElems > 0U && t.numElems <= 16U) {
            auto it = llvmStructSpvTy.find(tid);
            if (it != llvmStructSpvTy.end()) return it->second;
            uint32_t elemSpv = llvmTypeToSpv(t.elemType);
            if (elemSpv == voidTy) elemSpv = uintTy;
            std::vector<uint32_t> fields(t.numElems, elemSpv);
            uint32_t sid = spv.allocId();
            std::vector<uint32_t> w = {sid};
            w.insert(w.end(), fields.begin(), fields.end());
            spv.emit(spv::OpTypeStruct, w, spv.typesConstsVars);
            llvmStructSpvTy[tid]   = sid;
            structFieldSpvTys[sid] = std::move(fields);
            return sid;
        }
        return uintTy;
    };

    auto spvBitWidth = [&](uint32_t spvTy) -> uint32_t {
        if (spvTy == boolTy) return 1U;
        if (spvTy == uintTy || spvTy == f32Ty) return 32U;
        if (spvTy == v2f32Ty || spvTy == v2u32Ty) return 64U;
        if (spvTy == v3f32Ty || spvTy == v3u32Ty) return 96U;
        if (spvTy == v4f32Ty || spvTy == v4u32Ty) return 128U;
        if (spvTy == v2bTy) return 2U;
        if (spvTy == v3bTy) return 3U;
        if (spvTy == v4bTy) return 4U;
        return 0U;
    };

    std::function<uint32_t(uint32_t)> llvmTypeSizeBytes = [&](uint32_t tid) -> uint32_t {
        if (tid >= mod.types.size()) return 4U;
        const LlvmType &t = mod.types[tid];
        if (t.kind == LlvmTypeKind::Float) return std::max<uint32_t>(2U, t.bits / 8U);
        if (t.kind == LlvmTypeKind::Int)   return std::max<uint32_t>(1U, (t.bits + 7U) / 8U);
        if (t.kind == LlvmTypeKind::Ptr)   return 8U;
        if (t.kind == LlvmTypeKind::Vector) {
            uint32_t es = llvmTypeSizeBytes(t.elemType);
            uint32_t ne = (t.numElems == 3U) ? 4U : t.numElems;
            return es * std::max<uint32_t>(1U, ne);
        }
        if (t.kind == LlvmTypeKind::Array) {
            return llvmTypeSizeBytes(t.elemType) * std::max<uint32_t>(1U, t.numElems);
        }
        if (t.kind == LlvmTypeKind::Struct) {
            uint32_t off = 0U;
            uint32_t maxAl = 1U;
            for (uint32_t ft : t.paramTypes) {
                uint32_t fs = llvmTypeSizeBytes(ft);
                uint32_t al = 1U;
                if (!t.isPacked && ft < mod.types.size()) {
                    const LlvmType &mt = mod.types[ft];
                    if (mt.kind == LlvmTypeKind::Array) {
                        al = std::min<uint32_t>(16U, std::max<uint32_t>(1U, llvmTypeSizeBytes(mt.elemType)));
                    } else if (mt.kind == LlvmTypeKind::Struct) {
                        al = std::min<uint32_t>(16U, std::max<uint32_t>(1U, fs));
                    } else {
                        al = fs ? std::min<uint32_t>(16U, fs) : 1U;
                    }
                }
                if (al > maxAl) maxAl = al;
                if (al > 1U && (off % al) != 0U) off += al - (off % al);
                off += fs;
            }
            if (!t.isPacked && maxAl > 1U && (off % maxAl) != 0U) off += maxAl - (off % maxAl);
            return std::max<uint32_t>(4U, off);
        }
        return 4U;
    };

    auto llvmTypeAlignBytes = [&](uint32_t tid) -> uint32_t {
        if (tid >= mod.types.size()) return 4U;
        const LlvmType &t = mod.types[tid];
        if (t.kind == LlvmTypeKind::Array) {
            return std::min<uint32_t>(16U, std::max<uint32_t>(1U, llvmTypeSizeBytes(t.elemType)));
        }
        uint32_t fs = llvmTypeSizeBytes(tid);
        return fs ? std::min<uint32_t>(16U, fs) : 1U;
    };

    auto llvmStructFieldOffsetBytes = [&](uint32_t structTid, uint32_t fieldIdx) -> uint32_t {
        if (structTid >= mod.types.size() || mod.types[structTid].kind != LlvmTypeKind::Struct) {
            return fieldIdx * 4U;
        }
        const auto &t = mod.types[structTid];
        uint32_t off = 0U;
        for (uint32_t i = 0; i < fieldIdx && i < t.paramTypes.size(); ++i) {
            uint32_t fs = llvmTypeSizeBytes(t.paramTypes[i]);
            uint32_t al = t.isPacked ? 1U : llvmTypeAlignBytes(t.paramTypes[i]);
            if (al > 1U && (off % al) != 0U) off += al - (off % al);
            off += fs;
        }
        if (fieldIdx < t.paramTypes.size() && !t.isPacked) {
            uint32_t al = llvmTypeAlignBytes(t.paramTypes[fieldIdx]);
            if (al > 1U && (off % al) != 0U) off += al - (off % al);
        }
        return off;
    };

    // Cached null/zero constant for any SPIR-V type (ensures zero missing operand IDs)
    std::unordered_map<uint32_t, uint32_t> nullConstBySpvTy;
    std::function<uint32_t(uint32_t)> getNullConst = [&](uint32_t spvTy) -> uint32_t {
        if (spvTy == voidTy) return 0U;
        auto it = nullConstBySpvTy.find(spvTy);
        if (it != nullConstBySpvTy.end()) return it->second;
        if (spvTy == uintTy) { nullConstBySpvTy[spvTy] = c0Id; return c0Id; }
        if (spvTy == f32Ty)  { nullConstBySpvTy[spvTy] = f0Id; return f0Id; }
        uint32_t id = spv.allocId();
        spv.emit(spv::OpConstantNull, {spvTy, id}, spv.typesConstsVars);
        nullConstBySpvTy[spvTy] = id;
        return id;
    };

    std::unordered_map<uint32_t, uint32_t> valToSpv;
    std::unordered_map<uint32_t, uint32_t> valToSpvType;
    std::unordered_map<uint32_t, uint32_t> valLlvmIntBits;
    auto recordLlvmTypeBits = [&](uint32_t vid, uint32_t tid) {
        if (vid == 0U || tid >= mod.types.size()) return;
        const LlvmType &t = mod.types[tid];
        if (t.kind == LlvmTypeKind::Int) {
            valLlvmIntBits[vid] = t.bits;
        } else if (t.kind == LlvmTypeKind::Vector && t.elemType < mod.types.size() &&
                   mod.types[t.elemType].kind == LlvmTypeKind::Int) {
            valLlvmIntBits[vid] = mod.types[t.elemType].bits;
        }
    };
    if (targetFn->typeId < mod.types.size() && mod.types[targetFn->typeId].kind == LlvmTypeKind::Function) {
        const auto &pts = mod.types[targetFn->typeId].paramTypes;
        for (size_t i = 0; i < pts.size(); ++i) {
            recordLlvmTypeBits(targetFn->firstArgValId + static_cast<uint32_t>(i), pts[i]);
        }
    }
    for (const auto &c : targetFn->consts) {
        if (c.valueId != 0U) recordLlvmTypeBits(c.valueId, c.typeId);
    }
    for (const auto &ii : targetFn->insts) {
        if (ii.valueId != 0U && ii.typeId < mod.types.size()) {
            recordLlvmTypeBits(ii.valueId, ii.typeId);
        }
    }
    std::unordered_map<uint32_t, uint32_t> constIntValues;
    std::unordered_set<uint32_t> constUndefIds;
    std::unordered_map<uint32_t, std::vector<uint32_t>> constVecWords;
    std::unordered_map<uint32_t, SpvPtrInfo> ptrMap;
    std::unordered_map<uint32_t, uint32_t> texMap;     // valId -> OpTypeImage varId
    std::unordered_map<uint32_t, uint32_t> texKindMap; // valId -> 1=sampled, 2=storageWrite
    std::unordered_map<uint32_t, uint32_t> samplerMap; // valId -> OpTypeSampler varId

    std::unordered_map<uint32_t, std::string> fnProtoNames;
    for (const auto &fn : mod.functions) {
        if (!fn.name.empty()) fnProtoNames[fn.valueId] = fn.name;
    }

    auto f16BitsToF32Bits = [](uint16_t h) -> uint32_t {
        uint32_t s = static_cast<uint32_t>(h & 0x8000U) << 16;
        uint32_t e = (h >> 10) & 0x1FU;
        uint32_t m = h & 0x03FFU;
        if (e == 0) return s;
        if (e == 31) return s | 0x7F800000U | (m << 13);
        return s | ((e + 112U) << 23) | (m << 13);
    };

    auto materializeConsts = [&](const std::vector<LlvmConst> &consts, uint32_t firstId) {
        for (size_t i = 0; i < consts.size(); ++i) {
            const auto &c = consts[i];
            uint32_t vId  = (c.valueId != 0U) ? c.valueId : (firstId + static_cast<uint32_t>(i));
            const LlvmType *ct = (c.typeId < mod.types.size()) ? &mod.types[c.typeId] : nullptr;
            uint32_t spvTy = llvmTypeToSpv(c.typeId);
            if (c.isNull || c.isUndef) {
                if (spvTy == boolTy && !c.isInt) {
                    uint32_t cid = spv.allocId();
                    spv.emit(c.isUndef ? spv::OpUndef : spv::OpConstantFalse, {boolTy, cid}, spv.typesConstsVars);
                    valToSpv[vId] = cid;
                } else {
                    valToSpv[vId] = getNullConst(spvTy);
                }
                valToSpvType[vId] = spvTy;
                if (c.isUndef) constUndefIds.insert(vId);
                if (c.isNull && (spvTy == uintTy || spvTy == boolTy)) constIntValues[vId] = 0U;
                if (ct && ct->kind == LlvmTypeKind::Vector) {
                    constVecWords[vId].assign(std::max<uint32_t>(2U, ct->numElems), c.isUndef ? 0xFFFFFFFFU : 0U);
                }
            } else if (ct && ct->kind == LlvmTypeKind::Vector && !c.dataWords.empty()) {
                uint32_t ne = std::min<uint32_t>(4U, static_cast<uint32_t>(c.dataWords.size()));
                const LlvmType *elt = (ct->elemType < mod.types.size()) ? &mod.types[ct->elemType] : nullptr;
                uint32_t scTy = (elt && elt->kind == LlvmTypeKind::Float) ? f32Ty : uintTy;
                bool isF16Vec = (elt && elt->kind == LlvmTypeKind::Float && elt->bits == 16U);
                uint32_t vecTy = getVecType(scTy, ne);
                std::vector<uint32_t> compIds;
                for (uint32_t k = 0; k < ne; ++k) {
                    uint32_t word = isF16Vec ? f16BitsToF32Bits(static_cast<uint16_t>(c.dataWords[k] & 0xFFFFU))
                                             : c.dataWords[k];
                    uint32_t cid = spv.allocId();
                    spv.emit(spv::OpConstant, {scTy, cid, word}, spv.typesConstsVars);
                    compIds.push_back(cid);
                }
                uint32_t vc = spv.allocId();
                std::vector<uint32_t> cw = {vecTy, vc};
                cw.insert(cw.end(), compIds.begin(), compIds.end());
                spv.emit(spv::OpConstantComposite, cw, spv.typesConstsVars);
                valToSpv[vId]      = vc;
                valToSpvType[vId]  = vecTy;
                constVecWords[vId] = c.dataWords;
            } else if (ct && ct->kind == LlvmTypeKind::Vector && !c.aggElems.empty()) {
                uint32_t ne = std::min<uint32_t>(4U, static_cast<uint32_t>(c.aggElems.size()));
                uint32_t sc = f32Ty, cnt = 1;
                getElemTypeAndCount(spvTy, sc, cnt);
                std::vector<uint32_t> cw = {spvTy, spv.allocId()};
                std::vector<uint32_t> rawIdx;
                for (uint32_t k = 0; k < ne; ++k) {
                    uint32_t eid  = c.aggElems[k];
                    uint32_t eSpv = (valToSpv.count(eid) && valToSpvType.count(eid) && valToSpvType[eid] == sc)
                                        ? valToSpv[eid]
                                        : getNullConst(sc);
                    cw.push_back(eSpv);
                    if (constIntValues.count(eid)) rawIdx.push_back(constIntValues[eid]);
                    else if (constUndefIds.count(eid)) rawIdx.push_back(0xFFFFFFFFU);
                }
                spv.emit(spv::OpConstantComposite, cw, spv.typesConstsVars);
                valToSpv[vId]     = cw[1];
                valToSpvType[vId] = spvTy;
                if (rawIdx.size() == ne) constVecWords[vId] = std::move(rawIdx);
            } else if (ct && ct->kind == LlvmTypeKind::Float) {
                uint32_t bits32 = static_cast<uint32_t>(c.intVal);
                if (ct->bits == 16U) {
                    bits32 = f16BitsToF32Bits(static_cast<uint16_t>(c.intVal & 0xFFFFU));
                } else if (ct->bits == 64U) {
                    double dv = 0.0;
                    std::memcpy(&dv, &c.intVal, sizeof(dv));
                    float fv = static_cast<float>(dv);
                    std::memcpy(&bits32, &fv, sizeof(bits32));
                }
                uint32_t fc = spv.allocId();
                spv.emit(spv::OpConstant, {f32Ty, fc, bits32}, spv.typesConstsVars);
                valToSpv[vId]     = fc;
                valToSpvType[vId] = f32Ty;
            } else if (ct && ct->kind == LlvmTypeKind::Int && ct->bits == 1U) {
                uint32_t bc = spv.allocId();
                spv.emit((c.intVal & 1ULL) ? spv::OpConstantTrue : spv::OpConstantFalse, {boolTy, bc}, spv.typesConstsVars);
                valToSpv[vId]       = bc;
                valToSpvType[vId]   = boolTy;
                constIntValues[vId] = static_cast<uint32_t>(c.intVal & 1ULL);
            } else {
                uint32_t uval = static_cast<uint32_t>(c.intVal);
                uint32_t ic = spv.allocId();
                spv.emit(spv::OpConstant, {uintTy, ic, uval}, spv.typesConstsVars);
                valToSpv[vId]       = ic;
                valToSpvType[vId]   = uintTy;
                constIntValues[vId] = uval;
            }
        }
    };

    // Shared BufferBlock (RuntimeArray<uint> stride 4) + pointer types
    const uint32_t rtArrTy    = spv.allocId();
    const uint32_t ssboStruct = spv.allocId();
    const uint32_t ptrSsboTy  = spv.allocId();
    const uint32_t ptrEleTy   = spv.allocId();
    spv.emit(spv::OpTypeRuntimeArray, {rtArrTy, uintTy}, spv.typesConstsVars);
    spv.emit(spv::OpTypeStruct, {ssboStruct, rtArrTy}, spv.typesConstsVars);
    spv.emit(spv::OpTypePointer, {ptrSsboTy, spv::StorageClassUniform, ssboStruct}, spv.typesConstsVars);
    spv.emit(spv::OpTypePointer, {ptrEleTy, spv::StorageClassUniform, uintTy}, spv.typesConstsVars);
    spv.emit(spv::OpDecorate, {rtArrTy, spv::DecorationArrayStride, 4U}, spv.decorations);
    spv.emit(spv::OpMemberDecorate, {ssboStruct, 0U, spv::DecorationOffset, 0U}, spv.decorations);
    spv.emit(spv::OpDecorate, {ssboStruct, spv::DecorationBufferBlock}, spv.decorations);

    uint32_t img2dSampledTy   = 0;
    uint32_t ptrImgSampledTy  = 0;
    uint32_t img2dStorageTy   = 0;
    uint32_t ptrImgStorageTy  = 0;
    uint32_t samplerTy        = 0;
    uint32_t ptrSamplerTy     = 0;
    uint32_t sampledImg2dTy   = 0;
    bool     hasImageQueryCap = false;
    auto ensureImageQueryCap = [&]() {
        if (!hasImageQueryCap) {
            spv.emit(spv::OpCapability, {spv::CapabilityImageQuery}, spv.caps);
            hasImageQueryCap = true;
        }
    };

    auto ensureImageTypes = [&](bool needSampled, bool needStorage, bool needSampler) {
        if (needSampled && !img2dSampledTy) {
            img2dSampledTy  = spv.allocId();
            ptrImgSampledTy = spv.allocId();
            sampledImg2dTy  = spv.allocId();
            spv.emit(spv::OpTypeImage, {img2dSampledTy, f32Ty, spv::Dim2D, 0U, 0U, 0U, 1U, spv::ImageFormatUnknown}, spv.typesConstsVars);
            spv.emit(spv::OpTypePointer, {ptrImgSampledTy, spv::StorageClassUniformConstant, img2dSampledTy}, spv.typesConstsVars);
            spv.emit(spv::OpTypeSampledImage, {sampledImg2dTy, img2dSampledTy}, spv.typesConstsVars);
        }
        if (needStorage && !img2dStorageTy) {
            img2dStorageTy  = spv.allocId();
            ptrImgStorageTy = spv.allocId();
            spv.emit(spv::OpCapability, {spv::CapabilityStorageImageWriteWithoutFormat}, spv.caps);
            spv.emit(spv::OpTypeImage, {img2dStorageTy, f32Ty, spv::Dim2D, 0U, 0U, 0U, 2U, spv::ImageFormatUnknown}, spv.typesConstsVars);
            spv.emit(spv::OpTypePointer, {ptrImgStorageTy, spv::StorageClassUniformConstant, img2dStorageTy}, spv.typesConstsVars);
        }
        if (needSampler && !samplerTy) {
            samplerTy    = spv.allocId();
            ptrSamplerTy = spv.allocId();
            spv.emit(spv::OpTypeSampler, {samplerTy}, spv.typesConstsVars);
            spv.emit(spv::OpTypePointer, {ptrSamplerTy, spv::StorageClassUniformConstant, samplerTy}, spv.typesConstsVars);
        }
    };

    uint32_t wgArrTy     = 0;
    uint32_t ptrWgArrTy  = 0;
    uint32_t ptrWgEleTy  = 0;
    auto ensureWorkgroupTypes = [&]() {
        if (!wgArrTy) {
            uint32_t lenId = spv.allocId();
            wgArrTy    = spv.allocId();
            ptrWgArrTy = spv.allocId();
            ptrWgEleTy = spv.allocId();
            spv.emit(spv::OpConstant, {uintTy, lenId, 4096U}, spv.typesConstsVars);
            spv.emit(spv::OpTypeArray, {wgArrTy, uintTy, lenId}, spv.typesConstsVars);
            spv.emit(spv::OpTypePointer, {ptrWgArrTy, spv::StorageClassWorkgroup, wgArrTy}, spv.typesConstsVars);
            spv.emit(spv::OpTypePointer, {ptrWgEleTy, spv::StorageClassWorkgroup, uintTy}, spv.typesConstsVars);
        }
    };

    // Module globals: addrspace(3) in compute -> shared Workgroup array; otherwise Private scalar.
    std::unordered_map<uint32_t, uint32_t> ptrToFuncElemTy;
    for (const auto &gv : mod.globals) {
        if (gv.addrSpace == 3U && opts.stage == NvAirStage::Compute) {
            ensureWorkgroupTypes();
            uint32_t varId = spv.allocId();
            spv.emit(spv::OpVariable, {ptrWgArrTy, varId, spv::StorageClassWorkgroup}, spv.typesConstsVars);
            uint32_t ptElem = (gv.typeId < mod.types.size()) ? mod.types[gv.typeId].elemType : 0U;
            ptrMap[gv.valueId]          = {varId, c0Id, ptElem, false, true};
            valToSpv[gv.valueId]        = c0Id;
            valToSpvType[gv.valueId]    = uintTy;
            continue;
        }
        uint32_t ptTy = spv.allocId();
        uint32_t varId = spv.allocId();
        spv.emit(spv::OpTypePointer, {ptTy, spv::StorageClassPrivate, uintTy}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {ptTy, varId, spv::StorageClassPrivate, c0Id}, spv.typesConstsVars);
        ptrMap[gv.valueId]          = {varId, c0Id, uintTy, true};
        ptrToFuncElemTy[gv.valueId] = uintTy;
        valToSpv[gv.valueId]        = c0Id;
        valToSpvType[gv.valueId]    = uintTy;
    }

    // Index metadata params by arg index
    std::unordered_map<uint32_t, AirParamMeta> metaByArg;
    for (const auto &am : targetFn->airParams) metaByArg[am.argIndex] = am;

    std::vector<uint32_t> epIfaceVars;
    std::unordered_map<uint32_t, uint32_t> argVarToLoad; // param valId -> {Input varId} for entry load
    uint32_t glbVarId = 0, lidVarId = 0, wgVarId = 0;
    uint32_t vertIdxVarId = 0, instIdxVarId = 0, fragCoordVarId = 0;

    auto getVertexIndexVar = [&]() -> uint32_t {
        if (vertIdxVarId) return vertIdxVarId;
        uint32_t p = spv.allocId();
        vertIdxVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, uintTy}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, vertIdxVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {vertIdxVarId, spv::DecorationBuiltIn, spv::BuiltInVertexIndex}, spv.decorations);
        epIfaceVars.push_back(vertIdxVarId);
        return vertIdxVarId;
    };
    auto getInstanceIndexVar = [&]() -> uint32_t {
        if (instIdxVarId) return instIdxVarId;
        uint32_t p = spv.allocId();
        instIdxVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, uintTy}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, instIdxVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {instIdxVarId, spv::DecorationBuiltIn, spv::BuiltInInstanceIndex}, spv.decorations);
        epIfaceVars.push_back(instIdxVarId);
        return instIdxVarId;
    };
    auto getFragCoordVar = [&]() -> uint32_t {
        if (fragCoordVarId) return fragCoordVarId;
        uint32_t p = spv.allocId();
        fragCoordVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, v4f32Ty}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, fragCoordVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {fragCoordVarId, spv::DecorationBuiltIn, spv::BuiltInFragCoord}, spv.decorations);
        epIfaceVars.push_back(fragCoordVarId);
        return fragCoordVarId;
    };

    auto getGlobalInvocationVar = [&]() -> uint32_t {
        if (glbVarId) return glbVarId;
        uint32_t p = spv.allocId();
        glbVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, v3u32Ty}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, glbVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {glbVarId, spv::DecorationBuiltIn, spv::BuiltInGlobalInvocationId}, spv.decorations);
        epIfaceVars.push_back(glbVarId);
        return glbVarId;
    };
    auto getLocalInvocationVar = [&]() -> uint32_t {
        if (lidVarId) return lidVarId;
        uint32_t p = spv.allocId();
        lidVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, v3u32Ty}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, lidVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {lidVarId, spv::DecorationBuiltIn, spv::BuiltInLocalInvocationId}, spv.decorations);
        epIfaceVars.push_back(lidVarId);
        return lidVarId;
    };
    auto getWorkgroupIdVar = [&]() -> uint32_t {
        if (wgVarId) return wgVarId;
        uint32_t p = spv.allocId();
        wgVarId = spv.allocId();
        spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, v3u32Ty}, spv.typesConstsVars);
        spv.emit(spv::OpVariable, {p, wgVarId, spv::StorageClassInput}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {wgVarId, spv::DecorationBuiltIn, spv::BuiltInWorkgroupId}, spv.decorations);
        epIfaceVars.push_back(wgVarId);
        return wgVarId;
    };

    // Evaluate AIR function constants (@...MTL_FC_INIT_*) and _GLOBAL__sub_I_* static initializers
    // BEFORE mapping function parameters so dynamic !"air.location_index" and
    // !"air.function_constant" predicates resolve to the exact Metal binding slots!
    uint32_t modConstStart = static_cast<uint32_t>(mod.globals.size() + mod.functions.size());
    std::unordered_map<uint32_t, uint32_t> fcGlobalValues;
    std::unordered_map<uint32_t, uint32_t> fcGlobalBits;
    std::unordered_set<uint32_t>           fcGlobalDefined;
    {
        auto decodeFcEntry = [&](const AirFuncConstMeta &fcm, uint32_t &wordOut, bool &definedOut) {
            wordOut = 0U;
            definedOut = false;
            for (const auto &uc : opts.funcConsts) {
                bool match = uc.byName ? (uc.name == fcm.name) : (uc.index == fcm.index);
                if (!match || uc.bytes.empty()) continue;
                definedOut = true;
                if (uc.bytes.size() == 1U) wordOut = uc.bytes[0] ? 1U : 0U;
                else if (uc.bytes.size() == 2U) {
                    uint16_t raw16 = rd16le(uc.bytes.data());
                    wordOut = (fcm.typeName == "half") ? f16BitsToF32Bits(raw16) : static_cast<uint32_t>(raw16);
                } else if (uc.bytes.size() >= 4U) wordOut = rd32le(uc.bytes.data());
                return;
            }
        };
        for (const auto &gv : mod.globals) {
            if (gv.addrSpace != 3U) {
                fcGlobalValues[gv.valueId] = 0U;
                fcGlobalBits[gv.valueId]   = 32U;
            }
        }
        for (const auto &fcm : mod.funcConsts) {
            uint32_t w = 0U;
            bool def = false;
            decodeFcEntry(fcm, w, def);
            fcGlobalValues[fcm.initGlobalValId] = w;
            if (def) fcGlobalDefined.insert(fcm.initGlobalValId);
        }
        auto maskBits = [](uint32_t v, uint32_t bits) -> uint32_t {
            return (bits >= 32U || bits == 0U) ? v : (v & ((1U << bits) - 1U));
        };
        auto signExt = [](uint32_t v, uint32_t bits) -> int32_t {
            if (bits >= 32U || bits == 0U) return static_cast<int32_t>(v);
            uint32_t m = 1U << (bits - 1U);
            v &= (1U << bits) - 1U;
            return static_cast<int32_t>((v ^ m) - m);
        };
        for (const auto &initFn : mod.functions) {
            if (initFn.isProto || initFn.name.rfind("_GLOBAL__sub_I_", 0) != 0) continue;
            uint32_t inNumBB = std::max<uint32_t>(1U, initFn.numBlocks);
            for (const auto &ii : initFn.insts) {
                if (ii.bbIdx + 1U > inNumBB) inNumBB = ii.bbIdx + 1U;
            }
            std::vector<std::vector<const LlvmInst *>> inBBs(inNumBB);
            for (const auto &ii : initFn.insts) {
                if (ii.bbIdx < inNumBB) inBBs[ii.bbIdx].push_back(&ii);
            }
            std::unordered_map<uint32_t, uint32_t> valMap;
            std::unordered_map<uint32_t, uint32_t> valBits;
            std::unordered_map<uint32_t, uint32_t> ptrAlias;
            auto seedConsts = [&](const std::vector<LlvmConst> &cs, uint32_t startId) {
                for (size_t i = 0; i < cs.size(); ++i) {
                    uint32_t vid = startId + static_cast<uint32_t>(i);
                    const auto &c = cs[i];
                    const LlvmType *ct = (c.typeId < mod.types.size()) ? &mod.types[c.typeId] : nullptr;
                    if (c.isCastAlias) {
                        ptrAlias[vid] = c.castSrcId;
                        valMap[vid]   = 0U;
                        valBits[vid]  = 32U;
                        continue;
                    }
                    if (c.isNull || c.isUndef) {
                        valMap[vid] = 0U;
                    } else if (ct && ct->kind == LlvmTypeKind::Float) {
                        uint32_t bits32 = static_cast<uint32_t>(c.intVal);
                        if (ct->bits == 16U) bits32 = f16BitsToF32Bits(static_cast<uint16_t>(c.intVal & 0xFFFFU));
                        else if (ct->bits == 64U) {
                            double dv = 0.0;
                            std::memcpy(&dv, &c.intVal, sizeof(dv));
                            float fv = static_cast<float>(dv);
                            std::memcpy(&bits32, &fv, sizeof(bits32));
                        }
                        valMap[vid] = bits32;
                    } else {
                        valMap[vid] = static_cast<uint32_t>(c.intVal);
                    }
                    valBits[vid] = (ct && ct->kind == LlvmTypeKind::Int) ? ct->bits : 32U;
                }
            };
            seedConsts(mod.modConsts, modConstStart);
            seedConsts(initFn.consts, initFn.firstConstValId);
            auto resolvePtr = [&](uint32_t p) -> uint32_t {
                for (int d = 0; d < 8; ++d) {
                    auto it = ptrAlias.find(p);
                    if (it == ptrAlias.end() || it->second == p) break;
                    p = it->second;
                }
                return p;
            };
            auto getVal = [&](uint32_t id) -> uint32_t {
                auto it = valMap.find(id);
                return (it != valMap.end()) ? it->second : 0U;
            };
            auto getBits = [&](uint32_t id) -> uint32_t {
                auto it = valBits.find(id);
                return (it != valBits.end() && it->second > 0U) ? it->second : 32U;
            };
            uint32_t curBB = 0U, prevBB = UINT32_MAX;
            for (uint32_t step = 0U; step < 100000U && curBB < inNumBB; ++step) {
                uint32_t nextBB = UINT32_MAX;
                for (const LlvmInst *pi : inBBs[curBB]) {
                    const LlvmInst &ii = *pi;
                    if (ii.opcode == 16) { // PHI
                        uint32_t chosen = 0U;
                        uint32_t bits = (ii.typeId < mod.types.size() && mod.types[ii.typeId].kind == LlvmTypeKind::Int)
                                            ? mod.types[ii.typeId].bits : 32U;
                        for (size_t k = 0; k + 1U < ii.ops.size(); k += 2U) {
                            if (ii.ops[k + 1U] == prevBB) {
                                chosen = getVal(ii.ops[k]);
                                break;
                            }
                        }
                        valMap[ii.valueId]  = chosen;
                        valBits[ii.valueId] = bits;
                    } else if (ii.opcode == 20 && !ii.ops.empty()) { // LOAD
                        uint32_t p = resolvePtr(ii.ops[0]);
                        uint32_t bits = (ii.typeId < mod.types.size() && mod.types[ii.typeId].kind == LlvmTypeKind::Int)
                                            ? mod.types[ii.typeId].bits : 32U;
                        uint32_t v = fcGlobalValues.count(p) ? fcGlobalValues[p] : 0U;
                        valMap[ii.valueId]  = maskBits(v, bits);
                        valBits[ii.valueId] = bits;
                    } else if (ii.opcode == 44 && ii.ops.size() >= 2) { // STORE
                        uint32_t p = resolvePtr(ii.ops[0]);
                        if (fcGlobalValues.count(p)) {
                            fcGlobalValues[p] = getVal(ii.ops[1]);
                        }
                    } else if (ii.opcode == 3 && !ii.ops.empty()) { // CAST
                        uint32_t src = getVal(ii.ops[0]);
                        uint32_t sb  = getBits(ii.ops[0]);
                        uint32_t db  = (ii.typeId < mod.types.size() && mod.types[ii.typeId].kind == LlvmTypeKind::Int)
                                           ? mod.types[ii.typeId].bits : 32U;
                        if (ii.subOp == 11) { // BITCAST
                            ptrAlias[ii.valueId] = resolvePtr(ii.ops[0]);
                            valMap[ii.valueId]   = src;
                            valBits[ii.valueId]  = db;
                        } else if (ii.subOp == 0) { // TRUNC
                            valMap[ii.valueId]  = maskBits(src, db);
                            valBits[ii.valueId] = db;
                        } else if (ii.subOp == 1) { // ZEXT
                            valMap[ii.valueId]  = maskBits(src, sb);
                            valBits[ii.valueId] = db;
                        } else if (ii.subOp == 2) { // SEXT
                            valMap[ii.valueId]  = maskBits(static_cast<uint32_t>(signExt(src, sb)), db);
                            valBits[ii.valueId] = db;
                        } else {
                            valMap[ii.valueId]  = src;
                            valBits[ii.valueId] = db;
                        }
                    } else if (ii.opcode == 2 && ii.ops.size() >= 2) { // BINOP
                        uint32_t b = getBits(ii.ops[0]);
                        uint32_t a = maskBits(getVal(ii.ops[0]), b);
                        uint32_t c = maskBits(getVal(ii.ops[1]), b);
                        uint32_t r = 0U;
                        switch (ii.subOp) {
                        case 0:  r = a + c; break;
                        case 1:  r = a - c; break;
                        case 2:  r = a * c; break;
                        case 3:  r = c ? (a / c) : 0U; break;
                        case 4:  r = c ? static_cast<uint32_t>(signExt(a, b) / signExt(c, b)) : 0U; break;
                        case 5:  r = c ? (a % c) : 0U; break;
                        case 6:  r = c ? static_cast<uint32_t>(signExt(a, b) % signExt(c, b)) : 0U; break;
                        case 7:  r = (c < 32U) ? (a << c) : 0U; break;
                        case 8:  r = (c < 32U) ? (a >> c) : 0U; break;
                        case 9:  r = (c < 32U) ? static_cast<uint32_t>(signExt(a, b) >> c) : 0U; break;
                        case 10: r = a & c; break;
                        case 11: r = a | c; break;
                        case 12: r = a ^ c; break;
                        default: break;
                        }
                        valMap[ii.valueId]  = maskBits(r, b);
                        valBits[ii.valueId] = b;
                    } else if (ii.opcode == 28 && ii.ops.size() >= 2) { // ICMP
                        uint32_t b = getBits(ii.ops[0]);
                        uint32_t ua = maskBits(getVal(ii.ops[0]), b);
                        uint32_t uc = maskBits(getVal(ii.ops[1]), b);
                        int32_t  sa = signExt(ua, b);
                        int32_t  sc = signExt(uc, b);
                        bool r = false;
                        switch (ii.subOp) {
                        case 32: r = (ua == uc); break;
                        case 33: r = (ua != uc); break;
                        case 34: r = (ua >  uc); break;
                        case 35: r = (ua >= uc); break;
                        case 36: r = (ua <  uc); break;
                        case 37: r = (ua <= uc); break;
                        case 38: r = (sa >  sc); break;
                        case 39: r = (sa >= sc); break;
                        case 40: r = (sa <  sc); break;
                        case 41: r = (sa <= sc); break;
                        default: break;
                        }
                        valMap[ii.valueId]  = r ? 1U : 0U;
                        valBits[ii.valueId] = 1U;
                    } else if ((ii.opcode == 5 || ii.opcode == 29) && ii.ops.size() >= 3) { // SELECT
                        uint32_t cond = getVal(ii.ops[2]);
                        uint32_t chosen = (cond & 1U) ? getVal(ii.ops[0]) : getVal(ii.ops[1]);
                        valMap[ii.valueId]  = chosen;
                        valBits[ii.valueId] = getBits(ii.ops[0]);
                    } else if (ii.opcode == 34 && ii.valueId != 0U) { // CALL
                        std::string cn = fnProtoNames.count(ii.extra) ? fnProtoNames[ii.extra] : std::string();
                        if (cn.find("is_function_constant_defined") != std::string::npos && !ii.ops.empty()) {
                            uint32_t p = resolvePtr(ii.ops[0]);
                            valMap[ii.valueId]  = fcGlobalDefined.count(p) ? 1U : 0U;
                            valBits[ii.valueId] = 1U;
                        } else if (cn.find("normalize_function_constant_predicate") != std::string::npos && !ii.ops.empty()) {
                            valMap[ii.valueId]  = getVal(ii.ops[0]) ? 1U : 0U;
                            valBits[ii.valueId] = getBits(ii.ops[0]);
                        } else if (cn.find("air.convert.f.f32.u.i1") != std::string::npos && !ii.ops.empty()) {
                            valMap[ii.valueId]  = (getVal(ii.ops[0]) & 1U) ? 0x3f800000U : 0U;
                            valBits[ii.valueId] = 32U;
                        } else {
                            valMap[ii.valueId]  = 0U;
                            valBits[ii.valueId] = 32U;
                        }
                    } else if (ii.opcode == 11 && !ii.ops.empty()) { // BR
                        if (ii.ops.size() >= 3) {
                            nextBB = (getVal(ii.ops[2]) & 1U) ? ii.ops[0] : ii.ops[1];
                        } else {
                            nextBB = ii.ops[0];
                        }
                        break;
                    } else if (ii.opcode == 12 && !ii.ops.empty()) { // SWITCH
                        uint32_t condBits = (ii.typeId < mod.types.size() && mod.types[ii.typeId].kind == LlvmTypeKind::Int)
                                                ? mod.types[ii.typeId].bits : 32U;
                        uint32_t cv = maskBits(getVal(ii.ops[0]), condBits);
                        nextBB = ii.extra; // defaultBB
                        for (size_t k = 1U; k + 1U < ii.ops.size(); k += 2U) {
                            if (maskBits(getVal(ii.ops[k]), condBits) == cv) {
                                nextBB = ii.ops[k + 1U];
                                break;
                            }
                        }
                        break;
                    } else if (ii.opcode == 10 || ii.opcode == 15) { // RET / UNREACHABLE
                        nextBB = UINT32_MAX;
                        break;
                    }
                }
                if (nextBB == UINT32_MAX) break;
                prevBB = curBB;
                curBB  = nextBB;
            }
        }
    }

    // Map function parameters (metadata-first with fallback)
    std::unordered_set<uint32_t> usedDescBindings;
    uint32_t nextBufFallback = (opts.stage == NvAirStage::Fragment) ? 128U : 0U;
    uint32_t nextLocFallback = 0U;
    for (const auto &am : targetFn->airParams) {
        if (am.kind == AirParamKind::VertexInput || am.kind == AirParamKind::StageIn) {
            if (am.locationIndex >= nextLocFallback) nextLocFallback = am.locationIndex + 1U;
        }
    }
    std::vector<std::pair<uint32_t, AirParamKind>> pendingBuiltinArgLoads;
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> pendingInputVarLoads; // valId, inputVarId, spvTy

    uint32_t specLsX = 0U, specLsY = 0U, specLsZ = 0U, specWgVec = 0U;
    if (opts.stage == NvAirStage::Compute) {
        specLsX = spv.allocId();
        specLsY = spv.allocId();
        specLsZ = spv.allocId();
        specWgVec = spv.allocId();
        spv.emit(spv::OpDecorate, {specLsX, spv::DecorationSpecId, 0U}, spv.decorations);
        spv.emit(spv::OpDecorate, {specLsY, spv::DecorationSpecId, 1U}, spv.decorations);
        spv.emit(spv::OpDecorate, {specLsZ, spv::DecorationSpecId, 2U}, spv.decorations);
        spv.emit(spv::OpSpecConstant, {uintTy, specLsX, opts.localSizeX}, spv.typesConstsVars);
        spv.emit(spv::OpSpecConstant, {uintTy, specLsY, opts.localSizeY}, spv.typesConstsVars);
        spv.emit(spv::OpSpecConstant, {uintTy, specLsZ, opts.localSizeZ}, spv.typesConstsVars);
        spv.emit(spv::OpSpecConstantComposite, {v3u32Ty, specWgVec, specLsX, specLsY, specLsZ}, spv.typesConstsVars);
        spv.emit(spv::OpDecorate, {specWgVec, spv::DecorationBuiltIn, spv::BuiltInWorkgroupSize}, spv.decorations);
    }

    if (targetFn->typeId < mod.types.size() && mod.types[targetFn->typeId].kind == LlvmTypeKind::Function) {
        const auto &ptys = mod.types[targetFn->typeId].paramTypes;
        for (size_t i = 0; i < ptys.size(); ++i) {
            uint32_t valId = targetFn->firstArgValId + static_cast<uint32_t>(i);
            uint32_t ptId  = ptys[i];
            const LlvmType *lt = (ptId < mod.types.size()) ? &mod.types[ptId] : nullptr;
            auto itMeta = metaByArg.find(static_cast<uint32_t>(i));

            AirParamKind kind = AirParamKind::Unknown;
            uint32_t locIdx = 0;
            bool fcActive = true;
            if (itMeta != metaByArg.end()) {
                kind   = itMeta->second.kind;
                locIdx = itMeta->second.locationIndex;
                if (itMeta->second.fcPredGlobalValId != 0U) {
                    auto itP = fcGlobalValues.find(itMeta->second.fcPredGlobalValId);
                    fcActive = (itP != fcGlobalValues.end() && itP->second != 0U);
                }
                if (itMeta->second.locationGlobalValId != 0U) {
                    auto itL = fcGlobalValues.find(itMeta->second.locationGlobalValId);
                    if (itL != fcGlobalValues.end()) locIdx = itL->second;
                }
            } else if (lt && lt->kind == LlvmTypeKind::Ptr) {
                kind   = AirParamKind::Buffer;
                locIdx = nextBufFallback;
            } else if (opts.stage == NvAirStage::Compute) {
                kind = AirParamKind::ThreadPosInGrid;
            } else {
                kind   = AirParamKind::VertexInput;
                locIdx = nextLocFallback++;
            }

            if (!fcActive) {
                // Disabled by !"air.function_constant" predicate: do not allocate a descriptor binding.
                valToSpv[valId]     = c0Id;
                valToSpvType[valId] = uintTy;
                continue;
            }

            if (kind == AirParamKind::Buffer) {
                if (itMeta != metaByArg.end() && itMeta->second.addrSpace == 3U) {
                    ensureWorkgroupTypes();
                    uint32_t varId = spv.allocId();
                    spv.emit(spv::OpVariable, {ptrWgArrTy, varId, spv::StorageClassWorkgroup}, spv.typesConstsVars);
                    ptrMap[valId]       = {varId, c0Id, lt ? lt->elemType : 0U, false, true};
                    valToSpv[valId]     = c0Id;
                    valToSpvType[valId] = uintTy;
                } else {
                    uint32_t bind = (itMeta != metaByArg.end())
                                        ? (((opts.stage == NvAirStage::Fragment) ? 128U : 0U) + locIdx)
                                        : nextBufFallback++;
                    uint32_t varId = spv.allocId();
                    spv.emit(spv::OpVariable, {ptrSsboTy, varId, spv::StorageClassUniform}, spv.typesConstsVars);
                    spv.emit(spv::OpDecorate, {varId, spv::DecorationDescriptorSet, 0U}, spv.decorations);
                    spv.emit(spv::OpDecorate, {varId, spv::DecorationBinding, bind}, spv.decorations);
                    ptrMap[valId]       = {varId, c0Id, lt ? lt->elemType : 0U, false, false};
                    valToSpv[valId]     = c0Id;
                    valToSpvType[valId] = uintTy;
                }
            } else if (kind == AirParamKind::TextureSample || kind == AirParamKind::TextureRead) {
                uint32_t bind = 256U + locIdx;
                while (usedDescBindings.count(bind)) bind++;
                usedDescBindings.insert(bind);
                ensureImageTypes(true, false, true);
                uint32_t varId = spv.allocId();
                spv.emit(spv::OpVariable, {ptrImgSampledTy, varId, spv::StorageClassUniformConstant}, spv.typesConstsVars);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationDescriptorSet, 0U}, spv.decorations);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationBinding, bind}, spv.decorations);
                texMap[valId]       = varId;
                texKindMap[valId]   = 1U;
                valToSpv[valId]     = c0Id;
                valToSpvType[valId] = uintTy;
            } else if (kind == AirParamKind::TextureWrite) {
                uint32_t bind = 512U + locIdx;
                while (usedDescBindings.count(bind)) bind++;
                usedDescBindings.insert(bind);
                ensureImageTypes(false, true, false);
                uint32_t varId = spv.allocId();
                spv.emit(spv::OpVariable, {ptrImgStorageTy, varId, spv::StorageClassUniformConstant}, spv.typesConstsVars);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationDescriptorSet, 0U}, spv.decorations);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationBinding, bind}, spv.decorations);
                texMap[valId]       = varId;
                texKindMap[valId]   = 2U;
                valToSpv[valId]     = c0Id;
                valToSpvType[valId] = uintTy;
            } else if (kind == AirParamKind::Sampler) {
                ensureImageTypes(false, false, true);
                uint32_t varId = spv.allocId();
                spv.emit(spv::OpVariable, {ptrSamplerTy, varId, spv::StorageClassUniformConstant}, spv.typesConstsVars);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationDescriptorSet, 0U}, spv.decorations);
                spv.emit(spv::OpDecorate, {varId, spv::DecorationBinding, 384U + locIdx}, spv.decorations);
                samplerMap[valId]   = varId;
                valToSpv[valId]     = c0Id;
                valToSpvType[valId] = uintTy;
            } else if (kind == AirParamKind::ThreadPosInGrid) {
                (void)getGlobalInvocationVar();
                pendingBuiltinArgLoads.push_back({valId, kind});
                valToSpvType[valId] = llvmTypeToSpv(ptId);
            } else if (kind == AirParamKind::ThreadPosInGroup) {
                (void)getLocalInvocationVar();
                pendingBuiltinArgLoads.push_back({valId, kind});
                valToSpvType[valId] = llvmTypeToSpv(ptId);
            } else if (kind == AirParamKind::GroupPosInGrid) {
                (void)getWorkgroupIdVar();
                pendingBuiltinArgLoads.push_back({valId, kind});
                valToSpvType[valId] = llvmTypeToSpv(ptId);
            } else if (kind == AirParamKind::ThreadsPerGroup) {
                uint32_t lx = specLsX ? specLsX : spv.allocId();
                uint32_t ly = specLsY ? specLsY : spv.allocId();
                uint32_t lvec = specWgVec ? specWgVec : spv.allocId();
                if (!specLsX) {
                    uint32_t lz = spv.allocId();
                    spv.emit(spv::OpConstant, {uintTy, lx, opts.localSizeX}, spv.typesConstsVars);
                    spv.emit(spv::OpConstant, {uintTy, ly, opts.localSizeY}, spv.typesConstsVars);
                    spv.emit(spv::OpConstant, {uintTy, lz, opts.localSizeZ}, spv.typesConstsVars);
                    spv.emit(spv::OpConstantComposite, {v3u32Ty, lvec, lx, ly, lz}, spv.typesConstsVars);
                }
                uint32_t wantTy = llvmTypeToSpv(ptId);
                if (wantTy == v3u32Ty) {
                    valToSpv[valId] = lvec;
                    valToSpvType[valId] = v3u32Ty;
                } else if (wantTy == v2u32Ty) {
                    uint32_t v2 = spv.allocId();
                    spv.emit(specWgVec ? spv::OpSpecConstantComposite : spv::OpConstantComposite,
                             {v2u32Ty, v2, lx, ly}, spv.typesConstsVars);
                    valToSpv[valId] = v2;
                    valToSpvType[valId] = v2u32Ty;
                } else {
                    valToSpv[valId] = lx;
                    valToSpvType[valId] = uintTy;
                }
            } else if (opts.stage == NvAirStage::Compute) {
                uint32_t inTy = llvmTypeToSpv(ptId);
                if (inTy == voidTy) inTy = uintTy;
                valToSpv[valId]     = getNullConst(inTy);
                valToSpvType[valId] = inTy;
            } else if (kind == AirParamKind::VertexId) {
                uint32_t vid = getVertexIndexVar();
                pendingInputVarLoads.push_back({valId, vid, uintTy});
                valToSpvType[valId] = uintTy;
            } else if (kind == AirParamKind::InstanceId) {
                uint32_t iid = getInstanceIndexVar();
                pendingInputVarLoads.push_back({valId, iid, uintTy});
                valToSpvType[valId] = uintTy;
            } else if (kind == AirParamKind::FbFetch) {
                uint32_t inTy = llvmTypeToSpv(ptId);
                if (inTy == voidTy) inTy = v4f32Ty;
                valToSpv[valId]     = getNullConst(inTy);
                valToSpvType[valId] = inTy;
            } else if (opts.stage == NvAirStage::Vertex && itMeta == metaByArg.end() && lt && lt->kind == LlvmTypeKind::Int) {
                uint32_t bid = (!vertIdxVarId) ? getVertexIndexVar() : (!instIdxVarId ? getInstanceIndexVar() : 0U);
                if (bid) {
                    pendingInputVarLoads.push_back({valId, bid, uintTy});
                } else {
                    valToSpv[valId] = c0Id;
                }
                valToSpvType[valId] = uintTy;
            } else if (opts.stage == NvAirStage::Fragment && kind == AirParamKind::Position) {
                uint32_t fcv = getFragCoordVar();
                pendingInputVarLoads.push_back({valId, fcv, v4f32Ty});
                valToSpvType[valId] = v4f32Ty;
            } else {
                uint32_t inTy = llvmTypeToSpv(ptId);
                if (inTy == voidTy) inTy = v4f32Ty;
                uint32_t p = spv.allocId();
                uint32_t iv = spv.allocId();
                spv.emit(spv::OpTypePointer, {p, spv::StorageClassInput, inTy}, spv.typesConstsVars);
                spv.emit(spv::OpVariable, {p, iv, spv::StorageClassInput}, spv.typesConstsVars);
                if (opts.stage == NvAirStage::Fragment && inTy == boolTy) {
                    // VUID-StandaloneSpirv-Input-07290: OpTypeBool Input requires a BuiltIn decoration.
                    spv.emit(spv::OpDecorate, {iv, spv::DecorationBuiltIn, spv::BuiltInFrontFacing}, spv.decorations);
                } else {
                    spv.emit(spv::OpDecorate, {iv, spv::DecorationLocation, locIdx}, spv.decorations);
                }
                epIfaceVars.push_back(iv);
                pendingInputVarLoads.push_back({valId, iv, inTy});
                valToSpvType[valId] = inTy;
            }
        }
    }

    // Stage outputs (Vertex Position + VertexOutputs, or Fragment Color0)
    struct StageOutSlot {
        bool     isPosition {false};
        uint32_t varId {0};
        uint32_t spvTy {0};
    };
    std::vector<StageOutSlot> stageOuts;
    if (opts.stage == NvAirStage::Vertex || opts.stage == NvAirStage::Fragment) {
        if (!targetFn->airOutputs.empty()) {
            for (const auto &ao : targetFn->airOutputs) {
                uint32_t outTy = v4f32Ty;
                if (ao.typeName == "float2") outTy = v2f32Ty;
                else if (ao.typeName == "float3") outTy = v3f32Ty;
                else if (ao.typeName == "float") outTy = f32Ty;
                uint32_t p = spv.allocId();
                uint32_t ov = spv.allocId();
                spv.emit(spv::OpTypePointer, {p, spv::StorageClassOutput, outTy}, spv.typesConstsVars);
                spv.emit(spv::OpVariable, {p, ov, spv::StorageClassOutput}, spv.typesConstsVars);
                if (ao.kind == AirParamKind::Position) {
                    spv.emit(spv::OpDecorate, {ov, spv::DecorationBuiltIn, spv::BuiltInPosition}, spv.decorations);
                } else {
                    spv.emit(spv::OpDecorate, {ov, spv::DecorationLocation, ao.locationIndex}, spv.decorations);
                }
                epIfaceVars.push_back(ov);
                stageOuts.push_back({ao.kind == AirParamKind::Position, ov, outTy});
            }
        } else {
            uint32_t p = spv.allocId();
            uint32_t ov = spv.allocId();
            spv.emit(spv::OpTypePointer, {p, spv::StorageClassOutput, v4f32Ty}, spv.typesConstsVars);
            spv.emit(spv::OpVariable, {p, ov, spv::StorageClassOutput}, spv.typesConstsVars);
            if (opts.stage == NvAirStage::Vertex) {
                spv.emit(spv::OpDecorate, {ov, spv::DecorationBuiltIn, spv::BuiltInPosition}, spv.decorations);
            } else {
                spv.emit(spv::OpDecorate, {ov, spv::DecorationLocation, 0U}, spv.decorations);
            }
            epIfaceVars.push_back(ov);
            stageOuts.push_back({opts.stage == NvAirStage::Vertex, ov, v4f32Ty});
        }
    }

    materializeConsts(mod.modConsts, modConstStart);
    materializeConsts(targetFn->consts, targetFn->firstConstValId);

    const std::string epName = targetFn->name.empty() ? "main" : targetFn->name;
    spv::ExecutionModel execModel = spv::ExecutionModelGLCompute;
    if (opts.stage == NvAirStage::Vertex) execModel = spv::ExecutionModelVertex;
    else if (opts.stage == NvAirStage::Fragment) execModel = spv::ExecutionModelFragment;

    std::vector<uint32_t> epWords = {static_cast<uint32_t>(execModel), mainId};
    spv.emitString(epName, epWords);
    for (uint32_t iv : epIfaceVars) epWords.push_back(iv);
    spv.emit(spv::OpEntryPoint, epWords, spv.entryPoints);

    if (opts.stage == NvAirStage::Compute) {
        spv.emit(spv::OpExecutionMode,
                 {mainId, spv::ExecutionModeLocalSize, opts.localSizeX, opts.localSizeY, opts.localSizeZ},
                 spv.execModes);
    } else if (opts.stage == NvAirStage::Fragment) {
        spv.emit(spv::OpExecutionMode, {mainId, spv::ExecutionModeOriginUpperLeft}, spv.execModes);
    }

    // Allocate basic block labels, PHI IDs, and plan structured SPIR-V CFG (Selections + Loops + Trampolines)
    uint32_t numBB = std::max<uint32_t>(1U, targetFn->numBlocks);
    for (const auto &inst : targetFn->insts) {
        if (inst.bbIdx + 1U > numBB) numBB = inst.bbIdx + 1U;
    }

    // Lower LLVM SWITCH instructions before CFG planning:
    //  - Fold switches on invariant _FC_* global loads directly to an unconditional BR.
    //  - Lower remaining runtime switches to grouped icmp-eq + or + br chains.
    {
        bool hasSwitch = false;
        for (const auto &inst : targetFn->insts) {
            if (inst.opcode == 12) { hasSwitch = true; break; }
        }
        if (hasSwitch) {
            std::unordered_set<uint32_t> writtenGlobals;
            std::unordered_map<uint32_t, uint32_t> ptrAlias;
            auto resPtr = [&](uint32_t p) -> uint32_t {
                for (int d = 0; d < 8; ++d) {
                    auto it = ptrAlias.find(p);
                    if (it == ptrAlias.end() || it->second == p) break;
                    p = it->second;
                }
                return p;
            };
            for (const auto &inst : targetFn->insts) {
                if (inst.opcode == 3 && inst.subOp == 11 && !inst.ops.empty()) {
                    ptrAlias[inst.valueId] = resPtr(inst.ops[0]);
                } else if (inst.opcode == 44 && inst.ops.size() >= 2) {
                    uint32_t p = resPtr(inst.ops[0]);
                    if (fcGlobalValues.count(p)) writtenGlobals.insert(p);
                }
            }
            std::unordered_map<uint32_t, uint32_t> invVal;
            for (const auto &inst : targetFn->insts) {
                if (inst.opcode == 20 && !inst.ops.empty()) {
                    uint32_t p = resPtr(inst.ops[0]);
                    if (fcGlobalValues.count(p) && !writtenGlobals.count(p)) {
                        uint32_t bits = (inst.typeId < mod.types.size() && mod.types[inst.typeId].kind == LlvmTypeKind::Int)
                                            ? mod.types[inst.typeId].bits : 32U;
                        uint32_t v = fcGlobalValues[p];
                        if (bits > 0U && bits < 32U) v &= (1U << bits) - 1U;
                        invVal[inst.valueId] = v;
                    }
                } else if (inst.opcode == 3 && !inst.ops.empty() && invVal.count(inst.ops[0])) {
                    uint32_t db = (inst.typeId < mod.types.size() && mod.types[inst.typeId].kind == LlvmTypeKind::Int)
                                      ? mod.types[inst.typeId].bits : 32U;
                    uint32_t v = invVal[inst.ops[0]];
                    if (inst.subOp == 0 || inst.subOp == 1) {
                        if (db > 0U && db < 32U) v &= (1U << db) - 1U;
                        invVal[inst.valueId] = v;
                    }
                }
            }
            uint32_t swI1Ty = UINT32_MAX;
            for (uint32_t ti = 0; ti < mod.types.size(); ++ti) {
                if (mod.types[ti].kind == LlvmTypeKind::Int && mod.types[ti].bits == 1U) {
                    swI1Ty = ti;
                    break;
                }
            }
            if (swI1Ty == UINT32_MAX) {
                LlvmType t;
                t.kind = LlvmTypeKind::Int;
                t.bits = 1U;
                swI1Ty = static_cast<uint32_t>(mod.types.size());
                mod.types.push_back(t);
            }
            uint32_t nextSynId = 0x50000000U;
            // Rewrite rule per switch origBB: map targetBB -> exact predecessor BB (UINT32_MAX = drop edge)
            struct PhiRewrite {
                uint32_t origBB;
                uint32_t defaultNewBB;
                std::unordered_map<uint32_t, uint32_t> targetToNewBB;
                std::unordered_set<uint32_t> droppedTargets;
            };
            std::unordered_map<uint32_t, PhiRewrite> phiRewrites;
            std::vector<LlvmInst> newInsts;
            newInsts.reserve(targetFn->insts.size() + 256U);
            std::vector<LlvmInst> extraBBInsts;
            for (const auto &inst : targetFn->insts) {
                if (inst.opcode != 12) {
                    newInsts.push_back(inst);
                    continue;
                }
                if (inst.ops.empty()) {
                    LlvmInst br;
                    br.opcode = 11;
                    br.bbIdx  = inst.bbIdx;
                    br.ops    = { std::min<uint32_t>(inst.extra, numBB - 1U) };
                    newInsts.push_back(std::move(br));
                    continue;
                }
                uint32_t origBB    = inst.bbIdx;
                uint32_t condId    = inst.ops[0];
                uint32_t defaultBB = (inst.extra < numBB) ? inst.extra : origBB;
                uint32_t condBits  = (inst.typeId < mod.types.size() && mod.types[inst.typeId].kind == LlvmTypeKind::Int)
                                         ? mod.types[inst.typeId].bits : 32U;
                auto maskV = [&](uint32_t v) -> uint32_t {
                    return (condBits > 0U && condBits < 32U) ? (v & ((1U << condBits) - 1U)) : v;
                };
                // Check if cond is invariant constant from _FC_* global (or constant integer)
                bool isConstCond = false;
                uint32_t condConst = 0U;
                if (invVal.count(condId)) {
                    isConstCond = true;
                    condConst   = maskV(invVal[condId]);
                } else if (constIntValues.count(condId)) {
                    isConstCond = true;
                    condConst   = maskV(constIntValues[condId]);
                }
                bool allCasesConst = true;
                for (size_t k = 1U; k + 1U < inst.ops.size(); k += 2U) {
                    if (!constIntValues.count(inst.ops[k])) { allCasesConst = false; break; }
                }
                if (isConstCond && allCasesConst) {
                    uint32_t takenBB = defaultBB;
                    for (size_t k = 1U; k + 1U < inst.ops.size(); k += 2U) {
                        if (maskV(constIntValues[inst.ops[k]]) == condConst) {
                            uint32_t t = inst.ops[k + 1U];
                            takenBB = (t < numBB) ? t : defaultBB;
                            break;
                        }
                    }
                    PhiRewrite rw;
                    rw.origBB       = origBB;
                    rw.defaultNewBB = (defaultBB == takenBB) ? origBB : UINT32_MAX;
                    for (size_t k = 1U; k + 1U < inst.ops.size(); k += 2U) {
                        uint32_t t = inst.ops[k + 1U];
                        if (t < numBB && t != takenBB) rw.droppedTargets.insert(t);
                    }
                    if (defaultBB != takenBB) rw.droppedTargets.insert(defaultBB);
                    rw.targetToNewBB[takenBB] = origBB;
                    phiRewrites[origBB] = std::move(rw);

                    LlvmInst br;
                    br.opcode = 11;
                    br.bbIdx  = origBB;
                    br.ops    = { takenBB };
                    newInsts.push_back(std::move(br));
                    continue;
                }
                // Runtime switch: group unique non-default targetBBs
                std::vector<uint32_t> targetOrder;
                std::unordered_map<uint32_t, std::vector<uint32_t>> groups;
                for (size_t k = 1U; k + 1U < inst.ops.size(); k += 2U) {
                    uint32_t cv = inst.ops[k];
                    uint32_t t  = inst.ops[k + 1U];
                    if (t >= numBB || t == defaultBB) continue;
                    if (!groups.count(t)) targetOrder.push_back(t);
                    groups[t].push_back(cv);
                }
                if (targetOrder.empty()) {
                    LlvmInst br;
                    br.opcode = 11;
                    br.bbIdx  = origBB;
                    br.ops    = { defaultBB };
                    newInsts.push_back(std::move(br));
                    continue;
                }
                std::vector<uint32_t> checkBBs;
                checkBBs.reserve(targetOrder.size());
                checkBBs.push_back(origBB);
                for (size_t gi = 1U; gi < targetOrder.size(); ++gi) {
                    checkBBs.push_back(numBB++);
                }
                PhiRewrite rw;
                rw.origBB       = origBB;
                rw.defaultNewBB = checkBBs.back();
                for (size_t gi = 0U; gi < targetOrder.size(); ++gi) {
                    uint32_t curCheckBB = checkBBs[gi];
                    uint32_t tgtBB      = targetOrder[gi];
                    uint32_t nextBB     = (gi + 1U < targetOrder.size()) ? checkBBs[gi + 1U] : defaultBB;
                    rw.targetToNewBB[tgtBB] = curCheckBB;
                    auto &dstVec = (gi == 0U) ? newInsts : extraBBInsts;
                    uint32_t accCond = 0U;
                    for (uint32_t caseValId : groups[tgtBB]) {
                        LlvmInst cmp;
                        cmp.valueId = nextSynId++;
                        cmp.opcode  = 28; // CMP2
                        cmp.typeId  = swI1Ty;
                        cmp.subOp   = 32; // ICMP_EQ
                        cmp.bbIdx   = curCheckBB;
                        cmp.ops     = { condId, caseValId };
                        dstVec.push_back(cmp);
                        if (accCond == 0U) {
                            accCond = cmp.valueId;
                        } else {
                            LlvmInst orI;
                            orI.valueId = nextSynId++;
                            orI.opcode  = 2; // BINOP
                            orI.typeId  = swI1Ty;
                            orI.subOp   = 11; // OR
                            orI.bbIdx   = curCheckBB;
                            orI.ops     = { accCond, cmp.valueId };
                            dstVec.push_back(orI);
                            accCond = orI.valueId;
                        }
                    }
                    LlvmInst br;
                    br.opcode = 11;
                    br.bbIdx  = curCheckBB;
                    br.ops    = { tgtBB, nextBB, accCond };
                    dstVec.push_back(br);
                }
                phiRewrites[origBB] = std::move(rw);
            }
            for (auto &ei : extraBBInsts) newInsts.push_back(std::move(ei));
            // Rewrite PHI incoming edges affected by lowered/folded switches
            if (!phiRewrites.empty()) {
                for (auto &inst : newInsts) {
                    if (inst.opcode != 16) continue;
                    std::vector<uint32_t> newOps;
                    std::unordered_set<uint32_t> seenPred;
                    bool changed = false;
                    for (size_t k = 0U; k + 1U < inst.ops.size(); k += 2U) {
                        uint32_t v = inst.ops[k];
                        uint32_t p = inst.ops[k + 1U];
                        auto itRw = phiRewrites.find(p);
                        if (itRw != phiRewrites.end()) {
                            changed = true;
                            const auto &rw = itRw->second;
                            auto itT = rw.targetToNewBB.find(inst.bbIdx);
                            if (itT != rw.targetToNewBB.end()) {
                                uint32_t np = itT->second;
                                if (seenPred.insert(np).second) {
                                    newOps.push_back(v);
                                    newOps.push_back(np);
                                }
                            } else if (rw.droppedTargets.count(inst.bbIdx)) {
                                // Edge folded away; drop from PHI
                            } else if (rw.defaultNewBB != UINT32_MAX) {
                                uint32_t np = rw.defaultNewBB;
                                if (seenPred.insert(np).second) {
                                    newOps.push_back(v);
                                    newOps.push_back(np);
                                }
                            }
                        } else {
                            if (seenPred.insert(p).second) {
                                newOps.push_back(v);
                                newOps.push_back(p);
                            } else {
                                changed = true;
                            }
                        }
                    }
                    if (changed) inst.ops = std::move(newOps);
                }
            }
            targetFn->insts     = std::move(newInsts);
            targetFn->numBlocks = numBB;
        }
    }

    struct PlannedTerm {
        enum Kind { Br, CondBr, Ret, Kill } kind {Ret};
        uint32_t tBB {0};
        uint32_t fBB {0};
        uint32_t condId {0};
        uint32_t tLabel {0};
        uint32_t fLabel {0};
        bool     hasSelMerge {false};
        bool     hasLoopMerge {false};
        uint32_t mergeLabel {0};
        uint32_t contLabel {0};
    };
    std::vector<PlannedTerm> bbTerm(numBB);
    for (uint32_t b = 0; b < numBB; ++b) {
        bbTerm[b].kind = (b + 1U < numBB) ? PlannedTerm::Br : PlannedTerm::Ret;
        bbTerm[b].tBB  = (b + 1U < numBB) ? (b + 1U) : 0U;
    }
    std::vector<bool> bbHasExplicitTerm(numBB, false);
    for (const auto &inst : targetFn->insts) {
        if (inst.bbIdx >= numBB || bbHasExplicitTerm[inst.bbIdx]) continue;
        if (inst.opcode == 11 && !inst.ops.empty()) { // BR
            bbHasExplicitTerm[inst.bbIdx] = true;
            if (inst.ops.size() >= 3) {
                uint32_t tBB = (inst.ops[0] < numBB) ? inst.ops[0] : inst.bbIdx;
                uint32_t fBB = (inst.ops[1] < numBB) ? inst.ops[1] : inst.bbIdx;
                if (tBB == fBB) {
                    bbTerm[inst.bbIdx].kind = PlannedTerm::Br;
                    bbTerm[inst.bbIdx].tBB  = tBB;
                } else {
                    bbTerm[inst.bbIdx].kind   = PlannedTerm::CondBr;
                    bbTerm[inst.bbIdx].tBB    = tBB;
                    bbTerm[inst.bbIdx].fBB    = fBB;
                    bbTerm[inst.bbIdx].condId = inst.ops[2];
                }
            } else {
                bbTerm[inst.bbIdx].kind = PlannedTerm::Br;
                bbTerm[inst.bbIdx].tBB  = (inst.ops[0] < numBB) ? inst.ops[0] : inst.bbIdx;
            }
        } else if (inst.opcode == 10) { // RET
            bbHasExplicitTerm[inst.bbIdx] = true;
            bbTerm[inst.bbIdx].kind       = PlannedTerm::Ret;
        } else if (inst.opcode == 34 && fnProtoNames.count(inst.extra) &&
                   fnProtoNames[inst.extra] == "air.discard_fragment" &&
                   opts.stage == NvAirStage::Fragment) {
            bbHasExplicitTerm[inst.bbIdx] = true;
            bbTerm[inst.bbIdx].kind       = PlannedTerm::Kill;
        }
    }

    // Gate-block CFG structurization pre-pass: eliminate shared join blocks entered from multiple
    // non-dominating selection branches by routing them + matching bypasses through a bool-gated header G.
    uint32_t i1TypeId = UINT32_MAX;
    for (uint32_t ti = 0; ti < mod.types.size(); ++ti) {
        if (mod.types[ti].kind == LlvmTypeKind::Int && mod.types[ti].bits == 1U) {
            i1TypeId = ti;
            break;
        }
    }
    if (i1TypeId == UINT32_MAX) {
        LlvmType t;
        t.kind = LlvmTypeKind::Int;
        t.bits = 1U;
        i1TypeId = static_cast<uint32_t>(mod.types.size());
        mod.types.push_back(t);
    }
    const uint32_t synTrueValId  = 0x70000001U;
    const uint32_t synFalseValId = 0x70000002U;
    const uint32_t trueConstSpv  = spv.allocId();
    const uint32_t falseConstSpv = spv.allocId();
    spv.emit(spv::OpConstantTrue, {boolTy, trueConstSpv}, spv.typesConstsVars);
    spv.emit(spv::OpConstantFalse, {boolTy, falseConstSpv}, spv.typesConstsVars);
    valToSpv[synTrueValId]       = trueConstSpv;
    valToSpvType[synTrueValId]   = boolTy;
    valToSpv[synFalseValId]      = falseConstSpv;
    valToSpvType[synFalseValId]  = boolTy;
    uint32_t nextSynValId        = 0x70000100U;

    // Single-exit loop normalization pre-pass: if a natural loop has >= 2 distinct exit
    // targets (including exits from its continue/latch block), funnel all exits through a
    // single bool-gated dispatcher block right outside the loop so OpLoopMerge is exact.
    for (int loopPass = 0; loopPass < 32; ++loopPass) {
        std::vector<bool> reach(numBB, false);
        {
            std::vector<uint32_t> q = {0U};
            reach[0] = true;
            for (size_t h = 0; h < q.size(); ++h) {
                uint32_t u = q[h];
                auto push = [&](uint32_t v) { if (v < numBB && !reach[v]) { reach[v] = true; q.push_back(v); } };
                if (bbTerm[u].kind == PlannedTerm::Br) push(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { push(bbTerm[u].tBB); push(bbTerm[u].fBB); }
            }
        }
        std::vector<uint32_t> rpo;
        std::vector<uint32_t> rank(numBB, UINT32_MAX);
        {
            std::vector<uint8_t> vis(numBB, 0);
            std::vector<uint32_t> po;
            std::function<void(uint32_t)> dfs = [&](uint32_t u) {
                if (u >= numBB || vis[u]) return;
                vis[u] = 1;
                if (bbTerm[u].kind == PlannedTerm::Br) dfs(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { dfs(bbTerm[u].fBB); dfs(bbTerm[u].tBB); }
                po.push_back(u);
            };
            dfs(0U);
            rpo.assign(po.rbegin(), po.rend());
            for (size_t i = 0; i < rpo.size(); ++i) rank[rpo[i]] = static_cast<uint32_t>(i);
        }
        const size_t wc = (numBB + 64U) / 64U;
        std::vector<std::vector<uint32_t>> preds(numBB);
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind == PlannedTerm::Br && bbTerm[b].tBB < numBB && reach[bbTerm[b].tBB]) {
                preds[bbTerm[b].tBB].push_back(b);
            } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (bbTerm[b].tBB < numBB && reach[bbTerm[b].tBB]) preds[bbTerm[b].tBB].push_back(b);
                if (bbTerm[b].fBB < numBB && bbTerm[b].fBB != bbTerm[b].tBB && reach[bbTerm[b].fBB]) {
                    preds[bbTerm[b].fBB].push_back(b);
                }
            }
        }
        std::vector<std::vector<uint64_t>> dm(numBB, std::vector<uint64_t>(wc, ~0ULL));
        std::fill(dm[0].begin(), dm[0].end(), 0ULL);
        dm[0][0] = 1ULL;
        for (int iter = 0; iter < 16; ++iter) {
            bool ch = false;
            for (size_t ri = 1; ri < rpo.size(); ++ri) {
                uint32_t b = rpo[ri];
                std::vector<uint64_t> cur(wc, ~0ULL);
                bool anyP = false;
                for (uint32_t p : preds[b]) {
                    if (dm[p][p / 64U] == 0ULL && p != 0U) continue;
                    anyP = true;
                    for (size_t w = 0; w < wc; ++w) cur[w] &= dm[p][w];
                }
                if (!anyP) std::fill(cur.begin(), cur.end(), 0ULL);
                cur[b / 64U] |= (1ULL << (b % 64U));
                if (cur != dm[b]) { dm[b] = std::move(cur); ch = true; }
            }
            if (!ch) break;
        }
        auto domFn = [&](uint32_t a, uint32_t b) -> bool {
            return a < numBB && b < numBB && ((dm[b][a / 64U] >> (a % 64U)) & 1ULL) != 0ULL;
        };
        std::unordered_map<uint32_t, std::vector<uint32_t>> latches;
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind == PlannedTerm::Br && domFn(bbTerm[b].tBB, b)) latches[bbTerm[b].tBB].push_back(b);
            else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (domFn(bbTerm[b].tBB, b)) latches[bbTerm[b].tBB].push_back(b);
                if (domFn(bbTerm[b].fBB, b)) latches[bbTerm[b].fBB].push_back(b);
            }
        }

        uint32_t pickH = UINT32_MAX;
        std::vector<bool> pickInLoop;
        std::vector<uint32_t> pickExits; // sorted by rpoRank
        // Process inner-to-outer (reverse RPO)
        for (int ri = static_cast<int>(rpo.size()) - 1; ri >= 0; --ri) {
            uint32_t H = rpo[ri];
            if (!latches.count(H)) continue;
            std::vector<bool> inLoop(numBB, false);
            inLoop[H] = true;
            std::vector<uint32_t> lq;
            for (uint32_t l : latches[H]) {
                if (!inLoop[l]) { inLoop[l] = true; lq.push_back(l); }
            }
            for (size_t h = 0; h < lq.size(); ++h) {
                uint32_t u = lq[h];
                for (uint32_t p : preds[u]) {
                    if (domFn(H, p) && !inLoop[p]) { inLoop[p] = true; lq.push_back(p); }
                }
            }
            std::unordered_set<uint32_t> exitSet;
            for (uint32_t n : rpo) {
                if (!inLoop[n]) continue;
                auto chk = [&](uint32_t d) {
                    if (d < numBB && !inLoop[d]) exitSet.insert(d);
                };
                if (bbTerm[n].kind == PlannedTerm::Br) chk(bbTerm[n].tBB);
                else if (bbTerm[n].kind == PlannedTerm::CondBr) { chk(bbTerm[n].tBB); chk(bbTerm[n].fBB); }
            }
            if (exitSet.size() < 2U) continue;
            pickH = H;
            pickInLoop = std::move(inLoop);
            pickExits.assign(exitSet.begin(), exitSet.end());
            std::sort(pickExits.begin(), pickExits.end(), [&](uint32_t a, uint32_t b) {
                return rank[a] < rank[b];
            });
            break;
        }
        if (pickH == UINT32_MAX) break;

        // Group exit edges by exit target: split the earliest exit E0 vs the rest (E1..En)
        // using a single loop-exit dispatcher block D. Subsequent passes handle >2 exits.
        const uint32_t e0 = pickExits[0];
        const uint32_t e1 = pickExits[1]; // if >2, redirect E1..En to a second dispatcher D_rest
        uint32_t falseTarget = e1;
        std::vector<uint32_t> group0Preds;
        std::vector<uint32_t> group1Preds;
        std::unordered_map<uint32_t, uint32_t> origPredOfTramp;
        std::unordered_map<uint32_t, uint32_t> origExitOfPred; // redirected srcBB -> original exit target

        for (uint32_t n : rpo) {
            if (!pickInLoop[n]) continue;
            if (bbTerm[n].kind == PlannedTerm::Br) {
                uint32_t d = bbTerm[n].tBB;
                if (d < numBB && !pickInLoop[d]) {
                    origExitOfPred[n] = d;
                    if (d == e0) group0Preds.push_back(n);
                    else group1Preds.push_back(n);
                }
            } else if (bbTerm[n].kind == PlannedTerm::CondBr) {
                uint32_t t = bbTerm[n].tBB;
                uint32_t f = bbTerm[n].fBB;
                bool tOut = (t < numBB && !pickInLoop[t]);
                bool fOut = (f < numBB && !pickInLoop[f]);
                if (tOut && fOut) {
                    // Both arms exit: split t arm through a tiny trampoline inside the loop
                    // so D's PHI distinguishes t vs f cleanly.
                    uint32_t tTr = numBB++;
                    PlannedTerm tr; tr.kind = PlannedTerm::Br; tr.tBB = t;
                    bbTerm.push_back(tr);
                    pickInLoop.push_back(true);
                    bbTerm[n].tBB = tTr;
                    origPredOfTramp[tTr] = n;
                    origExitOfPred[tTr] = t;
                    if (t == e0) group0Preds.push_back(tTr);
                    else group1Preds.push_back(tTr);

                    uint32_t fTr = numBB++;
                    PlannedTerm fr; fr.kind = PlannedTerm::Br; fr.tBB = f;
                    bbTerm.push_back(fr);
                    pickInLoop.push_back(true);
                    bbTerm[n].fBB = fTr;
                    origPredOfTramp[fTr] = n;
                    origExitOfPred[fTr] = f;
                    if (f == e0) group0Preds.push_back(fTr);
                    else group1Preds.push_back(fTr);
                } else if (tOut) {
                    origExitOfPred[n] = t;
                    if (t == e0) group0Preds.push_back(n);
                    else group1Preds.push_back(n);
                } else if (fOut) {
                    origExitOfPred[n] = f;
                    if (f == e0) group0Preds.push_back(n);
                    else group1Preds.push_back(n);
                }
            }
        }
        if (group0Preds.empty() || group1Preds.empty()) break;

        // Helper: if >2 exits, emit a single intermediate block restBB? No, just handle exact
        // e0 vs e1 when size == 2; for >2 exits, route all non-e0 exits into a new restBB first.
        uint32_t restBB = e1;
        if (pickExits.size() > 2U) {
            // Merge pickExits[1] and pickExits[2..] via one extra bool-gated block only on loop exit
            // (outside loop: D -> e0 | restBB, where restBB will be fixed by an outer pass? No,
            // create direct restChain blocks right here for e1, e2, ...).
            std::vector<uint32_t> restExits(pickExits.begin() + 1, pickExits.end());
            // Build binary right-leaning chain from end: chain[k] dispatches restExits[k] vs chain[k+1]
            std::vector<uint32_t> chainBBs(restExits.size() - 1U, 0U);
            for (size_t k = restExits.size() - 1U; k > 0; --k) {
                uint32_t idx = static_cast<uint32_t>(k - 1U);
                uint32_t cBB = numBB++;
                uint32_t selVal = nextSynValId++;
                uint32_t tDst = restExits[idx];
                uint32_t fDst = (k == restExits.size() - 1U) ? restExits[k] : chainBBs[idx + 1U];
                PlannedTerm ct;
                ct.kind = PlannedTerm::CondBr;
                ct.tBB = tDst;
                ct.fBB = fDst;
                ct.condId = selVal;
                bbTerm.push_back(ct);
                pickInLoop.push_back(false);
                chainBBs[idx] = cBB;
            }
            restBB = chainBBs[0];
            falseTarget = restBB;
        }

        const uint32_t dispBB = numBB++;
        const uint32_t takeE0 = nextSynValId++;
        PlannedTerm dTerm;
        dTerm.kind   = PlannedTerm::CondBr;
        dTerm.tBB    = e0;
        dTerm.fBB    = falseTarget;
        dTerm.condId = takeE0;
        bbTerm.push_back(dTerm);
        pickInLoop.push_back(false);

        std::vector<LlvmInst> newPhis;
        {
            LlvmInst dPhi;
            dPhi.opcode  = 16;
            dPhi.typeId  = i1TypeId;
            dPhi.valueId = takeE0;
            dPhi.bbIdx   = dispBB;
            for (uint32_t p : group0Preds) { dPhi.ops.push_back(synTrueValId); dPhi.ops.push_back(p); }
            for (uint32_t p : group1Preds) { dPhi.ops.push_back(synFalseValId); dPhi.ops.push_back(p); }
            newPhis.push_back(std::move(dPhi));
        }

        // For >2 exits, also build chain predicates and redirect group1Preds -> dispBB -> restBB
        std::vector<uint32_t> exitChain; // chain blocks from dispBB down to each restExit
        std::unordered_map<uint32_t, uint32_t> predForExit; // exitBB -> immediate predecessor block in chain
        if (pickExits.size() == 2U) {
            predForExit[e0] = dispBB;
            predForExit[e1] = dispBB;
        } else {
            predForExit[e0] = dispBB;
            // Reconstruct the chain blocks we just allocated: numBB - 1 is dispBB,
            // numBB - 2 is chainBBs[0] (= restBB), numBB - 3 is chainBBs[1], ...
            const size_t nRest = pickExits.size() - 1U;
            std::vector<uint32_t> cBBs(nRest - 1U);
            for (size_t i = 0; i < nRest - 1U; ++i) cBBs[i] = (dispBB - 1U) - static_cast<uint32_t>(i);
            for (size_t i = 0; i < nRest - 1U; ++i) {
                uint32_t cBB = cBBs[i];
                uint32_t cVal = bbTerm[cBB].condId;
                uint32_t prevBB = (i == 0U) ? dispBB : cBBs[i - 1U];
                uint32_t wantExit = pickExits[1U + i];
                predForExit[wantExit] = cBB;
                if (i + 1U == nRest - 1U) predForExit[pickExits[2U + i]] = cBB;

                LlvmInst cp;
                cp.opcode = 16; cp.typeId = i1TypeId; cp.valueId = cVal; cp.bbIdx = dispBB;
                for (uint32_t p : group0Preds) { cp.ops.push_back(synFalseValId); cp.ops.push_back(p); }
                for (uint32_t p : group1Preds) {
                    uint32_t oe = origExitOfPred[p];
                    cp.ops.push_back((oe == wantExit) ? synTrueValId : synFalseValId);
                    cp.ops.push_back(p);
                }
                (void)prevBB;
                newPhis.push_back(std::move(cp));
            }
            // Note: cBBs are single-pred blocks so they directly use the dispBB PHI value.
            exitChain = cBBs;
        }

        // Forward PHIs in each exit target whose incoming predecessors came from inside the loop
        std::unordered_set<uint32_t> exitSetAll(pickExits.begin(), pickExits.end());
        auto origPred = [&](uint32_t p) -> uint32_t {
            return origPredOfTramp.count(p) ? origPredOfTramp[p] : p;
        };
        for (auto &inst : targetFn->insts) {
            if (inst.opcode != 16 || inst.valueId == 0U || !exitSetAll.count(inst.bbIdx)) continue;
            uint32_t ex = inst.bbIdx;
            std::unordered_map<uint32_t, uint32_t> byPred;
            std::vector<uint32_t> keptOps;
            bool touched = false;
            for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                uint32_t pr = inst.ops[i + 1];
                byPred[pr] = inst.ops[i];
                if (pr < pickInLoop.size() && pickInLoop[pr]) {
                    touched = true;
                } else {
                    keptOps.push_back(inst.ops[i]);
                    keptOps.push_back(pr);
                }
            }
            if (!touched) continue;
            LlvmInst fwd;
            fwd.opcode  = 16;
            fwd.typeId  = inst.typeId;
            fwd.valueId = nextSynValId++;
            fwd.bbIdx   = dispBB;
            for (uint32_t p : group0Preds) {
                uint32_t op = origPred(p);
                fwd.ops.push_back((origExitOfPred[p] == ex && byPred.count(op)) ? byPred[op] : 0U);
                fwd.ops.push_back(p);
            }
            for (uint32_t p : group1Preds) {
                uint32_t op = origPred(p);
                fwd.ops.push_back((origExitOfPred[p] == ex && byPred.count(op)) ? byPred[op] : 0U);
                fwd.ops.push_back(p);
            }
            keptOps.push_back(fwd.valueId);
            keptOps.push_back(predForExit[ex]);
            inst.ops = std::move(keptOps);
            newPhis.push_back(std::move(fwd));
        }

        // Forward non-PHI values defined inside the loop that don't dominate all exit preds
        // and are used outside the loop.
        {
            std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> defInfo;
            for (const auto &inst : targetFn->insts) {
                if (inst.valueId != 0U) defInfo[inst.valueId] = {inst.bbIdx, inst.typeId};
            }
            std::unordered_map<uint32_t, uint32_t> fwdMap;
            auto maybeFwd = [&](uint32_t valId) -> uint32_t {
                if (valId == 0U) return 0U;
                auto itF = fwdMap.find(valId);
                if (itF != fwdMap.end()) return itF->second;
                auto itD = defInfo.find(valId);
                if (itD == defInfo.end()) return valId;
                uint32_t defBB = itD->second.first;
                uint32_t defTy = itD->second.second;
                if (defBB >= pickInLoop.size() || !pickInLoop[defBB] || defBB == pickH) return valId;
                bool domsAll = true;
                for (uint32_t p : group0Preds) if (!domFn(defBB, origPred(p))) { domsAll = false; break; }
                if (domsAll) {
                    for (uint32_t p : group1Preds) if (!domFn(defBB, origPred(p))) { domsAll = false; break; }
                }
                if (domsAll) return valId;
                LlvmInst fwd;
                fwd.opcode  = 16;
                fwd.typeId  = defTy;
                fwd.valueId = nextSynValId++;
                fwd.bbIdx   = dispBB;
                for (uint32_t p : group0Preds) {
                    fwd.ops.push_back(domFn(defBB, origPred(p)) ? valId : 0U);
                    fwd.ops.push_back(p);
                }
                for (uint32_t p : group1Preds) {
                    fwd.ops.push_back(domFn(defBB, origPred(p)) ? valId : 0U);
                    fwd.ops.push_back(p);
                }
                uint32_t newId = fwd.valueId;
                fwdMap[valId] = newId;
                newPhis.push_back(std::move(fwd));
                return newId;
            };
            for (auto &inst : targetFn->insts) {
                bool inL = (inst.bbIdx < pickInLoop.size() && pickInLoop[inst.bbIdx]);
                if (inst.opcode == 16) {
                    if (inL) continue;
                    for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                        uint32_t pr = inst.ops[i + 1];
                        if (pr >= pickInLoop.size() || !pickInLoop[pr]) {
                            inst.ops[i] = maybeFwd(inst.ops[i]);
                        }
                    }
                } else if (!inL) {
                    for (uint32_t &op : inst.ops) op = maybeFwd(op);
                }
            }
            for (uint32_t b = 0; b < numBB; ++b) {
                if (b < pickInLoop.size() && pickInLoop[b]) continue;
                if (bbTerm[b].kind == PlannedTerm::CondBr && bbTerm[b].condId != 0U) {
                    bbTerm[b].condId = maybeFwd(bbTerm[b].condId);
                }
            }
        }
        for (auto &np : newPhis) targetFn->insts.push_back(std::move(np));

        // Redirect all exit edges from pickInLoop to dispBB
        auto redir = [&](uint32_t p) {
            uint32_t oe = origExitOfPred[p];
            if (bbTerm[p].tBB == oe) bbTerm[p].tBB = dispBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].fBB == oe) bbTerm[p].fBB = dispBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].tBB == bbTerm[p].fBB) {
                bbTerm[p].kind = PlannedTerm::Br;
            }
        };
        for (uint32_t p : group0Preds) redir(p);
        for (uint32_t p : group1Preds) redir(p);
    }

    for (int gatePass = 0; gatePass < 64; ++gatePass) {
        std::vector<bool> reach(numBB, false);
        {
            std::vector<uint32_t> q = {0U};
            reach[0] = true;
            for (size_t h = 0; h < q.size(); ++h) {
                uint32_t u = q[h];
                auto push = [&](uint32_t v) { if (v < numBB && !reach[v]) { reach[v] = true; q.push_back(v); } };
                if (bbTerm[u].kind == PlannedTerm::Br) push(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { push(bbTerm[u].tBB); push(bbTerm[u].fBB); }
            }
        }
        std::vector<uint32_t> rpo;
        std::vector<uint32_t> rank(numBB, UINT32_MAX);
        {
            std::vector<uint8_t> vis(numBB, 0);
            std::vector<uint32_t> po;
            std::function<void(uint32_t)> dfs = [&](uint32_t u) {
                if (u >= numBB || vis[u]) return;
                vis[u] = 1;
                if (bbTerm[u].kind == PlannedTerm::Br) dfs(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { dfs(bbTerm[u].fBB); dfs(bbTerm[u].tBB); }
                po.push_back(u);
            };
            dfs(0U);
            rpo.assign(po.rbegin(), po.rend());
            for (size_t i = 0; i < rpo.size(); ++i) rank[rpo[i]] = static_cast<uint32_t>(i);
        }
        const size_t wc = (numBB + 64U) / 64U;
        std::vector<std::vector<uint32_t>> preds(numBB);
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind == PlannedTerm::Br && bbTerm[b].tBB < numBB && reach[bbTerm[b].tBB]) {
                preds[bbTerm[b].tBB].push_back(b);
            } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (bbTerm[b].tBB < numBB && reach[bbTerm[b].tBB]) preds[bbTerm[b].tBB].push_back(b);
                if (bbTerm[b].fBB < numBB && bbTerm[b].fBB != bbTerm[b].tBB && reach[bbTerm[b].fBB]) {
                    preds[bbTerm[b].fBB].push_back(b);
                }
            }
        }
        std::vector<std::vector<uint64_t>> dm(numBB, std::vector<uint64_t>(wc, ~0ULL));
        std::fill(dm[0].begin(), dm[0].end(), 0ULL);
        dm[0][0] = 1ULL;
        for (int iter = 0; iter < 16; ++iter) {
            bool ch = false;
            for (size_t ri = 1; ri < rpo.size(); ++ri) {
                uint32_t b = rpo[ri];
                std::vector<uint64_t> cur(wc, ~0ULL);
                bool anyP = false;
                for (uint32_t p : preds[b]) {
                    if (dm[p][p / 64U] == 0ULL && p != 0U) continue;
                    anyP = true;
                    for (size_t w = 0; w < wc; ++w) cur[w] &= dm[p][w];
                }
                if (!anyP) std::fill(cur.begin(), cur.end(), 0ULL);
                cur[b / 64U] |= (1ULL << (b % 64U));
                if (cur != dm[b]) { dm[b] = std::move(cur); ch = true; }
            }
            if (!ch) break;
        }
        auto domFn = [&](uint32_t a, uint32_t b) -> bool {
            return a < numBB && b < numBB && ((dm[b][a / 64U] >> (a % 64U)) & 1ULL) != 0ULL;
        };
        std::unordered_set<uint32_t> lHeaders;
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind == PlannedTerm::Br && domFn(bbTerm[b].tBB, b)) lHeaders.insert(bbTerm[b].tBB);
            else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (domFn(bbTerm[b].tBB, b)) lHeaders.insert(bbTerm[b].tBB);
                if (domFn(bbTerm[b].fBB, b)) lHeaders.insert(bbTerm[b].fBB);
            }
        }
        const uint32_t ve = numBB;
        std::vector<std::vector<uint32_t>> fSuccs(numBB);
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind == PlannedTerm::Br && rank[bbTerm[b].tBB] > rank[b]) fSuccs[b].push_back(bbTerm[b].tBB);
            else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (rank[bbTerm[b].tBB] > rank[b]) fSuccs[b].push_back(bbTerm[b].tBB);
                if (rank[bbTerm[b].fBB] > rank[b]) fSuccs[b].push_back(bbTerm[b].fBB);
            }
            if (fSuccs[b].empty()) fSuccs[b].push_back(ve);
        }
        std::vector<std::vector<uint64_t>> pd(numBB + 1U, std::vector<uint64_t>(wc, ~0ULL));
        std::fill(pd[ve].begin(), pd[ve].end(), 0ULL);
        pd[ve][ve / 64U] |= (1ULL << (ve % 64U));
        for (int ri = static_cast<int>(rpo.size()) - 1; ri >= 0; --ri) {
            uint32_t b = rpo[ri];
            std::vector<uint64_t> cur(wc, ~0ULL);
            for (uint32_t s : fSuccs[b]) {
                for (size_t w = 0; w < wc; ++w) cur[w] &= pd[s][w];
            }
            cur[b / 64U] |= (1ULL << (b % 64U));
            pd[b] = std::move(cur);
        }

        // Find earliest selection header b with a non-dominated block inside its construct
        uint32_t pickJ = UINT32_MAX, pickD = UINT32_MAX, pickM = UINT32_MAX;
        std::vector<uint32_t> toJPreds;
        std::vector<uint32_t> bypassPreds;
        for (uint32_t b : rpo) {
            if (bbTerm[b].kind != PlannedTerm::CondBr || lHeaders.count(b)) continue;
            uint32_t tBB = bbTerm[b].tBB, fBB = bbTerm[b].fBB;
            if (rank[tBB] <= rank[b] || rank[fBB] <= rank[b]) continue;
            uint32_t mBB = ve;
            for (size_t xi = rank[b] + 1U; xi < rpo.size(); ++xi) {
                uint32_t x = rpo[xi];
                if (((pd[tBB][x / 64U] >> (x % 64U)) & 1ULL) && ((pd[fBB][x / 64U] >> (x % 64U)) & 1ULL)) {
                    mBB = x;
                    break;
                }
            }
            if (mBB >= numBB) continue;
            // Collect all forward reachable non-dominated non-loop-header join candidates strictly before mBB
            std::vector<uint32_t> candJs;
            std::vector<bool> vis(numBB, false);
            std::vector<uint32_t> q;
            auto addQ = [&](uint32_t u) {
                if (u < numBB && u != mBB && rank[u] > rank[b] && rank[u] < rank[mBB] && !vis[u]) {
                    vis[u] = true; q.push_back(u);
                }
            };
            addQ(tBB); addQ(fBB);
            for (size_t h = 0; h < q.size(); ++h) {
                uint32_t u = q[h];
                if (!domFn(b, u) && !lHeaders.count(u) && preds[u].size() >= 2U) {
                    candJs.push_back(u);
                }
                if (bbTerm[u].kind == PlannedTerm::Br) addQ(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { addQ(bbTerm[u].tBB); addQ(bbTerm[u].fBB); }
            }
            std::sort(candJs.begin(), candJs.end(), [&](uint32_t a, uint32_t c) {
                return rank[a] < rank[c];
            });
            for (uint32_t candJ : candJs) {
                for (size_t xi = rank[candJ] + 1U; xi < rpo.size(); ++xi) {
                    uint32_t x = rpo[xi];
                    if (!((pd[candJ][x / 64U] >> (x % 64U)) & 1ULL)) continue;
                    uint32_t bestD = UINT32_MAX, bestDRank = 0;
                    for (uint32_t d : rpo) {
                        if (d != candJ && d != x && domFn(d, candJ) &&
                            ((pd[d][x / 64U] >> (x % 64U)) & 1ULL) && rank[d] >= bestDRank) {
                            bestDRank = rank[d];
                            bestD     = d;
                        }
                    }
                    if (bestD == UINT32_MAX) continue;

                    std::unordered_set<uint32_t> jRegionEarly;
                    {
                        std::vector<uint32_t> jq = {candJ};
                        jRegionEarly.insert(candJ);
                        for (size_t h = 0; h < jq.size(); ++h) {
                            uint32_t u = jq[h];
                            auto pushJ = [&](uint32_t nx) {
                                if (nx < numBB && nx != x && rank[nx] > rank[u] && rank[nx] < rank[x] && !jRegionEarly.count(nx)) {
                                    jRegionEarly.insert(nx);
                                    jq.push_back(nx);
                                }
                            };
                            if (bbTerm[u].kind == PlannedTerm::Br) pushJ(bbTerm[u].tBB);
                            else if (bbTerm[u].kind == PlannedTerm::CondBr) { pushJ(bbTerm[u].tBB); pushJ(bbTerm[u].fBB); }
                        }
                    }

                    std::vector<uint32_t> candToJ;
                    std::vector<uint32_t> candBypass;
                    for (uint32_t u : rpo) {
                        if (!domFn(bestD, u) || domFn(candJ, u) || jRegionEarly.count(u) || rank[u] >= rank[x]) continue;
                        bool uToJ = false, uToM = false;
                        if (bbTerm[u].kind == PlannedTerm::Br) {
                            if (bbTerm[u].tBB == candJ) uToJ = true;
                            else if (bbTerm[u].tBB == x) uToM = true;
                        } else if (bbTerm[u].kind == PlannedTerm::CondBr) {
                            if (bbTerm[u].tBB == candJ || bbTerm[u].fBB == candJ) uToJ = true;
                            if (bbTerm[u].tBB == x || bbTerm[u].fBB == x) uToM = true;
                        }
                        if (uToJ) candToJ.push_back(u);
                        if (uToM) candBypass.push_back(u);
                    }
                    if (candToJ.size() >= 2U && !candBypass.empty()) {
                        pickJ = candJ;
                        pickD = bestD;
                        pickM = x;
                        toJPreds = std::move(candToJ);
                        bypassPreds = std::move(candBypass);
                        break;
                    }
                }
                if (pickJ != UINT32_MAX) break;
            }
            if (pickJ != UINT32_MAX) break;
        }
        if (pickJ == UINT32_MAX) break;

        // Split any block u that has edges to BOTH J and M by introducing a tiny trampoline T for its M-arm
        std::unordered_map<uint32_t, uint32_t> bypassTrampForOrig; // newBB -> orig u
        for (size_t bi = 0; bi < bypassPreds.size(); ++bi) {
            uint32_t u = bypassPreds[bi];
            bool alsoToJ = false;
            for (uint32_t tj : toJPreds) { if (tj == u) { alsoToJ = true; break; } }
            if (alsoToJ && bbTerm[u].kind == PlannedTerm::CondBr) {
                uint32_t trampBB = numBB++;
                PlannedTerm pt;
                pt.kind = PlannedTerm::Br;
                pt.tBB  = pickM;
                bbTerm.push_back(pt);
                if (bbTerm[u].tBB == pickM) bbTerm[u].tBB = trampBB;
                if (bbTerm[u].fBB == pickM) bbTerm[u].fBB = trampBB;
                bypassTrampForOrig[trampBB] = u;
                bypassPreds[bi] = trampBB;
            }
        }

        const uint32_t gBB = numBB++;
        PlannedTerm gTerm;
        const uint32_t goVal = nextSynValId++;
        gTerm.kind   = PlannedTerm::CondBr;
        gTerm.tBB    = pickJ;
        gTerm.fBB    = pickM;
        gTerm.condId = goVal;
        bbTerm.push_back(gTerm);

        // Emit go_J PHI into G
        {
            LlvmInst gPhi;
            gPhi.opcode  = 16;
            gPhi.typeId  = i1TypeId;
            gPhi.valueId = goVal;
            gPhi.bbIdx   = gBB;
            for (uint32_t p : toJPreds) {
                gPhi.ops.push_back(synTrueValId);
                gPhi.ops.push_back(p);
            }
            for (uint32_t p : bypassPreds) {
                gPhi.ops.push_back(synFalseValId);
                gPhi.ops.push_back(p);
            }
            targetFn->insts.push_back(std::move(gPhi));
        }

        std::unordered_set<uint32_t> toJSet(toJPreds.begin(), toJPreds.end());
        std::unordered_set<uint32_t> bypassSet(bypassPreds.begin(), bypassPreds.end());
        std::vector<LlvmInst> newPhis;

        // Forward PHIs in J through G, and PHIs in M (from bypassPreds) through G
        for (auto &inst : targetFn->insts) {
            if (inst.opcode != 16 || inst.valueId == 0U) continue;
            if (inst.bbIdx == pickJ) {
                LlvmInst fwd;
                fwd.opcode  = 16;
                fwd.typeId  = inst.typeId;
                fwd.valueId = nextSynValId++;
                fwd.bbIdx   = gBB;
                std::vector<uint32_t> keptOps;
                std::unordered_map<uint32_t, uint32_t> byPred;
                for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                    byPred[inst.ops[i + 1]] = inst.ops[i];
                    if (!toJSet.count(inst.ops[i + 1])) {
                        keptOps.push_back(inst.ops[i]);
                        keptOps.push_back(inst.ops[i + 1]);
                    }
                }
                for (uint32_t p : toJPreds) {
                    fwd.ops.push_back(byPred.count(p) ? byPred[p] : 0U);
                    fwd.ops.push_back(p);
                }
                for (uint32_t p : bypassPreds) {
                    fwd.ops.push_back(0U);
                    fwd.ops.push_back(p);
                }
                keptOps.push_back(fwd.valueId);
                keptOps.push_back(gBB);
                inst.ops = std::move(keptOps);
                newPhis.push_back(std::move(fwd));
            } else if (inst.bbIdx == pickM) {
                std::unordered_map<uint32_t, uint32_t> byPred;
                std::vector<uint32_t> keptOps;
                bool touched = false;
                for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                    byPred[inst.ops[i + 1]] = inst.ops[i];
                }
                // Check if any bypass pred (or its original u before split) was in M's PHI
                for (uint32_t p : bypassPreds) {
                    uint32_t origU = bypassTrampForOrig.count(p) ? bypassTrampForOrig[p] : p;
                    if (byPred.count(origU)) touched = true;
                }
                if (touched) {
                    LlvmInst fwd;
                    fwd.opcode  = 16;
                    fwd.typeId  = inst.typeId;
                    fwd.valueId = nextSynValId++;
                    fwd.bbIdx   = gBB;
                    for (uint32_t p : bypassPreds) {
                        uint32_t origU = bypassTrampForOrig.count(p) ? bypassTrampForOrig[p] : p;
                        fwd.ops.push_back(byPred.count(origU) ? byPred[origU] : 0U);
                        fwd.ops.push_back(p);
                    }
                    for (uint32_t p : toJPreds) {
                        fwd.ops.push_back(0U);
                        fwd.ops.push_back(p);
                    }
                    std::unordered_set<uint32_t> dropOrig;
                    for (uint32_t p : bypassPreds) {
                        dropOrig.insert(bypassTrampForOrig.count(p) ? bypassTrampForOrig[p] : p);
                    }
                    for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                        if (!dropOrig.count(inst.ops[i + 1])) {
                            keptOps.push_back(inst.ops[i]);
                            keptOps.push_back(inst.ops[i + 1]);
                        }
                    }
                    keptOps.push_back(fwd.valueId);
                    keptOps.push_back(gBB);
                    inst.ops = std::move(keptOps);
                    newPhis.push_back(std::move(fwd));
                }
            }
        }
        // Forward non-PHI values defined inside pickD (not dominating bypassPreds) that are
        // used inside the J-region (reachable from pickJ before pickM), since routing
        // bypassPreds through G destroys their dominance over J.
        {
            std::unordered_set<uint32_t> jRegion;
            std::vector<uint32_t> jq = {pickJ};
            jRegion.insert(pickJ);
            for (size_t h = 0; h < jq.size(); ++h) {
                uint32_t u = jq[h];
                auto pushJ = [&](uint32_t nx) {
                    if (nx < numBB && nx != pickM && rank[nx] > rank[u] && rank[nx] < rank[pickM] && !jRegion.count(nx)) {
                        jRegion.insert(nx);
                        jq.push_back(nx);
                    }
                };
                if (bbTerm[u].kind == PlannedTerm::Br) pushJ(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { pushJ(bbTerm[u].tBB); pushJ(bbTerm[u].fBB); }
            }
            std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> defInfo; // valId -> {bb, typeId}
            for (const auto &inst : targetFn->insts) {
                if (inst.valueId != 0U) defInfo[inst.valueId] = {inst.bbIdx, inst.typeId};
            }
            std::unordered_map<uint32_t, uint32_t> fwdMap;
            auto maybeFwd = [&](uint32_t valId) -> uint32_t {
                if (valId == 0U) return 0U;
                auto itF = fwdMap.find(valId);
                if (itF != fwdMap.end()) return itF->second;
                auto itD = defInfo.find(valId);
                if (itD == defInfo.end()) return valId;
                uint32_t defBB = itD->second.first;
                uint32_t defTy = itD->second.second;
                if (defBB >= numBB || jRegion.count(defBB)) return valId;
                // Only forward if defBB loses dominance over G because of bypassPreds
                if (!domFn(pickD, defBB) || defBB == pickD) return valId;
                bool domsAllBypass = true;
                for (uint32_t p : bypassPreds) {
                    uint32_t origU = bypassTrampForOrig.count(p) ? bypassTrampForOrig[p] : p;
                    if (!domFn(defBB, origU)) { domsAllBypass = false; break; }
                }
                if (domsAllBypass) return valId;
                bool domsAnyToJ = false;
                for (uint32_t p : toJPreds) {
                    if (domFn(defBB, p)) { domsAnyToJ = true; break; }
                }
                if (!domsAnyToJ) return valId;
                LlvmInst fwd;
                fwd.opcode  = 16;
                fwd.typeId  = defTy;
                fwd.valueId = nextSynValId++;
                fwd.bbIdx   = gBB;
                for (uint32_t p : toJPreds) {
                    fwd.ops.push_back(domFn(defBB, p) ? valId : 0U);
                    fwd.ops.push_back(p);
                }
                for (uint32_t p : bypassPreds) {
                    fwd.ops.push_back(0U);
                    fwd.ops.push_back(p);
                }
                uint32_t newId = fwd.valueId;
                fwdMap[valId] = newId;
                newPhis.push_back(std::move(fwd));
                return newId;
            };
            for (auto &inst : targetFn->insts) {
                if (inst.opcode == 16) {
                    for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                        uint32_t pred = inst.ops[i + 1];
                        if (jRegion.count(pred) || (jRegion.count(inst.bbIdx) && pred == gBB)) {
                            inst.ops[i] = maybeFwd(inst.ops[i]);
                        }
                    }
                } else if (jRegion.count(inst.bbIdx)) {
                    for (uint32_t &op : inst.ops) {
                        op = maybeFwd(op);
                    }
                }
            }
            for (uint32_t u : jRegion) {
                if (bbTerm[u].kind == PlannedTerm::CondBr && bbTerm[u].condId != 0U) {
                    bbTerm[u].condId = maybeFwd(bbTerm[u].condId);
                }
            }
        }
        for (auto &np : newPhis) targetFn->insts.push_back(std::move(np));

        // Redirect edges from toJPreds -> G and bypassPreds -> G
        for (uint32_t p : toJPreds) {
            if (bbTerm[p].tBB == pickJ) bbTerm[p].tBB = gBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].fBB == pickJ) bbTerm[p].fBB = gBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].tBB == bbTerm[p].fBB) {
                bbTerm[p].kind = PlannedTerm::Br;
            }
        }
        for (uint32_t p : bypassPreds) {
            if (bbTerm[p].tBB == pickM) bbTerm[p].tBB = gBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].fBB == pickM) bbTerm[p].fBB = gBB;
            if (bbTerm[p].kind == PlannedTerm::CondBr && bbTerm[p].tBB == bbTerm[p].fBB) {
                bbTerm[p].kind = PlannedTerm::Br;
            }
        }
    }

    // Normalize pure/small void-return blocks AFTER gatePass so gatePass still sees shared
    // bypass return targets, while remaining early-return patterns like MIBox_Transpose and
    // traceEdges_lines get dominated per-arm Ret blocks.
    {
        std::vector<bool> bbHasNonRet(numBB, false);
        std::vector<bool> bbHasRetVal(numBB, false);
        std::unordered_set<uint32_t> phiPredBBs;
        for (const auto &inst : targetFn->insts) {
            if (inst.opcode == 16) {
                for (size_t i = 1; i < inst.ops.size(); i += 2) phiPredBBs.insert(inst.ops[i]);
            }
            if (inst.bbIdx >= numBB) continue;
            if (inst.opcode == 10) {
                if (!inst.ops.empty()) bbHasRetVal[inst.bbIdx] = true;
            } else if (inst.opcode == 34 && fnProtoNames.count(inst.extra)) {
                const std::string &cn = fnProtoNames[inst.extra];
                const bool isNoOpMeta =
                    cn.rfind("llvm.lifetime.", 0) == 0 ||
                    cn.rfind("llvm.dbg.", 0) == 0 ||
                    cn.rfind("llvm.invariant.", 0) == 0 ||
                    cn.rfind("llvm.assume", 0) == 0;
                if (!isNoOpMeta) bbHasNonRet[inst.bbIdx] = true;
            } else if (inst.opcode != 11) {
                bbHasNonRet[inst.bbIdx] = true;
            }
        }
        auto isPureVoidRet = [&](uint32_t b) -> bool {
            return b < numBB && bbTerm[b].kind == PlannedTerm::Ret &&
                   !bbHasNonRet[b] && !bbHasRetVal[b] && !phiPredBBs.count(b);
        };
        for (int pass = 0; pass < 4; ++pass) {
            bool ch = false;
            for (uint32_t b = 0; b < numBB; ++b) {
                if (bbTerm[b].kind == PlannedTerm::Br && !bbHasRetVal[b] &&
                    !phiPredBBs.count(b) && isPureVoidRet(bbTerm[b].tBB)) {
                    bbTerm[b].kind = PlannedTerm::Ret;
                    ch = true;
                }
            }
            if (!ch) break;
        }
        std::vector<uint32_t> retInstCount(numBB, 0U);
        std::vector<bool> bbHasPhi(numBB, false);
        std::unordered_map<uint32_t, uint32_t> valDefBB;
        for (const auto &inst : targetFn->insts) {
            if (inst.bbIdx < numBB) {
                if (inst.opcode == 16) bbHasPhi[inst.bbIdx] = true;
                else if (inst.opcode != 10 && inst.opcode != 11) retInstCount[inst.bbIdx]++;
            }
            if (inst.valueId != 0U) valDefBB[inst.valueId] = inst.bbIdx;
        }
        std::vector<bool> bbDefUsedOutside(numBB, false);
        for (const auto &inst : targetFn->insts) {
            for (uint32_t op : inst.ops) {
                auto it = valDefBB.find(op);
                if (it != valDefBB.end() && it->second < numBB && it->second != inst.bbIdx) {
                    bbDefUsedOutside[it->second] = true;
                }
            }
        }
        for (uint32_t b = 0; b < numBB; ++b) {
            if (bbTerm[b].kind == PlannedTerm::CondBr && bbTerm[b].condId != 0U) {
                auto it = valDefBB.find(bbTerm[b].condId);
                if (it != valDefBB.end() && it->second < numBB && it->second != b) {
                    bbDefUsedOutside[it->second] = true;
                }
            }
        }
        // Mark any block reachable directly from inside a natural loop so cloneRetBlock never
        // splits a single-exit loop's void-Ret merge block into two exits (fixes kNxNR* / median).
        std::vector<bool> targetIsLoopExit(numBB, false);
        {
            std::vector<uint32_t> rpoTmp;
            std::vector<uint8_t> visTmp(numBB, 0);
            std::function<void(uint32_t)> dfsTmp = [&](uint32_t u) {
                if (u >= numBB || visTmp[u]) return;
                visTmp[u] = 1;
                if (bbTerm[u].kind == PlannedTerm::Br) dfsTmp(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { dfsTmp(bbTerm[u].fBB); dfsTmp(bbTerm[u].tBB); }
                rpoTmp.push_back(u);
            };
            dfsTmp(0U);
            std::reverse(rpoTmp.begin(), rpoTmp.end());
            const size_t wcTmp = (numBB + 64U) / 64U;
            std::vector<std::vector<uint32_t>> predsTmp(numBB);
            for (uint32_t b : rpoTmp) {
                if (bbTerm[b].kind == PlannedTerm::Br && bbTerm[b].tBB < numBB) predsTmp[bbTerm[b].tBB].push_back(b);
                else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                    if (bbTerm[b].tBB < numBB) predsTmp[bbTerm[b].tBB].push_back(b);
                    if (bbTerm[b].fBB < numBB && bbTerm[b].fBB != bbTerm[b].tBB) predsTmp[bbTerm[b].fBB].push_back(b);
                }
            }
            std::vector<std::vector<uint64_t>> dmTmp(numBB, std::vector<uint64_t>(wcTmp, ~0ULL));
            std::fill(dmTmp[0].begin(), dmTmp[0].end(), 0ULL);
            dmTmp[0][0] = 1ULL;
            for (int it = 0; it < 16; ++it) {
                bool ch = false;
                for (size_t ri = 1; ri < rpoTmp.size(); ++ri) {
                    uint32_t b = rpoTmp[ri];
                    std::vector<uint64_t> cur(wcTmp, ~0ULL);
                    bool anyP = false;
                    for (uint32_t p : predsTmp[b]) {
                        if (dmTmp[p][p / 64U] == 0ULL && p != 0U) continue;
                        anyP = true;
                        for (size_t w = 0; w < wcTmp; ++w) cur[w] &= dmTmp[p][w];
                    }
                    if (!anyP) std::fill(cur.begin(), cur.end(), 0ULL);
                    cur[b / 64U] |= (1ULL << (b % 64U));
                    if (cur != dmTmp[b]) { dmTmp[b] = std::move(cur); ch = true; }
                }
                if (!ch) break;
            }
            auto domTmp = [&](uint32_t a, uint32_t b) {
                return a < numBB && b < numBB && ((dmTmp[b][a / 64U] >> (a % 64U)) & 1ULL) != 0ULL;
            };
            std::unordered_map<uint32_t, std::vector<uint32_t>> lTmp;
            for (uint32_t b : rpoTmp) {
                if (bbTerm[b].kind == PlannedTerm::Br && domTmp(bbTerm[b].tBB, b)) lTmp[bbTerm[b].tBB].push_back(b);
                else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                    if (domTmp(bbTerm[b].tBB, b)) lTmp[bbTerm[b].tBB].push_back(b);
                    if (domTmp(bbTerm[b].fBB, b)) lTmp[bbTerm[b].fBB].push_back(b);
                }
            }
            for (const auto &kv : lTmp) {
                uint32_t H = kv.first;
                std::vector<bool> inL(numBB, false);
                inL[H] = true;
                std::vector<uint32_t> q;
                for (uint32_t l : kv.second) if (!inL[l]) { inL[l] = true; q.push_back(l); }
                for (size_t h = 0; h < q.size(); ++h) {
                    for (uint32_t p : predsTmp[q[h]]) if (domTmp(H, p) && !inL[p]) { inL[p] = true; q.push_back(p); }
                }
                for (uint32_t n : rpoTmp) {
                    if (!inL[n]) continue;
                    if (bbTerm[n].kind == PlannedTerm::Br && bbTerm[n].tBB < numBB && !inL[bbTerm[n].tBB])
                        targetIsLoopExit[bbTerm[n].tBB] = true;
                    else if (bbTerm[n].kind == PlannedTerm::CondBr) {
                        if (bbTerm[n].tBB < numBB && !inL[bbTerm[n].tBB]) targetIsLoopExit[bbTerm[n].tBB] = true;
                        if (bbTerm[n].fBB < numBB && !inL[bbTerm[n].fBB]) targetIsLoopExit[bbTerm[n].fBB] = true;
                    }
                }
            }
        }
        auto isClonableVoidRet = [&](uint32_t b) -> bool {
            if (b >= numBB || bbTerm[b].kind != PlannedTerm::Ret || bbHasRetVal[b] ||
                bbHasPhi[b] || phiPredBBs.count(b) || bbDefUsedOutside[b] || targetIsLoopExit[b]) {
                return false;
            }
            return retInstCount[b] <= 8U;
        };
        auto cloneRetBlock = [&](uint32_t srcBB) -> uint32_t {
            uint32_t c = numBB++;
            PlannedTerm rt;
            rt.kind = PlannedTerm::Ret;
            bbTerm.push_back(rt);
            std::unordered_map<uint32_t, uint32_t> remap;
            std::vector<LlvmInst> copies;
            for (const auto &inst : targetFn->insts) {
                if (inst.bbIdx != srcBB || inst.opcode == 11) continue;
                LlvmInst ni = inst;
                ni.bbIdx = c;
                if (ni.valueId != 0U) {
                    uint32_t nv = nextSynValId++;
                    remap[ni.valueId] = nv;
                    ni.valueId = nv;
                }
                for (uint32_t &op : ni.ops) {
                    auto it = remap.find(op);
                    if (it != remap.end()) op = it->second;
                }
                copies.push_back(std::move(ni));
            }
            for (auto &ci : copies) targetFn->insts.push_back(std::move(ci));
            return c;
        };
        std::vector<uint32_t> pureRetInCount(numBB, 0U);
        for (uint32_t b = 0; b < numBB; ++b) {
            if (bbTerm[b].kind == PlannedTerm::Br && bbTerm[b].tBB < numBB) {
                pureRetInCount[bbTerm[b].tBB]++;
            } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (bbTerm[b].tBB < numBB) pureRetInCount[bbTerm[b].tBB]++;
                if (bbTerm[b].fBB < numBB) pureRetInCount[bbTerm[b].fBB]++;
            }
        }
        const uint32_t origN = numBB;
        for (uint32_t b = 0; b < origN; ++b) {
            if (bbTerm[b].kind != PlannedTerm::CondBr) continue;
            if (isClonableVoidRet(bbTerm[b].tBB) && pureRetInCount[bbTerm[b].tBB] > 1U) {
                uint32_t orig = bbTerm[b].tBB;
                pureRetInCount[orig]--;
                bbTerm[b].tBB = cloneRetBlock(orig);
            }
            if (isClonableVoidRet(bbTerm[b].fBB) && pureRetInCount[bbTerm[b].fBB] > 1U) {
                uint32_t orig = bbTerm[b].fBB;
                pureRetInCount[orig]--;
                bbTerm[b].fBB = cloneRetBlock(orig);
            }
        }
    }

    for (const auto &inst : targetFn->insts) {
        if (inst.opcode == 16 && inst.valueId != 0U) { // PHI
            uint32_t pty = llvmTypeToSpv(inst.typeId);
            if (pty == voidTy) pty = uintTy;
            valToSpv[inst.valueId]     = spv.allocId();
            valToSpvType[inst.valueId] = pty;
        }
    }

    // Compute reachability/RPO/dominators/loop headers; if any loop header branches
    // conditionally to two blocks strictly inside its loop (cannot emit both OpLoopMerge
    // and OpSelectionMerge on one block in SPIR-V), split the conditional branch into a
    // dedicated empty header-body block and recompute CFG analyses once.
    std::vector<bool> bbReachable;
    std::vector<uint32_t> rpoOrder;
    std::vector<uint32_t> rpoRank;
    size_t wordCount = 0;
    std::vector<std::vector<uint32_t>> reachPreds;
    std::vector<std::vector<uint64_t>> dom;
    std::unordered_map<uint32_t, std::vector<uint32_t>> loopLatches;

    for (int cfgRound = 0; cfgRound < 2; ++cfgRound) {
        bbReachable.assign(numBB, false);
        {
            std::vector<uint32_t> q = {0U};
            bbReachable[0] = true;
            for (size_t h = 0; h < q.size(); ++h) {
                uint32_t u = q[h];
                auto push = [&](uint32_t v) {
                    if (v < numBB && !bbReachable[v]) { bbReachable[v] = true; q.push_back(v); }
                };
                if (bbTerm[u].kind == PlannedTerm::Br) push(bbTerm[u].tBB);
                else if (bbTerm[u].kind == PlannedTerm::CondBr) { push(bbTerm[u].tBB); push(bbTerm[u].fBB); }
            }
        }

        // Compute Reverse Post-Order (RPO) from entry block 0 (guarantees dominators precede dominated blocks)
        rpoOrder.clear();
        rpoRank.assign(numBB, UINT32_MAX);
        {
            std::vector<uint8_t> vis(numBB, 0);
            std::vector<uint32_t> po;
            std::function<void(uint32_t)> dfs = [&](uint32_t u) {
                if (u >= numBB || vis[u]) return;
                vis[u] = 1;
                if (bbTerm[u].kind == PlannedTerm::Br) {
                    dfs(bbTerm[u].tBB);
                } else if (bbTerm[u].kind == PlannedTerm::CondBr) {
                    dfs(bbTerm[u].fBB);
                    dfs(bbTerm[u].tBB);
                }
                po.push_back(u);
            };
            dfs(0U);
            rpoOrder.assign(po.rbegin(), po.rend());
            for (size_t i = 0; i < rpoOrder.size(); ++i) {
                rpoRank[rpoOrder[i]] = static_cast<uint32_t>(i);
            }
        }

        // Build reachable predecessors and compute true dominators on RPO
        wordCount = (numBB + 64U) / 64U;
        reachPreds.assign(numBB, {});
        for (uint32_t b : rpoOrder) {
            if (bbTerm[b].kind == PlannedTerm::Br && bbTerm[b].tBB < numBB && bbReachable[bbTerm[b].tBB]) {
                reachPreds[bbTerm[b].tBB].push_back(b);
            } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                if (bbTerm[b].tBB < numBB && bbReachable[bbTerm[b].tBB]) reachPreds[bbTerm[b].tBB].push_back(b);
                if (bbTerm[b].fBB < numBB && bbTerm[b].fBB != bbTerm[b].tBB && bbReachable[bbTerm[b].fBB]) {
                    reachPreds[bbTerm[b].fBB].push_back(b);
                }
            }
        }
        dom.assign(numBB, std::vector<uint64_t>(wordCount, ~0ULL));
        std::fill(dom[0].begin(), dom[0].end(), 0ULL);
        dom[0][0] = 1ULL;
        for (int iter = 0; iter < 16; ++iter) {
            bool changed = false;
            for (size_t ri = 1; ri < rpoOrder.size(); ++ri) {
                uint32_t b = rpoOrder[ri];
                std::vector<uint64_t> cur(wordCount, ~0ULL);
                bool anyPred = false;
                for (uint32_t p : reachPreds[b]) {
                    if (dom[p][p / 64U] == 0ULL && p != 0U) continue;
                    anyPred = true;
                    for (size_t w = 0; w < wordCount; ++w) cur[w] &= dom[p][w];
                }
                if (!anyPred) std::fill(cur.begin(), cur.end(), 0ULL);
                cur[b / 64U] |= (1ULL << (b % 64U));
                if (cur != dom[b]) { dom[b] = std::move(cur); changed = true; }
            }
            if (!changed) break;
        }
        auto domCheck = [&](uint32_t a, uint32_t b) -> bool {
            return a < numBB && b < numBB && ((dom[b][a / 64U] >> (a % 64U)) & 1ULL) != 0ULL;
        };

        // Detect true natural loop headers (backedge L -> H where H dominates L)
        loopLatches.clear();
        for (uint32_t b : rpoOrder) {
            auto checkBack = [&](uint32_t dst) {
                if (domCheck(dst, b)) loopLatches[dst].push_back(b);
            };
            if (bbTerm[b].kind == PlannedTerm::Br) checkBack(bbTerm[b].tBB);
            else if (bbTerm[b].kind == PlannedTerm::CondBr) { checkBack(bbTerm[b].tBB); checkBack(bbTerm[b].fBB); }
        }

        if (cfgRound > 0) break;
        bool splitAny = false;
        const uint32_t origNumBB = numBB;
        for (uint32_t b : rpoOrder) {
            if (b >= origNumBB || !loopLatches.count(b) || bbTerm[b].kind != PlannedTerm::CondBr) continue;
            uint32_t tBB = bbTerm[b].tBB;
            uint32_t fBB = bbTerm[b].fBB;
            if (tBB == fBB || tBB == b || fBB == b || tBB >= origNumBB || fBB >= origNumBB) continue;

            std::vector<bool> inLoop(origNumBB, false);
            inLoop[b] = true;
            std::vector<uint32_t> lq;
            for (uint32_t l : loopLatches[b]) {
                if (l < origNumBB && !inLoop[l]) { inLoop[l] = true; lq.push_back(l); }
            }
            for (size_t h = 0; h < lq.size(); ++h) {
                uint32_t u = lq[h];
                for (uint32_t p : reachPreds[u]) {
                    if (p < origNumBB && domCheck(b, p) && !inLoop[p]) { inLoop[p] = true; lq.push_back(p); }
                }
            }
            if (!inLoop[tBB] || !inLoop[fBB]) continue;

            uint32_t splitBB = numBB++;
            PlannedTerm splitTerm = bbTerm[b];
            splitTerm.hasLoopMerge = false;
            splitTerm.hasSelMerge  = false;
            bbTerm.push_back(splitTerm);
            bbTerm[b].kind   = PlannedTerm::Br;
            bbTerm[b].tBB    = splitBB;
            bbTerm[b].fBB    = 0U;
            bbTerm[b].condId = 0U;

            for (auto &inst : targetFn->insts) {
                if (inst.opcode != 16 || (inst.bbIdx != tBB && inst.bbIdx != fBB)) continue;
                for (size_t i = 0; i + 1 < inst.ops.size(); i += 2) {
                    if (inst.ops[i + 1] == b) inst.ops[i + 1] = splitBB;
                }
            }
            splitAny = true;
        }
        if (!splitAny) break;
    }

    std::vector<uint32_t> bbLabels(numBB);
    for (uint32_t b = 0; b < numBB; ++b) bbLabels[b] = spv.allocId();

    auto dominates = [&](uint32_t a, uint32_t b) -> bool {
        return a < numBB && b < numBB && ((dom[b][a / 64U] >> (a % 64U)) & 1ULL) != 0ULL;
    };

    // Forward DAG adjacency & post-dominators in RPO (ignoring backedges; virtual EXIT = numBB)
    const uint32_t virtExit = numBB;
    std::vector<std::vector<uint32_t>> fwdSuccs(numBB);
    for (uint32_t b : rpoOrder) {
        if (bbTerm[b].kind == PlannedTerm::Br) {
            if (rpoRank[bbTerm[b].tBB] > rpoRank[b]) fwdSuccs[b].push_back(bbTerm[b].tBB);
        } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
            if (rpoRank[bbTerm[b].tBB] > rpoRank[b]) fwdSuccs[b].push_back(bbTerm[b].tBB);
            if (rpoRank[bbTerm[b].fBB] > rpoRank[b]) fwdSuccs[b].push_back(bbTerm[b].fBB);
        }
        if (fwdSuccs[b].empty()) fwdSuccs[b].push_back(virtExit);
    }
    std::vector<std::vector<uint64_t>> pdom(numBB + 1U, std::vector<uint64_t>(wordCount, ~0ULL));
    std::fill(pdom[virtExit].begin(), pdom[virtExit].end(), 0ULL);
    pdom[virtExit][virtExit / 64U] |= (1ULL << (virtExit % 64U));
    for (int ri = static_cast<int>(rpoOrder.size()) - 1; ri >= 0; --ri) {
        uint32_t b = rpoOrder[ri];
        std::vector<uint64_t> cur(wordCount, ~0ULL);
        for (uint32_t s : fwdSuccs[b]) {
            for (size_t w = 0; w < wordCount; ++w) cur[w] &= pdom[s][w];
        }
        cur[b / 64U] |= (1ULL << (b % 64U));
        pdom[b] = std::move(cur);
    }

    for (uint32_t b = 0; b < numBB; ++b) {
        bbTerm[b].tLabel = bbLabels[bbTerm[b].tBB < numBB ? bbTerm[b].tBB : 0U];
        bbTerm[b].fLabel = bbLabels[bbTerm[b].fBB < numBB ? bbTerm[b].fBB : 0U];
    }

    struct TrampBlock {
        uint32_t label {0};
        uint32_t targetBB {0};
        uint32_t targetLabel {0};
        std::vector<std::pair<uint32_t, uint32_t>> preds; // {srcLabel, srcOrigBB}
    };
    std::vector<TrampBlock> trampBlocks;
    std::vector<bool> mergeUsed(numBB, false);
    std::unordered_map<uint32_t, uint32_t> labelOrigBB;
    for (uint32_t b = 0; b < numBB; ++b) labelOrigBB[bbLabels[b]] = b;
    std::vector<uint32_t> unreachMergeLabels;
    auto newUnreachMerge = [&]() -> uint32_t {
        uint32_t lbl = spv.allocId();
        unreachMergeLabels.push_back(lbl);
        return lbl;
    };

    // Track loop membership (innermost enclosing loop header and its merge/exit bounds) for each block
    std::vector<int32_t> enclosingLoopH(numBB, -1);
    std::unordered_map<uint32_t, uint32_t> loopMergeBB;

    // Assign OpLoopMerge on loop headers, and OpSelectionMerge + chained edge redirection on selections (in RPO outer->inner)
    for (uint32_t b : rpoOrder) {
        if (loopLatches.count(b)) {
            uint32_t maxLatch = b;
            uint32_t maxLatchRank = rpoRank[b];
            for (uint32_t l : loopLatches[b]) {
                if (rpoRank[l] >= maxLatchRank) { maxLatchRank = rpoRank[l]; maxLatch = l; }
            }
            // Collect loop body blocks strictly dominated by b that can reach a latch of b
            std::vector<bool> inLoop(numBB, false);
            inLoop[b] = true;
            std::vector<uint32_t> lq;
            for (uint32_t l : loopLatches[b]) {
                if (!inLoop[l]) { inLoop[l] = true; lq.push_back(l); }
            }
            for (size_t h = 0; h < lq.size(); ++h) {
                uint32_t u = lq[h];
                for (uint32_t p : reachPreds[u]) {
                    if (dominates(b, p) && !inLoop[p]) { inLoop[p] = true; lq.push_back(p); }
                }
            }
            uint32_t exitBB = virtExit;
            uint32_t exitRank = UINT32_MAX;
            for (uint32_t n : rpoOrder) {
                if (!inLoop[n]) continue;
                enclosingLoopH[n] = static_cast<int32_t>(b);
                auto testOut = [&](uint32_t d) {
                    if (d < numBB && !inLoop[d] && rpoRank[d] < exitRank) {
                        exitRank = rpoRank[d];
                        exitBB   = d;
                    }
                };
                if (bbTerm[n].kind == PlannedTerm::Br) testOut(bbTerm[n].tBB);
                else if (bbTerm[n].kind == PlannedTerm::CondBr) { testOut(bbTerm[n].tBB); testOut(bbTerm[n].fBB); }
            }
            // If >1 latch backedge exists, coalesce backedges into maxLatch? No, pick contLabel = maxLatch
            uint32_t mLab = 0;
            if (exitBB < numBB) {
                loopMergeBB[b] = exitBB;
                if (!mergeUsed[exitBB]) {
                    mergeUsed[exitBB] = true;
                    mLab = bbLabels[exitBB];
                } else {
                    uint32_t curOuterTarget = bbLabels[exitBB];
                    for (uint32_t n : rpoOrder) {
                        if (!inLoop[n]) continue;
                        auto chk = [&](uint32_t lab) {
                            if (lab != bbLabels[exitBB] && labelOrigBB.count(lab) && labelOrigBB[lab] == exitBB) {
                                curOuterTarget = lab;
                            }
                        };
                        if (bbTerm[n].kind == PlannedTerm::Br) chk(bbTerm[n].tLabel);
                        else if (bbTerm[n].kind == PlannedTerm::CondBr) { chk(bbTerm[n].tLabel); chk(bbTerm[n].fLabel); }
                    }
                    mLab = spv.allocId();
                    labelOrigBB[mLab] = exitBB;
                    trampBlocks.push_back({mLab, exitBB, curOuterTarget, {}});
                    for (uint32_t n : rpoOrder) {
                        if (!inLoop[n]) continue;
                        if (bbTerm[n].kind == PlannedTerm::Br && bbTerm[n].tLabel == curOuterTarget) bbTerm[n].tLabel = mLab;
                        else if (bbTerm[n].kind == PlannedTerm::CondBr) {
                            if (bbTerm[n].tLabel == curOuterTarget) bbTerm[n].tLabel = mLab;
                            if (bbTerm[n].fLabel == curOuterTarget) bbTerm[n].fLabel = mLab;
                        }
                    }
                }
            } else {
                mLab = newUnreachMerge();
            }
            // Mark maxLatch used as a continue target so inner loops/selections never use maxLatch directly as their merge block
            if (maxLatch != b) mergeUsed[maxLatch] = true;
            bbTerm[b].hasLoopMerge = true;
            bbTerm[b].mergeLabel   = mLab;
            bbTerm[b].contLabel    = bbLabels[maxLatch];
            continue;
        }
        if (bbTerm[b].kind != PlannedTerm::CondBr) continue;
        uint32_t tBB = bbTerm[b].tBB;
        uint32_t fBB = bbTerm[b].fBB;
        if (rpoRank[tBB] <= rpoRank[b] || rpoRank[fBB] <= rpoRank[b]) {
            continue;
        }
        int32_t encH = enclosingLoopH[b];
        uint32_t maxAllowedRank = (encH >= 0 && loopMergeBB.count(static_cast<uint32_t>(encH)))
                                      ? rpoRank[loopMergeBB[static_cast<uint32_t>(encH)]]
                                      : static_cast<uint32_t>(rpoOrder.size());
        // If inside a loop and exactly one branch exits/continues loop while the other stays in loop, merge at the staying branch.
        // Also handle the split-loop-header guard pattern `H_body -> A | B; A -> loopExit | B` where B is the natural merge.
        if (encH >= 0) {
            uint32_t hIdx = static_cast<uint32_t>(encH);
            uint32_t lExit = loopMergeBB.count(hIdx) ? loopMergeBB[hIdx] : virtExit;
            bool tOut = (rpoRank[tBB] >= maxAllowedRank || tBB == hIdx || enclosingLoopH[tBB] != encH);
            bool fOut = (rpoRank[fBB] >= maxAllowedRank || fBB == hIdx || enclosingLoopH[fBB] != encH);
            auto isBreakToJoin = [&](uint32_t a, uint32_t join) -> bool {
                if (bbTerm[a].kind != PlannedTerm::CondBr) return false;
                uint32_t s1 = bbTerm[a].tBB, s2 = bbTerm[a].fBB;
                bool s1Exit = (s1 == lExit || s1 == hIdx || rpoRank[s1] >= maxAllowedRank);
                bool s2Exit = (s2 == lExit || s2 == hIdx || rpoRank[s2] >= maxAllowedRank);
                return (s1Exit && s2 == join) || (s2Exit && s1 == join);
            };
            auto useStayOrTramp = [&](uint32_t stayBB, bool isTrueStay) {
                if (!mergeUsed[stayBB]) {
                    mergeUsed[stayBB]     = true;
                    bbTerm[b].hasSelMerge = true;
                    bbTerm[b].mergeLabel  = bbLabels[stayBB];
                    return;
                }
                uint32_t curOuter = isTrueStay ? bbTerm[b].tLabel : bbTerm[b].fLabel;
                uint32_t tramp    = spv.allocId();
                labelOrigBB[tramp] = stayBB;
                trampBlocks.push_back({tramp, stayBB, curOuter, {}});
                if (isTrueStay) bbTerm[b].tLabel = tramp;
                else            bbTerm[b].fLabel = tramp;
                bbTerm[b].hasSelMerge = true;
                bbTerm[b].mergeLabel  = tramp;
            };
            if (isBreakToJoin(tBB, fBB) && !mergeUsed[fBB] && dominates(b, fBB)) {
                mergeUsed[fBB] = true; bbTerm[b].hasSelMerge = true; bbTerm[b].mergeLabel = bbLabels[fBB]; continue;
            }
            if (isBreakToJoin(fBB, tBB) && !mergeUsed[tBB] && dominates(b, tBB)) {
                mergeUsed[tBB] = true; bbTerm[b].hasSelMerge = true; bbTerm[b].mergeLabel = bbLabels[tBB]; continue;
            }
            if (tOut && !fOut && !isBreakToJoin(fBB, tBB)) {
                useStayOrTramp(fBB, false); continue;
            }
            if (fOut && !tOut && !isBreakToJoin(tBB, fBB)) {
                useStayOrTramp(tBB, true); continue;
            }
        }
        // Also handle Kill early-exit selections outside loops: in SPIR-V, OpKill is a valid
        // structured exit from inside any selection construct, so when one branch exits via
        // OpKill (and cannot reach the other), the surviving branch is the natural merge
        // (fixes RenderBox alpha_effect/filter_color/resolve_sample/custom_effect/uber).
        if (encH < 0) {
            auto isKillBlock = [&](uint32_t x) -> bool {
                return x < numBB && bbTerm[x].kind == PlannedTerm::Kill;
            };
            auto useStayOrTrampTop = [&](uint32_t stayBB, bool isTrueStay) {
                if (!mergeUsed[stayBB] && !loopLatches.count(stayBB) && dominates(b, stayBB)) {
                    mergeUsed[stayBB]     = true;
                    bbTerm[b].hasSelMerge = true;
                    bbTerm[b].mergeLabel  = bbLabels[stayBB];
                    return;
                }
                // Even when b does not dominate stayBB (e.g. parent already branches to stayBB),
                // routing b's arm through a fresh trampoline gives b a dominated merge block.
                uint32_t curOuter = isTrueStay ? bbTerm[b].tLabel : bbTerm[b].fLabel;
                uint32_t tramp    = spv.allocId();
                labelOrigBB[tramp] = stayBB;
                trampBlocks.push_back({tramp, stayBB, curOuter, {}});
                if (isTrueStay) bbTerm[b].tLabel = tramp;
                else            bbTerm[b].fLabel = tramp;
                bbTerm[b].hasSelMerge = true;
                bbTerm[b].mergeLabel  = tramp;
            };
            auto isKillGuardToJoin = [&](uint32_t a, uint32_t join) -> bool {
                if (a >= numBB || bbTerm[a].kind != PlannedTerm::CondBr) return false;
                uint32_t s1 = bbTerm[a].tBB, s2 = bbTerm[a].fBB;
                return (isKillBlock(s1) && s2 == join) || (isKillBlock(s2) && s1 == join);
            };
            if ((isKillBlock(tBB) || isKillGuardToJoin(tBB, fBB)) && !isKillBlock(fBB)) {
                useStayOrTrampTop(fBB, false); continue;
            }
            if ((isKillBlock(fBB) || isKillGuardToJoin(fBB, tBB)) && !isKillBlock(tBB)) {
                useStayOrTrampTop(tBB, true); continue;
            }
        }
        // Pick smallest rpoRank x > b (within enclosing loop if any) that post-dominates both tBB and fBB
        uint32_t mBB = virtExit;
        for (size_t xi = rpoRank[b] + 1U; xi < rpoOrder.size() && xi < maxAllowedRank; ++xi) {
            uint32_t x = rpoOrder[xi];
            if (((pdom[tBB][x / 64U] >> (x % 64U)) & 1ULL) &&
                ((pdom[fBB][x / 64U] >> (x % 64U)) & 1ULL)) {
                mBB = x;
                break;
            }
        }
        if (mBB < numBB) {
            if (!mergeUsed[mBB] && dominates(b, mBB)) {
                mergeUsed[mBB]        = true;
                bbTerm[b].hasSelMerge = true;
                bbTerm[b].mergeLabel  = bbLabels[mBB];
            } else {
                // Find the current target label for exits reaching mBB from inside b's selection region
                uint32_t mRank = rpoRank[mBB];
                std::vector<bool> inReg(numBB, false);
                std::vector<uint32_t> q;
                if (tBB != mBB && rpoRank[tBB] < mRank) { inReg[tBB] = true; q.push_back(tBB); }
                if (fBB != mBB && rpoRank[fBB] < mRank && !inReg[fBB]) { inReg[fBB] = true; q.push_back(fBB); }
                for (size_t h = 0; h < q.size(); ++h) {
                    uint32_t u = q[h];
                    auto adv = [&](uint32_t v) {
                        if (v < numBB && rpoRank[v] > rpoRank[u] && rpoRank[v] < mRank && !inReg[v]) {
                            inReg[v] = true; q.push_back(v);
                        }
                    };
                    if (bbTerm[u].kind == PlannedTerm::Br) adv(bbTerm[u].tBB);
                    else if (bbTerm[u].kind == PlannedTerm::CondBr) { adv(bbTerm[u].tBB); adv(bbTerm[u].fBB); }
                }
                inReg[b] = true;
                uint32_t curOuterTarget = bbLabels[mBB];
                for (size_t ui = rpoRank[b]; ui < mRank && ui < rpoOrder.size(); ++ui) {
                    uint32_t u = rpoOrder[ui];
                    if (!inReg[u]) continue;
                    auto chk = [&](uint32_t lab) {
                        if (lab != bbLabels[mBB] && labelOrigBB.count(lab) && labelOrigBB[lab] == mBB) {
                            curOuterTarget = lab;
                        }
                    };
                    if (bbTerm[u].kind == PlannedTerm::Br) chk(bbTerm[u].tLabel);
                    else if (bbTerm[u].kind == PlannedTerm::CondBr) { chk(bbTerm[u].tLabel); chk(bbTerm[u].fLabel); }
                }
                uint32_t tramp = spv.allocId();
                labelOrigBB[tramp] = mBB;
                trampBlocks.push_back({tramp, mBB, curOuterTarget, {}});
                for (size_t ui = rpoRank[b]; ui < mRank && ui < rpoOrder.size(); ++ui) {
                    uint32_t u = rpoOrder[ui];
                    if (!inReg[u]) continue;
                    if (bbTerm[u].kind == PlannedTerm::Br && bbTerm[u].tLabel == curOuterTarget) {
                        bbTerm[u].tLabel = tramp;
                    } else if (bbTerm[u].kind == PlannedTerm::CondBr) {
                        if (bbTerm[u].tLabel == curOuterTarget) bbTerm[u].tLabel = tramp;
                        if (bbTerm[u].fLabel == curOuterTarget) bbTerm[u].fLabel = tramp;
                        if (bbTerm[u].tLabel == bbTerm[u].fLabel) {
                            bbTerm[u].kind        = PlannedTerm::Br;
                            bbTerm[u].hasSelMerge = false;
                        }
                    }
                    if (bbTerm[u].hasSelMerge && bbTerm[u].mergeLabel == curOuterTarget) {
                        bbTerm[u].mergeLabel = tramp;
                    }
                }
                bbTerm[b].hasSelMerge = true;
                bbTerm[b].mergeLabel  = tramp;
            }
        } else {
            bbTerm[b].hasSelMerge = true;
            bbTerm[b].mergeLabel  = newUnreachMerge();
        }
    }

    // For any remaining conditional branch lacking merge (e.g. non-dominating backedge), collapse cleanly
    for (uint32_t b : rpoOrder) {
        if (bbTerm[b].kind == PlannedTerm::CondBr && !bbTerm[b].hasSelMerge && !bbTerm[b].hasLoopMerge) {
            if (rpoRank[bbTerm[b].tBB] <= rpoRank[b] || rpoRank[bbTerm[b].fBB] <= rpoRank[b]) {
                uint32_t outerLoopH = UINT32_MAX;
                for (const auto &kv : loopLatches) {
                    if (dominates(kv.first, b)) { outerLoopH = kv.first; break; }
                }
                if (outerLoopH == UINT32_MAX) {
                    uint32_t fwdT = (rpoRank[bbTerm[b].tBB] > rpoRank[b]) ? bbTerm[b].tBB : bbTerm[b].fBB;
                    bbTerm[b].kind   = PlannedTerm::Br;
                    bbTerm[b].tBB    = fwdT;
                    bbTerm[b].tLabel = bbLabels[fwdT];
                }
            }
        }
    }

    // Build exact SPIR-V predecessor table & trampoline OpPhi forwarding IDs
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> spvPredsByLabel;
    for (uint32_t b : rpoOrder) {
        if (bbTerm[b].kind == PlannedTerm::Br) {
            spvPredsByLabel[bbTerm[b].tLabel].push_back({bbLabels[b], b});
        } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
            spvPredsByLabel[bbTerm[b].tLabel].push_back({bbLabels[b], b});
            if (bbTerm[b].fLabel != bbTerm[b].tLabel) {
                spvPredsByLabel[bbTerm[b].fLabel].push_back({bbLabels[b], b});
            }
        }
    }
    // Index PHIs per block so trampolines can forward distinct incoming values via OpPhi
    std::unordered_map<uint64_t, uint32_t> trampPhiOutId; // ((uint64_t)trampLabel << 32) | origPhiValId -> trampPhiSpvId
    std::unordered_map<uint32_t, const LlvmInst *> phiInstByValId;
    for (const auto &inst : targetFn->insts) {
        if (inst.opcode == 16 && inst.valueId != 0U) phiInstByValId[inst.valueId] = &inst;
    }
    std::unordered_map<uint32_t, uint32_t> trampIdxByLabel;
    for (size_t ti = 0; ti < trampBlocks.size(); ++ti) trampIdxByLabel[trampBlocks[ti].label] = static_cast<uint32_t>(ti);
    // Assign preds in reverse (inner-to-outer trampoline chain) -> outer already reads inner; forward pass works when tramp created outer->inner
    // Populate trampoline preds in reverse creation order (inner trampolines first feed outer trampolines!)
    for (int ti = static_cast<int>(trampBlocks.size()) - 1; ti >= 0; --ti) {
        auto &tb = trampBlocks[ti];
        tb.preds = spvPredsByLabel[tb.label];
        if (tb.preds.empty()) continue;
        uint32_t reprBB = tb.preds[0].second;
        spvPredsByLabel[tb.targetLabel].push_back({tb.label, reprBB});
        uint32_t finalTgtBB = tb.targetBB;
        for (const auto &inst : targetFn->insts) {
            if (inst.bbIdx == finalTgtBB && inst.opcode == 16 && inst.valueId != 0U) {
                trampPhiOutId[(static_cast<uint64_t>(tb.label) << 32) | inst.valueId] = spv.allocId();
            }
        }
    }

    // Emit Function Header + All Blocks (BBs + Trampolines + UnreachMerges) in Final Post-Trampoline RPO Order
    spv.emit(spv::OpFunction, {voidTy, mainId, spv::FunctionControlMaskNone, fnTy}, spv.functions);

    std::vector<std::vector<const LlvmInst *>> instsByBB(numBB);
    for (const auto &inst : targetFn->insts) {
        if (inst.bbIdx < numBB) instsByBB[inst.bbIdx].push_back(&inst);
    }

    std::unordered_map<uint32_t, uint32_t> labelToBBIdx;
    for (uint32_t b = 0; b < numBB; ++b) labelToBBIdx[bbLabels[b]] = b;
    std::unordered_map<uint32_t, const TrampBlock *> labelToTramp;
    for (const auto &tb : trampBlocks) labelToTramp[tb.label] = &tb;
    std::vector<uint32_t> finalEmitLabels;
    {
        std::unordered_set<uint32_t> vis;
        std::vector<uint32_t> po;
        std::function<void(uint32_t)> dfsFinal = [&](uint32_t lab) {
            if (!lab || vis.count(lab)) return;
            vis.insert(lab);
            if (labelToBBIdx.count(lab)) {
                uint32_t b = labelToBBIdx[lab];
                if (bbTerm[b].kind == PlannedTerm::Br) {
                    dfsFinal(bbTerm[b].tLabel);
                } else if (bbTerm[b].kind == PlannedTerm::CondBr) {
                    dfsFinal(bbTerm[b].fLabel);
                    dfsFinal(bbTerm[b].tLabel);
                }
                if ((bbTerm[b].hasSelMerge || bbTerm[b].hasLoopMerge) && bbTerm[b].mergeLabel) {
                    // Only traverse unreach merge lazily if not already visited
                }
            } else if (labelToTramp.count(lab)) {
                dfsFinal(labelToTramp[lab]->targetLabel);
            }
            po.push_back(lab);
        };
        dfsFinal(bbLabels[0]);
        finalEmitLabels.assign(po.rbegin(), po.rend());
        // Filter spvPredsByLabel and trampBlocks[].preds to ONLY edges from blocks actually reachable/emitted from entry
        for (auto &kv : spvPredsByLabel) {
            std::vector<std::pair<uint32_t, uint32_t>> kept;
            for (const auto &pr : kv.second) {
                if (vis.count(pr.first)) kept.push_back(pr);
            }
            kv.second = std::move(kept);
        }
        for (auto &tb : trampBlocks) {
            std::vector<std::pair<uint32_t, uint32_t>> kept;
            for (const auto &pr : tb.preds) {
                if (vis.count(pr.first)) kept.push_back(pr);
            }
            tb.preds = std::move(kept);
        }
        // Append unreachMergeLabels that weren't directly targeted by branches
        for (uint32_t ul : unreachMergeLabels) {
            if (!vis.count(ul)) finalEmitLabels.push_back(ul);
        }
    }

    auto getValOrZero = [&](uint32_t id, uint32_t expectedSpvTy) -> uint32_t {
        auto it = valToSpv.find(id);
        if (it != valToSpv.end() && it->second != 0U) return it->second;
        return getNullConst(expectedSpvTy);
    };
    auto coerceVal = [&](uint32_t id, uint32_t expectedTy) -> uint32_t {
        if (expectedTy == voidTy) return 0U;
        auto it = valToSpv.find(id);
        if (it == valToSpv.end() || it->second == 0U) return getNullConst(expectedTy);
        uint32_t actTy = valToSpvType.count(id) ? valToSpvType[id] : expectedTy;
        if (actTy == expectedTy) return it->second;
        uint32_t eSc = 0, eCnt = 1, aSc = 0, aCnt = 1;
        getElemTypeAndCount(expectedTy, eSc, eCnt);
        getElemTypeAndCount(actTy, aSc, aCnt);
        if (eCnt > 1 && aCnt == 1 && actTy == eSc) {
            uint32_t splat = spv.allocId();
            std::vector<uint32_t> cw = {expectedTy, splat};
            for (uint32_t k = 0; k < eCnt; ++k) cw.push_back(it->second);
            spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
            return splat;
        }
        uint32_t bwE = spvBitWidth(expectedTy), bwA = spvBitWidth(actTy);
        if (bwE != 0U && bwE == bwA && !isBoolSpvType(expectedTy) && !isBoolSpvType(actTy)) {
            uint32_t bc = spv.allocId();
            spv.emit(spv::OpBitcast, {expectedTy, bc, it->second}, spv.functions);
            return bc;
        }
        return getNullConst(expectedTy);
    };

    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> compositePairMap; // {vec4, status} for texture sample
    std::unordered_map<uint32_t, uint32_t> ptrToFuncVar;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> localGepField; // gepVal -> {baseAllocaPtr, fieldIdx}
    struct AllocaArrayInfo {
        uint32_t varId {0};
        uint32_t elemSpvTy {0};
        uint32_t ptrElemSpvTy {0};
        uint32_t numElems {0};
    };
    struct AllocaArrayElem {
        uint32_t varId {0};
        uint32_t elemSpvTy {0};
        uint32_t ptrElemSpvTy {0};
        uint32_t idxSpvId {0};
    };
    std::unordered_map<uint32_t, AllocaArrayInfo> allocaArrInfo;
    std::unordered_map<uint32_t, AllocaArrayElem> allocaArrElem;
    std::unordered_map<uint32_t, uint32_t> ptrFuncElemCache; // elemSpvTy -> OpTypePointer Function elemSpvTy
    auto getFuncElemPtrTy = [&](uint32_t elemTy) -> uint32_t {
        auto it = ptrFuncElemCache.find(elemTy);
        if (it != ptrFuncElemCache.end()) return it->second;
        uint32_t pt = spv.allocId();
        spv.emit(spv::OpTypePointer, {pt, spv::StorageClassFunction, elemTy}, spv.typesConstsVars);
        ptrFuncElemCache[elemTy] = pt;
        return pt;
    };
    std::unordered_map<uint32_t, uint32_t> allocaTexVar;   // baseAllocaPtr -> sampled imgVar
    std::unordered_map<uint32_t, uint32_t> allocaSmpVar;   // baseAllocaPtr -> samplerVar
    std::unordered_map<uint32_t, uint32_t> allocaCoordVal; // baseAllocaPtr -> v2f32 SPIR-V id

    struct PendingPhiPatch {
        size_t   wordIdx;
        uint32_t llvmValId;
        uint32_t spvTy;
    };
    std::vector<PendingPhiPatch> pendingPhiPatches;

    std::unordered_set<uint32_t> unreachSet(unreachMergeLabels.begin(), unreachMergeLabels.end());
    for (uint32_t emitLabel : finalEmitLabels) {
        if (unreachSet.count(emitLabel)) {
            spv.emit(spv::OpLabel, {emitLabel}, spv.functions);
            spv.emit(spv::OpUnreachable, {}, spv.functions);
            continue;
        }
        if (labelToTramp.count(emitLabel)) {
            const TrampBlock &tb = *labelToTramp[emitLabel];
            spv.emit(spv::OpLabel, {tb.label}, spv.functions);
            std::vector<std::vector<uint32_t>> deferredPhis;
            for (const LlvmInst *pInst : instsByBB[tb.targetBB]) {
                if (pInst->opcode != 16 || pInst->valueId == 0U) continue;
                uint64_t tKey = (static_cast<uint64_t>(tb.label) << 32) | pInst->valueId;
                if (!trampPhiOutId.count(tKey)) continue;
                uint32_t pty = valToSpvType[pInst->valueId];
                std::unordered_map<uint32_t, uint32_t> phiInByOrigBB;
                for (size_t i = 0; i + 1 < pInst->ops.size(); i += 2) {
                    phiInByOrigBB[pInst->ops[i + 1]] = pInst->ops[i];
                }
                std::vector<uint32_t> pw = {pty, trampPhiOutId[tKey]};
                for (const auto &pr : tb.preds) {
                    uint32_t srcLab = pr.first;
                    uint32_t origBB = pr.second;
                    uint64_t subKey = (static_cast<uint64_t>(srcLab) << 32) | pInst->valueId;
                    uint32_t v = 0U;
                    if (trampPhiOutId.count(subKey)) {
                        v = trampPhiOutId[subKey];
                    } else if (phiInByOrigBB.count(origBB)) {
                        uint32_t vid = phiInByOrigBB[origBB];
                        v = (valToSpv.count(vid) && valToSpvType.count(vid) && valToSpvType[vid] == pty)
                                ? valToSpv[vid]
                                : getNullConst(pty);
                    } else {
                        v = getNullConst(pty);
                    }
                    pw.push_back(v);
                    pw.push_back(srcLab);
                }
                deferredPhis.push_back(std::move(pw));
            }
            for (const auto &pw : deferredPhis) spv.emit(spv::OpPhi, pw, spv.functions);
            spv.emit(spv::OpBranch, {tb.targetLabel}, spv.functions);
            continue;
        }
        uint32_t bb = labelToBBIdx[emitLabel];
        spv.emit(spv::OpLabel, {bbLabels[bb]}, spv.functions);

        if (bb == 0) {
            // Emit ALLOCA as non-pointer scalar placeholder in valToSpv so pointer IDs never enter arithmetic/PHI ops
            for (const auto &inst : targetFn->insts) {
                if (inst.opcode == 19 && inst.valueId != 0U) {
                    const LlvmType *at = (inst.typeId < mod.types.size()) ? &mod.types[inst.typeId] : nullptr;
                    if (at && at->kind == LlvmTypeKind::Array && at->numElems > 0U && at->numElems <= 64U) {
                        uint32_t eSpv = llvmTypeToSpv(at->elemType);
                        if (eSpv == voidTy) eSpv = uintTy;
                        uint32_t lenId = spv.allocId();
                        uint32_t arrTy = spv.allocId();
                        uint32_t pArrTy = spv.allocId();
                        uint32_t vId   = spv.allocId();
                        spv.emit(spv::OpConstant, {uintTy, lenId, at->numElems}, spv.typesConstsVars);
                        spv.emit(spv::OpTypeArray, {arrTy, eSpv, lenId}, spv.typesConstsVars);
                        spv.emit(spv::OpTypePointer, {pArrTy, spv::StorageClassFunction, arrTy}, spv.typesConstsVars);
                        spv.emit(spv::OpVariable, {pArrTy, vId, spv::StorageClassFunction}, spv.functions);
                        uint32_t pEleTy = getFuncElemPtrTy(eSpv);
                        valToSpv[inst.valueId]        = c0Id;
                        valToSpvType[inst.valueId]    = uintTy;
                        ptrMap[inst.valueId]          = {vId, c0Id, inst.typeId, true};
                        ptrToFuncVar[inst.valueId]    = vId;
                        ptrToFuncElemTy[inst.valueId] = eSpv;
                        allocaArrInfo[inst.valueId]   = {vId, eSpv, pEleTy, at->numElems};
                        continue;
                    }
                    uint32_t elemSpv = llvmTypeToSpv(inst.typeId);
                    if (elemSpv == voidTy) elemSpv = uintTy;
                    uint32_t pTy = getFuncElemPtrTy(elemSpv);
                    uint32_t vId = spv.allocId();
                    spv.emit(spv::OpVariable, {pTy, vId, spv::StorageClassFunction}, spv.functions);
                    valToSpv[inst.valueId]       = c0Id;
                    valToSpvType[inst.valueId]   = uintTy;
                    ptrMap[inst.valueId]         = {vId, c0Id, inst.typeId, true};
                    ptrToFuncVar[inst.valueId]   = vId;
                    ptrToFuncElemTy[inst.valueId]= elemSpv;
                }
            }

            // Load Stage Inputs and BuiltIns
            for (const auto &kv : pendingBuiltinArgLoads) {
                uint32_t valId = kv.first;
                uint32_t varId = (kv.second == AirParamKind::ThreadPosInGroup) ? getLocalInvocationVar()
                               : (kv.second == AirParamKind::GroupPosInGrid)  ? getWorkgroupIdVar()
                                                                              : getGlobalInvocationVar();
                uint32_t v3Val = spv.allocId();
                spv.emit(spv::OpLoad, {v3u32Ty, v3Val, varId}, spv.functions);
                uint32_t wantTy = valToSpvType.count(valId) ? valToSpvType[valId] : uintTy;
                if (wantTy == v3u32Ty) {
                    valToSpv[valId] = v3Val;
                } else if (wantTy == v2u32Ty) {
                    uint32_t sh = spv.allocId();
                    spv.emit(spv::OpVectorShuffle, {v2u32Ty, sh, v3Val, v3Val, 0U, 1U}, spv.functions);
                    valToSpv[valId] = sh;
                } else {
                    uint32_t x = spv.allocId();
                    spv.emit(spv::OpCompositeExtract, {uintTy, x, v3Val, 0U}, spv.functions);
                    valToSpv[valId]     = x;
                    valToSpvType[valId] = uintTy;
                }
            }
            // Store exact CPU-evaluated AIR function constants and _GLOBAL__sub_I_* results
            // into module-global Private OpVariables.
            for (const auto &kv : fcGlobalValues) {
                uint32_t gvId = kv.first;
                uint32_t w    = kv.second;
                auto itPtr = ptrMap.find(gvId);
                if (itPtr != ptrMap.end() && itPtr->second.isLocalVar) {
                    uint32_t cId = c0Id;
                    if (w == 1U) cId = c1Id;
                    else if (w != 0U) {
                        cId = spv.allocId();
                        spv.emit(spv::OpConstant, {uintTy, cId, w}, spv.typesConstsVars);
                    }
                    spv.emit(spv::OpStore, {itPtr->second.baseVar, cId}, spv.functions);
                }
            }

            for (const auto &tup : pendingInputVarLoads) {
                uint32_t valId = std::get<0>(tup);
                uint32_t varId = std::get<1>(tup);
                uint32_t inTy  = std::get<2>(tup);
                uint32_t ld    = spv.allocId();
                spv.emit(spv::OpLoad, {inTy, ld, varId}, spv.functions);
                valToSpv[valId]     = ld;
                valToSpvType[valId] = inTy;
            }
        }

        // First emit PHIs matching exact SPIR-V predecessors of this block
        const auto &actualPreds = spvPredsByLabel[bbLabels[bb]];
        if (!bbReachable[bb]) {
            spv.emit(spv::OpUnreachable, {}, spv.functions);
            continue;
        }
        for (const LlvmInst *pInst : instsByBB[bb]) {
            if (pInst->opcode != 16 || pInst->valueId == 0U) continue;
            uint32_t pty = valToSpvType[pInst->valueId];
            if (actualPreds.empty()) {
                valToSpv[pInst->valueId] = getNullConst(pty);
                continue;
            }
            std::unordered_map<uint32_t, uint32_t> phiInByOrigBB;
            for (size_t i = 0; i + 1 < pInst->ops.size(); i += 2) {
                phiInByOrigBB[pInst->ops[i + 1]] = pInst->ops[i];
            }
            std::vector<uint32_t> pw = {pty, valToSpv[pInst->valueId]};
            std::vector<PendingPhiPatch> localPatches;
            for (const auto &pr : actualPreds) {
                uint32_t srcLab = pr.first;
                uint32_t origBB = pr.second;
                uint64_t tKey   = (static_cast<uint64_t>(srcLab) << 32) | pInst->valueId;
                uint32_t v      = 0U;
                if (trampPhiOutId.count(tKey)) {
                    v = trampPhiOutId[tKey];
                } else {
                    auto itIn = phiInByOrigBB.find(origBB);
                    if (itIn != phiInByOrigBB.end()) {
                        auto itSpv = valToSpv.find(itIn->second);
                        uint32_t aTy = valToSpvType.count(itIn->second) ? valToSpvType[itIn->second] : pty;
                        if (itSpv != valToSpv.end() && itSpv->second != 0U && aTy == pty) {
                            v = itSpv->second;
                        } else if (itSpv == valToSpv.end() && itIn->second != 0U) {
                            // Likely a loop back-edge value not emitted yet; patch after all blocks emit.
                            localPatches.push_back({pw.size(), itIn->second, pty});
                            v = 0U;
                        } else {
                            v = getNullConst(pty);
                        }
                    } else {
                        v = getNullConst(pty);
                    }
                }
                pw.push_back(v);
                pw.push_back(srcLab);
            }
            size_t phiWordsStart = spv.functions.size() + 1U;
            spv.emit(spv::OpPhi, pw, spv.functions);
            for (const auto &lp : localPatches) {
                pendingPhiPatches.push_back({phiWordsStart + lp.wordIdx, lp.llvmValId, lp.spvTy});
            }
        }

        auto emitBranchTerm = [&](const PlannedTerm &t) {
            if (t.kind == PlannedTerm::CondBr) {
                uint32_t cond = (valToSpvType.count(t.condId) && valToSpvType[t.condId] == boolTy)
                                    ? getValOrZero(t.condId, boolTy)
                                    : getNullConst(boolTy);
                if (t.hasLoopMerge) {
                    spv.emit(spv::OpLoopMerge, {t.mergeLabel, t.contLabel, spv::LoopControlMaskNone}, spv.functions);
                } else if (t.hasSelMerge) {
                    spv.emit(spv::OpSelectionMerge, {t.mergeLabel, spv::SelectionControlMaskNone}, spv.functions);
                }
                spv.emit(spv::OpBranchConditional, {cond, t.tLabel, t.fLabel}, spv.functions);
            } else if (t.kind == PlannedTerm::Br) {
                if (t.hasLoopMerge) {
                    spv.emit(spv::OpLoopMerge, {t.mergeLabel, t.contLabel, spv::LoopControlMaskNone}, spv.functions);
                }
                spv.emit(spv::OpBranch, {t.tLabel}, spv.functions);
            } else {
                spv.emit(spv::OpReturn, {}, spv.functions);
            }
        };
        bool terminated = false;
        for (const LlvmInst *pInst : instsByBB[bb]) {
            const LlvmInst &inst = *pInst;
            if (terminated) break;

            if (inst.opcode == 16 || inst.opcode == 19) continue; // handled above

            if (inst.opcode == 2 && inst.ops.size() >= 2) { // BINOP
                uint32_t resTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : uintTy;
                if (resTy != uintTy && resTy != f32Ty && resTy != v2f32Ty && resTy != v3f32Ty && resTy != v4f32Ty &&
                    resTy != v2u32Ty && resTy != v3u32Ty && resTy != v4u32Ty) {
                    resTy = uintTy;
                }
                uint32_t lhs   = coerceVal(inst.ops[0], resTy);
                uint32_t rhs   = coerceVal(inst.ops[1], resTy);
                spv::Op spvOp  = spv::OpNop;
                if (isFloatSpvType(resTy)) {
                    switch (inst.subOp) {
                    case 0: spvOp = spv::OpFAdd; break;
                    case 1: spvOp = spv::OpFSub; break;
                    case 2: spvOp = spv::OpFMul; break;
                    case 3:
                    case 4: spvOp = spv::OpFDiv; break;
                    case 5:
                    case 6: spvOp = spv::OpFRem; break;
                    default: break;
                    }
                } else {
                    switch (inst.subOp) {
                    case 0:  spvOp = spv::OpIAdd; break;
                    case 1:  spvOp = spv::OpISub; break;
                    case 2:  spvOp = spv::OpIMul; break;
                    case 3:  spvOp = spv::OpUDiv; break;
                    case 4:  spvOp = spv::OpSDiv; break;
                    case 5:  spvOp = spv::OpUMod; break;
                    case 6:  spvOp = spv::OpSRem; break;
                    case 7:  spvOp = spv::OpShiftLeftLogical; break;
                    case 8:  spvOp = spv::OpShiftRightLogical; break;
                    case 9:  spvOp = spv::OpShiftRightArithmetic; break;
                    case 10: spvOp = spv::OpBitwiseAnd; break;
                    case 11: spvOp = spv::OpBitwiseOr; break;
                    case 12: spvOp = spv::OpBitwiseXor; break;
                    default: break;
                    }
                }
                if (spvOp != spv::OpNop) {
                    uint32_t res = spv.allocId();
                    spv.emit(spvOp, {resTy, res, lhs, rhs}, spv.functions);
                    valToSpv[inst.valueId]     = res;
                    valToSpvType[inst.valueId] = resTy;
                }
            } else if (inst.opcode == 56 && !inst.ops.empty()) { // UNOP FNeg
                uint32_t resTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : f32Ty;
                uint32_t src   = getValOrZero(inst.ops[0], resTy);
                uint32_t res   = spv.allocId();
                spv.emit(spv::OpFNegate, {resTy, res, src}, spv.functions);
                valToSpv[inst.valueId]     = res;
                valToSpvType[inst.valueId] = resTy;
            } else if (inst.opcode == 3 && !inst.ops.empty()) { // CAST
                uint32_t dstTy = llvmTypeToSpv(inst.typeId);
                if (dstTy == voidTy) dstTy = uintTy;
                // Pointer bitcasts preserve pointer metadata cleanly without emitting logical-pointer OpBitcast
                if (inst.subOp == 11 && ptrMap.count(inst.ops[0])) {
                    ptrMap[inst.valueId]       = ptrMap[inst.ops[0]];
                    if (ptrToFuncElemTy.count(inst.ops[0])) ptrToFuncElemTy[inst.valueId] = ptrToFuncElemTy[inst.ops[0]];
                    if (allocaArrInfo.count(inst.ops[0])) allocaArrInfo[inst.valueId] = allocaArrInfo[inst.ops[0]];
                    if (allocaArrElem.count(inst.ops[0])) allocaArrElem[inst.valueId] = allocaArrElem[inst.ops[0]];
                    valToSpv[inst.valueId]     = c0Id;
                    valToSpvType[inst.valueId] = uintTy;
                } else {
                    uint32_t srcTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : uintTy;
                    uint32_t src   = getValOrZero(inst.ops[0], srcTy);
                    auto isIntOrVecInt = [&](uint32_t t) {
                        return t == uintTy || t == v2u32Ty || t == v3u32Ty || t == v4u32Ty;
                    };
                    if (srcTy == dstTy) {
                        valToSpv[inst.valueId]     = src;
                        valToSpvType[inst.valueId] = dstTy;
                    } else if (inst.subOp == 0 || inst.subOp == 1 || inst.subOp == 2) { // TRUNC / ZEXT / SEXT
                        if (isBoolSpvType(srcTy) && !isBoolSpvType(dstTy)) {
                            uint32_t dSc = uintTy, dCnt = 1;
                            getElemTypeAndCount(dstTy, dSc, dCnt);
                            if (dSc == uintTy && dCnt == 1 && srcTy == boolTy) {
                                uint32_t sel = spv.allocId();
                                uint32_t one = (inst.subOp == 2) ? [&]() {
                                    uint32_t id = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, id, 0xFFFFFFFFU}, spv.typesConstsVars);
                                    return id;
                                }() : c1Id;
                                spv.emit(spv::OpSelect, {uintTy, sel, src, one, c0Id}, spv.functions);
                                valToSpv[inst.valueId]     = sel;
                                valToSpvType[inst.valueId] = uintTy;
                            } else {
                                valToSpv[inst.valueId]     = getNullConst(dstTy);
                                valToSpvType[inst.valueId] = dstTy;
                            }
                        } else if (!isBoolSpvType(srcTy) && isBoolSpvType(dstTy) && srcTy == uintTy && dstTy == boolTy) {
                            uint32_t cmp = spv.allocId();
                            spv.emit(spv::OpINotEqual, {boolTy, cmp, src, c0Id}, spv.functions);
                            valToSpv[inst.valueId]     = cmp;
                            valToSpvType[inst.valueId] = boolTy;
                        } else if (inst.subOp == 2 && isIntOrVecInt(srcTy) && isIntOrVecInt(dstTy) &&
                                   valLlvmIntBits.count(inst.ops[0]) &&
                                   valLlvmIntBits[inst.ops[0]] > 1U &&
                                   valLlvmIntBits[inst.ops[0]] < 32U) {
                            uint32_t sBits = valLlvmIntBits[inst.ops[0]];
                            uint32_t cntC  = spv.allocId();
                            uint32_t res   = spv.allocId();
                            spv.emit(spv::OpConstant, {uintTy, cntC, sBits}, spv.typesConstsVars);
                            spv.emit(spv::OpBitFieldSExtract, {dstTy, res, coerceVal(inst.ops[0], dstTy), c0Id, cntC}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = dstTy;
                        } else {
                            valToSpv[inst.valueId]     = coerceVal(inst.ops[0], dstTy);
                            valToSpvType[inst.valueId] = dstTy;
                        }
                    } else if ((inst.subOp == 3 || inst.subOp == 4) && isFloatSpvType(srcTy) && isIntOrVecInt(dstTy)) { // FPToUI / FPToSI
                        uint32_t sSc = 0, sCnt = 1, dSc = 0, dCnt = 1;
                        getElemTypeAndCount(srcTy, sSc, sCnt);
                        getElemTypeAndCount(dstTy, dSc, dCnt);
                        if (sCnt == dCnt) {
                            uint32_t res = spv.allocId();
                            spv.emit(inst.subOp == 3 ? spv::OpConvertFToU : spv::OpConvertFToS, {dstTy, res, src}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = dstTy;
                        } else {
                            valToSpv[inst.valueId]     = getNullConst(dstTy);
                            valToSpvType[inst.valueId] = dstTy;
                        }
                    } else if ((inst.subOp == 5 || inst.subOp == 6) && isIntOrVecInt(srcTy) && isFloatSpvType(dstTy)) { // UIToFP / SIToFP
                        uint32_t sSc = 0, sCnt = 1, dSc = 0, dCnt = 1;
                        getElemTypeAndCount(srcTy, sSc, sCnt);
                        getElemTypeAndCount(dstTy, dSc, dCnt);
                        if (sCnt == dCnt) {
                            uint32_t res = spv.allocId();
                            spv.emit(inst.subOp == 5 ? spv::OpConvertUToF : spv::OpConvertSToF, {dstTy, res, src}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = dstTy;
                        } else {
                            valToSpv[inst.valueId]     = getNullConst(dstTy);
                            valToSpvType[inst.valueId] = dstTy;
                        }
                    } else if ((inst.subOp == 7 || inst.subOp == 8) && isFloatSpvType(srcTy) && isFloatSpvType(dstTy)) { // FPTrunc / FPExt
                        valToSpv[inst.valueId]     = coerceVal(inst.ops[0], dstTy);
                        valToSpvType[inst.valueId] = dstTy;
                    } else if (inst.subOp == 11) { // BITCAST
                        uint32_t bwS = spvBitWidth(srcTy), bwD = spvBitWidth(dstTy);
                        if (bwS != 0U && bwS == bwD && !isBoolSpvType(srcTy) && !isBoolSpvType(dstTy)) {
                            uint32_t res = spv.allocId();
                            spv.emit(spv::OpBitcast, {dstTy, res, src}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = dstTy;
                        } else if (srcTy == v2u32Ty && dstTy == v4f32Ty) { // <2 x i32> -> <4 x half> (lowered as v4f32)
                            uint32_t u0  = spv.allocId();
                            uint32_t u1  = spv.allocId();
                            uint32_t h01 = spv.allocId();
                            uint32_t h23 = spv.allocId();
                            uint32_t res = spv.allocId();
                            spv.emit(spv::OpCompositeExtract, {uintTy, u0, src, 0U}, spv.functions);
                            spv.emit(spv::OpCompositeExtract, {uintTy, u1, src, 1U}, spv.functions);
                            spv.emit(spv::OpExtInst, {v2f32Ty, h01, glslExt, static_cast<uint32_t>(GLSLstd450UnpackHalf2x16), u0}, spv.functions);
                            spv.emit(spv::OpExtInst, {v2f32Ty, h23, glslExt, static_cast<uint32_t>(GLSLstd450UnpackHalf2x16), u1}, spv.functions);
                            spv.emit(spv::OpVectorShuffle, {v4f32Ty, res, h01, h23, 0U, 1U, 2U, 3U}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = v4f32Ty;
                        } else if (srcTy == v4f32Ty && dstTy == v2u32Ty) { // <4 x half> (lowered as v4f32) -> <2 x i32>
                            uint32_t h01 = spv.allocId();
                            uint32_t h23 = spv.allocId();
                            uint32_t u0  = spv.allocId();
                            uint32_t u1  = spv.allocId();
                            uint32_t res = spv.allocId();
                            spv.emit(spv::OpVectorShuffle, {v2f32Ty, h01, src, src, 0U, 1U}, spv.functions);
                            spv.emit(spv::OpVectorShuffle, {v2f32Ty, h23, src, src, 2U, 3U}, spv.functions);
                            spv.emit(spv::OpExtInst, {uintTy, u0, glslExt, static_cast<uint32_t>(GLSLstd450PackHalf2x16), h01}, spv.functions);
                            spv.emit(spv::OpExtInst, {uintTy, u1, glslExt, static_cast<uint32_t>(GLSLstd450PackHalf2x16), h23}, spv.functions);
                            spv.emit(spv::OpCompositeConstruct, {v2u32Ty, res, u0, u1}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = v2u32Ty;
                        } else if (srcTy == uintTy && dstTy == v2f32Ty) { // i32 -> <2 x half>
                            uint32_t res = spv.allocId();
                            spv.emit(spv::OpExtInst, {v2f32Ty, res, glslExt, static_cast<uint32_t>(GLSLstd450UnpackHalf2x16), src}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = v2f32Ty;
                        } else if (srcTy == v2f32Ty && dstTy == uintTy) { // <2 x half> -> i32
                            uint32_t res = spv.allocId();
                            spv.emit(spv::OpExtInst, {uintTy, res, glslExt, static_cast<uint32_t>(GLSLstd450PackHalf2x16), src}, spv.functions);
                            valToSpv[inst.valueId]     = res;
                            valToSpvType[inst.valueId] = uintTy;
                        } else {
                            valToSpv[inst.valueId]     = getNullConst(dstTy);
                            valToSpvType[inst.valueId] = dstTy;
                        }
                    } else {
                        valToSpv[inst.valueId]     = getNullConst(dstTy);
                        valToSpvType[inst.valueId] = dstTy;
                    }
                }
            } else if (inst.opcode == 28 && inst.ops.size() >= 2) { // CMP2
                uint32_t opTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : uintTy;
                uint32_t lhs  = getValOrZero(inst.ops[0], opTy);
                uint32_t rhs  = coerceVal(inst.ops[1], opTy);
                uint32_t sc = 0, cnt = 1;
                getElemTypeAndCount(opTy, sc, cnt);
                uint32_t bResTy = (cnt > 1) ? getVecType(boolTy, cnt) : boolTy;
                spv::Op cmpOp = spv::OpNop;
                if (isFloatSpvType(opTy)) {
                    switch (inst.subOp) {
                    case 1:  cmpOp = spv::OpFOrdEqual; break;
                    case 2:  cmpOp = spv::OpFOrdGreaterThan; break;
                    case 3:  cmpOp = spv::OpFOrdGreaterThanEqual; break;
                    case 4:  cmpOp = spv::OpFOrdLessThan; break;
                    case 5:  cmpOp = spv::OpFOrdLessThanEqual; break;
                    case 6:  cmpOp = spv::OpFOrdNotEqual; break;
                    case 7:  cmpOp = spv::OpOrdered; break;
                    case 8:  cmpOp = spv::OpUnordered; break;
                    case 9:  cmpOp = spv::OpFUnordEqual; break;
                    case 10: cmpOp = spv::OpFUnordGreaterThan; break;
                    case 11: cmpOp = spv::OpFUnordGreaterThanEqual; break;
                    case 12: cmpOp = spv::OpFUnordLessThan; break;
                    case 13: cmpOp = spv::OpFUnordLessThanEqual; break;
                    case 14: cmpOp = spv::OpFUnordNotEqual; break;
                    default: cmpOp = spv::OpFOrdEqual; break;
                    }
                } else if (isBoolSpvType(opTy)) {
                    if (inst.subOp == 32 || inst.subOp == 33) {
                        cmpOp = (inst.subOp == 32) ? spv::OpLogicalEqual : spv::OpLogicalNotEqual;
                    } else {
                        uint32_t uTy = (cnt > 1) ? getVecType(uintTy, cnt) : uintTy;
                        uint32_t ones = c1Id, zeros = c0Id;
                        if (cnt > 1) {
                            std::vector<uint32_t> w1 = {uTy, spv.allocId()}, w0 = {uTy, spv.allocId()};
                            for (uint32_t k = 0; k < cnt; ++k) { w1.push_back(c1Id); w0.push_back(c0Id); }
                            spv.emit(spv::OpCompositeConstruct, w1, spv.functions);
                            spv.emit(spv::OpCompositeConstruct, w0, spv.functions);
                            ones = w1[1]; zeros = w0[1];
                        }
                        uint32_t lU = spv.allocId(), rU = spv.allocId();
                        spv.emit(spv::OpSelect, {uTy, lU, lhs, ones, zeros}, spv.functions);
                        spv.emit(spv::OpSelect, {uTy, rU, rhs, ones, zeros}, spv.functions);
                        lhs = lU; rhs = rU;
                        switch (inst.subOp) {
                        case 34: cmpOp = spv::OpUGreaterThan; break;
                        case 35: cmpOp = spv::OpUGreaterThanEqual; break;
                        case 36: cmpOp = spv::OpULessThan; break;
                        case 37: cmpOp = spv::OpULessThanEqual; break;
                        case 38: cmpOp = spv::OpSGreaterThan; break;
                        case 39: cmpOp = spv::OpSGreaterThanEqual; break;
                        case 40: cmpOp = spv::OpSLessThan; break;
                        case 41: cmpOp = spv::OpSLessThanEqual; break;
                        default: break;
                        }
                    }
                } else if (isIntSpvType(opTy)) {
                    switch (inst.subOp) {
                    case 32: cmpOp = spv::OpIEqual; break;
                    case 33: cmpOp = spv::OpINotEqual; break;
                    case 34: cmpOp = spv::OpUGreaterThan; break;
                    case 35: cmpOp = spv::OpUGreaterThanEqual; break;
                    case 36: cmpOp = spv::OpULessThan; break;
                    case 37: cmpOp = spv::OpULessThanEqual; break;
                    case 38: cmpOp = spv::OpSGreaterThan; break;
                    case 39: cmpOp = spv::OpSGreaterThanEqual; break;
                    case 40: cmpOp = spv::OpSLessThan; break;
                    case 41: cmpOp = spv::OpSLessThanEqual; break;
                    default: break;
                    }
                } else {
                    std::function<uint32_t(uint32_t, uint32_t, uint32_t)> emitAggEq =
                        [&](uint32_t ty, uint32_t a, uint32_t b) -> uint32_t {
                        if (isFloatSpvType(ty) || isIntSpvType(ty) || isBoolSpvType(ty)) {
                            uint32_t fSc = 0, fCnt = 1;
                            getElemTypeAndCount(ty, fSc, fCnt);
                            uint32_t fBoolTy = (fCnt > 1) ? getVecType(boolTy, fCnt) : boolTy;
                            spv::Op eqOp = isFloatSpvType(ty) ? spv::OpFOrdEqual
                                           : (isBoolSpvType(ty) ? spv::OpLogicalEqual : spv::OpIEqual);
                            uint32_t c = spv.allocId();
                            spv.emit(eqOp, {fBoolTy, c, a, b}, spv.functions);
                            if (fCnt > 1) {
                                uint32_t allId = spv.allocId();
                                spv.emit(spv::OpAll, {boolTy, allId, c}, spv.functions);
                                return allId;
                            }
                            return c;
                        }
                        auto itS = structFieldSpvTys.find(ty);
                        if (itS != structFieldSpvTys.end() && !itS->second.empty()) {
                            uint32_t acc = 0;
                            for (uint32_t fi = 0; fi < itS->second.size(); ++fi) {
                                uint32_t fTy = itS->second[fi];
                                uint32_t ea = spv.allocId(), eb = spv.allocId();
                                spv.emit(spv::OpCompositeExtract, {fTy, ea, a, fi}, spv.functions);
                                spv.emit(spv::OpCompositeExtract, {fTy, eb, b, fi}, spv.functions);
                                uint32_t feq = emitAggEq(fTy, ea, eb);
                                if (acc == 0) {
                                    acc = feq;
                                } else {
                                    uint32_t next = spv.allocId();
                                    spv.emit(spv::OpLogicalAnd, {boolTy, next, acc, feq}, spv.functions);
                                    acc = next;
                                }
                            }
                            return acc;
                        }
                        uint32_t tId = spv.allocId();
                        spv.emit(spv::OpLogicalNot, {boolTy, tId, getNullConst(boolTy)}, spv.functions);
                        return tId;
                    };
                    uint32_t res = getNullConst(boolTy);
                    if (inst.subOp == 32) {
                        res = emitAggEq(opTy, lhs, rhs);
                    } else if (inst.subOp == 33) {
                        uint32_t eq = emitAggEq(opTy, lhs, rhs);
                        res = spv.allocId();
                        spv.emit(spv::OpLogicalNot, {boolTy, res, eq}, spv.functions);
                    }
                    valToSpv[inst.valueId]     = res;
                    valToSpvType[inst.valueId] = boolTy;
                    cmpOp = spv::OpNop;
                }
                if (cmpOp != spv::OpNop) {
                    uint32_t res = spv.allocId();
                    spv.emit(cmpOp, {bResTy, res, lhs, rhs}, spv.functions);
                    valToSpv[inst.valueId]     = res;
                    valToSpvType[inst.valueId] = bResTy;
                }
            } else if ((inst.opcode == 5 || inst.opcode == 29) && inst.ops.size() >= 3) { // SELECT / VSELECT
                uint32_t resTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : uintTy;
                if (resTy == ptrSsboTy) resTy = uintTy;
                uint32_t sc = 0, cnt = 1;
                getElemTypeAndCount(resTy, sc, cnt);
                uint32_t fValTy = valToSpvType.count(inst.ops[1]) ? valToSpvType[inst.ops[1]] : resTy;
                uint32_t tVal  = getValOrZero(inst.ops[0], resTy);
                uint32_t fVal  = (fValTy == resTy) ? getValOrZero(inst.ops[1], resTy) : getNullConst(resTy);
                uint32_t condTy = valToSpvType.count(inst.ops[2]) ? valToSpvType[inst.ops[2]] : boolTy;
                uint32_t cond  = getValOrZero(inst.ops[2], (cnt > 1 && isBoolSpvType(condTy) && condTy != boolTy) ? getVecType(boolTy, cnt) : boolTy);
                if (cnt > 1 && condTy == boolTy) {
                    uint32_t bVecTy = getVecType(boolTy, cnt);
                    uint32_t splat  = spv.allocId();
                    std::vector<uint32_t> cw = {bVecTy, splat};
                    for (uint32_t c = 0; c < cnt; ++c) cw.push_back(cond);
                    spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
                    cond = splat;
                } else if (cnt > 1 && (!isBoolSpvType(condTy) || condTy == boolTy)) {
                    cond = getNullConst(getVecType(boolTy, cnt));
                } else if (cnt == 1 && !isBoolSpvType(condTy)) {
                    cond = getNullConst(boolTy);
                }
                std::function<uint32_t(uint32_t, uint32_t, uint32_t, uint32_t)> emitSelectVal =
                    [&](uint32_t ty, uint32_t c, uint32_t tv, uint32_t fv) -> uint32_t {
                    auto itS = structFieldSpvTys.find(ty);
                    if (itS != structFieldSpvTys.end() && !itS->second.empty()) {
                        std::vector<uint32_t> fields;
                        fields.reserve(itS->second.size());
                        for (uint32_t fi = 0; fi < itS->second.size(); ++fi) {
                            uint32_t fTy = itS->second[fi];
                            uint32_t et = spv.allocId();
                            uint32_t ef = spv.allocId();
                            spv.emit(spv::OpCompositeExtract, {fTy, et, tv, fi}, spv.functions);
                            spv.emit(spv::OpCompositeExtract, {fTy, ef, fv, fi}, spv.functions);
                            fields.push_back(emitSelectVal(fTy, c, et, ef));
                        }
                        uint32_t agg = spv.allocId();
                        std::vector<uint32_t> cw = {ty, agg};
                        cw.insert(cw.end(), fields.begin(), fields.end());
                        spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
                        return agg;
                    }
                    uint32_t fSc = 0, fCnt = 1;
                    getElemTypeAndCount(ty, fSc, fCnt);
                    uint32_t effC = c;
                    if (fCnt > 1 && cnt == 1) {
                        uint32_t bVecTy = getVecType(boolTy, fCnt);
                        uint32_t splat  = spv.allocId();
                        std::vector<uint32_t> cw = {bVecTy, splat};
                        for (uint32_t k = 0; k < fCnt; ++k) cw.push_back(c);
                        spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
                        effC = splat;
                    }
                    uint32_t r = spv.allocId();
                    spv.emit(spv::OpSelect, {ty, r, effC, tv, fv}, spv.functions);
                    return r;
                };
                uint32_t res = emitSelectVal(resTy, cond, tVal, fVal);
                valToSpv[inst.valueId]     = res;
                valToSpvType[inst.valueId] = resTy;
            } else if (inst.opcode == 6 && inst.ops.size() >= 2) { // EXTRACTELT
                uint32_t vTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : v4f32Ty;
                uint32_t scTy = f32Ty, cnt = 1;
                getElemTypeAndCount(vTy, scTy, cnt);
                if (cnt <= 1) {
                    vTy = v4f32Ty; scTy = f32Ty; cnt = 4;
                }
                uint32_t vec = (valToSpvType.count(inst.ops[0]) && valToSpvType[inst.ops[0]] == vTy)
                                   ? getValOrZero(inst.ops[0], vTy)
                                   : getNullConst(vTy);
                uint32_t res = spv.allocId();
                auto itIdx = constIntValues.find(inst.ops[1]);
                if (itIdx != constIntValues.end() && itIdx->second < cnt) {
                    spv.emit(spv::OpCompositeExtract, {scTy, res, vec, itIdx->second}, spv.functions);
                } else {
                    uint32_t dynIdx = coerceVal(inst.ops[1], uintTy);
                    spv.emit(spv::OpVectorExtractDynamic, {scTy, res, vec, dynIdx}, spv.functions);
                }
                valToSpv[inst.valueId]     = res;
                valToSpvType[inst.valueId] = scTy;
                if (valLlvmIntBits.count(inst.ops[0])) {
                    valLlvmIntBits[inst.valueId] = valLlvmIntBits[inst.ops[0]];
                }
            } else if (inst.opcode == 7 && inst.ops.size() >= 3) { // INSERTELT
                uint32_t vTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : v4f32Ty;
                uint32_t scTy = f32Ty, cnt = 4;
                getElemTypeAndCount(vTy, scTy, cnt);
                if (cnt <= 1) { vTy = v4f32Ty; scTy = f32Ty; cnt = 4; }
                uint32_t vec = (valToSpvType.count(inst.ops[0]) && valToSpvType[inst.ops[0]] == vTy)
                                   ? getValOrZero(inst.ops[0], vTy)
                                   : getNullConst(vTy);
                uint32_t elt = (valToSpvType.count(inst.ops[1]) && valToSpvType[inst.ops[1]] == scTy)
                                   ? getValOrZero(inst.ops[1], scTy)
                                   : getNullConst(scTy);
                uint32_t res = spv.allocId();
                auto itIdx = constIntValues.find(inst.ops[2]);
                if (itIdx != constIntValues.end() && itIdx->second < cnt) {
                    spv.emit(spv::OpCompositeInsert, {vTy, res, elt, vec, itIdx->second}, spv.functions);
                } else {
                    uint32_t dynIdx = coerceVal(inst.ops[2], uintTy);
                    spv.emit(spv::OpVectorInsertDynamic, {vTy, res, vec, elt, dynIdx}, spv.functions);
                }
                valToSpv[inst.valueId]     = res;
                valToSpvType[inst.valueId] = vTy;
            } else if (inst.opcode == 8 && inst.ops.size() >= 3) { // SHUFFLEVEC
                uint32_t v1Ty = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : v2f32Ty;
                uint32_t scTy = f32Ty, inCnt = 2;
                getElemTypeAndCount(v1Ty, scTy, inCnt);
                if (inCnt <= 1) { v1Ty = v2f32Ty; scTy = f32Ty; inCnt = 2; }
                uint32_t v1 = coerceVal(inst.ops[0], v1Ty);
                uint32_t v2 = coerceVal(inst.ops[1], v1Ty);
                std::vector<uint32_t> mask = {0, 1};
                bool hasMask = constVecWords.count(inst.ops[2]) != 0;
                if (hasMask) mask = constVecWords[inst.ops[2]];
                uint32_t outCnt = std::min<uint32_t>(4U, std::max<uint32_t>(2U, static_cast<uint32_t>(mask.size())));
                if (!hasMask && inst.typeId < mod.types.size() && mod.types[inst.typeId].kind == LlvmTypeKind::Vector) {
                    outCnt = std::min<uint32_t>(4U, std::max<uint32_t>(2U, mod.types[inst.typeId].numElems));
                }
                uint32_t outTy  = getVecType(scTy, outCnt);
                uint32_t res    = spv.allocId();
                std::vector<uint32_t> sw = {outTy, res, v1, v2};
                for (uint32_t k = 0; k < outCnt; ++k) {
                    uint32_t m = (k < mask.size()) ? mask[k] : 0U;
                    sw.push_back((m < inCnt * 2U) ? m : 0xFFFFFFFFU);
                }
                spv.emit(spv::OpVectorShuffle, sw, spv.functions);
                valToSpv[inst.valueId]     = res;
                valToSpvType[inst.valueId] = outTy;
            } else if (inst.opcode == 26 && inst.ops.size() >= 2) { // EXTRACTVAL
                uint32_t aggId = inst.ops[0];
                uint32_t idx0  = inst.ops[1];
                if (compositePairMap.count(aggId)) {
                    uint32_t v = (idx0 == 0) ? compositePairMap[aggId].first : compositePairMap[aggId].second;
                    uint32_t t = (idx0 == 0) ? v4f32Ty : uintTy;
                    valToSpv[inst.valueId]     = v;
                    valToSpvType[inst.valueId] = t;
                } else if (valToSpvType.count(aggId)) {
                    uint32_t aggTy = valToSpvType[aggId];
                    uint32_t eltTy = aggTy;
                    bool validIdx  = true;
                    for (size_t k = 1; k < inst.ops.size(); ++k) {
                        uint32_t ix = inst.ops[k];
                        if (structFieldSpvTys.count(eltTy)) {
                            const auto &fs = structFieldSpvTys[eltTy];
                            if (ix < fs.size()) eltTy = fs[ix];
                            else { validIdx = false; break; }
                        } else {
                            uint32_t sc = 0, cnt = 1;
                            getElemTypeAndCount(eltTy, sc, cnt);
                            if (cnt > 1 && ix < cnt) eltTy = sc;
                            else { validIdx = false; break; }
                        }
                    }
                    if (validIdx && eltTy != aggTy) {
                        uint32_t res = spv.allocId();
                        std::vector<uint32_t> ew = {eltTy, res, getValOrZero(aggId, aggTy)};
                        for (size_t k = 1; k < inst.ops.size(); ++k) ew.push_back(inst.ops[k]);
                        spv.emit(spv::OpCompositeExtract, ew, spv.functions);
                        valToSpv[inst.valueId]     = res;
                        valToSpvType[inst.valueId] = eltTy;
                    } else {
                        uint32_t ft = (inst.typeId < mod.types.size()) ? llvmTypeToSpv(inst.typeId) : f32Ty;
                        valToSpv[inst.valueId]     = getNullConst(ft);
                        valToSpvType[inst.valueId] = ft;
                    }
                    if (texMap.count(aggId)) texMap[inst.valueId] = texMap[aggId];
                    if (samplerMap.count(aggId)) samplerMap[inst.valueId] = samplerMap[aggId];
                    if (ptrMap.count(aggId)) ptrMap[inst.valueId] = ptrMap[aggId];
                }
            } else if (inst.opcode == 27 && inst.ops.size() >= 3) { // INSERTVAL
                uint32_t aggId = inst.ops[0];
                uint32_t eltId = inst.ops[1];
                uint32_t aggTy = valToSpvType.count(aggId) ? valToSpvType[aggId] : v4f32Ty;
                uint32_t expectedElt = aggTy;
                bool validIdx = true;
                for (size_t k = 2; k < inst.ops.size(); ++k) {
                    uint32_t ix = inst.ops[k];
                    if (structFieldSpvTys.count(expectedElt)) {
                        const auto &fs = structFieldSpvTys[expectedElt];
                        if (ix < fs.size()) expectedElt = fs[ix];
                        else { validIdx = false; break; }
                    } else {
                        uint32_t sc = 0, cnt = 1;
                        getElemTypeAndCount(expectedElt, sc, cnt);
                        if (cnt > 1 && ix < cnt) expectedElt = sc;
                        else { validIdx = false; break; }
                    }
                }
                if (validIdx && expectedElt != aggTy) {
                    uint32_t agg = getValOrZero(aggId, aggTy);
                    uint32_t elt = coerceVal(eltId, expectedElt);
                    uint32_t res = spv.allocId();
                    std::vector<uint32_t> iw = {aggTy, res, elt, agg};
                    for (size_t k = 2; k < inst.ops.size(); ++k) iw.push_back(inst.ops[k]);
                    spv.emit(spv::OpCompositeInsert, iw, spv.functions);
                    valToSpv[inst.valueId]     = res;
                    valToSpvType[inst.valueId] = aggTy;
                } else {
                    valToSpv[inst.valueId]     = getNullConst(aggTy);
                    valToSpvType[inst.valueId] = aggTy;
                }
            } else if (inst.opcode == 43 && inst.ops.size() >= 2) { // GEP
                uint32_t basePtrId = inst.ops[0];
                auto itPtr = ptrMap.find(basePtrId);
                if (itPtr != ptrMap.end()) {
                    SpvPtrInfo outPtr = itPtr->second;
                    uint32_t curTy    = (inst.typeId < mod.types.size()) ? inst.typeId : outPtr.pointeeType;
                    uint32_t curWord  = outPtr.wordOffset;
                    if (!outPtr.isLocalVar) {
                        uint32_t curSubB = outPtr.subWordByteOff;
                        bool curDynB     = outPtr.hasDynamicByteOff;
                        uint32_t curDynBSpv = outPtr.byteOffSpv;
                        auto addConstBytes = [&](uint32_t bAdd) {
                            if (bAdd == 0U) return;
                            if (!curDynB) {
                                uint32_t tot = curSubB + bAdd;
                                uint32_t wAdd = tot / 4U;
                                curSubB = tot % 4U;
                                if (wAdd != 0U) {
                                    uint32_t wc = spv.allocId();
                                    uint32_t addId = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, wc, wAdd}, spv.typesConstsVars);
                                    if (curWord == c0Id) curWord = wc;
                                    else {
                                        spv.emit(spv::OpIAdd, {uintTy, addId, curWord, wc}, spv.functions);
                                        curWord = addId;
                                    }
                                }
                            } else {
                                uint32_t bc = spv.allocId();
                                uint32_t tot = spv.allocId();
                                uint32_t c2 = spv.allocId();
                                uint32_t c3 = spv.allocId();
                                uint32_t wAdd = spv.allocId();
                                uint32_t nWord = spv.allocId();
                                uint32_t nSub = spv.allocId();
                                spv.emit(spv::OpConstant, {uintTy, bc, bAdd}, spv.typesConstsVars);
                                spv.emit(spv::OpIAdd, {uintTy, tot, curDynBSpv, bc}, spv.functions);
                                spv.emit(spv::OpConstant, {uintTy, c2, 2U}, spv.typesConstsVars);
                                spv.emit(spv::OpConstant, {uintTy, c3, 3U}, spv.typesConstsVars);
                                spv.emit(spv::OpShiftRightLogical, {uintTy, wAdd, tot, c2}, spv.functions);
                                spv.emit(spv::OpIAdd, {uintTy, nWord, curWord, wAdd}, spv.functions);
                                spv.emit(spv::OpBitwiseAnd, {uintTy, nSub, tot, c3}, spv.functions);
                                curWord = nWord;
                                curDynBSpv = nSub;
                            }
                        };
                        for (size_t k = 1; k < inst.ops.size(); ++k) {
                            uint32_t idxValId = inst.ops[k];
                            if (k == 1) {
                                uint32_t elemBytes = std::max<uint32_t>(1U, llvmTypeSizeBytes(curTy));
                                if (elemBytes >= 4U) {
                                    uint32_t elemWords = std::max<uint32_t>(1U, elemBytes / 4U);
                                    uint32_t idxSpv = getValOrZero(idxValId, uintTy);
                                    if (elemWords != 1U) {
                                        uint32_t ewConst = spv.allocId();
                                        uint32_t mulId   = spv.allocId();
                                        spv.emit(spv::OpConstant, {uintTy, ewConst, elemWords}, spv.typesConstsVars);
                                        spv.emit(spv::OpIMul, {uintTy, mulId, idxSpv, ewConst}, spv.functions);
                                        idxSpv = mulId;
                                    }
                                    if (curWord == c0Id) {
                                        curWord = idxSpv;
                                    } else {
                                        uint32_t addId = spv.allocId();
                                        spv.emit(spv::OpIAdd, {uintTy, addId, curWord, idxSpv}, spv.functions);
                                        curWord = addId;
                                    }
                                } else if (constIntValues.count(idxValId)) {
                                    addConstBytes(constIntValues[idxValId] * elemBytes);
                                } else {
                                    uint32_t idxSpv = getValOrZero(idxValId, uintTy);
                                    uint32_t ebC = spv.allocId();
                                    uint32_t bMul = spv.allocId();
                                    uint32_t tot = bMul;
                                    spv.emit(spv::OpConstant, {uintTy, ebC, elemBytes}, spv.typesConstsVars);
                                    spv.emit(spv::OpIMul, {uintTy, bMul, idxSpv, ebC}, spv.functions);
                                    if (curDynB) {
                                        tot = spv.allocId();
                                        spv.emit(spv::OpIAdd, {uintTy, tot, curDynBSpv, bMul}, spv.functions);
                                    } else if (curSubB != 0U) {
                                        uint32_t sbC = spv.allocId();
                                        tot = spv.allocId();
                                        spv.emit(spv::OpConstant, {uintTy, sbC, curSubB}, spv.typesConstsVars);
                                        spv.emit(spv::OpIAdd, {uintTy, tot, bMul, sbC}, spv.functions);
                                    }
                                    uint32_t c2 = spv.allocId();
                                    uint32_t c3 = spv.allocId();
                                    uint32_t wAdd = spv.allocId();
                                    uint32_t nWord = spv.allocId();
                                    uint32_t nSub = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, c2, 2U}, spv.typesConstsVars);
                                    spv.emit(spv::OpConstant, {uintTy, c3, 3U}, spv.typesConstsVars);
                                    spv.emit(spv::OpShiftRightLogical, {uintTy, wAdd, tot, c2}, spv.functions);
                                    spv.emit(spv::OpIAdd, {uintTy, nWord, curWord, wAdd}, spv.functions);
                                    spv.emit(spv::OpBitwiseAnd, {uintTy, nSub, tot, c3}, spv.functions);
                                    curWord = nWord;
                                    curDynB = true;
                                    curDynBSpv = nSub;
                                    curSubB = 0U;
                                }
                            } else if (curTy < mod.types.size()) {
                                const LlvmType &ct = mod.types[curTy];
                                if (ct.kind == LlvmTypeKind::Struct) {
                                    uint32_t fIdx = constIntValues.count(idxValId) ? constIntValues[idxValId] : 0U;
                                    uint32_t bOff = llvmStructFieldOffsetBytes(curTy, fIdx);
                                    addConstBytes(bOff);
                                    curTy = (fIdx < ct.paramTypes.size()) ? ct.paramTypes[fIdx] : 0U;
                                } else if (ct.kind == LlvmTypeKind::Array || ct.kind == LlvmTypeKind::Vector) {
                                    uint32_t elemBytes = std::max<uint32_t>(1U, llvmTypeSizeBytes(ct.elemType));
                                    if (elemBytes >= 4U) {
                                        uint32_t subW = std::max<uint32_t>(1U, elemBytes / 4U);
                                        uint32_t idxSpv = getValOrZero(idxValId, uintTy);
                                        if (subW != 1U) {
                                            uint32_t wc = spv.allocId();
                                            uint32_t mulId = spv.allocId();
                                            spv.emit(spv::OpConstant, {uintTy, wc, subW}, spv.typesConstsVars);
                                            spv.emit(spv::OpIMul, {uintTy, mulId, idxSpv, wc}, spv.functions);
                                            idxSpv = mulId;
                                        }
                                        if (!(constIntValues.count(idxValId) && constIntValues[idxValId] == 0U)) {
                                            uint32_t addId = spv.allocId();
                                            spv.emit(spv::OpIAdd, {uintTy, addId, curWord, idxSpv}, spv.functions);
                                            curWord = addId;
                                        }
                                    } else if (constIntValues.count(idxValId)) {
                                        addConstBytes(constIntValues[idxValId] * elemBytes);
                                    } else {
                                        uint32_t idxSpv = getValOrZero(idxValId, uintTy);
                                        uint32_t ebC = spv.allocId();
                                        uint32_t bMul = spv.allocId();
                                        uint32_t tot = bMul;
                                        spv.emit(spv::OpConstant, {uintTy, ebC, elemBytes}, spv.typesConstsVars);
                                        spv.emit(spv::OpIMul, {uintTy, bMul, idxSpv, ebC}, spv.functions);
                                        if (curDynB) {
                                            tot = spv.allocId();
                                            spv.emit(spv::OpIAdd, {uintTy, tot, curDynBSpv, bMul}, spv.functions);
                                        } else if (curSubB != 0U) {
                                            uint32_t sbC = spv.allocId();
                                            tot = spv.allocId();
                                            spv.emit(spv::OpConstant, {uintTy, sbC, curSubB}, spv.typesConstsVars);
                                            spv.emit(spv::OpIAdd, {uintTy, tot, bMul, sbC}, spv.functions);
                                        }
                                        uint32_t c2 = spv.allocId();
                                        uint32_t c3 = spv.allocId();
                                        uint32_t wAdd = spv.allocId();
                                        uint32_t nWord = spv.allocId();
                                        uint32_t nSub = spv.allocId();
                                        spv.emit(spv::OpConstant, {uintTy, c2, 2U}, spv.typesConstsVars);
                                        spv.emit(spv::OpConstant, {uintTy, c3, 3U}, spv.typesConstsVars);
                                        spv.emit(spv::OpShiftRightLogical, {uintTy, wAdd, tot, c2}, spv.functions);
                                        spv.emit(spv::OpIAdd, {uintTy, nWord, curWord, wAdd}, spv.functions);
                                        spv.emit(spv::OpBitwiseAnd, {uintTy, nSub, tot, c3}, spv.functions);
                                        curWord = nWord;
                                        curDynB = true;
                                        curDynBSpv = nSub;
                                        curSubB = 0U;
                                    }
                                    curTy = ct.elemType;
                                }
                            }
                        }
                        outPtr.wordOffset        = curWord;
                        outPtr.pointeeType       = curTy;
                        outPtr.subWordByteOff    = curSubB;
                        outPtr.hasDynamicByteOff = curDynB;
                        outPtr.byteOffSpv        = curDynBSpv;
                    }
                    if (ptrToFuncElemTy.count(basePtrId)) ptrToFuncElemTy[inst.valueId] = ptrToFuncElemTy[basePtrId];
                    if (outPtr.isLocalVar) {
                        uint32_t fIdx = (inst.ops.size() >= 3 && constIntValues.count(inst.ops[2]))
                                            ? constIntValues[inst.ops[2]]
                                            : 0U;
                        uint32_t rootPtr = localGepField.count(basePtrId) ? localGepField[basePtrId].first : basePtrId;
                        localGepField[inst.valueId] = {rootPtr, fIdx};
                        auto itArr = allocaArrInfo.find(basePtrId);
                        if (itArr != allocaArrInfo.end() && inst.ops.size() >= 3) {
                            uint32_t idxSpv = getValOrZero(inst.ops[2], uintTy);
                            allocaArrElem[inst.valueId] = {
                                itArr->second.varId,
                                itArr->second.elemSpvTy,
                                itArr->second.ptrElemSpvTy,
                                idxSpv
                            };
                        } else if (allocaArrElem.count(basePtrId)) {
                            allocaArrElem[inst.valueId] = allocaArrElem[basePtrId];
                        }
                    }
                    ptrMap[inst.valueId]       = outPtr;
                    valToSpv[inst.valueId]     = curWord;
                    valToSpvType[inst.valueId] = uintTy;
                }
            } else if (inst.opcode == 20 && !inst.ops.empty()) { // LOAD
                uint32_t resSpvTy = llvmTypeToSpv(inst.typeId);
                if (resSpvTy == voidTy) resSpvTy = uintTy;
                auto itPtr = ptrMap.find(inst.ops[0]);
                if (itPtr != ptrMap.end()) {
                    const SpvPtrInfo &p = itPtr->second;
                    if (p.isLocalVar) {
                        auto itAE = allocaArrElem.find(inst.ops[0]);
                        auto itAI = allocaArrInfo.find(inst.ops[0]);
                        if (itAE != allocaArrElem.end()) {
                            uint32_t ptrId = spv.allocId();
                            uint32_t ld    = spv.allocId();
                            spv.emit(spv::OpAccessChain, {itAE->second.ptrElemSpvTy, ptrId, itAE->second.varId, itAE->second.idxSpvId}, spv.functions);
                            spv.emit(spv::OpLoad, {itAE->second.elemSpvTy, ld, ptrId}, spv.functions);
                            if (resSpvTy != itAE->second.elemSpvTy &&
                                spvBitWidth(resSpvTy) != 0U &&
                                spvBitWidth(resSpvTy) == spvBitWidth(itAE->second.elemSpvTy) &&
                                !isBoolSpvType(resSpvTy) && !isBoolSpvType(itAE->second.elemSpvTy)) {
                                uint32_t bc = spv.allocId();
                                spv.emit(spv::OpBitcast, {resSpvTy, bc, ld}, spv.functions);
                                valToSpv[inst.valueId]     = bc;
                                valToSpvType[inst.valueId] = resSpvTy;
                            } else {
                                valToSpv[inst.valueId]     = ld;
                                valToSpvType[inst.valueId] = itAE->second.elemSpvTy;
                            }
                        } else if (itAI != allocaArrInfo.end()) {
                            uint32_t ptrId = spv.allocId();
                            uint32_t ld    = spv.allocId();
                            spv.emit(spv::OpAccessChain, {itAI->second.ptrElemSpvTy, ptrId, itAI->second.varId, c0Id}, spv.functions);
                            spv.emit(spv::OpLoad, {itAI->second.elemSpvTy, ld, ptrId}, spv.functions);
                            if (resSpvTy != itAI->second.elemSpvTy &&
                                spvBitWidth(resSpvTy) != 0U &&
                                spvBitWidth(resSpvTy) == spvBitWidth(itAI->second.elemSpvTy) &&
                                !isBoolSpvType(resSpvTy) && !isBoolSpvType(itAI->second.elemSpvTy)) {
                                uint32_t bc = spv.allocId();
                                spv.emit(spv::OpBitcast, {resSpvTy, bc, ld}, spv.functions);
                                valToSpv[inst.valueId]     = bc;
                                valToSpvType[inst.valueId] = resSpvTy;
                            } else {
                                valToSpv[inst.valueId]     = ld;
                                valToSpvType[inst.valueId] = itAI->second.elemSpvTy;
                            }
                        } else {
                            uint32_t localElem = ptrToFuncElemTy.count(inst.ops[0]) ? ptrToFuncElemTy[inst.ops[0]] : resSpvTy;
                            uint32_t ld = spv.allocId();
                            spv.emit(spv::OpLoad, {localElem, ld, p.baseVar}, spv.functions);
                            if (resSpvTy != localElem &&
                                spvBitWidth(resSpvTy) != 0U &&
                                spvBitWidth(resSpvTy) == spvBitWidth(localElem) &&
                                !isBoolSpvType(resSpvTy) && !isBoolSpvType(localElem)) {
                                uint32_t bc = spv.allocId();
                                spv.emit(spv::OpBitcast, {resSpvTy, bc, ld}, spv.functions);
                                valToSpv[inst.valueId]     = bc;
                                valToSpvType[inst.valueId] = resSpvTy;
                            } else {
                                valToSpv[inst.valueId]     = ld;
                                valToSpvType[inst.valueId] = localElem;
                            }
                        }
                    } else {
                        uint32_t sc = uintTy, cnt = 1;
                        getElemTypeAndCount(resSpvTy, sc, cnt);
                        auto loadWordAsScalar = [&](uint32_t wOff) -> uint32_t {
                            uint32_t ptrId = spv.allocId();
                            uint32_t rawId = spv.allocId();
                            if (p.isWorkgroup) {
                                spv.emit(spv::OpAccessChain, {ptrWgEleTy, ptrId, p.baseVar, wOff}, spv.functions);
                            } else {
                                spv.emit(spv::OpAccessChain, {ptrEleTy, ptrId, p.baseVar, c0Id, wOff}, spv.functions);
                            }
                            spv.emit(spv::OpLoad, {uintTy, rawId, ptrId}, spv.functions);
                            if (sc == f32Ty) {
                                uint32_t fId = spv.allocId();
                                spv.emit(spv::OpBitcast, {f32Ty, fId, rawId}, spv.functions);
                                return fId;
                            }
                            return rawId;
                        };
                        if (cnt <= 1) {
                            const LlvmType *lt = (inst.typeId < mod.types.size()) ? &mod.types[inst.typeId] : nullptr;
                            if (lt && lt->kind == LlvmTypeKind::Float && lt->bits == 16U) {
                                uint32_t ptrId = spv.allocId();
                                uint32_t rawId = spv.allocId();
                                uint32_t unpk  = spv.allocId();
                                if (p.isWorkgroup) {
                                    spv.emit(spv::OpAccessChain, {ptrWgEleTy, ptrId, p.baseVar, p.wordOffset}, spv.functions);
                                } else {
                                    spv.emit(spv::OpAccessChain, {ptrEleTy, ptrId, p.baseVar, c0Id, p.wordOffset}, spv.functions);
                                }
                                spv.emit(spv::OpLoad, {uintTy, rawId, ptrId}, spv.functions);
                                spv.emit(spv::OpExtInst, {v2f32Ty, unpk, glslExt, static_cast<uint32_t>(GLSLstd450UnpackHalf2x16), rawId}, spv.functions);
                                uint32_t outF = spv.allocId();
                                if (p.hasDynamicByteOff) {
                                    uint32_t lo = spv.allocId();
                                    uint32_t hi = spv.allocId();
                                    uint32_t c2 = spv.allocId();
                                    uint32_t isHi = spv.allocId();
                                    spv.emit(spv::OpCompositeExtract, {f32Ty, lo, unpk, 0U}, spv.functions);
                                    spv.emit(spv::OpCompositeExtract, {f32Ty, hi, unpk, 1U}, spv.functions);
                                    spv.emit(spv::OpConstant, {uintTy, c2, 2U}, spv.typesConstsVars);
                                    spv.emit(spv::OpUGreaterThanEqual, {boolTy, isHi, p.byteOffSpv, c2}, spv.functions);
                                    spv.emit(spv::OpSelect, {f32Ty, outF, isHi, hi, lo}, spv.functions);
                                } else {
                                    uint32_t lane = (p.subWordByteOff >= 2U) ? 1U : 0U;
                                    spv.emit(spv::OpCompositeExtract, {f32Ty, outF, unpk, lane}, spv.functions);
                                }
                                valToSpv[inst.valueId]     = outF;
                                valToSpvType[inst.valueId] = f32Ty;
                            } else if (lt && lt->kind == LlvmTypeKind::Int && (lt->bits == 16U || lt->bits == 8U)) {
                                uint32_t ptrId = spv.allocId();
                                uint32_t rawId = spv.allocId();
                                if (p.isWorkgroup) {
                                    spv.emit(spv::OpAccessChain, {ptrWgEleTy, ptrId, p.baseVar, p.wordOffset}, spv.functions);
                                } else {
                                    spv.emit(spv::OpAccessChain, {ptrEleTy, ptrId, p.baseVar, c0Id, p.wordOffset}, spv.functions);
                                }
                                spv.emit(spv::OpLoad, {uintTy, rawId, ptrId}, spv.functions);
                                uint32_t bitOffId = c0Id;
                                if (p.hasDynamicByteOff) {
                                    uint32_t c3 = spv.allocId();
                                    uint32_t sh = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, c3, 3U}, spv.typesConstsVars);
                                    spv.emit(spv::OpShiftLeftLogical, {uintTy, sh, p.byteOffSpv, c3}, spv.functions);
                                    bitOffId = sh;
                                } else if (p.subWordByteOff != 0U) {
                                    uint32_t oc = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, oc, p.subWordByteOff * 8U}, spv.typesConstsVars);
                                    bitOffId = oc;
                                }
                                uint32_t cntC = spv.allocId();
                                uint32_t extId = spv.allocId();
                                spv.emit(spv::OpConstant, {uintTy, cntC, lt->bits}, spv.typesConstsVars);
                                spv.emit(spv::OpBitFieldUExtract, {uintTy, extId, rawId, bitOffId, cntC}, spv.functions);
                                valToSpv[inst.valueId]       = extId;
                                valToSpvType[inst.valueId]   = uintTy;
                                valLlvmIntBits[inst.valueId] = lt->bits;
                            } else {
                                uint32_t ld = loadWordAsScalar(p.wordOffset);
                                valToSpv[inst.valueId]     = ld;
                                valToSpvType[inst.valueId] = sc;
                            }
                        } else {
                            uint32_t elemBits = 32U;
                            if (inst.typeId < mod.types.size() && mod.types[inst.typeId].kind == LlvmTypeKind::Vector) {
                                uint32_t et = mod.types[inst.typeId].elemType;
                                if (et < mod.types.size() && mod.types[et].kind == LlvmTypeKind::Int) {
                                    elemBits = mod.types[et].bits;
                                }
                            }
                            if ((elemBits == 16U || elemBits == 8U) && sc == uintTy) {
                                uint32_t perWord = 32U / elemBits;
                                uint32_t startSub = p.hasDynamicByteOff ? 0U : (p.subWordByteOff / (elemBits / 8U));
                                uint32_t numWords = (startSub + cnt + perWord - 1U) / perWord;
                                std::vector<uint32_t> packedWords;
                                packedWords.reserve(numWords);
                                for (uint32_t wi = 0; wi < numWords; ++wi) {
                                    uint32_t wOff = p.wordOffset;
                                    if (wi > 0) {
                                        uint32_t wc = spv.allocId();
                                        uint32_t nx = spv.allocId();
                                        spv.emit(spv::OpConstant, {uintTy, wc, wi}, spv.typesConstsVars);
                                        spv.emit(spv::OpIAdd, {uintTy, nx, p.wordOffset, wc}, spv.functions);
                                        wOff = nx;
                                    }
                                    packedWords.push_back(loadWordAsScalar(wOff));
                                }
                                uint32_t cntC = spv.allocId();
                                spv.emit(spv::OpConstant, {uintTy, cntC, elemBits}, spv.typesConstsVars);
                                std::vector<uint32_t> elems;
                                elems.reserve(cnt);
                                for (uint32_t e = 0; e < cnt; ++e) {
                                    uint32_t absE = startSub + e;
                                    uint32_t wi = absE / perWord;
                                    uint32_t bitOff = (absE % perWord) * elemBits;
                                    uint32_t offC = spv.allocId();
                                    uint32_t extId = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, offC, bitOff}, spv.typesConstsVars);
                                    spv.emit(spv::OpBitFieldUExtract, {uintTy, extId, packedWords[wi], offC, cntC}, spv.functions);
                                    elems.push_back(extId);
                                }
                                uint32_t vecId = spv.allocId();
                                std::vector<uint32_t> cw = {resSpvTy, vecId};
                                cw.insert(cw.end(), elems.begin(), elems.end());
                                spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
                                valToSpv[inst.valueId]       = vecId;
                                valToSpvType[inst.valueId]   = resSpvTy;
                                valLlvmIntBits[inst.valueId] = elemBits;
                            } else {
                                std::vector<uint32_t> elems;
                                for (uint32_t e = 0; e < cnt; ++e) {
                                    uint32_t wOff = p.wordOffset;
                                    if (e > 0) {
                                        uint32_t ec = spv.allocId();
                                        uint32_t nx = spv.allocId();
                                        spv.emit(spv::OpConstant, {uintTy, ec, e}, spv.typesConstsVars);
                                        spv.emit(spv::OpIAdd, {uintTy, nx, p.wordOffset, ec}, spv.functions);
                                        wOff = nx;
                                    }
                                    elems.push_back(loadWordAsScalar(wOff));
                                }
                                uint32_t vecId = spv.allocId();
                                std::vector<uint32_t> cw = {resSpvTy, vecId};
                                cw.insert(cw.end(), elems.begin(), elems.end());
                                spv.emit(spv::OpCompositeConstruct, cw, spv.functions);
                                valToSpv[inst.valueId]     = vecId;
                                valToSpvType[inst.valueId] = resSpvTy;
                            }
                        }
                    }
                }
            } else if (inst.opcode == 44 && inst.ops.size() >= 2) { // STORE
                auto itPtr = ptrMap.find(inst.ops[0]);
                uint32_t valTy = valToSpvType.count(inst.ops[1]) ? valToSpvType[inst.ops[1]] : uintTy;
                uint32_t val   = getValOrZero(inst.ops[1], valTy);
                if (itPtr != ptrMap.end()) {
                    const SpvPtrInfo &p = itPtr->second;
                    if (p.isLocalVar) {
                        uint32_t rootPtr = localGepField.count(inst.ops[0]) ? localGepField[inst.ops[0]].first : inst.ops[0];
                        if (texMap.count(inst.ops[1])) allocaTexVar[rootPtr] = texMap[inst.ops[1]];
                        if (samplerMap.count(inst.ops[1])) allocaSmpVar[rootPtr] = samplerMap[inst.ops[1]];
                        if (valTy == v2f32Ty) allocaCoordVal[rootPtr] = val;
                        auto itAE = allocaArrElem.find(inst.ops[0]);
                        auto itAI = allocaArrInfo.find(inst.ops[0]);
                        if (itAE != allocaArrElem.end()) {
                            uint32_t ptrId = spv.allocId();
                            spv.emit(spv::OpAccessChain, {itAE->second.ptrElemSpvTy, ptrId, itAE->second.varId, itAE->second.idxSpvId}, spv.functions);
                            spv.emit(spv::OpStore, {ptrId, coerceVal(inst.ops[1], itAE->second.elemSpvTy)}, spv.functions);
                        } else if (itAI != allocaArrInfo.end()) {
                            uint32_t ptrId = spv.allocId();
                            spv.emit(spv::OpAccessChain, {itAI->second.ptrElemSpvTy, ptrId, itAI->second.varId, c0Id}, spv.functions);
                            spv.emit(spv::OpStore, {ptrId, coerceVal(inst.ops[1], itAI->second.elemSpvTy)}, spv.functions);
                        } else {
                            uint32_t localElem = ptrToFuncElemTy.count(inst.ops[0]) ? ptrToFuncElemTy[inst.ops[0]] : valTy;
                            spv.emit(spv::OpStore, {p.baseVar, coerceVal(inst.ops[1], localElem)}, spv.functions);
                        }
                    } else {
                        uint32_t sc = uintTy, cnt = 1;
                        getElemTypeAndCount(valTy, sc, cnt);
                        auto storeScalarWord = [&](uint32_t wOff, uint32_t sval) {
                            uint32_t uval = sval;
                            if (sc == f32Ty) {
                                uval = spv.allocId();
                                spv.emit(spv::OpBitcast, {uintTy, uval, sval}, spv.functions);
                            } else if (sc != uintTy) {
                                uval = (sc == boolTy) ? [&]() {
                                    uint32_t sel = spv.allocId();
                                    spv.emit(spv::OpSelect, {uintTy, sel, sval, c1Id, c0Id}, spv.functions);
                                    return sel;
                                }() : c0Id;
                            }
                            uint32_t ptrId = spv.allocId();
                            if (p.isWorkgroup) {
                                spv.emit(spv::OpAccessChain, {ptrWgEleTy, ptrId, p.baseVar, wOff}, spv.functions);
                            } else {
                                spv.emit(spv::OpAccessChain, {ptrEleTy, ptrId, p.baseVar, c0Id, wOff}, spv.functions);
                            }
                            spv.emit(spv::OpStore, {ptrId, uval}, spv.functions);
                        };
                        if (cnt <= 1) {
                            storeScalarWord(p.wordOffset, val);
                        } else {
                            for (uint32_t e = 0; e < cnt; ++e) {
                                uint32_t ext = spv.allocId();
                                spv.emit(spv::OpCompositeExtract, {sc, ext, val, e}, spv.functions);
                                uint32_t wOff = p.wordOffset;
                                if (e > 0) {
                                    uint32_t ec = spv.allocId();
                                    uint32_t nx = spv.allocId();
                                    spv.emit(spv::OpConstant, {uintTy, ec, e}, spv.typesConstsVars);
                                    spv.emit(spv::OpIAdd, {uintTy, nx, p.wordOffset, ec}, spv.functions);
                                    wOff = nx;
                                }
                                storeScalarWord(wOff, ext);
                            }
                        }
                    }
                }
            } else if (inst.opcode == 34) { // CALL
                const std::string &cname = fnProtoNames[inst.extra];
                uint32_t retTy = (inst.typeId < mod.types.size()) ? llvmTypeToSpv(inst.typeId) : voidTy;
                auto emitGlslUnary = [&](GLSLstd450 gop, uint32_t argIdx) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t x  = coerceVal(inst.ops[argIdx], ty);
                    uint32_t r  = spv.allocId();
                    spv.emit(spv::OpExtInst, {ty, r, glslExt, static_cast<uint32_t>(gop), x}, spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                };
                auto emitGlslBinary = [&](GLSLstd450 gop, uint32_t a0, uint32_t a1) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t x  = coerceVal(inst.ops[a0], ty);
                    uint32_t y  = coerceVal(inst.ops[a1], ty);
                    uint32_t r  = spv.allocId();
                    spv.emit(spv::OpExtInst, {ty, r, glslExt, static_cast<uint32_t>(gop), x, y}, spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                };

                if (cname.find("air.convert.") == 0 && !inst.ops.empty()) {
                    uint32_t srcTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : uintTy;
                    uint32_t src   = getValOrZero(inst.ops[0], srcTy);
                    uint32_t dstTy = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t sSc = 0, sCnt = 1, dSc = 0, dCnt = 1;
                    getElemTypeAndCount(srcTy, sSc, sCnt);
                    getElemTypeAndCount(dstTy, dSc, dCnt);
                    if (sSc == boolTy && dSc == f32Ty && sCnt == dCnt) {
                        uint32_t r = spv.allocId();
                        uint32_t oneV = f1Id, zeroV = getNullConst(dstTy);
                        if (dCnt > 1) {
                            oneV = spv.allocId();
                            std::vector<uint32_t> cw = {dstTy, oneV};
                            for (uint32_t k = 0; k < dCnt; ++k) cw.push_back(f1Id);
                            spv.emit(spv::OpConstantComposite, cw, spv.typesConstsVars);
                        }
                        spv.emit(spv::OpSelect, {dstTy, r, src, oneV, zeroV}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = dstTy;
                    } else if (sSc == boolTy && dSc == uintTy && sCnt == dCnt) {
                        uint32_t r = spv.allocId();
                        uint32_t oneV = c1Id, zeroV = getNullConst(dstTy);
                        if (dCnt > 1) {
                            oneV = spv.allocId();
                            std::vector<uint32_t> cw = {dstTy, oneV};
                            for (uint32_t k = 0; k < dCnt; ++k) cw.push_back(c1Id);
                            spv.emit(spv::OpConstantComposite, cw, spv.typesConstsVars);
                        }
                        spv.emit(spv::OpSelect, {dstTy, r, src, oneV, zeroV}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = dstTy;
                    } else if (isFloatSpvType(dstTy) && (sSc == uintTy) && sCnt == dCnt) {
                        uint32_t r = spv.allocId();
                        spv::Op cop = (cname.find(".s.") != std::string::npos) ? spv::OpConvertSToF : spv::OpConvertUToF;
                        spv.emit(cop, {dstTy, r, src}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = dstTy;
                    } else if ((dSc == uintTy) && isFloatSpvType(srcTy) && sCnt == dCnt) {
                        uint32_t r = spv.allocId();
                        spv::Op cop = (cname.find(".s.") != std::string::npos) ? spv::OpConvertFToS : spv::OpConvertFToU;
                        spv.emit(cop, {dstTy, r, src}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = dstTy;
                    } else {
                        valToSpv[inst.valueId] = coerceVal(inst.ops[0], dstTy);
                        valToSpvType[inst.valueId] = dstTy;
                    }
                } else if (cname.find("air.any.") == 0 && !inst.ops.empty()) {
                    uint32_t srcTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : boolTy;
                    uint32_t src   = getValOrZero(inst.ops[0], srcTy);
                    if (srcTy == v2bTy || srcTy == v3bTy || srcTy == v4bTy) {
                        uint32_t r = spv.allocId();
                        spv.emit(spv::OpAny, {boolTy, r, src}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = boolTy;
                    } else {
                        valToSpv[inst.valueId] = coerceVal(inst.ops[0], boolTy);
                        valToSpvType[inst.valueId] = boolTy;
                    }
                } else if (cname.find("air.all.") == 0 && !inst.ops.empty()) {
                    uint32_t srcTy = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : boolTy;
                    uint32_t src   = getValOrZero(inst.ops[0], srcTy);
                    if (srcTy == v2bTy || srcTy == v3bTy || srcTy == v4bTy) {
                        uint32_t r = spv.allocId();
                        spv.emit(spv::OpAll, {boolTy, r, src}, spv.functions);
                        valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = boolTy;
                    } else {
                        valToSpv[inst.valueId] = coerceVal(inst.ops[0], boolTy);
                        valToSpvType[inst.valueId] = boolTy;
                    }
                } else if ((cname.find("air.fast_fmax") == 0 || cname.find("air.fmax") == 0 || cname.find("llvm.maxnum") == 0) && inst.ops.size() >= 2) {
                    emitGlslBinary(GLSLstd450FMax, 0, 1);
                } else if ((cname.find("air.fast_fmin") == 0 || cname.find("air.fmin") == 0 || cname.find("llvm.minnum") == 0) && inst.ops.size() >= 2) {
                    emitGlslBinary(GLSLstd450FMin, 0, 1);
                } else if ((cname.find("air.fast_pow") == 0 || cname.find("llvm.pow") == 0) && inst.ops.size() >= 2) {
                    emitGlslBinary(GLSLstd450Pow, 0, 1);
                } else if ((cname.find("air.fast_sqrt") == 0 || cname.find("air.sqrt") == 0 || cname.find("llvm.sqrt") == 0) && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Sqrt, 0);
                } else if (cname.find("air.fast_rsqrt") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450InverseSqrt, 0);
                } else if ((cname.find("air.fast_fabs") == 0 || cname.find("llvm.fabs") == 0) && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450FAbs, 0);
                } else if (cname.find("air.sign") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450FSign, 0);
                } else if (cname.find("air.fast_sin") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Sin, 0);
                } else if (cname.find("air.fast_cos") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Cos, 0);
                } else if (cname.find("air.fast_exp2") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Exp2, 0);
                } else if (cname.find("air.fast_log2") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Log2, 0);
                } else if (cname.find("air.floor") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Floor, 0);
                } else if (cname.find("air.ceil") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Ceil, 0);
                } else if (cname.find("air.fract") == 0 && !inst.ops.empty()) {
                    emitGlslUnary(GLSLstd450Fract, 0);
                } else if ((cname.find("air.fast_clamp") == 0 || cname.find("air.clamp") == 0) && inst.ops.size() >= 3) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    GLSLstd450 gop = isFloatSpvType(ty)
                                         ? GLSLstd450FClamp
                                         : ((cname.find(".s.") != std::string::npos) ? GLSLstd450SClamp : GLSLstd450UClamp);
                    uint32_t r  = spv.allocId();
                    spv.emit(spv::OpExtInst,
                             {ty, r, glslExt, static_cast<uint32_t>(gop),
                              coerceVal(inst.ops[0], ty),
                              coerceVal(inst.ops[1], ty),
                              coerceVal(inst.ops[2], ty)},
                             spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                } else if (cname.find("air.fast_saturate") == 0 && !inst.ops.empty()) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t sc = f32Ty, cnt = 1;
                    getElemTypeAndCount(ty, sc, cnt);
                    uint32_t oneVal = f1Id;
                    if (cnt > 1) {
                        oneVal = spv.allocId();
                        std::vector<uint32_t> cw = {ty, oneVal};
                        for (uint32_t k = 0; k < cnt; ++k) cw.push_back(f1Id);
                        spv.emit(spv::OpConstantComposite, cw, spv.typesConstsVars);
                    }
                    uint32_t r = spv.allocId();
                    spv.emit(spv::OpExtInst,
                             {ty, r, glslExt, GLSLstd450FClamp,
                              coerceVal(inst.ops[0], ty), getNullConst(ty), oneVal},
                             spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                } else if ((cname.find("air.fma") == 0 || cname.find("llvm.fma") == 0) && inst.ops.size() >= 3) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t r  = spv.allocId();
                    spv.emit(spv::OpExtInst,
                             {ty, r, glslExt, GLSLstd450Fma,
                              coerceVal(inst.ops[0], ty),
                              coerceVal(inst.ops[1], ty),
                              coerceVal(inst.ops[2], ty)},
                             spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                } else if (cname.find("air.mix") == 0 && inst.ops.size() >= 3) {
                    uint32_t ty = (retTy != voidTy) ? retTy : f32Ty;
                    uint32_t r  = spv.allocId();
                    spv.emit(spv::OpExtInst,
                             {ty, r, glslExt, GLSLstd450FMix,
                              coerceVal(inst.ops[0], ty),
                              coerceVal(inst.ops[1], ty),
                              coerceVal(inst.ops[2], ty)},
                             spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = ty;
                } else if (cname.find("air.dot") == 0 && inst.ops.size() >= 2) {
                    uint32_t vty = valToSpvType.count(inst.ops[0]) ? valToSpvType[inst.ops[0]] : v4f32Ty;
                    uint32_t sc = f32Ty, cnt = 4;
                    getElemTypeAndCount(vty, sc, cnt);
                    if (cnt < 2) { vty = v4f32Ty; }
                    uint32_t v0 = (valToSpvType.count(inst.ops[0]) && valToSpvType[inst.ops[0]] == vty) ? getValOrZero(inst.ops[0], vty) : getNullConst(vty);
                    uint32_t v1 = (valToSpvType.count(inst.ops[1]) && valToSpvType[inst.ops[1]] == vty) ? getValOrZero(inst.ops[1], vty) : getNullConst(vty);
                    uint32_t r = spv.allocId();
                    spv.emit(spv::OpDot, {f32Ty, r, v0, v1}, spv.functions);
                    valToSpv[inst.valueId] = r; valToSpvType[inst.valueId] = f32Ty;
                } else if (cname.find("air.sample_texture_2d") == 0 && inst.ops.size() >= 3) {
                    ensureImageTypes(true, false, true);
                    uint32_t imgVar = texMap.count(inst.ops[0]) ? texMap[inst.ops[0]] : 0U;
                    uint32_t smpVar = samplerMap.count(inst.ops[1]) ? samplerMap[inst.ops[1]] : 0U;
                    if (!smpVar && !samplerMap.empty()) smpVar = samplerMap.begin()->second;
                    uint32_t coord  = getValOrZero(inst.ops[2], v2f32Ty);
                    if (imgVar && smpVar) {
                        uint32_t imgId = spv.allocId();
                        uint32_t smpId = spv.allocId();
                        uint32_t siId  = spv.allocId();
                        uint32_t pxId  = spv.allocId();
                        spv.emit(spv::OpLoad, {img2dSampledTy, imgId, imgVar}, spv.functions);
                        // Apply integer texel offset (ops[4]) when non-zero.
                        if (inst.ops.size() >= 5 && valToSpvType.count(inst.ops[4]) &&
                            valToSpvType[inst.ops[4]] == v2u32Ty) {
                            bool offIsZero = false;
                            if (constVecWords.count(inst.ops[4])) {
                                const auto &ow = constVecWords[inst.ops[4]];
                                offIsZero = (ow.size() >= 2 && ow[0] == 0U && ow[1] == 0U);
                            }
                            if (!offIsZero) {
                                bool unnorm = (constIntValues.count(inst.ops[3]) && constIntValues[inst.ops[3]] != 0U);
                                uint32_t offVal = getValOrZero(inst.ops[4], v2u32Ty);
                                uint32_t offF = spv.allocId();
                                spv.emit(spv::OpConvertSToF, {v2f32Ty, offF, offVal}, spv.functions);
                                if (!unnorm) {
                                    ensureImageQueryCap();
                                    uint32_t szU = spv.allocId();
                                    uint32_t szF = spv.allocId();
                                    uint32_t uvOff = spv.allocId();
                                    spv.emit(spv::OpImageQuerySizeLod, {v2u32Ty, szU, imgId, c0Id}, spv.functions);
                                    spv.emit(spv::OpConvertUToF, {v2f32Ty, szF, szU}, spv.functions);
                                    spv.emit(spv::OpFDiv, {v2f32Ty, uvOff, offF, szF}, spv.functions);
                                    offF = uvOff;
                                }
                                uint32_t adjCoord = spv.allocId();
                                spv.emit(spv::OpFAdd, {v2f32Ty, adjCoord, coord, offF}, spv.functions);
                                coord = adjCoord;
                            }
                        }
                        spv.emit(spv::OpLoad, {samplerTy, smpId, smpVar}, spv.functions);
                        spv.emit(spv::OpSampledImage, {sampledImg2dTy, siId, imgId, smpId}, spv.functions);
                        if (opts.stage == NvAirStage::Fragment) {
                            spv.emit(spv::OpImageSampleImplicitLod, {v4f32Ty, pxId, siId, coord}, spv.functions);
                        } else {
                            spv.emit(spv::OpImageSampleExplicitLod,
                                     {v4f32Ty, pxId, siId, coord, spv::ImageOperandsLodMask, getNullConst(f32Ty)},
                                     spv.functions);
                        }
                        compositePairMap[inst.valueId] = {pxId, c0Id};
                        valToSpv[inst.valueId]         = pxId;
                        valToSpvType[inst.valueId]     = v4f32Ty;
                    } else if (inst.valueId != 0U) {
                        uint32_t z = getNullConst(v4f32Ty);
                        compositePairMap[inst.valueId] = {z, c0Id};
                        valToSpv[inst.valueId]         = z;
                        valToSpvType[inst.valueId]     = v4f32Ty;
                    }
                } else if (cname.find("air.read_texture_2d") == 0 && inst.ops.size() >= 2) {
                    ensureImageTypes(true, false, true);
                    uint32_t imgVar = texMap.count(inst.ops[0]) ? texMap[inst.ops[0]] : 0U;
                    // AIR passes (tex, read_sampler, coord, offset, lod, ...) when >=3 args
                    uint32_t coordOp = (inst.ops.size() >= 3 &&
                                        (!valToSpvType.count(inst.ops[1]) || valToSpvType[inst.ops[1]] == uintTy))
                                           ? inst.ops[2]
                                           : inst.ops[1];
                    uint32_t cTy = valToSpvType.count(coordOp) ? valToSpvType[coordOp] : 0U;
                    uint32_t coord = 0U;
                    if (cTy == v2u32Ty) {
                        coord = getValOrZero(coordOp, v2u32Ty);
                    } else if (cTy == v2f32Ty) {
                        uint32_t fcoord = getValOrZero(coordOp, v2f32Ty);
                        coord = spv.allocId();
                        spv.emit(spv::OpConvertFToU, {v2u32Ty, coord, fcoord}, spv.functions);
                    } else {
                        coord = coerceVal(coordOp, v2u32Ty);
                        if (coord == 0U || (cTy == uintTy && coordOp != 0U)) {
                            coord = getNullConst(v2u32Ty);
                        }
                    }
                    uint32_t lodId = (inst.ops.size() >= 5 && valToSpvType.count(inst.ops[4]) &&
                                      valToSpvType[inst.ops[4]] == uintTy)
                                         ? getValOrZero(inst.ops[4], uintTy)
                                         : c0Id;
                    if (imgVar) {
                        uint32_t imgId = spv.allocId();
                        uint32_t pxId  = spv.allocId();
                        spv.emit(spv::OpLoad, {img2dSampledTy, imgId, imgVar}, spv.functions);
                        spv.emit(spv::OpImageFetch, {v4f32Ty, pxId, imgId, coord, 0x02U /*Lod*/, lodId}, spv.functions);
                        compositePairMap[inst.valueId] = {pxId, c0Id};
                        valToSpv[inst.valueId]         = pxId;
                        valToSpvType[inst.valueId]     = v4f32Ty;
                    }
                } else if (cname.find("air.write_texture_2d") == 0 && inst.ops.size() >= 3) {
                    ensureImageTypes(false, true, false);
                    uint32_t imgVar = texMap.count(inst.ops[0]) ? texMap[inst.ops[0]] : 0U;
                    if (imgVar && texKindMap[inst.ops[0]] == 2U) {
                        uint32_t imgId = spv.allocId();
                        uint32_t coord = coerceVal(inst.ops[1], v2u32Ty);
                        uint32_t texel = coerceVal(inst.ops[2], v4f32Ty);
                        spv.emit(spv::OpLoad, {img2dStorageTy, imgId, imgVar}, spv.functions);
                        spv.emit(spv::OpImageWrite, {imgId, coord, texel}, spv.functions);
                    }
                } else if ((cname.find("air.get_width_texture_2d") == 0 || cname.find("air.get_height_texture_2d") == 0) &&
                           !inst.ops.empty()) {
                    uint32_t imgVar = texMap.count(inst.ops[0]) ? texMap[inst.ops[0]] : 0U;
                    uint32_t res = c0Id;
                    if (imgVar) {
                        ensureImageQueryCap();
                        uint32_t isStorage = (texKindMap[inst.ops[0]] == 2U);
                        ensureImageTypes(!isStorage, isStorage, false);
                        uint32_t imgTy = isStorage ? img2dStorageTy : img2dSampledTy;
                        uint32_t imgId = spv.allocId();
                        uint32_t szVec = spv.allocId();
                        spv.emit(spv::OpLoad, {imgTy, imgId, imgVar}, spv.functions);
                        if (isStorage) {
                            spv.emit(spv::OpImageQuerySize, {v2u32Ty, szVec, imgId}, spv.functions);
                        } else {
                            spv.emit(spv::OpImageQuerySizeLod, {v2u32Ty, szVec, imgId, c0Id}, spv.functions);
                        }
                        res = spv.allocId();
                        uint32_t comp = (cname.find("get_height") != std::string::npos) ? 1U : 0U;
                        spv.emit(spv::OpCompositeExtract, {uintTy, res, szVec, comp}, spv.functions);
                    }
                    valToSpv[inst.valueId]     = res;
                    valToSpvType[inst.valueId] = uintTy;
                } else if (cname == "air.wg.barrier") {
                    uint32_t scope = spv.allocId();
                    uint32_t sem   = spv.allocId();
                    spv.emit(spv::OpConstant, {uintTy, scope, 2U}, spv.typesConstsVars); // Workgroup
                    spv.emit(spv::OpConstant, {uintTy, sem, 0x108U}, spv.typesConstsVars); // AcquireRelease | WorkgroupMemory
                    spv.emit(spv::OpControlBarrier, {scope, scope, sem}, spv.functions);
                } else if (cname == "air.discard_fragment" && opts.stage == NvAirStage::Fragment) {
                    spv.emit(spv::OpKill, {}, spv.functions);
                    terminated = true;
                } else if (cname.find("normalize_function_constant_predicate") != std::string::npos && !inst.ops.empty()) {
                    uint32_t v   = coerceVal(inst.ops[0], uintTy);
                    uint32_t cmp = spv.allocId();
                    uint32_t sel = spv.allocId();
                    spv.emit(spv::OpINotEqual, {boolTy, cmp, v, c0Id}, spv.functions);
                    spv.emit(spv::OpSelect, {uintTy, sel, cmp, c1Id, c0Id}, spv.functions);
                    valToSpv[inst.valueId]     = sel;
                    valToSpvType[inst.valueId] = uintTy;
                } else if (cname.find("9coreimage7sampler5coordEv") != std::string::npos && !inst.ops.empty()) {
                    uint32_t rootPtr = localGepField.count(inst.ops[0]) ? localGepField[inst.ops[0]].first : inst.ops[0];
                    uint32_t cId = allocaCoordVal.count(rootPtr) ? allocaCoordVal[rootPtr] : getNullConst(v2f32Ty);
                    valToSpv[inst.valueId]     = cId;
                    valToSpvType[inst.valueId] = v2f32Ty;
                } else if (cname.find("6sampleE") != std::string::npos &&
                           cname.find("7samplerE") != std::string::npos &&
                           inst.ops.size() >= 3) {
                    // C++ wrapper helper like _MPSGaussianBlurTexture::sample(metal::sampler, float2)
                    ensureImageTypes(true, false, true);
                    uint32_t rootPtr = localGepField.count(inst.ops[0]) ? localGepField[inst.ops[0]].first : inst.ops[0];
                    uint32_t imgVar = allocaTexVar.count(rootPtr) ? allocaTexVar[rootPtr] : (texMap.empty() ? 0U : texMap.begin()->second);
                    uint32_t smpVar = samplerMap.count(inst.ops[1]) ? samplerMap[inst.ops[1]] : (allocaSmpVar.count(rootPtr) ? allocaSmpVar[rootPtr] : (samplerMap.empty() ? 0U : samplerMap.begin()->second));
                    // Scan operands for the float2 UV coordinate (RenderBox passes extra flags structs
                    // before the float2 coord, whereas MPS passes it directly at ops[2]).
                    uint32_t coord = 0U;
                    if (valToSpvType.count(inst.ops[2]) && valToSpvType[inst.ops[2]] == v2f32Ty) {
                        coord = getValOrZero(inst.ops[2], v2f32Ty);
                    } else {
                        for (size_t oi = 1; oi < inst.ops.size(); ++oi) {
                            if (valToSpvType.count(inst.ops[oi]) && valToSpvType[inst.ops[oi]] == v2f32Ty) {
                                coord = getValOrZero(inst.ops[oi], v2f32Ty);
                                break;
                            }
                        }
                        if (!coord) coord = getNullConst(v2f32Ty);
                    }
                    if (imgVar && smpVar) {
                        uint32_t imgId = spv.allocId();
                        uint32_t smpId = spv.allocId();
                        uint32_t siId  = spv.allocId();
                        uint32_t pxId  = spv.allocId();
                        spv.emit(spv::OpLoad, {img2dSampledTy, imgId, imgVar}, spv.functions);
                        spv.emit(spv::OpLoad, {samplerTy, smpId, smpVar}, spv.functions);
                        spv.emit(spv::OpSampledImage, {sampledImg2dTy, siId, imgId, smpId}, spv.functions);
                        if (opts.stage == NvAirStage::Fragment) {
                            spv.emit(spv::OpImageSampleImplicitLod, {v4f32Ty, pxId, siId, coord}, spv.functions);
                        } else {
                            spv.emit(spv::OpImageSampleExplicitLod,
                                     {v4f32Ty, pxId, siId, coord, spv::ImageOperandsLodMask, getNullConst(f32Ty)},
                                     spv.functions);
                        }
                        valToSpv[inst.valueId]     = pxId;
                        valToSpvType[inst.valueId] = v4f32Ty;
                    } else if (inst.valueId != 0U) {
                        valToSpv[inst.valueId]     = getNullConst(v4f32Ty);
                        valToSpvType[inst.valueId] = v4f32Ty;
                    }
                } else if (cname.find("9coreimage7sampler6sampleE") != std::string::npos && inst.ops.size() >= 2) {
                    ensureImageTypes(true, false, true);
                    uint32_t rootPtr = localGepField.count(inst.ops[0]) ? localGepField[inst.ops[0]].first : inst.ops[0];
                    uint32_t imgVar = allocaTexVar.count(rootPtr) ? allocaTexVar[rootPtr] : (texMap.empty() ? 0U : texMap.begin()->second);
                    uint32_t smpVar = allocaSmpVar.count(rootPtr) ? allocaSmpVar[rootPtr] : (samplerMap.empty() ? 0U : samplerMap.begin()->second);
                    uint32_t coord  = getValOrZero(inst.ops[1], v2f32Ty);
                    if (imgVar && smpVar) {
                        uint32_t imgId = spv.allocId();
                        uint32_t smpId = spv.allocId();
                        uint32_t siId  = spv.allocId();
                        uint32_t pxId  = spv.allocId();
                        spv.emit(spv::OpLoad, {img2dSampledTy, imgId, imgVar}, spv.functions);
                        spv.emit(spv::OpLoad, {samplerTy, smpId, smpVar}, spv.functions);
                        spv.emit(spv::OpSampledImage, {sampledImg2dTy, siId, imgId, smpId}, spv.functions);
                        if (opts.stage == NvAirStage::Fragment) {
                            spv.emit(spv::OpImageSampleImplicitLod, {v4f32Ty, pxId, siId, coord}, spv.functions);
                        } else {
                            spv.emit(spv::OpImageSampleExplicitLod,
                                     {v4f32Ty, pxId, siId, coord, spv::ImageOperandsLodMask, getNullConst(f32Ty)},
                                     spv.functions);
                        }
                        valToSpv[inst.valueId]     = pxId;
                        valToSpvType[inst.valueId] = v4f32Ty;
                    } else if (inst.valueId != 0U) {
                        valToSpv[inst.valueId]     = getNullConst(v4f32Ty);
                        valToSpvType[inst.valueId] = v4f32Ty;
                    }
                } else if (inst.valueId != 0U && retTy != voidTy) {
                    valToSpv[inst.valueId]     = getNullConst(retTy);
                    valToSpvType[inst.valueId] = retTy;
                }
            } else if (inst.opcode == 11 && !inst.ops.empty()) { // BR (use pre-planned structured CFG + trampolines)
                emitBranchTerm(bbTerm[bb]);
                terminated = true;
            } else if (inst.opcode == 10) { // RET
                if ((opts.stage == NvAirStage::Vertex || opts.stage == NvAirStage::Fragment) && !inst.ops.empty()) {
                    uint32_t retId = inst.ops[0];
                    uint32_t rTy   = valToSpvType.count(retId) ? valToSpvType[retId] : v4f32Ty;
                    uint32_t rVal  = getValOrZero(retId, rTy);
                    if (stageOuts.size() == 1U && rTy == stageOuts[0].spvTy) {
                        spv.emit(spv::OpStore, {stageOuts[0].varId, rVal}, spv.functions);
                    } else if (stageOuts.size() >= 1U) {
                        for (uint32_t s = 0; s < stageOuts.size(); ++s) {
                            if (rTy == stageOuts[s].spvTy && s == 0) {
                                spv.emit(spv::OpStore, {stageOuts[s].varId, rVal}, spv.functions);
                            } else if (structFieldSpvTys.count(rTy) && s < structFieldSpvTys[rTy].size()) {
                                uint32_t ext = spv.allocId();
                                uint32_t fTy = structFieldSpvTys[rTy][s];
                                spv.emit(spv::OpCompositeExtract, {fTy, ext, rVal, s}, spv.functions);
                                if (fTy == stageOuts[s].spvTy) {
                                    spv.emit(spv::OpStore, {stageOuts[s].varId, ext}, spv.functions);
                                }
                            }
                        }
                    }
                }
                spv.emit(spv::OpReturn, {}, spv.functions);
                terminated = true;
            }
        }
        if (!terminated) {
            emitBranchTerm(bbTerm[bb]);
        }
    }

    for (const auto &pp : pendingPhiPatches) {
        auto itSpv = valToSpv.find(pp.llvmValId);
        auto itTy  = valToSpvType.find(pp.llvmValId);
        uint32_t resolved = (itSpv != valToSpv.end() && itSpv->second != 0U &&
                             itTy != valToSpvType.end() && itTy->second == pp.spvTy)
                                ? itSpv->second
                                : getNullConst(pp.spvTy);
        spv.functions[pp.wordIdx] = resolved;
    }

    spv.emit(spv::OpFunctionEnd, {}, spv.functions);
    spirvOut = spv.finalize();
    return true;
}

bool buildStitchedParsedModule(const NvAirStitchGraphSpec &graph,
                               ParsedBitcodeModule &outMod,
                               NvAirEntryOptions &outOpts,
                               std::string *errOut) {
    if (graph.nodes.empty()) {
        if (errOut) *errOut = "Stitched graph has no function nodes";
        return false;
    }

    struct ParsedNode {
        ParsedBitcodeModule mod;
        const LlvmFunction *fn {nullptr};
    };
    std::vector<ParsedNode> pnodes(graph.nodes.size());
    for (size_t k = 0; k < graph.nodes.size(); ++k) {
        const auto &ns = graph.nodes[k];
        if (ns.isEarlyReturn) continue;
        if (ns.bitcode.size() < 4U) {
            if (errOut) *errOut = "Missing bitcode for stitched node: " + ns.fnName;
            return false;
        }
        const uint8_t *bc = ns.bitcode.data();
        size_t bcSz = ns.bitcode.size();
        if (bcSz >= 20U && rd32le(bc) == 0x0B17C0DEU) {
            uint32_t wOff = rd32le(bc + 8U);
            uint32_t wSz  = rd32le(bc + 12U);
            if (wOff < bcSz && wSz >= 4U && static_cast<size_t>(wOff) + static_cast<size_t>(wSz) <= bcSz) {
                bc   += wOff;
                bcSz  = wSz;
            }
        }
        BitcodeParser parser(bc, bcSz);
        if (!parser.parse(pnodes[k].mod, errOut)) return false;
        for (const auto &fn : pnodes[k].mod.functions) {
            if (!fn.isProto && (ns.fnName.empty() || fn.name == ns.fnName)) {
                pnodes[k].fn = &fn;
                break;
            }
        }
        if (!pnodes[k].fn) {
            for (const auto &fn : pnodes[k].mod.functions) {
                if (!fn.isProto) { pnodes[k].fn = &fn; break; }
            }
        }
        if (!pnodes[k].fn) {
            if (errOut) *errOut = "Stitched function not found in node bitcode: " + ns.fnName;
            return false;
        }
    }

    // Reserve Void / uint32 base types? Copy recursively on demand via per-node memoization
    std::vector<std::unordered_map<uint32_t, uint32_t>> typeMaps(pnodes.size());
    std::function<uint32_t(size_t, uint32_t)> remapType = [&](size_t nIdx, uint32_t srcTid) -> uint32_t {
        if (srcTid == 0U && pnodes[nIdx].mod.types.empty()) return 0U;
        auto it = typeMaps[nIdx].find(srcTid);
        if (it != typeMaps[nIdx].end()) return it->second;
        if (srcTid >= pnodes[nIdx].mod.types.size()) return 0U;
        // Allocate slot first to prevent cycles
        uint32_t dstTid = static_cast<uint32_t>(outMod.types.size());
        outMod.types.push_back(LlvmType {});
        typeMaps[nIdx][srcTid] = dstTid;

        LlvmType cp = pnodes[nIdx].mod.types[srcTid];
        if (cp.elemType != 0U || !pnodes[nIdx].mod.types.empty()) {
            if (cp.kind == LlvmTypeKind::Ptr || cp.kind == LlvmTypeKind::Vector || cp.kind == LlvmTypeKind::Array) {
                cp.elemType = remapType(nIdx, cp.elemType);
            }
        }
        if (cp.kind == LlvmTypeKind::Function) {
            cp.retType = remapType(nIdx, cp.retType);
            for (uint32_t &pt : cp.paramTypes) pt = remapType(nIdx, pt);
        } else if (cp.kind == LlvmTypeKind::Struct) {
            for (uint32_t &ft : cp.paramTypes) ft = remapType(nIdx, ft);
        }
        outMod.types[dstTid] = std::move(cp);
        return dstTid;
    };

    // Ensure at least one Void, i32, ptr(addrspace 2), and <2 x i32> fallback type
    LlvmType i32Fallback {};
    i32Fallback.kind = LlvmTypeKind::Int;
    i32Fallback.bits = 32U;
    uint32_t i32FallbackTid = static_cast<uint32_t>(outMod.types.size());
    outMod.types.push_back(i32Fallback);

    LlvmType v2i32Fallback {};
    v2i32Fallback.kind = LlvmTypeKind::Vector;
    v2i32Fallback.elemType = i32FallbackTid;
    v2i32Fallback.numElems = 2U;
    uint32_t v2i32FallbackTid = static_cast<uint32_t>(outMod.types.size());
    outMod.types.push_back(v2i32Fallback);

    LlvmType bufPtrFallback {};
    bufPtrFallback.kind = LlvmTypeKind::Ptr;
    bufPtrFallback.elemType = i32FallbackTid;
    bufPtrFallback.addrSpace = 2U;
    uint32_t bufPtrFallbackTid = static_cast<uint32_t>(outMod.types.size());
    outMod.types.push_back(bufPtrFallback);

    // Helper: detect texture usage (write/read/sample) of arg index a inside node k
    auto detectTexArgKind = [&](size_t k, uint32_t argIdx) -> AirParamKind {
        const auto &pm = pnodes[k].mod;
        const auto *pf = pnodes[k].fn;
        if (!pf) return AirParamKind::TextureSample;
        uint32_t argVid = pf->firstArgValId + argIdx;
        std::unordered_map<uint32_t, std::string> protoNames;
        for (const auto &fn : pm.functions) {
            if (fn.isProto) protoNames[fn.valueId] = fn.name;
        }
        // Check metadata first
        for (const auto &am : pf->airParams) {
            if (am.argIndex == argIdx &&
                (am.kind == AirParamKind::TextureWrite || am.kind == AirParamKind::TextureRead ||
                 am.kind == AirParamKind::TextureSample)) {
                return am.kind;
            }
        }
        for (const auto &inst : pf->insts) {
            if (inst.opcode == 34 && !inst.ops.empty()) {
                auto itN = protoNames.find(inst.extra);
                if (itN == protoNames.end()) continue;
                bool usesArg = false;
                for (uint32_t op : inst.ops) if (op == argVid) { usesArg = true; break; }
                if (!usesArg) continue;
                if (itN->second.find("air.write_texture_") == 0) return AirParamKind::TextureWrite;
                if (itN->second.find("air.read_texture_") == 0)  return AirParamKind::TextureRead;
                if (itN->second.find("air.sample_texture_") == 0) return AirParamKind::TextureSample;
            }
        }
        return AirParamKind::TextureSample;
    };

    // Determine stitched entry inputs across graph nodes
    std::vector<uint32_t> entryParamTypes;
    std::vector<AirParamMeta> entryAirParams;
    std::vector<bool> entryParamSet;

    uint32_t tidEntryIdx = UINT32_MAX;
    std::unordered_map<uint32_t, uint32_t> bufEntryIdxByBind;
    std::unordered_map<uint64_t, uint32_t> texEntryIdxByKey; // (kind << 32) | bind
    std::unordered_map<uint32_t, uint32_t> sampEntryIdxByBind;

    // First handle traditional InputNode indices (public stitched API)
    uint32_t maxInputIdx = 0U;
    bool hasAnyInput = false;
    for (const auto &ns : graph.nodes) {
        if (ns.isEarlyReturn) continue;
        for (const auto &a : ns.args) {
            if (a.kind == NvAirStitchArgKind::Input) {
                if (!hasAnyInput || a.index > maxInputIdx) maxInputIdx = a.index;
                hasAnyInput = true;
            }
        }
    }
    if (hasAnyInput) {
        uint32_t n = maxInputIdx + 1U;
        entryParamTypes.resize(n, i32FallbackTid);
        entryAirParams.resize(n);
        entryParamSet.resize(n, false);
    }

    auto allocEntryParam = [&](uint32_t tyId, const AirParamMeta &meta) -> uint32_t {
        uint32_t idx = static_cast<uint32_t>(entryParamTypes.size());
        entryParamTypes.push_back(tyId);
        AirParamMeta m = meta;
        m.argIndex = idx;
        entryAirParams.push_back(std::move(m));
        entryParamSet.push_back(true);
        return idx;
    };

    for (size_t k = 0; k < graph.nodes.size(); ++k) {
        const auto &ns = graph.nodes[k];
        if (ns.isEarlyReturn) continue;
        const auto &pm = pnodes[k].mod;
        const auto *pf = pnodes[k].fn;
        std::unordered_map<uint32_t, AirParamMeta> srcMetaByArg;
        for (const auto &am : pf->airParams) srcMetaByArg[am.argIndex] = am;

        std::vector<uint32_t> emptyParams;
        const auto &srcPtypes = (pf->typeId < pm.types.size() && pm.types[pf->typeId].kind == LlvmTypeKind::Function)
                                    ? pm.types[pf->typeId].paramTypes
                                    : emptyParams;
        for (size_t a = 0; a < ns.args.size(); ++a) {
            const auto &arg = ns.args[a];
            if (arg.kind == NvAirStitchArgKind::Input) {
                uint32_t inIdx = arg.index;
                if (inIdx >= entryParamTypes.size() || entryParamSet[inIdx]) continue;
                entryParamSet[inIdx] = true;
                entryParamTypes[inIdx] = (a < srcPtypes.size()) ? remapType(k, srcPtypes[a]) : i32FallbackTid;
                if (srcMetaByArg.count(static_cast<uint32_t>(a))) {
                    entryAirParams[inIdx] = srcMetaByArg[static_cast<uint32_t>(a)];
                    entryAirParams[inIdx].argIndex = inIdx;
                }
            } else if (arg.kind == NvAirStitchArgKind::ThreadPosInGrid) {
                if (tidEntryIdx == UINT32_MAX) {
                    AirParamMeta m;
                    m.kind = AirParamKind::ThreadPosInGrid;
                    tidEntryIdx = allocEntryParam(v2i32FallbackTid, m);
                }
            } else if (arg.kind == NvAirStitchArgKind::BufferAddress) {
                if (!bufEntryIdxByBind.count(arg.index)) {
                    AirParamMeta m;
                    m.kind = AirParamKind::Buffer;
                    m.locationIndex = arg.index;
                    m.addrSpace = 2U;
                    bufEntryIdxByBind[arg.index] = allocEntryParam(bufPtrFallbackTid, m);
                }
            } else if (arg.kind == NvAirStitchArgKind::Texture) {
                AirParamKind tk = detectTexArgKind(k, static_cast<uint32_t>(a));
                uint64_t key = (static_cast<uint64_t>(tk) << 32) | static_cast<uint64_t>(arg.index);
                if (!texEntryIdxByKey.count(key)) {
                    uint32_t pt = (a < srcPtypes.size()) ? remapType(k, srcPtypes[a]) : bufPtrFallbackTid;
                    AirParamMeta m;
                    m.kind = tk;
                    m.locationIndex = arg.index;
                    texEntryIdxByKey[key] = allocEntryParam(pt, m);
                }
            } else if (arg.kind == NvAirStitchArgKind::Sampler) {
                if (!sampEntryIdxByBind.count(arg.index)) {
                    uint32_t pt = (a < srcPtypes.size()) ? remapType(k, srcPtypes[a]) : bufPtrFallbackTid;
                    AirParamMeta m;
                    m.kind = AirParamKind::Sampler;
                    m.locationIndex = arg.index;
                    sampEntryIdxByBind[arg.index] = allocEntryParam(pt, m);
                }
            }
        }
    }
    uint32_t numEntryInputs = static_cast<uint32_t>(entryParamTypes.size());

    // Build return type from outputNode
    uint32_t outNodeIdx = (graph.outputNodeIndex < graph.nodes.size())
                              ? graph.outputNodeIndex
                              : static_cast<uint32_t>(graph.nodes.size() - 1U);
    while (outNodeIdx > 0 && graph.nodes[outNodeIdx].isEarlyReturn) --outNodeIdx;
    const auto &outPmod = pnodes[outNodeIdx].mod;
    const auto *outPfn  = pnodes[outNodeIdx].fn;
    uint32_t entryRetTid = i32FallbackTid;
    if (outPfn && outPfn->typeId < outPmod.types.size() && outPmod.types[outPfn->typeId].kind == LlvmTypeKind::Function) {
        entryRetTid = remapType(outNodeIdx, outPmod.types[outPfn->typeId].retType);
    }
    LlvmType entryFnTy;
    entryFnTy.kind       = LlvmTypeKind::Function;
    entryFnTy.retType    = entryRetTid;
    entryFnTy.paramTypes = entryParamTypes;
    uint32_t entryFnTid = static_cast<uint32_t>(outMod.types.size());
    outMod.types.push_back(std::move(entryFnTy));

    // Reassign clean location indices across merged inputs (unless preserveResourceBindings==true for SPI graphs)
    uint32_t nextInLoc = 0, nextTexLoc = 0, nextSmpLoc = 0, nextBufLoc = 0;
    LlvmFunction entryFn;
    entryFn.name   = graph.outputFnName.empty() ? "stitched_main" : graph.outputFnName;
    entryFn.typeId = entryFnTid;
    if (outPfn) entryFn.airOutputs = outPfn->airOutputs;
    for (uint32_t i = 0; i < numEntryInputs; ++i) {
        if (entryAirParams[i].kind == AirParamKind::Unknown) continue;
        AirParamMeta am = entryAirParams[i];
        am.argIndex = i;
        if (!graph.preserveResourceBindings) {
            if (am.kind == AirParamKind::VertexInput || am.kind == AirParamKind::StageIn) am.locationIndex = nextInLoc++;
            else if (am.kind == AirParamKind::TextureSample || am.kind == AirParamKind::TextureRead ||
                     am.kind == AirParamKind::TextureWrite) am.locationIndex = nextTexLoc++;
            else if (am.kind == AirParamKind::Sampler) am.locationIndex = nextSmpLoc++;
            else if (am.kind == AirParamKind::Buffer) am.locationIndex = nextBufLoc++;
        }
        entryFn.airParams.push_back(std::move(am));
    }

    // Populate globals & prototype functions in outMod cleanly
    uint32_t nextModVid = 0;
    std::vector<std::unordered_map<uint32_t, uint32_t>> valMaps(pnodes.size());
    for (size_t k = 0; k < pnodes.size(); ++k) {
        if (graph.nodes[k].isEarlyReturn) continue;
        for (const auto &gv : pnodes[k].mod.globals) {
            LlvmGlobalVar dstGv = gv;
            dstGv.valueId = nextModVid++;
            dstGv.typeId  = remapType(k, gv.typeId);
            dstGv.initValId = 0U;
            valMaps[k][gv.valueId] = dstGv.valueId;
            outMod.globals.push_back(dstGv);
        }
        for (const auto &fcm : pnodes[k].mod.funcConsts) {
            AirFuncConstMeta fc = fcm;
            if (valMaps[k].count(fcm.initGlobalValId)) fc.initGlobalValId = valMaps[k][fcm.initGlobalValId];
            outMod.funcConsts.push_back(std::move(fc));
        }
    }

    std::unordered_map<std::string, uint32_t> protoIdByName;
    for (size_t k = 0; k < pnodes.size(); ++k) {
        if (graph.nodes[k].isEarlyReturn) continue;
        for (const auto &fn : pnodes[k].mod.functions) {
            if (!fn.isProto) continue;
            auto it = protoIdByName.find(fn.name);
            if (it != protoIdByName.end()) {
                valMaps[k][fn.valueId] = it->second;
            } else {
                LlvmFunction pfn;
                pfn.name    = fn.name;
                pfn.valueId = nextModVid++;
                pfn.typeId  = remapType(k, fn.typeId);
                pfn.isProto = true;
                valMaps[k][fn.valueId] = pfn.valueId;
                protoIdByName[fn.name] = pfn.valueId;
                outMod.functions.push_back(std::move(pfn));
            }
        }
    }

    entryFn.valueId         = nextModVid++;
    outMod.nextModValId     = nextModVid;
    entryFn.firstArgValId   = nextModVid;
    uint32_t curValId       = entryFn.firstArgValId + numEntryInputs;
    entryFn.firstConstValId = curValId;

    auto remapConstsVec = [&](size_t k, const std::vector<LlvmConst> &srcConsts, uint32_t fallbackStartVid) {
        for (size_t i = 0; i < srcConsts.size(); ++i) {
            const auto &c = srcConsts[i];
            uint32_t srcVid = (c.valueId != 0U) ? c.valueId : (fallbackStartVid + static_cast<uint32_t>(i));
            LlvmConst nc = c;
            nc.valueId = curValId++;
            nc.typeId  = remapType(k, c.typeId);
            valMaps[k][srcVid] = nc.valueId;
            entryFn.consts.push_back(std::move(nc));
        }
        // Second pass to fix aggElems referencing module/fn constants
        size_t base = entryFn.consts.size() - srcConsts.size();
        for (size_t i = 0; i < srcConsts.size(); ++i) {
            for (uint32_t &ae : entryFn.consts[base + i].aggElems) {
                if (valMaps[k].count(ae)) ae = valMaps[k][ae];
            }
        }
    };
    for (size_t k = 0; k < pnodes.size(); ++k) {
        if (graph.nodes[k].isEarlyReturn || !pnodes[k].fn) continue;
        const auto &pm = pnodes[k].mod;
        uint32_t modCStart = static_cast<uint32_t>(pm.globals.size() + pm.functions.size());
        remapConstsVec(k, pm.modConsts, modCStart);
        remapConstsVec(k, pnodes[k].fn->consts, pnodes[k].fn->firstConstValId);
    }

    // Helper: compute byte size of a type in outMod (Metal constant address space: vec3 -> 16B stride)
    std::function<uint32_t(uint32_t)> outTypeSizeBytes = [&](uint32_t tid) -> uint32_t {
        if (tid >= outMod.types.size()) return 4U;
        const LlvmType &t = outMod.types[tid];
        if (t.kind == LlvmTypeKind::Float) return std::max<uint32_t>(2U, t.bits / 8U);
        if (t.kind == LlvmTypeKind::Int)   return std::max<uint32_t>(1U, (t.bits + 7U) / 8U);
        if (t.kind == LlvmTypeKind::Ptr)   return 8U;
        if (t.kind == LlvmTypeKind::Vector) {
            uint32_t es = outTypeSizeBytes(t.elemType);
            uint32_t ne = (t.numElems == 3U) ? 4U : t.numElems;
            return es * std::max<uint32_t>(1U, ne);
        }
        if (t.kind == LlvmTypeKind::Array) {
            return outTypeSizeBytes(t.elemType) * std::max<uint32_t>(1U, t.numElems);
        }
        if (t.kind == LlvmTypeKind::Struct) {
            uint32_t off = 0U;
            for (uint32_t ft : t.paramTypes) {
                uint32_t fs = outTypeSizeBytes(ft);
                uint32_t al = (t.isPacked || fs == 0) ? 1U : std::min<uint32_t>(16U, fs);
                if (al > 1U && (off % al) != 0U) off += al - (off % al);
                off += fs;
            }
            return std::max<uint32_t>(4U, off);
        }
        return 4U;
    };

    auto makeConstU32 = [&](uint32_t v) -> uint32_t {
        LlvmConst c;
        c.valueId = curValId++;
        c.typeId  = i32FallbackTid;
        c.isInt   = true;
        c.intVal  = v;
        entryFn.consts.push_back(c);
        return c.valueId;
    };

    auto makeNullConst = [&](uint32_t tid) -> uint32_t {
        LlvmConst c;
        c.valueId = curValId++;
        c.typeId  = tid;
        c.isNull  = true;
        entryFn.consts.push_back(c);
        return c.valueId;
    };

    std::function<uint32_t(uint32_t, uint32_t, uint32_t, uint32_t)> emitBufLoad =
        [&](uint32_t bufArgVid, uint32_t byteOff, uint32_t tid, uint32_t bbIdx) -> uint32_t {
        if (tid < outMod.types.size()) {
            const LlvmType &t = outMod.types[tid];
            if (t.kind == LlvmTypeKind::Array && t.numElems > 0U && t.numElems <= 16U) {
                uint32_t elemSz = outTypeSizeBytes(t.elemType);
                uint32_t acc = makeNullConst(tid);
                for (uint32_t e = 0; e < t.numElems; ++e) {
                    uint32_t ev = emitBufLoad(bufArgVid, byteOff + e * elemSz, t.elemType, bbIdx);
                    uint32_t nv = curValId++;
                    LlvmInst iv;
                    iv.opcode  = 27; // INSERTVAL
                    iv.bbIdx   = bbIdx;
                    iv.valueId = nv;
                    iv.typeId  = tid;
                    iv.ops     = {acc, ev, e};
                    entryFn.insts.push_back(std::move(iv));
                    acc = nv;
                }
                return acc;
            }
            if (t.kind == LlvmTypeKind::Struct && !t.paramTypes.empty()) {
                uint32_t acc = makeNullConst(tid);
                uint32_t off = 0U;
                for (uint32_t e = 0; e < t.paramTypes.size(); ++e) {
                    uint32_t ft = t.paramTypes[e];
                    uint32_t fs = outTypeSizeBytes(ft);
                    uint32_t al = (t.isPacked || fs == 0) ? 1U : std::min<uint32_t>(16U, fs);
                    if (al > 1U && (off % al) != 0U) off += al - (off % al);
                    uint32_t ev = emitBufLoad(bufArgVid, byteOff + off, ft, bbIdx);
                    uint32_t nv = curValId++;
                    LlvmInst iv;
                    iv.opcode  = 27; // INSERTVAL
                    iv.bbIdx   = bbIdx;
                    iv.valueId = nv;
                    iv.typeId  = tid;
                    iv.ops     = {acc, ev, e};
                    entryFn.insts.push_back(std::move(iv));
                    acc = nv;
                    off += fs;
                }
                return acc;
            }
        }
        uint32_t wOff = byteOff / 4U;
        uint32_t wConstVid = makeConstU32(wOff);
        uint32_t gepVid = curValId++;
        LlvmInst gep;
        gep.opcode  = 43; // GEP
        gep.bbIdx   = bbIdx;
        gep.valueId = gepVid;
        gep.typeId  = i32FallbackTid;
        gep.ops     = {bufArgVid, wConstVid};
        entryFn.insts.push_back(std::move(gep));

        uint32_t ldVid = curValId++;
        LlvmInst ld;
        ld.opcode  = 20; // LOAD
        ld.bbIdx   = bbIdx;
        ld.valueId = ldVid;
        ld.typeId  = tid;
        ld.ops     = {gepVid};
        entryFn.insts.push_back(std::move(ld));
        return ldVid;
    };

    // Inline each node's instructions into consecutive BBs inside entryFn
    uint32_t curBBBase = 0;
    std::vector<uint32_t> nodeOutValIds(pnodes.size(), 0U);
    for (size_t k = 0; k < pnodes.size(); ++k) {
        const auto &ns = graph.nodes[k];
        if (ns.isEarlyReturn) {
            uint32_t condVid = (ns.condNodeIndex < k) ? nodeOutValIds[ns.condNodeIndex] : 0U;
            uint32_t retBB   = curBBBase + 1U;
            uint32_t contBB  = curBBBase + 2U;
            if (condVid != 0U) {
                LlvmInst br;
                br.opcode = 11; // BR cond, retBB, contBB
                br.bbIdx  = curBBBase;
                br.ops    = {retBB, contBB, condVid};
                entryFn.insts.push_back(std::move(br));

                LlvmInst r;
                r.opcode = 10; // RET void
                r.bbIdx  = retBB;
                entryFn.insts.push_back(std::move(r));
            } else {
                LlvmInst br;
                br.opcode = 11;
                br.bbIdx  = curBBBase;
                br.ops    = {contBB};
                entryFn.insts.push_back(std::move(br));
            }
            curBBBase = contBB;
            continue;
        }

        const auto &pm = pnodes[k].mod;
        const auto *pf = pnodes[k].fn;
        auto &vmap = valMaps[k];

        std::vector<uint32_t> emptyParams;
        const auto &srcPtypes = (pf->typeId < pm.types.size() && pm.types[pf->typeId].kind == LlvmTypeKind::Function)
                                    ? pm.types[pf->typeId].paramTypes
                                    : emptyParams;
        size_t numArgs = srcPtypes.size();
        for (size_t a = 0; a < numArgs && a < ns.args.size(); ++a) {
            uint32_t srcArgVid = pf->firstArgValId + static_cast<uint32_t>(a);
            const auto &arg = ns.args[a];
            if (arg.kind == NvAirStitchArgKind::Input && arg.index < numEntryInputs) {
                vmap[srcArgVid] = entryFn.firstArgValId + arg.index;
            } else if (arg.kind == NvAirStitchArgKind::NodeRef && arg.index < k) {
                vmap[srcArgVid] = nodeOutValIds[arg.index];
            } else if (arg.kind == NvAirStitchArgKind::ThreadPosInGrid && tidEntryIdx != UINT32_MAX) {
                vmap[srcArgVid] = entryFn.firstArgValId + tidEntryIdx;
            } else if (arg.kind == NvAirStitchArgKind::Texture) {
                AirParamKind tk = detectTexArgKind(k, static_cast<uint32_t>(a));
                uint64_t key = (static_cast<uint64_t>(tk) << 32) | static_cast<uint64_t>(arg.index);
                if (texEntryIdxByKey.count(key)) {
                    vmap[srcArgVid] = entryFn.firstArgValId + texEntryIdxByKey[key];
                }
            } else if (arg.kind == NvAirStitchArgKind::Sampler) {
                if (sampEntryIdxByBind.count(arg.index)) {
                    vmap[srcArgVid] = entryFn.firstArgValId + sampEntryIdxByBind[arg.index];
                }
            } else if (arg.kind == NvAirStitchArgKind::BufferAddress) {
                if (bufEntryIdxByBind.count(arg.index)) {
                    uint32_t bufArgVid = entryFn.firstArgValId + bufEntryIdxByBind[arg.index];
                    uint32_t dstParamTid = remapType(k, srcPtypes[a]);
                    vmap[srcArgVid] = emitBufLoad(bufArgVid, arg.byteOffset, dstParamTid, curBBBase);
                }
            }
        }

        // Index single-block internal helper functions in pnodes[k].mod (e.g., coreimage::srgb_to_linear / linear_to_srgb)
        std::unordered_map<uint32_t, const LlvmFunction *> internalHelpersById;
        std::unordered_map<uint32_t, std::string> pmFnNames;
        for (const auto &fn : pm.functions) {
            pmFnNames[fn.valueId] = fn.name;
            if (!fn.isProto && &fn != pf && fn.name.rfind("_GLOBAL__sub_I_", 0) != 0 &&
                fn.numBlocks <= 1U && !fn.insts.empty()) {
                internalHelpersById[fn.valueId] = &fn;
            }
        }
        // Also match by name when a helper is declared via a prototype ID with same name
        std::unordered_map<std::string, const LlvmFunction *> internalHelpersByName;
        for (const auto &kv : internalHelpersById) {
            if (!kv.second->name.empty()) internalHelpersByName[kv.second->name] = kv.second;
        }
        // Map prototype IDs in pm to matching defined helper if present
        for (const auto &fn : pm.functions) {
            if (fn.isProto && !fn.name.empty() && internalHelpersByName.count(fn.name)) {
                internalHelpersById[fn.valueId] = internalHelpersByName[fn.name];
            }
        }

        // Pre-allocate value IDs for all value-producing instructions in pf
        uint32_t nodeMaxBB = std::max<uint32_t>(1U, pf->numBlocks);
        for (const auto &inst : pf->insts) {
            if (inst.bbIdx + 1U > nodeMaxBB) nodeMaxBB = inst.bbIdx + 1U;
            if (inst.valueId != 0U) vmap[inst.valueId] = curValId++;
        }

        bool isFinalNode = (k == graph.nodes.size() - 1U);
        uint32_t contBB  = curBBBase + nodeMaxBB;
        std::vector<std::pair<uint32_t, uint32_t>> retIncoming; // {bb, mappedRetVal}
        auto mapVal = [&](uint32_t id) -> uint32_t {
            auto it = vmap.find(id);
            return (it != vmap.end()) ? it->second : id;
        };

        std::function<uint32_t(const LlvmFunction *, const std::vector<uint32_t> &, uint32_t, int)> inlineHelper =
            [&](const LlvmFunction *hf, const std::vector<uint32_t> &mappedArgs, uint32_t targetBb, int depth) -> uint32_t {
            if (!hf || depth > 4) return 0U;
            std::unordered_map<uint32_t, uint32_t> hmap = vmap;
            for (size_t a = 0; a < mappedArgs.size(); ++a) {
                hmap[hf->firstArgValId + static_cast<uint32_t>(a)] = mappedArgs[a];
            }
            for (size_t ci = 0; ci < hf->consts.size(); ++ci) {
                const auto &c = hf->consts[ci];
                uint32_t srcVid = (c.valueId != 0U) ? c.valueId : (hf->firstConstValId + static_cast<uint32_t>(ci));
                LlvmConst nc = c;
                nc.valueId = curValId++;
                nc.typeId  = remapType(k, c.typeId);
                hmap[srcVid] = nc.valueId;
                entryFn.consts.push_back(std::move(nc));
            }
            if (!hf->consts.empty()) {
                size_t base = entryFn.consts.size() - hf->consts.size();
                for (size_t ci = 0; ci < hf->consts.size(); ++ci) {
                    for (uint32_t &ae : entryFn.consts[base + ci].aggElems) {
                        if (hmap.count(ae)) ae = hmap[ae];
                    }
                }
            }
            for (const auto &hi : hf->insts) {
                if (hi.valueId != 0U) hmap[hi.valueId] = curValId++;
            }
            auto hm = [&](uint32_t id) -> uint32_t {
                auto it = hmap.find(id);
                return (it != hmap.end()) ? it->second : id;
            };
            uint32_t retVal = 0U;
            for (const auto &hi : hf->insts) {
                if (hi.opcode == 10) { // RET
                    if (!hi.ops.empty()) retVal = hm(hi.ops[0]);
                    break;
                }
                if (hi.opcode == 34 && internalHelpersById.count(hi.extra)) {
                    std::vector<uint32_t> subArgs;
                    subArgs.reserve(hi.ops.size());
                    for (uint32_t op : hi.ops) subArgs.push_back(hm(op));
                    uint32_t subRet = inlineHelper(internalHelpersById[hi.extra], subArgs, targetBb, depth + 1);
                    if (hi.valueId != 0U) hmap[hi.valueId] = subRet;
                    continue;
                }
                LlvmInst nhi = hi;
                nhi.bbIdx   = targetBb;
                nhi.typeId  = remapType(k, hi.typeId);
                nhi.valueId = (hi.valueId != 0U) ? hm(hi.valueId) : 0U;
                if (hi.opcode == 26 && !nhi.ops.empty()) {
                    nhi.ops[0] = hm(hi.ops[0]);
                } else if (hi.opcode == 27 && nhi.ops.size() >= 2) {
                    nhi.ops[0] = hm(hi.ops[0]);
                    nhi.ops[1] = hm(hi.ops[1]);
                } else {
                    if (hi.opcode == 43) nhi.extra = remapType(k, hi.extra);
                    else if (hi.opcode == 34) nhi.extra = hm(hi.extra);
                    for (uint32_t &op : nhi.ops) op = hm(op);
                }
                entryFn.insts.push_back(std::move(nhi));
            }
            return retVal;
        };

        for (const auto &inst : pf->insts) {
            if (inst.opcode == 34 && internalHelpersById.count(inst.extra)) {
                std::vector<uint32_t> mappedArgs;
                mappedArgs.reserve(inst.ops.size());
                for (uint32_t op : inst.ops) mappedArgs.push_back(mapVal(op));
                uint32_t hRet = inlineHelper(internalHelpersById[inst.extra], mappedArgs, curBBBase + inst.bbIdx, 0);
                if (inst.valueId != 0U) vmap[inst.valueId] = hRet;
                continue;
            }
            LlvmInst ni = inst;
            ni.bbIdx   = curBBBase + inst.bbIdx;
            ni.typeId  = remapType(k, inst.typeId);
            ni.valueId = (inst.valueId != 0U) ? mapVal(inst.valueId) : 0U;

            if (inst.opcode == 10) { // RET
                uint32_t rv = inst.ops.empty() ? 0U : mapVal(inst.ops[0]);
                if (isFinalNode) {
                    if (!ni.ops.empty()) ni.ops[0] = rv;
                    entryFn.insts.push_back(std::move(ni));
                } else {
                    retIncoming.push_back({ni.bbIdx, rv});
                    LlvmInst br;
                    br.opcode = 11; // BR -> contBB
                    br.bbIdx  = ni.bbIdx;
                    br.ops    = {contBB};
                    entryFn.insts.push_back(std::move(br));
                }
                continue;
            } else if (inst.opcode == 11 && !inst.ops.empty()) { // BR
                if (ni.ops.size() >= 3) {
                    ni.ops[0] += curBBBase;
                    ni.ops[1] += curBBBase;
                    ni.ops[2]  = mapVal(inst.ops[2]);
                } else {
                    ni.ops[0] += curBBBase;
                }
            } else if (inst.opcode == 12 && !inst.ops.empty()) { // SWITCH
                ni.extra += curBBBase;
                ni.ops[0] = mapVal(inst.ops[0]);
                for (size_t i = 1; i + 1 < ni.ops.size(); i += 2) {
                    ni.ops[i]      = mapVal(inst.ops[i]);
                    ni.ops[i + 1] += curBBBase;
                }
            } else if (inst.opcode == 16) { // PHI
                for (size_t i = 0; i + 1 < ni.ops.size(); i += 2) {
                    ni.ops[i]      = mapVal(inst.ops[i]);
                    ni.ops[i + 1] += curBBBase;
                }
            } else if (inst.opcode == 26 && !ni.ops.empty()) { // EXTRACTVAL (op0=val, op1..=indices)
                ni.ops[0] = mapVal(inst.ops[0]);
            } else if (inst.opcode == 27 && ni.ops.size() >= 2) { // INSERTVAL (op0..1=vals, op2..=indices)
                ni.ops[0] = mapVal(inst.ops[0]);
                ni.ops[1] = mapVal(inst.ops[1]);
            } else {
                if (inst.opcode == 43) ni.extra = remapType(k, inst.extra);
                else if (inst.opcode == 34) ni.extra = mapVal(inst.extra);
                for (uint32_t &op : ni.ops) op = mapVal(op);
            }
            entryFn.insts.push_back(std::move(ni));
        }

        if (!isFinalNode) {
            if (retIncoming.size() == 1U) {
                nodeOutValIds[k] = retIncoming[0].second;
            } else if (!retIncoming.empty()) {
                uint32_t phiVid = curValId++;
                LlvmInst phi;
                phi.opcode  = 16;
                phi.bbIdx   = contBB;
                phi.valueId = phiVid;
                phi.typeId  = remapType(k, (pf->typeId < pm.types.size() ? pm.types[pf->typeId].retType : 0U));
                for (const auto &pr : retIncoming) {
                    phi.ops.push_back(pr.second);
                    phi.ops.push_back(pr.first);
                }
                entryFn.insts.push_back(std::move(phi));
                nodeOutValIds[k] = phiVid;
            }
            curBBBase = contBB;
        } else {
            curBBBase += nodeMaxBB;
        }
    }
    entryFn.numBlocks = std::max<uint32_t>(1U, curBBBase);
    outMod.functions.push_back(std::move(entryFn));

    outOpts.entryName  = graph.outputFnName.empty() ? "stitched_main" : graph.outputFnName;
    outOpts.stage      = (graph.outputStage == NvAirStage::Compute) ? NvAirStage::Compute : NvAirStage::Fragment;
    outOpts.funcConsts = graph.funcConsts;
    return true;
}

} // namespace

bool nvTranslateAirBitcodeToSpirv(const uint8_t *bitcode,
                                  size_t bitcodeSize,
                                  const NvAirEntryOptions &opts,
                                  std::vector<uint32_t> &spirvOut,
                                  std::string *errOut) {
    spirvOut.clear();
    if (!bitcode || bitcodeSize < 4U) {
        if (errOut) *errOut = "Empty bitcode input";
        return false;
    }
    if (opts.stage == NvAirStage::Unknown) {
        if (errOut) *errOut = "Unsupported AIR shader stage";
        return false;
    }

    if (bitcodeSize >= 20U && rd32le(bitcode) == 0x0B17C0DEU) {
        uint32_t wrapOff = rd32le(bitcode + 8U);
        uint32_t wrapSz  = rd32le(bitcode + 12U);
        if (wrapOff < bitcodeSize && wrapSz >= 4U &&
            static_cast<size_t>(wrapOff) + static_cast<size_t>(wrapSz) <= bitcodeSize) {
            bitcode     += wrapOff;
            bitcodeSize  = wrapSz;
        }
    }

    ParsedBitcodeModule mod;
    BitcodeParser parser(bitcode, bitcodeSize);
    if (!parser.parse(mod, errOut)) return false;
    return translateParsedModuleToSpirv(mod, opts, spirvOut, errOut);
}

bool nvTranslateStitchedGraphToSpirv(const NvAirStitchGraphSpec &graph,
                                     std::vector<uint32_t> &spirvOut,
                                     std::string *errOut) {
    spirvOut.clear();
    ParsedBitcodeModule merged;
    NvAirEntryOptions opts;
    if (!buildStitchedParsedModule(graph, merged, opts, errOut)) return false;
    return translateParsedModuleToSpirv(merged, opts, spirvOut, errOut);
}

bool nvReflectSpirvBindings(const std::vector<uint32_t> &spirv,
                            std::vector<NvSpvBinding> &out) {
    out.clear();
    if (spirv.size() < 5 || spirv[0] != spv::MagicNumber) return false;

    std::unordered_map<uint32_t, uint32_t> descSetById;
    std::unordered_map<uint32_t, uint32_t> bindingById;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> ptrPointee; // ptrTypeId -> {storageClass, pointeeType}
    std::unordered_map<uint32_t, uint32_t> imageSampledAttr;               // imgTypeId -> sampled (1=sampled, 2=storage)
    std::unordered_set<uint32_t> samplerTypes;
    struct VarInfo { uint32_t ptrTy; uint32_t sc; };
    std::unordered_map<uint32_t, VarInfo> vars;

    size_t i = 5;
    while (i < spirv.size()) {
        uint32_t header = spirv[i];
        uint32_t wc = header >> 16;
        uint32_t op = header & 0xFFFFU;
        if (wc == 0 || i + wc > spirv.size()) break;

        if (op == spv::OpDecorate && wc >= 4) {
            uint32_t target = spirv[i + 1];
            uint32_t dec    = spirv[i + 2];
            uint32_t val    = spirv[i + 3];
            if (dec == spv::DecorationDescriptorSet) descSetById[target] = val;
            else if (dec == spv::DecorationBinding)  bindingById[target] = val;
        } else if (op == spv::OpTypeImage && wc >= 9) {
            imageSampledAttr[spirv[i + 1]] = spirv[i + 7];
        } else if (op == spv::OpTypeSampler && wc >= 2) {
            samplerTypes.insert(spirv[i + 1]);
        } else if (op == spv::OpTypePointer && wc >= 4) {
            ptrPointee[spirv[i + 1]] = {spirv[i + 2], spirv[i + 3]};
        } else if (op == spv::OpVariable && wc >= 4) {
            uint32_t sc = spirv[i + 3];
            if (sc == spv::StorageClassUniform || sc == spv::StorageClassStorageBuffer ||
                sc == spv::StorageClassUniformConstant) {
                vars[spirv[i + 2]] = {spirv[i + 1], sc};
            }
        }
        i += wc;
    }

    for (const auto &kv : vars) {
        uint32_t varId = kv.first;
        if (!bindingById.count(varId)) continue;
        if (descSetById.count(varId) && descSetById[varId] != 0U) continue;
        uint32_t b = bindingById[varId];
        uint32_t pt = kv.second.ptrTy;
        uint32_t pointee = ptrPointee.count(pt) ? ptrPointee[pt].second : 0U;
        NvSpvDescKind kind = NvSpvDescKind::StorageBuffer;
        if (kv.second.sc == spv::StorageClassUniformConstant) {
            if (samplerTypes.count(pointee)) kind = NvSpvDescKind::Sampler;
            else if (imageSampledAttr.count(pointee) && imageSampledAttr[pointee] == 2U) kind = NvSpvDescKind::StorageImage;
            else kind = NvSpvDescKind::SampledImage;
        }
        out.push_back({b, kind});
    }
    std::sort(out.begin(), out.end(), [](const NvSpvBinding &a, const NvSpvBinding &b) {
        return a.binding < b.binding;
    });
    return true;
}
