// Native packed-format reference. Build without D3DMetal, GFXT or wrapper.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <cstring>

static NSString *const source = @R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 tri(uint id [[vertex_id]]) {
    return float4(id == 2 ? 3.f : -1.f, id == 1 ? 3.f : -1.f, 0, 1);
}
fragment float4 writeColor(float4 pos [[position]], constant float4 *values [[buffer(0)]]) {
    return values[uint(pos.x)];
}
kernel void probe(texture2d<float, access::read> raw [[texture(0)]],
                  texture2d<float> sampled [[texture(1)]],
#ifdef FORCE_STORE
                  texture2d<float, access::write> out [[texture(2)]],
                  constant float4 *values [[buffer(0)]],
#endif
                  device float4 *result [[buffer(1)]],
                  uint x [[thread_position_in_grid]]) {
    constexpr sampler point(coord::pixel, address::clamp_to_edge, filter::nearest);
    result[2*x] = raw.read(uint2(x, 0));
    result[2*x+1] = sampled.sample(point, float2(x + 0.5f, 0.5f), level(0));
#ifdef FORCE_STORE
    out.write(values[x], uint2(x, 0));
#endif
}
)MSL";

using Color = float[4];
constexpr unsigned count = 6;
struct Format {
    MTLPixelFormat metal;
    const char *name;
    uint16_t dxgi[count];
    Color mix;
};

static const Format formats[] = {
    {MTLPixelFormatB5G6R5Unorm, "B5G6R5",
        {0xf800, 0x07e0, 0x001f, 0x0000, 0xf800, 0xc210}, {24.f/31,16.f/63,16.f/31,1}},
    {MTLPixelFormatBGR5A1Unorm, "B5G5R5A1",
        {0x7c00, 0x03e0, 0x001f, 0x8000, 0xfc00, 0xe110}, {24.f/31,8.f/31,16.f/31,1}},
    {MTLPixelFormatABGR4Unorm, "B4G4R4A4",
        {0x0f00, 0x00f0, 0x000f, 0xf000, 0xff00, 0xfb48}, {11.f/15,4.f/15,8.f/15,1}}
};

static id<MTLTexture> view(id<MTLTexture> base, bool swizzle) {
    if (!swizzle) return base;
    return [base newTextureViewWithPixelFormat:base.pixelFormat textureType:MTLTextureType2D
        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                              MTLTextureSwizzleAlpha, MTLTextureSwizzleRed)];
}

