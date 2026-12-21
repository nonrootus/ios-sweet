/* CoreAnimation filter uniforms for the 20H392 EAGL renderer. */
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uuid/uuid.h>

extern void redwood_gl_function_values(void *context, unsigned function,
    unsigned index, size_t components, size_t count, const float *values);

typedef void (*uniform_fn)(void *, unsigned, size_t, size_t, const float *);
static uniform_fn original_uniform;

/*
 * Shadow-cache CoreAnimation's per-function (index 0, up to 20 floats) filter
 * uniform vectors so unchanged draws skip cross-TU redwood_gl_function_values()
 * calls and 80-byte copies on backboardd's 120 Hz render thread.
 */
static void *shadow_context;
static _Alignas(16) uint32_t shadow_words[90][20];
static uint8_t shadow_len[90];

static inline bool
uniform_words_equal(const uint32_t *cached, const float *values, size_t n)
{
    switch (n) {
    case 1: {
        uint32_t b0;
        __builtin_memcpy(&b0, values, 4);
        return cached[0] == b0;
    }
    case 2: {
        uint64_t a0, b0;
        __builtin_memcpy(&a0, cached, 8);
        __builtin_memcpy(&b0, values, 8);
        return a0 == b0;
    }
    case 4: {
        uint64_t a0, a1, b0, b1;
        __builtin_memcpy(&a0, cached, 8);
        __builtin_memcpy(&a1, cached + 2, 8);
        __builtin_memcpy(&b0, values, 8);
        __builtin_memcpy(&b1, values + 2, 8);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    case 8: {
        uint64_t a0, a1, a2, a3, b0, b1, b2, b3;
        __builtin_memcpy(&a0, cached, 8);
        __builtin_memcpy(&a1, cached + 2, 8);
        __builtin_memcpy(&a2, cached + 4, 8);
        __builtin_memcpy(&a3, cached + 6, 8);
        __builtin_memcpy(&b0, values, 8);
        __builtin_memcpy(&b1, values + 2, 8);
        __builtin_memcpy(&b2, values + 4, 8);
        __builtin_memcpy(&b3, values + 6, 8);
        return ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) == 0;
    }
    case 16: {
        uint64_t diff = 0;
        for (size_t i = 0; i < 16; i += 4) {
            uint64_t a0, a1, b0, b1;
            __builtin_memcpy(&a0, cached + i, 8);
            __builtin_memcpy(&a1, cached + i + 2, 8);
            __builtin_memcpy(&b0, values + i, 8);
            __builtin_memcpy(&b1, values + i + 2, 8);
            diff |= (a0 ^ b0) | (a1 ^ b1);
        }
        return diff == 0;
    }
    case 20: {
        uint64_t diff = 0;
        for (size_t i = 0; i < 20; i += 4) {
            uint64_t a0, a1, b0, b1;
            __builtin_memcpy(&a0, cached + i, 8);
            __builtin_memcpy(&a1, cached + i + 2, 8);
            __builtin_memcpy(&b0, values + i, 8);
            __builtin_memcpy(&b1, values + i + 2, 8);
            diff |= (a0 ^ b0) | (a1 ^ b1);
        }
        return diff == 0;
    }
    default: {
        size_t i = 0;
        uint64_t diff = 0;
        for (; i + 2 <= n; i += 2) {
            uint64_t a, b;
            __builtin_memcpy(&a, cached + i, 8);
            __builtin_memcpy(&b, values + i, 8);
            diff |= a ^ b;
        }
        if (i < n) {
            uint32_t b;
            __builtin_memcpy(&b, values + i, 4);
            diff |= cached[i] ^ b;
        }
        return diff == 0;
    }
    }
}

__attribute__((noinline)) static void
forward_uniform_update(void *context, unsigned fn, unsigned index,
    size_t components, size_t count, const float *values, size_t copy_words)
{
    shadow_context = context;
    if (copy_words != 0) {
        shadow_len[fn] = (uint8_t)copy_words;
        __builtin_memcpy(shadow_words[fn], values, copy_words * sizeof(uint32_t));
    }
    redwood_gl_function_values(context, fn, index, components, count, values);
    original_uniform(context, index, components, count, values);
}

static void
forward_uniform(void *context, unsigned index, size_t components, size_t count,
    const float *values)
{
    const uint8_t *function = *(const uint8_t *const *)((const uint8_t *)context + 0x10);
    if (__builtin_expect(function != NULL, 1)) {
        unsigned fn = function[0x10];
        bool same_ctx = __builtin_expect(context == shadow_context, 1);
        if (__builtin_expect(index == 0 && fn < 90 && values != NULL, 1)) {
            size_t total = components * count;
            if (__builtin_expect(components > 0 && components <= 20 &&
                count > 0 && count <= 20 && total <= 20, 1)) {
                if (__builtin_expect(!same_ctx || shadow_len[fn] != (uint8_t)total ||
                    !uniform_words_equal(shadow_words[fn], values, total), 0)) {
                    forward_uniform_update(context, fn, 0, components, count, values, total);
                    return;
                }
            } else if (__builtin_expect(!same_ctx, 0)) {
                forward_uniform_update(context, fn, index, components, count, values, 0);
                return;
            }
        } else if (__builtin_expect(!same_ctx, 0)) {
            forward_uniform_update(context, fn, index, components, count, values, 0);
            return;
        }
    }
    original_uniform(context, index, components, count, values);
}

/* The vtable and original method are from the same iPhone X 16.7.16 cache
 * as the Topaz EAGL integration. The copy-on-write change is process-local. */
void
sweet_install_ca_uniforms(void)
{
    static const uuid_t cache_uuid = {
        0x8f, 0x97, 0x04, 0x52, 0xc9, 0xe3, 0x3e, 0x88,
        0xb1, 0x14, 0xfe, 0xb1, 0x86, 0x4b, 0xc9, 0xe0,
    };
    const char *name = getprogname();
    bool (*get_uuid)(uuid_t) = dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_uuid");
    const void *(*get_range)(size_t *) = dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
    uuid_t actual;
    if (name == NULL || strcmp(name, "backboardd") != 0 || get_uuid == NULL ||
        !get_uuid(actual) || memcmp(actual, cache_uuid, sizeof(actual)) != 0 || get_range == NULL) {
        return;
    }

    const uintptr_t cache_base = 0x180000000UL;
    const uintptr_t slot_offset = 0x1d5b2f6e8UL + 0x10 + 0x388 - cache_base;
    const uintptr_t original_offset = 0x1884b21acUL - cache_base;
    size_t size = 0;
    uintptr_t cache = (uintptr_t)get_range(&size);
    if (cache == 0 || size < slot_offset + sizeof(uintptr_t) || size <= original_offset) {
        return;
    }

    uintptr_t *slot = (uintptr_t *)(cache + slot_offset);
    uintptr_t expected = cache + original_offset;
    if (*slot != expected) {
        fputs("SWEET CA: filter uniform slot mismatch\n", stderr);
        return;
    }
    vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
    kern_return_t rc = vm_protect(mach_task_self(), page, vm_page_size, false,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (rc != KERN_SUCCESS) {
        fprintf(stderr, "SWEET CA: filter uniform table protection rc=%d\n", rc);
        return;
    }

    original_uniform = (uniform_fn)expected;
    *slot = (uintptr_t)forward_uniform;
    rc = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
    fprintf(stderr, "SWEET CA: filter uniform hook installed, restore rc=%d\n", rc);
}
