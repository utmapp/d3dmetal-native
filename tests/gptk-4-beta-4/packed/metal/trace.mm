// Local observation for a test process only. No changes to the library or GPTK.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <dlfcn.h>

static std::string channels(MTLTextureSwizzleChannels c) {
    static const char key[] = "01RGBA";
    return {key[c.red], key[c.green], key[c.blue], key[c.alpha]};
}

static bool packed(MTLPixelFormat f) {
    return f == MTLPixelFormatB5G6R5Unorm || f == MTLPixelFormatBGR5A1Unorm ||
           f == MTLPixelFormatABGR4Unorm;
}

static uint64_t number(MTLResourceID rid) {
    uint64_t n;
    static_assert(sizeof(n) == sizeof(rid));
    memcpy(&n,&rid,sizeof(n));
    return n;
}

static void report(id<MTLTexture> t, const char *event, id parent = nil) {
    if (!packed(t.pixelFormat)) return;
    fprintf(stderr,"TRACE %s texture=%p parent=%p fmt=%lu size=%lux%lu usage=%#lx storage=%lu swizzle=%s\n",
            event,t,parent,t.pixelFormat,t.width,t.height,t.usage,t.storageMode,channels(t.swizzle).c_str());
}

template<typename Fn, typename Builder>
static void watch(id sample, SEL sel, Builder handler) {
    Class cls = object_getClass(sample);
    Method meth = class_getInstanceMethod(cls,sel);
    if (!meth) return;
    IMP orig = method_getImplementation(meth);
    Dl_info im{};
    dladdr((void*)orig,&im);
    fprintf(stderr,"TRACE watching %s %s original=%s\n",class_getName(cls),sel_getName(sel),im.dli_fname);
    IMP repl = imp_implementationWithBlock(handler((Fn)orig,sel));
    class_replaceMethod(cls,sel,repl,method_getTypeEncoding(meth));
}

static void descriptor(id<MTLTexture> t, MTLTextureDescriptor *d, SEL s) {
    if (!packed(d.pixelFormat)) return;
    fprintf(stderr,"TRACE %s fmt=%lu usage=%#lx storage=%lu swizzle=%s -> %p\n",
            sel_getName(s),d.pixelFormat,d.usage,d.storageMode,channels(d.swizzle).c_str(),t);
    report(t,"created");
}

static void pipeline(id encoder) {
    watch<void(*)(id,SEL,id)>(encoder,@selector(setComputePipelineState:),[](auto fn, SEL sel){
        return [[^(id self, id state){
            fprintf(stderr,"TRACE compute encoder=%p PSO=%p\n",self,state);
            fn(self,sel,state);
        } copy] autorelease];
    });
}

