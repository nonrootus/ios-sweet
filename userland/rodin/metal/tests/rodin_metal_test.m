/*
 * metal_compute_test: the Metal.framework API, one process, end to end: MTLCreateSystemDefaultDevice ->
 * newCommandQueue -> newLibraryWithURL: (a .metallib with one kernel, "bc") -> newFunctionWithName: ->
 * newComputePipelineStateWithFunction:error: -> a compute encoder that dispatches it -> read back.
 *
 * It goes through Apple's Metal.framework into the plug-in (src/metal_driver.m, bundled as HakiosMetal.bundle),
 * which the kernel names by IOAcceleratorES's MetalPluginName (boot-arg metal=1, metal_props on). The kernel is
 * tools/air/buffer_compare.ll, packed by tools/air/mkmetallib.py: dst[0] = (dst == src ? 1 : 2),
 * dst[1] = (dst + 1 == src ? 3 : 4), so with two separate buffers the expected result is 2,4.
 *
 *   metal_compute_test [LIBRARY.metallib]     default: buffer_compare.metallib in the working directory
 *
 * The verdict line is "mali-metal: ok=1 ..." (or ok=0 with the step that failed), as metal_compute_test.c prints.
 * Built with ARC against the iPhoneOS 16.5 SDK; see components/metal/docs/ (metal-plugin notes) for the command line.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

#define FAIL(step, ...)                                  \
	do {                                                 \
		printf("mali-metal: ok=0 %s: ", step);           \
		printf(__VA_ARGS__);                             \
		printf("\n");                                    \
		return 1;                                        \
	} while (0)

static NSString *
describe(NSError *error)
{
	return error != nil ? [error localizedDescription] : @"(no error object)";
}

/*
 * rodin: CoreAnimation's two-attachment pass in small (xnu104: an offscreen pass whose attachment 1 held the shape and
 * attachment 0 stayed empty; xnu105: draw 2 read zero from colour 1). Draw 1 writes red, draw 2 framebuffer-fetches
 * it and writes it to colour 0. Attachment 0 is cleared blue first unless said otherwise.
 *   0  fbw to colour 1 (colour 0 masked off), fbf from colour 1 to colour 0 (colour 1 masked off); attachment 1 stored
 *   1  the same, attachment 1 memoryless and not stored, as CoreAnimation's is
 *   2  one attachment, cleared black: rf red to colour 0, then fbs fetches colour 0 and swaps red and blue: blue right
 *   3  as 0 with no write mask on either attachment in either pipeline
 *   4  as 0 with blending (one, zero) on in both pipelines, which keeps a later draw from killing an earlier one
 */
