#include "../utility/VirtualStack.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <utility>

using reverSilly::Lang::Utility::VirtualStack;

int main() {
    // 1. Reserve-then-commit: zero committed bytes until first alloc
    VirtualStack st(256 * 1024);
    assert(st.base() != nullptr);
    assert(st.capacity() >= 256 * 1024);
    assert(st.used() == 0);
    assert(st.committed() == 0);

    uint8_t* m0 = st.mark();
    uint8_t b1 = 0xAB;
    uint8_t* p1 = st.push(&b1, 1, 1);
    assert(*p1 == 0xAB);
    assert(st.committed() >= VirtualStack::kCommitChunkBytes);
    assert(st.committed() < st.capacity());

    // 2. Multi-chunk incremental commit growth
    uint8_t* big = st.alloc(100 * 1024, 16);
    assert((reinterpret_cast<uintptr_t>(big) & 15ULL) == 0);
    big[0] = 0x12;
    big[100 * 1024 - 1] = 0x34;
    assert(st.committed() >= 100 * 1024);
    st.reset(m0);

    // 3. Alignment, push, contains
    uint8_t* p_align1 = st.push(&b1, 1, 1);
    uint64_t v64 = 0x1122334455667788ULL;
    uint8_t* p2 = st.push(&v64, 8, 8);
    assert((reinterpret_cast<uintptr_t>(p2) & 7ULL) == 0);
    uint64_t read_back = 0;
    std::memcpy(&read_back, p2, 8);
    assert(read_back == v64);
    assert(st.contains(p_align1) && st.contains(p2));

    // 4. Commit inside [mark, sp_) compacts down to aligned mark
    uint8_t* m1 = st.mark();
    uint64_t junk1 = 111, junk2 = 222, keep_v = 333;
    (void)st.push(&junk1, 8, 8);
    (void)st.push(&junk2, 8, 8);
    uint8_t* keep_p = st.push(&keep_v, 8, 8);
    uint8_t* compacted = st.commit(m1, keep_p, 8, 8);
    uint8_t* expected = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(m1) + 7ULL) & ~7ULL);
    assert(compacted == expected);
    std::memcpy(&read_back, compacted, 8);
    assert(read_back == 333);
    assert(st.mark() == expected + 8);

    // 5. Commit with external (.rodata / static) pointer resets mark and returns pointer unchanged
    static const uint64_t kRodata = 0xDEADBEEFCAFEBABEULL;
    uint8_t* m2 = st.mark();
    (void)st.push(&junk1, 8, 8);
    uint8_t* ext_ptr = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(&kRodata));
    uint8_t* res_ext = st.commit(m2, ext_ptr, 8, 8);
    assert(res_ext == ext_ptr);
    assert(st.mark() == m2);

    // 6. Commit with pre-mark pointer resets to mark and preserves pre-mark pointer
    uint8_t* res_pre = st.commit(m2, p2, 8, 8);
    assert(res_pre == p2);
    assert(st.mark() == m2);

    // 7. Commit with size == 0 resets to mark and returns nullptr
    assert(st.commit(m0, nullptr, 0, 1) == nullptr);
    assert(st.mark() == m0);
    assert(st.used() == 0);

    // 8. Overflow throws std::runtime_error cleanly
    bool threw = false;
    try {
        (void)st.alloc(st.capacity() + 1, 1);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);

    // 9. Move semantics preserve fixed base address & committed watermark
    uint8_t* orig_base = st.base();
    size_t orig_committed = st.committed();
    VirtualStack st2 = std::move(st);
    assert(st.base() == nullptr && st.committed() == 0);
    assert(st2.base() == orig_base && st2.committed() == orig_committed);
    st2.release();
    assert(st2.base() == nullptr && st2.committed() == 0);

    std::cout << "All VirtualStack unit tests passed!" << std::endl;
    return 0;
}
