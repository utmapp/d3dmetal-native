// Standalone, CPU-only Metal Shader Converter check for Phase 5B.
// No D3DMetal entry points, wrapper, GFXT host, Metal device or shader edits.
// See README.md for the documented C ABI and build/run commands.
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <vector>

// The evaluation image supplies the dylib without SDK headers. Only the
// converter ABI used by this test is declared here, including RS 1.1.
struct IRCompiler;
struct IRObject;
struct IRError;
struct IRMetalLibBinary;
struct IRRootSignature;
struct Range { uint32_t type, count, base, space, flags, offset; };
struct Parameter {
    uint32_t type;
    union {
        struct { uint32_t count; const Range* ranges; } table;
        struct { uint32_t reg, space, flags; } descriptor;
    };
    uint32_t visibility;
};
struct Signature {
    uint32_t version;
    struct {
        uint32_t count;
        const Parameter* params;
        uint32_t samplerCount;
        const void* samplers;
        uint32_t flags;
    } v1;
};
static_assert(sizeof(Parameter) == 32 && sizeof(Signature) == 48);
extern "C" {
void IRVersionedRootSignatureDescriptorReleaseString(const char*);
const char* IRVersionedRootSignatureDescriptorCopyJSONString(const Signature*);
IRCompiler* IRCompilerCreate();
void IRCompilerDestroy(IRCompiler*);
void IRCompilerSetEntryPointName(IRCompiler*, const char*);
void IRCompilerSetMinimumDeploymentTarget(IRCompiler*, uint32_t, const char*);
void IRCompilerSetMinimumGPUFamily(IRCompiler*, uint32_t);
IRRootSignature* IRRootSignatureCreateFromDescriptor(const Signature*, IRError**);
void IRRootSignatureDestroy(IRRootSignature*);
void IRCompilerSetGlobalRootSignature(IRCompiler*, const IRRootSignature*);
IRObject* IRObjectCreateFromDXIL(const unsigned char*, size_t, uint32_t);
void IRObjectDestroy(IRObject*);
IRObject* IRCompilerAllocCompileAndLink(IRCompiler*, const char*, const IRObject*, IRError**);
uint32_t IRErrorGetCode(const IRError*);
void IRErrorDestroy(IRError*);
uint32_t IRObjectGetMetalIRShaderStage(const IRObject*);
IRMetalLibBinary* IRMetalLibBinaryCreate();
bool IRObjectGetMetalLibBinary(const IRObject*, uint32_t, IRMetalLibBinary*);
size_t IRMetalLibGetBytecodeSize(const IRMetalLibBinary*);
void IRMetalLibBinaryDestroy(IRMetalLibBinary*);
}

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4 ||
        (strcmp(argv[2], "linear") && strcmp(argv[2], "root") && strcmp(argv[2], "table")) ||
        (argc == 4 && strcmp(argv[3], "apple9"))) {
        fprintf(stderr, "usage: %s shader.cso linear|root|table [apple9]\n", argv[0]);
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    std::vector<unsigned char> bytes(std::istreambuf_iterator<char>(input), {});
    if (bytes.size() < 32 || memcmp(bytes.data(), "DXBC", 4)) return 2;
    Dl_info info = {};
    if (!dladdr((void*)IRCompilerCreate, &info)) return 2;
    printf("converter=%s\n", info.dli_fname);
    auto* compiler = IRCompilerCreate();
    if (!compiler) return 2;
    IRCompilerSetEntryPointName(compiler, "CSMain");
    if (argc == 4) {
        IRCompilerSetMinimumDeploymentTarget(compiler, 0, "27.0.0"); // macOS
        IRCompilerSetMinimumGPUFamily(compiler, 1009);               // Apple9
    }

    IRError* error = nullptr;
    IRRootSignature* root = nullptr;
    const bool table = !strcmp(argv[2], "table");
    // RS 1.1 with volatile descriptors and data, matching RS 1.0 semantics.
    const Range uav = {1, table ? 3u : 1u, 0, 0, 3, 0};
    Parameter params[3] = {};
    params[0].table = {1, &uav};
    for (unsigned i = 1; i <= 2; ++i) {
        params[i].type = 4; // Root UAV
        params[i].descriptor = {i, 0, 2};
    }
    const Signature sig = {2, {table ? 1u : 3u, params, 0, nullptr, 0}};
    if (strcmp(argv[2], "linear")) {
        if (const auto* json = IRVersionedRootSignatureDescriptorCopyJSONString(&sig)) {
            puts(json);
            IRVersionedRootSignatureDescriptorReleaseString(json);
        }
        root = IRRootSignatureCreateFromDescriptor(&sig, &error);
        if (!root || error) {
            fprintf(stderr, "signature failed, error=%u\n", error ? IRErrorGetCode(error) : ~0u);
            if (error) IRErrorDestroy(error);
            IRCompilerDestroy(compiler);
            if (root) IRRootSignatureDestroy(root);
            return 2;
        }
        IRCompilerSetGlobalRootSignature(compiler, root);
    }

    auto* dxil = IRObjectCreateFromDXIL(bytes.data(), bytes.size(), 0);
    auto* ir = dxil ? IRCompilerAllocCompileAndLink(compiler, nullptr, dxil, &error) : nullptr;
    int rc = 2;
    if (ir && !error) {
        const auto stage = IRObjectGetMetalIRShaderStage(ir);
        auto* binary = IRMetalLibBinaryCreate();
        const auto size = binary && IRObjectGetMetalLibBinary(ir, stage, binary)
            ? IRMetalLibGetBytecodeSize(binary) : 0;
        printf("stage=%u metallib_bytes=%zu\n", stage, size);
        if (stage == 8 && size) rc = 0; // Compute
        if (binary) IRMetalLibBinaryDestroy(binary);
    } else if (dxil && !ir && error) {
        printf("IRCompilerAllocCompileAndLink error=%u\n", IRErrorGetCode(error));
        rc = 1;
    }
    if (error) IRErrorDestroy(error);
    if (ir) IRObjectDestroy(ir);
    if (dxil) IRObjectDestroy(dxil);
    IRCompilerDestroy(compiler);
    if (root) IRRootSignatureDestroy(root);
    return rc;
}
