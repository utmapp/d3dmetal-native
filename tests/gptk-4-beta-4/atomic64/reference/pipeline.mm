// Phase 5B. Compile the verified DXIL to Metal, then attempt PSO creation only.
// Public converter C ABI, linear layout. No D3DMetal, GFXT, wrapper or dispatch.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <cstdio>

extern "C" {
struct IRCompiler;
struct IRObject;
struct IRError;
struct IRMetalLibBinary;
IRCompiler* IRCompilerCreate();
void IRCompilerDestroy(IRCompiler*);
void IRCompilerSetEntryPointName(IRCompiler*, const char*);
IRObject* IRObjectCreateFromDXIL(const unsigned char*, size_t, uint32_t);
IRObject* IRCompilerAllocCompileAndLink(IRCompiler*, const char*, const IRObject*, IRError**);
uint32_t IRErrorGetCode(const IRError*);
void IRErrorDestroy(IRError*);
uint32_t IRObjectGetMetalIRShaderStage(const IRObject*);
void IRObjectDestroy(IRObject*);
IRMetalLibBinary* IRMetalLibBinaryCreate();
bool IRObjectGetMetalLibBinary(const IRObject*, uint32_t, IRMetalLibBinary*);
dispatch_data_t IRMetalLibGetBytecodeData(const IRMetalLibBinary*);
void IRMetalLibBinaryDestroy(IRMetalLibBinary*);
}

static int pipeline(dispatch_data_t data) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return 2;
    printf("device=%s metallib_bytes=%zu\n", dev.name.UTF8String, dispatch_data_get_size(data));
    NSError* error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithData:data error:&error];
    if (!lib) {
        printf("library failed %s\n", error.description.UTF8String);
        return 2;
    }
    id<MTLFunction> fun = [lib newFunctionWithName:@"CSMain"];
    if (!fun || fun.functionType != MTLFunctionTypeKernel) return 2;
    puts("library OK compute function CSMain OK");
    error = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fun error:&error];
    if (!pso) {
        printf("pipeline failed %s\n", error.description.UTF8String);
        return 1;
    }
    printf("pipeline OK maxThreads=%zu\n", (size_t)pso.maxTotalThreadsPerThreadgroup);
    return pso.maxTotalThreadsPerThreadgroup >= 64 ? 0 : 2;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        setbuf(stdout, nullptr);
        NSData* __attribute__((objc_precise_lifetime)) dx =
            [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];
        Dl_info info = {};
        if (dx.length < 32 || !dladdr((void*)IRCompilerCreate, &info)) return 2;
        printf("converter=%s\n", info.dli_fname);
        IRCompiler* c = IRCompilerCreate();
        if (!c) return 2;
        IRCompilerSetEntryPointName(c, "CSMain");
        IRObject* o = IRObjectCreateFromDXIL((const unsigned char*)dx.bytes, dx.length, 0);
        IRError* e = nullptr;
        IRObject* ir = o ? IRCompilerAllocCompileAndLink(c, nullptr, o, &e) : nullptr;
        IRMetalLibBinary* binary = IRMetalLibBinaryCreate();
        int rc = 2;
        if (ir && binary && !e && IRObjectGetMetalIRShaderStage(ir) == 8 &&
            IRObjectGetMetalLibBinary(ir, 8, binary)) {
            dispatch_data_t data = IRMetalLibGetBytecodeData(binary);
            if (data) rc = pipeline(data);
        }
        if (e) {
            printf("converter error=%u\n", IRErrorGetCode(e));
            IRErrorDestroy(e);
        }
        if (binary) IRMetalLibBinaryDestroy(binary);
        if (ir) IRObjectDestroy(ir);
        if (o) IRObjectDestroy(o);
        IRCompilerDestroy(c);
        return rc;
    }
}
