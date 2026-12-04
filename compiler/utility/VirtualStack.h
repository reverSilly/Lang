#pragma once

#include <cstddef>
#include <cstdint>

namespace reverSilly::Lang::Utility {

// Cross-platform fixed-base linear virtual memory stack (ADR-0004 Decision 1).
// Uses two-phase reserve-then-commit:
//   - POSIX: mmap(PROT_NONE) reserve + incremental mprotect(PROT_READ | PROT_WRITE) commit
//   - Windows: VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS) + incremental MEM_COMMIT(PAGE_READWRITE)
// Trailing 1-page guard page stays inaccessible. Base address never moves for stack lifetime.
class VirtualStack {
public:
    static constexpr size_t kDefaultReserveBytes = 64ULL * 1024ULL * 1024ULL; // 64 MiB
    static constexpr size_t kCommitChunkBytes = 64ULL * 1024ULL;              // 64 KiB

    explicit VirtualStack(size_t reserve_bytes = kDefaultReserveBytes);
    ~VirtualStack();

    VirtualStack(const VirtualStack&) = delete;
    VirtualStack& operator=(const VirtualStack&) = delete;

    VirtualStack(VirtualStack&& other) noexcept;
    VirtualStack& operator=(VirtualStack&& other) noexcept;

    uint8_t* base() const noexcept { return base_; }
    size_t capacity() const noexcept { return capacity_; }
    size_t committed() const noexcept { return base_ ? static_cast<size_t>(committed_ - base_) : 0; }
    size_t used() const noexcept { return base_ ? static_cast<size_t>(sp_ - base_) : 0; }
    bool contains(const uint8_t* p) const noexcept { return p >= base_ && p < sp_; }

    uint8_t* mark() const noexcept { return sp_; }

    void reset(uint8_t* m) noexcept {
        if (m >= base_ && m <= sp_) {
            sp_ = m;
        }
    }

    uint8_t* alloc(uint64_t size, uint64_t align);
    uint8_t* push(const void* src, uint64_t size, uint64_t align);

    // Compacts [ptr, ptr + size) down to aligned `mark` if `ptr` lies in [mark, sp_).
    // If `ptr` is outside [mark, sp_) (e.g. .rodata, outer frame, or pre-mark), resets to `mark`
    // and returns `ptr` unchanged with zero memmove.
    uint8_t* commit(uint8_t* m, uint8_t* ptr, uint64_t size, uint64_t align) noexcept;

    void clear() noexcept { sp_ = base_; }
    void release() noexcept;

private:
    void ensure_committed(uint8_t* target);

    uint8_t* base_ = nullptr;
    uint8_t* sp_ = nullptr;
    uint8_t* committed_ = nullptr;
    uint8_t* end_ = nullptr;
    size_t capacity_ = 0;
    size_t mapped_bytes_ = 0;
    size_t page_size_ = 4096;
};

} // namespace reverSilly::Lang::Utility