static int probe(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pso,
                 const Format &fmt, bool swizzle, id<MTLLibrary> lib, bool force) {
    id<MTLDevice> device = queue.device;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt.metal
        width:count height:1 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> tin = [device newTextureWithDescriptor:desc];
    desc.usage |= force ? MTLTextureUsageShaderWrite : MTLTextureUsageRenderTarget;
    id<MTLTexture> tout = [device newTextureWithDescriptor:desc];
    id<MTLTexture> src = view(tin, swizzle), dst = view(tout, force && swizzle);
    Color rgba[count] = {{1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1}, {1,0,0,1}, {}};
    memcpy(rgba[5], fmt.mix, sizeof(Color));
    id<MTLBuffer> result = [device newBufferWithLength:2*sizeof(rgba) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (!src || !dst || !result || !enc) {
        fprintf(stderr, "Unable to create resources for %s\n", fmt.name);
        return 2;
    }
    const MTLRegion rect = MTLRegionMake2D(0,0,count,1);
    uint16_t initial[count], stored[count];
    memset(initial, 0x55, sizeof(initial));
    [tin replaceRegion:rect mipmapLevel:0 withBytes:fmt.dxgi bytesPerRow:sizeof(fmt.dxgi)];
    [tout replaceRegion:rect mipmapLevel:0 withBytes:initial bytesPerRow:sizeof(initial)];
    [enc setComputePipelineState:pso];
    [enc setTexture:src atIndex:0];
    [enc setTexture:src atIndex:1];
    if (force) {
        [enc setTexture:dst atIndex:2];
        [enc setBytes:rgba length:sizeof(rgba) atIndex:0];
    }
    [enc setBuffer:result offset:0 atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(count,1,1)];
    [enc endEncoding];
    if (!force) {
        MTLRenderPipelineDescriptor *render = [MTLRenderPipelineDescriptor new];
        render.vertexFunction = [lib newFunctionWithName:@"tri"];
        render.fragmentFunction = [lib newFunctionWithName:@"writeColor"];
        render.colorAttachments[0].pixelFormat = fmt.metal;
        NSError *error = nil;
        id<MTLRenderPipelineState> rp = [device newRenderPipelineStateWithDescriptor:render error:&error];
        if (!rp) {
            fprintf(stderr, "Render pipeline failed %s\n", error.description.UTF8String);
            return 2;
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = dst;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> writer = [cmd renderCommandEncoderWithDescriptor:pass];
        if (!writer) return 2;
        [writer setRenderPipelineState:rp];
        [writer setFragmentBytes:rgba length:sizeof(rgba) atIndex:0];
        [writer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [writer endEncoding];
    }
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error) {
        fprintf(stderr, "GPU error %s\n", cmd.error.description.UTF8String);
        return 2;
    }
    [tin getBytes:initial bytesPerRow:sizeof(initial) fromRegion:rect mipmapLevel:0];
    [tout getBytes:stored bytesPerRow:sizeof(stored) fromRegion:rect mipmapLevel:0];
    Color outputs[2*count];
    memcpy(outputs, result.contents, sizeof(outputs));
    bool valid = true;
    for (unsigned i=0; i<count; ++i) {
        const bool b4 = fmt.metal == MTLPixelFormatABGR4Unorm;
        uint16_t word = fmt.dxgi[i];
        uint16_t native = b4 && !(force && swizzle) ? uint16_t((word << 4) | (word >> 12)) : word;
        bool ok = stored[i] == native && initial[i] == word;
        for (unsigned c=0; c<4; ++c) {
            float want = rgba[i][b4 && !swizzle ? (c+3)%4 : c];
            if (fmt.metal == MTLPixelFormatB5G6R5Unorm && c == 3) want = 1;
            for (unsigned s=0; s<2; ++s) ok &= std::fabs(outputs[2*i+s][c]-want) < 0.001f;
        }
        const auto &r = outputs[2*i], &s = outputs[2*i+1];
        printf("%s fmt=%lu read-view=%s write-view=%s input=%04x after=%04x read=(%g %g %g %g) "
               "sample=(%g %g %g %g) store=%04x native=%04x dxgi=%04x %s\n",
               fmt.name, (unsigned long)fmt.metal, swizzle ? "GBAR" : "RGBA", force && swizzle ? "GBAR" : "RGBA", word, initial[i],
               r[0],r[1],r[2],r[3], s[0],s[1],s[2],s[3], stored[i], native, word,
               ok ? "native-ok" : "MISMATCH");
        valid &= ok;
    }
    return !valid;
}

int main(int argc, char **argv) {
    bool force = argc == 2 && !strcmp(argv[1], "--force-compute");
    bool b4only = argc == 2 && !strcmp(argv[1], "--force-b4");
    if (!force && !b4only && argc != 1) return 2;
    force |= b4only;
    @autoreleasepool {
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [gpu newCommandQueue];
        NSError *error = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        if (force) options.preprocessorMacros = @{@"FORCE_STORE":@1};
        id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:options error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"probe"];
        id<MTLComputePipelineState> pso = fn ? [gpu newComputePipelineStateWithFunction:fn error:&error] : nil;
        if (!queue || !pso) {
            fprintf(stderr, "Native setup failed %s\n", error.description.UTF8String);
            return 2;
        }
        printf("device=%s OS=%s\n", gpu.name.UTF8String,
               NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        int rc = 0;
        printf("write path=%s\n", force ? "forced compute (unsupported)" : "render");
        fflush(stdout);
        for (const auto &fmt : formats)
            if (!b4only || fmt.metal == MTLPixelFormatABGR4Unorm)
                rc |= probe(queue,pso,fmt,false,lib,force);
        rc |= probe(queue,pso,formats[2],true,lib,force);
        return rc;
    }
}
