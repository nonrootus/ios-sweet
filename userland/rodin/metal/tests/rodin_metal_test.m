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
		return ok ? 0 : 1;
	}
}
