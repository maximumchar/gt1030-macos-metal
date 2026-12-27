#ifndef NV_PASCAL_AIR_HPP
#define NV_PASCAL_AIR_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

enum class NvAirStage : uint8_t {
    Vertex     = 0,
    Fragment   = 1,
    Compute    = 2,
    Visible    = 4,
    Stitchable = 5,
    Unknown    = 255,
};

struct NvMetallibFunction {
    std::string          name;
    NvAirStage           stage {NvAirStage::Unknown};
    uint64_t             bitcodeOffset {0};
    uint64_t             bitcodeSize {0};
    std::vector<uint8_t> bitcode;
};

struct NvMetallibArchive {
    uint16_t                        fileVersion {0};
    uint16_t                        targetPlatform {0};
    uint64_t                        sliceOffset {0};
    uint64_t                        sliceSize {0};
    std::vector<NvMetallibFunction> functions;
};

struct NvAirFuncConstValue {
    bool                 byName {false};
    uint32_t             index {0};
    std::string          name;
    uint32_t             dataType {0};
    std::vector<uint8_t> bytes;
};

struct NvAirEntryOptions {
    std::string                      entryName {"main"};
    NvAirStage                       stage {NvAirStage::Compute};
    uint32_t                         localSizeX {64};
    uint32_t                         localSizeY {1};
    uint32_t                         localSizeZ {1};
    std::vector<NvAirFuncConstValue> funcConsts;
};

enum class NvAirStitchArgKind : uint8_t {
    Input = 0,          // MTLFunctionStitchingInputNode (shader input arg index)
    NodeRef = 1,        // Reference to another node's return value
    ThreadPosInGrid = 2,// [[thread_position_in_grid]]
    BufferAddress = 3,  // buffer(bindIndex) + byteOffset (dereferenced load)
    Texture = 4,        // texture(bindIndex)
    Sampler = 5,        // sampler(bindIndex)
};

struct NvAirStitchArgSpec {
    bool               isInput {true};
    uint32_t           index {0};       // shader input index / node index / bindIndex
    NvAirStitchArgKind kind {NvAirStitchArgKind::Input};
    uint32_t           byteOffset {0};  // used for BufferAddress
    bool               dereference {true};

    NvAirStitchArgSpec() = default;
    NvAirStitchArgSpec(bool inp, uint32_t idx)
        : isInput(inp), index(idx),
          kind(inp ? NvAirStitchArgKind::Input : NvAirStitchArgKind::NodeRef) {}
    NvAirStitchArgSpec(NvAirStitchArgKind k, uint32_t idx, uint32_t off = 0, bool deref = true)
        : isInput(k != NvAirStitchArgKind::NodeRef), index(idx), kind(k),
          byteOffset(off), dereference(deref) {}
};

struct NvAirStitchNodeSpec {
    std::string                     fnName;
    std::vector<uint8_t>            bitcode;
    std::vector<NvAirStitchArgSpec> args;
    bool                            isEarlyReturn {false};
    uint32_t                        condNodeIndex {0};
};

struct NvAirStitchGraphSpec {
    std::string                      outputFnName;
    NvAirStage                       outputStage {NvAirStage::Fragment};
    std::vector<NvAirStitchNodeSpec> nodes;
    uint32_t                         outputNodeIndex {0};
    std::vector<NvAirFuncConstValue> funcConsts;
    bool                             preserveResourceBindings {false};
};

// Lower an AIR function-stitching DAG (TYPE=4/TYPE=5 visible/stitchable nodes) into Vulkan SPIR-V.
bool nvTranslateStitchedGraphToSpirv(const NvAirStitchGraphSpec &graph,
                                     std::vector<uint32_t> &spirvOut,
                                     std::string *errOut = nullptr);

// Parse an Apple .metallib ("MTLB" or fat 0xCAFEBABE wrapper) binary container and extract function descriptors.
bool nvParseMetallib(const uint8_t *data,
                     size_t size,
                     NvMetallibArchive &out,
                     std::string *errOut = nullptr,
                     bool copyBitcode = true);

// Decode LLVM bitcode ("BC\xC0\xDE") / AIR IR and emit a Vulkan-compatible SPIR-V module.
bool nvTranslateAirBitcodeToSpirv(const uint8_t *bitcode,
                                  size_t bitcodeSize,
                                  const NvAirEntryOptions &opts,
                                  std::vector<uint32_t> &spirvOut,
                                  std::string *errOut = nullptr);

enum class NvSpvDescKind : uint8_t {
    StorageBuffer = 0,
    SampledImage  = 1,
    Sampler       = 2,
    StorageImage  = 3,
};

struct NvSpvBinding {
    uint32_t      binding {0};
    NvSpvDescKind kind {NvSpvDescKind::StorageBuffer};
};

// Reflect descriptor set 0 resource bindings directly from a SPIR-V module word stream.
bool nvReflectSpirvBindings(const std::vector<uint32_t> &spirv,
                            std::vector<NvSpvBinding> &out);

#endif // NV_PASCAL_AIR_HPP
