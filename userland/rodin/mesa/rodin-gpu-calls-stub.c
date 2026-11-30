/*
 * sweet's sweet-gpu-calls.c times libOSMesa's calls into the SweetAdreno user client and sends EAGL's
 * direct-panel requests (selector 0x7f) on that connection. On rodin the connection is RodinMaliGPU's,
 * whose selectors are panthor's, and the direct panel path is sweet_k6a's panel: neither applies. The
 * same interface, doing nothing: no times, every request refused.
 */
#include "sweet-gpu-calls.h"

#include <string.h>

bool
sweet_gpu_calls_install(void)
{
	return false;
}

void
sweet_gpu_calls_sample(struct sweet_gpu_calls *out)
{
	memset(out, 0, sizeof(*out));
}

int
sweet_gpu_call(uint32_t selector, void *data, size_t size)
{
	(void)selector;
	(void)data;
	(void)size;
	return -1;
}