static int
fetch_test(id<MTLDevice> device, id<MTLCommandQueue> queue, NSString *path, int variant)
{
	NSError *error = nil;
	id<MTLLibrary> lib = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
	if (lib == nil) {
		printf("mali-metal: fetch%d ok=0 library: %s\n", variant, [describe(error) UTF8String]);
		return 1;
	}
	bool one = variant == 2;
	id<MTLFunction> rv = [lib newFunctionWithName:@"rv"];
	id<MTLFunction> f1 = [lib newFunctionWithName:one ? @"rf" : @"fbw"], f2 = [lib newFunctionWithName:one ? @"fbs" : @"fbf"];
	if (rv == nil || f1 == nil || f2 == nil) {
		printf("mali-metal: fetch%d ok=0 functions %d %d %d\n", variant, rv != nil, f1 != nil, f2 != nil);
		return 1;
	}
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = rv;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	if (!one) {
		d.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
	}
	if (variant == 4) {
		for (int i = 0; i < 2; i++) {
			d.colorAttachments[i].blendingEnabled = YES;
			d.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
			d.colorAttachments[i].sourceAlphaBlendFactor = MTLBlendFactorOne;
			d.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorZero;
			d.colorAttachments[i].destinationAlphaBlendFactor = MTLBlendFactorZero;
		}
	}
	d.fragmentFunction = f1;
	if (!one && variant != 3) {
		d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
		d.colorAttachments[1].writeMask = MTLColorWriteMaskAll;
	}
	id<MTLRenderPipelineState> pw = [device newRenderPipelineStateWithDescriptor:d error:&error];
	d.fragmentFunction = f2;
	if (!one && variant != 3) {
		d.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
		d.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
	}
	id<MTLRenderPipelineState> pf = [device newRenderPipelineStateWithDescriptor:d error:&error];
	if (pw == nil || pf == nil) {
		printf("mali-metal: fetch%d ok=0 pipelines %d %d: %s\n", variant, pw != nil, pf != nil, [describe(error) UTF8String]);
		return 1;
	}
	MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
										     width:64 height:64 mipmapped:NO];
	t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	t.storageMode = MTLStorageModeShared;
	id<MTLTexture> a0 = [device newTextureWithDescriptor:t];
	if (variant == 1) {
		t.storageMode = MTLStorageModeMemoryless;
	}
	id<MTLTexture> a1 = one ? nil : [device newTextureWithDescriptor:t];
	float corners[24] = { -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, -1, 0, 1, 1, 1, 0, 1, -1, 1, 0, 1 };
	id<MTLBuffer> vb = [device newBufferWithBytes:corners length:sizeof(corners) options:MTLResourceStorageModeShared];
	if (a0 == nil || (!one && a1 == nil) || vb == nil) {
		printf("mali-metal: fetch%d ok=0 textures %d %d buffer %d\n", variant, a0 != nil, a1 != nil, vb != nil);
		return 1;
	}
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = a0;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].clearColor = one ? MTLClearColorMake(0, 0, 0, 1) : MTLClearColorMake(0, 0, 1, 1);
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	if (!one) {
		rp.colorAttachments[1].texture = a1;
		rp.colorAttachments[1].loadAction = MTLLoadActionClear;
		rp.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
		rp.colorAttachments[1].storeAction = variant == 1 ? MTLStoreActionDontCare : MTLStoreActionStore;
	}
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setVertexBuffer:vb offset:0 atIndex:0];
	[e setRenderPipelineState:pw];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
	[e setRenderPipelineState:pf];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	uint32_t c0 = 0, c1 = 0;
	[a0 getBytes:&c0 bytesPerRow:4 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
	if (!one && variant != 1) {
		[a1 getBytes:&c1 bytesPerRow:4 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
	}
	uint32_t want = one ? 0xff0000ffu : 0xffff0000u;
	int ok = c0 == want;
	printf("mali-metal: fetch%d ok=%d status %ld attachment0 %08x (want %08x; ff0000ff blue, ffff0000 red, 0 = fetched "
	       "zero) attachment1 %08x\n", variant, ok, (long)[cb status], c0, want, c1);
	return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	@autoreleasepool {
		NSString *path = argc > 1 ? [NSString stringWithUTF8String:argv[1]]
		                          : [[NSFileManager defaultManager] currentDirectoryPath];
		if (argc <= 1) {
			path = [path stringByAppendingPathComponent:@"buffer_compare.metallib"];
		}

		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		if (device == nil) {
			FAIL("device", "MTLCreateSystemDefaultDevice returned nil (is metal=1 set and metal_props on run?)");
		}
		printf("mali-metal: device %s\n", [[device name] UTF8String]);

		id<MTLCommandQueue> queue = [device newCommandQueue];
		if (queue == nil) {
			FAIL("queue", "newCommandQueue returned nil");
		}

		NSError *error = nil;
		id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
		if (library == nil) {
			FAIL("library", "%s", [describe(error) UTF8String]);
		}
		printf("mali-metal: library functions: %s\n", [[[library functionNames] componentsJoinedByString:@","] UTF8String]);

		id<MTLFunction> function = [library newFunctionWithName:@"bc"];
		if (function == nil) {
			FAIL("function", "no kernel named bc in %s", [path UTF8String]);
		}

		error = nil;
		id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
		if (pipeline == nil) {
			FAIL("pipeline", "%s", [describe(error) UTF8String]);
		}
		printf("mali-metal: pipeline maxThreads=%lu width=%lu\n",
		       (unsigned long)[pipeline maxTotalThreadsPerThreadgroup],
		       (unsigned long)[pipeline threadExecutionWidth]);

		id<MTLBuffer> dst = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
		id<MTLBuffer> src = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
		if (dst == nil || src == nil) {
			FAIL("buffer", "newBufferWithLength:64 returned nil");
		}
		memset([dst contents], 0, 64);
		memset([src contents], 0, 64);

		id<MTLCommandBuffer> commands = [queue commandBuffer];
		id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
		if (commands == nil || encoder == nil) {
			FAIL("encoder", "commandBuffer or computeCommandEncoder returned nil");
		}
		[encoder setComputePipelineState:pipeline];
		[encoder setBuffer:dst offset:0 atIndex:0];
		[encoder setBuffer:src offset:0 atIndex:1];
		[encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[encoder endEncoding];
		[commands commit];
		[commands waitUntilCompleted];
		if ([commands status] != MTLCommandBufferStatusCompleted) {
			FAIL("dispatch", "command buffer status %ld: %s", (long)[commands status],
			     [describe([commands error]) UTF8String]);
		}

		const uint32_t *d = [dst contents];
		int ok = d[0] == 2 && d[1] == 4;
		printf("mali-metal: ok=%d dst=%u,%u expected 2,4\n", ok, d[0], d[1]);
		NSString *fetch = [[path stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"fetch.metallib"];
		if ([[NSFileManager defaultManager] fileExistsAtPath:fetch]) {
			for (int v = 0; v <= 4; v++) {
				fetch_test(device, queue, fetch, v);
			}
		}
		return ok ? 0 : 1;
	}
}
