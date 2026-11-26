#include "memory/guest_memory.h"

#include <cstdio>
#include <cstdlib>

#define WAKFU_CHECK(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__,    \
                         #cond);                                              \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

int main() {
    wakfu::GuestMemory mem;
    WAKFU_CHECK(mem.initialize());
    WAKFU_CHECK(mem.base() != nullptr);

    // Out-of-range commit must fail
    WAKFU_CHECK(!mem.commit(0xFFFFFFFFU, 2));
    WAKFU_CHECK(!mem.commit(0x82000000U, 0));

    // Commit across low, image, kernel, physical, and top 4GB addresses
    const uint32_t probe_vas[] = {
        0x00010000U,
        0x82000000U,
        0x8E000000U,
        0xA0000000U,
        0xFFFFF000U,
    };

    for (uint32_t va : probe_vas) {
        WAKFU_CHECK(!mem.is_committed(va, 4096));
        WAKFU_CHECK(mem.commit(va, 4096));
        WAKFU_CHECK(mem.is_committed(va, 4096));

        mem.write_u8(va + 0x10, 0xAB);
        WAKFU_CHECK(mem.read_u8(va + 0x10) == 0xAB);

        mem.write_u16_be(va + 0x12, 0x1234U);
        WAKFU_CHECK(mem.read_u16_be(va + 0x12) == 0x1234U);
        WAKFU_CHECK(mem.read_u8(va + 0x12) == 0x12 && mem.read_u8(va + 0x13) == 0x34);

        mem.write_u32_be(va + 0x18, 0xDEADBEEFU);
        WAKFU_CHECK(mem.read_u32_be(va + 0x18) == 0xDEADBEEFU);
        WAKFU_CHECK(mem.read_u8(va + 0x18) == 0xDE && mem.read_u8(va + 0x1B) == 0xEF);

        mem.write_u64_be(va + 0x20, 0x0123456789ABCDEFULL);
        WAKFU_CHECK(mem.read_u64_be(va + 0x20) == 0x0123456789ABCDEFULL);
        WAKFU_CHECK(mem.read_u32_be(va + 0x20) == 0x01234567U);
        WAKFU_CHECK(mem.read_u32_be(va + 0x24) == 0x89ABCDEFU);
    }

    // Verify zero-copy OS-level aliasing between 0xA4000000 and 0xC4000000
    WAKFU_CHECK(mem.commit(0xA4010000U, 4096));
    mem.write_u32_be(0xC4010020U, 0xCAFEBABEU);
    asm volatile("" ::: "memory");
    WAKFU_CHECK(mem.read_u32_be(0xA4010020U) == 0xCAFEBABEU);
    mem.write_u32_be(0xA4010020U, 0x00000000U);
    asm volatile("" ::: "memory");
    WAKFU_CHECK(mem.read_u32_be(0xC4010020U) == 0x00000000U);

    std::printf("[PASS] test_guest_memory\n");
    return 0;
}
