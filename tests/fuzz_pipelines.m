#import <Metal/Metal.h>
#import <objc/runtime.h>

#include "fuzz_pipelines.h"

@protocol FuzzMetalSPI
- (NSData *)serializeRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)d;
- (NSData *)serializeComputePipelineDescriptor:(MTLComputePipelineDescriptor *)d;
- (NSData *)serializeTileRenderPipelineDescriptor:(MTLTileRenderPipelineDescriptor *)d;
- (NSData *)libraryDataContents;
@end

static uint32_t keep(uint8_t *to, size_t cap, NSData *data) {
    if (!data.length || data.length > cap) return 0;
    memcpy(to, data.bytes, data.length);
    return (uint32_t)data.length;
}

int fuzz_pipelines_make(FuzzPipelines *p, const uint32_t refs[FUZZ_FUNCTIONS]) {
    @autoreleasepool {
        static NSString *const sources[FUZZ_FUNCTIONS] = {
            @"vertex float4 f(uint i [[vertex_id]]) { return float4(i & 1, i >> 1 & 1, 0, 1); }",
            @"fragment float4 f() { return 1; }",
            @"kernel void f() {}",
            @"struct C { float4 at [[attribute(0)]]; };\n[[patch(triangle, 3)]] vertex float4 f(patch_control_point<C> c [[stage_in]], float3 p [[position_in_patch]]) { return c[0].at + float4(p, 0); }",
            @"struct I { float4 c [[color(0)]]; };\nkernel void f(imageblock<I> b, ushort2 at [[thread_position_in_threadgroup]]) { I i = b.read(at); i.c.x = 1; b.write(i, at); }",
        };
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<FuzzMetalSPI> spi = (id)device;
        if (![device respondsToSelector:@selector(serializeRenderPipelineDescriptor:)] ||
            ![device respondsToSelector:@selector(serializeComputePipelineDescriptor:)]) return -1;
        NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray new];
        for (int i = 0; i < FUZZ_FUNCTIONS; i++) {
            id<MTLLibrary> library = [device newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n" stringByAppendingString:sources[i]]
                                                          options:nil error:nil];
            id<MTLFunction> f = [library newFunctionWithName:@"f"];
            if (!f || ![(id)library respondsToSelector:@selector(libraryDataContents)]) return -1;
            if (!(p->library_len[i] = keep(p->library[i], sizeof p->library[i], [(id<FuzzMetalSPI>)library libraryDataContents]))) return -1;
            [functions addObject:f];
        }
        /* A descriptor holds its functions' functionRef, 0 for one that is not a guest's. */
        const uint32_t numbers[FUZZ_FUNCTIONS] = {refs[0], refs[1], refs[2], refs[3], refs[4]};
        const uint32_t *named = numbers;
        Method ref = class_getInstanceMethod([functions[0] class], sel_registerName("functionRef"));
        if (!ref) return -1;
        IMP ours = imp_implementationWithBlock(^uint32_t(id f) {
            NSUInteger at = [functions indexOfObjectIdenticalTo:f];
            return at < FUZZ_FUNCTIONS ? named[at] : 0;
        });
        IMP was = method_setImplementation(ref, ours);
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = functions[FUZZ_VERTEX], r.fragmentFunction = functions[FUZZ_FRAGMENT];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        MTLComputePipelineDescriptor *c = [MTLComputePipelineDescriptor new];
        c.computeFunction = functions[FUZZ_KERNEL];
        MTLRenderPipelineDescriptor *patches = [MTLRenderPipelineDescriptor new];
        patches.vertexFunction = functions[FUZZ_PATCH], patches.fragmentFunction = functions[FUZZ_FRAGMENT];
        patches.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        patches.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat4;
        patches.vertexDescriptor.layouts[0].stride = 16;
        patches.vertexDescriptor.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        MTLTileRenderPipelineDescriptor *tile = [MTLTileRenderPipelineDescriptor new];
        tile.tileFunction = functions[FUZZ_TILE], tile.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        NSData *made[4] = {[spi serializeRenderPipelineDescriptor:r], [spi serializeComputePipelineDescriptor:c], [spi serializeRenderPipelineDescriptor:patches]};
        if ([device respondsToSelector:@selector(serializeTileRenderPipelineDescriptor:)]) made[3] = [spi serializeTileRenderPipelineDescriptor:tile];
        for (int i = 0; i < 4; i++) p->descriptor_len[i] = keep(p->descriptor[i], sizeof p->descriptor[i], made[i]);
        method_setImplementation(ref, was);
        return p->descriptor_len[0] && p->descriptor_len[1] && p->descriptor_len[2] ? 0 : -1;
    }
}

void fuzz_pipelines_only(const FuzzPipelines *p) {
    static const char *const readers[] = {"newRenderPipelineDescriptorWithSerializedData:deserializationContext:", "newTileRenderPipelineDescriptorWithSerializedData:deserializationContext:",
                                          "newComputePipelineDescriptorWithSerializedData:deserializationContext:"};
    static const int made[3][2] = {{0, 2}, {3, 3}, {1, 1}}; /* the descriptors each reads */
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    for (int i = 0; i < 3; i++) {
        SEL name = sel_registerName(readers[i]);
        Method method = class_getInstanceMethod([device class], name);
        if (!method) continue;
        void *(*was)(id, SEL, NSData *, id) = (void *(*)(id, SEL, NSData *, id))method_getImplementation(method);
        method_setImplementation(method, imp_implementationWithBlock(^void *(id d, NSData *data, id context) {
            for (int k = 0; k < 2; k++) {
                uint32_t n = p->descriptor_len[made[i][k]];
                if (n && data.length == n && !memcmp(data.bytes, p->descriptor[made[i][k]], n)) return was(d, name, data, context);
            }
            return NULL;
        }));
    }
}
