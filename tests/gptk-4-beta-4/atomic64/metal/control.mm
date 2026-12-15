// Independent native arithmetic control. No D3DMetal, GFXT, DXC or wrapper.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

static int check(id<MTLDevice> device, const char *operation) {
    NSString *body;
    uint64_t initial, expected;
    const bool add32 = !strcmp(operation, "add32");
    if (add32) {
        body = @"atomic_fetch_add_explicit(target, 1u, memory_order_relaxed);";
        initial = 0x400;
        expected = 0x440;
    } else if (!strcmp(operation, "add")) {
        body = @"atomic_fetch_add_explicit(target, 0x100000001ul, memory_order_relaxed);";
        initial = 0x400;
        expected = 0x4000000440;
    } else if (!strcmp(operation, "maximum")) {
        body = @"atomic_max_explicit(target, (ulong(index) + 1ul) << 33, memory_order_relaxed);";
        initial = 0x200;
        expected = 0x8000000000;
    } else {
        body = @"threadgroup atomic_ulong sum;\n"
                "if (!index) atomic_store_explicit(&sum, 0ul, memory_order_relaxed);\n"
                "threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "atomic_fetch_add_explicit(&sum, 0x100000001ul, memory_order_relaxed);\n"
                "threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                "if (!index) atomic_store_explicit(target, atomic_load_explicit(&sum, memory_order_relaxed), memory_order_relaxed);";
        initial = 0x400;
        expected = 0x4000000040;
    }
    NSString *source = [NSString stringWithFormat:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void probe(device %@ *target [[buffer(0)]], uint index [[thread_index_in_threadgroup]]) {\n%@\n}\n",
         add32 ? @"atomic_uint" : @"atomic_ulong", body];
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion4_1;
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:options error:&error];
    if (!lib) {
        fprintf(stderr, "%s library failed: %s\n", operation, error.localizedDescription.UTF8String);
        return 1;
    }
    id<MTLFunction> fun = [lib newFunctionWithName:@"probe"];
    id<MTLComputePipelineState> pso = fun ? [device newComputePipelineStateWithFunction:fun error:&error] : nil;
    if (!pso || pso.maxTotalThreadsPerThreadgroup < 64) {
        fprintf(stderr, "%s pipeline failed: %s\n", operation, error.description.UTF8String);
        return 1;
    }
    id<MTLBuffer> value = [device newBufferWithBytes:&initial length:sizeof(initial) options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [cmd computeCommandEncoder];
    if (!value || !encoder) return 1;
    [encoder setComputePipelineState:pso];
    [encoder setBuffer:value offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
    [encoder endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error) {
        fprintf(stderr, "%s dispatch failed: %s\n", operation, cmd.error.description.UTF8String);
        return 1;
    }
    uint64_t actual;
    memcpy(&actual, value.contents, sizeof(actual));
    printf("%s initial=%#llx actual=%#llx expected=%#llx status=completed\n",
           operation, initial, actual, expected);
    return actual != expected;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "No Metal device\n");
            return 2;
        }
        printf("device=%s Apple9=%d MSL=4.1\n", device.name.UTF8String, [device supportsFamily:MTLGPUFamilyApple9]);
        int rc = check(device, "add32");
        rc |= check(device, "maximum");
        rc |= check(device, "add");
        rc |= check(device, "threadgroup-add");
        return rc;
    }
}