void packed_trace() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatABGR4Unorm
                                                    width:2 height:1 mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead|MTLTextureUsagePixelFormatView;
        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 65536;
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        watch<id(*)(id,SEL,MTLTextureDescriptor*)>(device,@selector(newTextureWithDescriptor:),[](auto fn, SEL sel){
            return [[^(id self, MTLTextureDescriptor *d){
                if (getenv("TRACE_GBAR") && d.pixelFormat == MTLPixelFormatABGR4Unorm &&
                    (d.usage & MTLTextureUsageShaderWrite)) {
                    fprintf(stderr,"TRACE diagnostic override usage=%#lx swizzle=%s -> GBAR\n",
                            d.usage,channels(d.swizzle).c_str());
                    d = [[d copy] autorelease];
                    d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen,MTLTextureSwizzleBlue,
                                                              MTLTextureSwizzleAlpha,MTLTextureSwizzleRed);
                }
                id t = fn(self,sel,d);
                descriptor(t,d,sel);
                if (getenv("TRACE_VIEW") && d.pixelFormat == MTLPixelFormatABGR4Unorm &&
                    (d.usage & MTLTextureUsageShaderWrite)) {
                    id<MTLTexture> parent = t;
                    t = [parent newTextureViewWithPixelFormat:d.pixelFormat textureType:d.textureType
                        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen,MTLTextureSwizzleBlue,
                                                             MTLTextureSwizzleAlpha,MTLTextureSwizzleRed)];
                    report(t,"diagnostic-GBAR-child",parent);
                    [parent release];
                }
                return t;
            } copy] autorelease];
        });
        watch<id(*)(id,SEL,MTLTextureDescriptor*,NSUInteger)>(heap,@selector(newTextureWithDescriptor:offset:),[](auto fn, SEL sel){
            return [[^(id self, MTLTextureDescriptor *d,NSUInteger offset){
                id t = fn(self,sel,d,offset);
                descriptor(t,d,sel);
                if (getenv("TRACE_VIEW") && d.pixelFormat == MTLPixelFormatABGR4Unorm &&
                    (d.usage & MTLTextureUsageShaderWrite)) {
                    id<MTLTexture> parent = t;
                    t = [parent newTextureViewWithPixelFormat:d.pixelFormat textureType:d.textureType
                        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen,MTLTextureSwizzleBlue,
                                                             MTLTextureSwizzleAlpha,MTLTextureSwizzleRed)];
                    report(t,"diagnostic-GBAR-child",parent);
                    [parent release];
                }
                return t;
            } copy] autorelease];
        });
        watch<MTLResourceID(*)(id,SEL)>(tex,@selector(gpuResourceID),[](auto fn, SEL sel){
            return [[^(id<MTLTexture> self){
                auto rid = fn(self,sel);
                if (packed(self.pixelFormat))
                    fprintf(stderr,"TRACE gpuResourceID texture=%p fmt=%lu swizzle=%s rid=%#llx\n",self,self.pixelFormat,
                            channels(self.swizzle).c_str(),number(rid));
                return rid;
            } copy] autorelease];
        });
        watch<id(*)(id,SEL,MTLPixelFormat,MTLTextureType,NSRange,NSRange,MTLTextureSwizzleChannels)>
            (tex,@selector(newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:),[](auto fn, SEL sel){
            return [[^(id self, MTLPixelFormat f, MTLTextureType tt, NSRange l, NSRange s, MTLTextureSwizzleChannels sw){
                if (packed(f))
                    fprintf(stderr,"TRACE requested view fmt=%lu type=%lu swizzle=%s parent=%p\n",f,tt,channels(sw).c_str(),self);
                id t = fn(self,sel,f,tt,l,s,sw);
                report(t,"view",self);
                return t;
            } copy] autorelease];
        });
        watch<id(*)(id,SEL,MTLTextureViewDescriptor*)>(tex,@selector(newTextureViewWithDescriptor:),[](auto fn, SEL sel){
            return [[^(id self, MTLTextureViewDescriptor *d){
                id t = fn(self,sel,d);
                report(t,"descriptor-view",self);
                return t;
            } copy] autorelease];
        });

        id<MTLCommandQueue> q = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        pipeline(enc);
        watch<void(*)(id,SEL,id,NSUInteger)>(enc,@selector(setTexture:atIndex:),[](auto fn,SEL sel){
            return [[^(id self,id tex,NSUInteger index){
                if (tex) report(tex,"setTexture",self);
                fn(self,sel,tex,index);
            } copy] autorelease];
        });
        watch<void(*)(id,SEL,id,MTLResourceUsage)>(enc,@selector(useResource:usage:),[](auto fn,SEL sel){
            return [[^(id self,id tex,MTLResourceUsage u){
                if ([tex conformsToProtocol:@protocol(MTLTexture)]) report(tex,"useResource",self);
                fn(self,sel,tex,u);
            } copy] autorelease];
        });
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        id<MTL4CommandBuffer> cb4 = [device newCommandBuffer];
        id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
        [cb4 beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> enc4 = [cb4 computeCommandEncoder];
        if (object_getClass(enc) != object_getClass(enc4)) pipeline(enc4);
        [enc4 endEncoding];
        [cb4 endCommandBuffer];
        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxTextureBindCount = 2;
        id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:atd error:nil];
        watch<void(*)(id,SEL,MTLResourceID,NSUInteger)>(table,@selector(setTexture:atIndex:),[](auto fn,SEL sel){
            return [[^(id self,MTLResourceID rid, NSUInteger index){
                fprintf(stderr,"TRACE setTexture table=%p index=%lu rid=%#llx\n",self,index,number(rid));
                fn(self,sel,rid,index);
            } copy] autorelease];
        });
        fprintf(stderr,"TRACE ready\n");
    }
}
