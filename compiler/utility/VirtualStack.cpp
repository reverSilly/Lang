#include "VirtualStack.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace reverSilly::Lang::Utility {

namespace {

size_t os_page_size() noexcept {
#if defined(_WIN32)
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return si.dwPageSize ? static_cast<size_t>(si.dwPageSize) : 4096ULL;
#else
    long ps = sysconf(_SC_PAGESIZE);
    return (ps > 0) ? static_cast<size_t>(ps) : 4096ULL;
#endif
}

size_t round_up_pow2(size_t n, size_t gran) noexcept {
    if (n == 0) return gran;
    return (n + gran - 1) & ~(gran - 1);
}

} // namespace

VirtualStack::VirtualStack(size_t reserve_bytes) {
    const size_t page = os_page_size();
    const size_t usable = round_up_pow2(reserve_bytes, page);
    const size_t total = usable + page; // trailing guard page stays inaccessible

#if defined(_WIN32)
    void* mem = VirtualAlloc(nullptr, total, MEM_RESERVE, PAGE_NOACCESS);
    if (!mem) {
        throw std::runtime_error("VirtualStack: VirtualAlloc reserve failed");
    }
#else
    void* mem = mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        throw std::runtime_error("VirtualStack: mmap reserve failed");
    }
#endif

    base_ = static_cast<uint8_t*>(mem);
    sp_ = base_;
    committed_ = base_;
    end_ = base_ + usable;
    capacity_ = usable;
    mapped_bytes_ = total;
    page_size_ = page;
}

VirtualStack::~VirtualStack() {
    release();
}

VirtualStack::VirtualStack(VirtualStack&& other) noexcept
    : base_(std::exchange(other.base_, nullptr)),
      sp_(std::exchange(other.sp_, nullptr)),
      committed_(std::exchange(other.committed_, nullptr)),
      end_(std::exchange(other.end_, nullptr)),
      capacity_(std::exchange(other.capacity_, 0)),
      mapped_bytes_(std::exchange(other.mapped_bytes_, 0)),
      page_size_(std::exchange(other.page_size_, 4096)) {}

VirtualStack& VirtualStack::operator=(VirtualStack&& other) noexcept {
    if (this != &other) {
        release();
        base_ = std::exchange(other.base_, nullptr);
        sp_ = std::exchange(other.sp_, nullptr);
        committed_ = std::exchange(other.committed_, nullptr);
        end_ = std::exchange(other.end_, nullptr);
        capacity_ = std::exchange(other.capacity_, 0);
        mapped_bytes_ = std::exchange(other.mapped_bytes_, 0);
        page_size_ = std::exchange(other.page_size_, 4096);
    }
    return *this;
}

void VirtualStack::ensure_committed(uint8_t* target) {
    if (target <= committed_) {
        return;
    }
    const size_t chunk = std::max(page_size_, kCommitChunkBytes);
    const size_t need = static_cast<size_t>(target - base_);
    const size_t rounded = round_up_pow2(need, chunk);
    const size_t new_commit_bytes = std::min(capacity_, rounded);
    uint8_t* new_committed = base_ + new_commit_bytes;
    const size_t delta = static_cast<size_t>(new_committed - committed_);
    if (delta == 0) {
        return;
    }

#if defined(_WIN32)
    if (!VirtualAlloc(committed_, delta, MEM_COMMIT, PAGE_READWRITE)) {
        throw std::runtime_error("VirtualStack: VirtualAlloc commit failed");
    }
#else
    if (mprotect(committed_, delta, PROT_READ | PROT_WRITE) != 0) {
        throw std::runtime_error("VirtualStack: mprotect commit failed");
    }
#endif
    committed_ = new_committed;
}

uint8_t* VirtualStack::alloc(uint64_t size, uint64_t align) {
    if (!base_) {
        throw std::runtime_error("VirtualStack::alloc: stack has been released");
    }
    const uintptr_t a = (align == 0) ? 1 : static_cast<uintptr_t>(align);
    const uintptr_t cur = reinterpret_cast<uintptr_t>(sp_);
    const uintptr_t aligned = (cur + a - 1) & ~(a - 1);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(end_);
    if (aligned < cur || aligned > limit || static_cast<uintptr_t>(size) > limit - aligned) {
        throw std::runtime_error("VirtualStack::alloc: stack overflow");
    }
    uint8_t* next_sp = reinterpret_cast<uint8_t*>(aligned + static_cast<uintptr_t>(size));
    if (next_sp > committed_) {
        ensure_committed(next_sp);
    }
    sp_ = next_sp;
    return reinterpret_cast<uint8_t*>(aligned);
}

uint8_t* VirtualStack::push(const void* src, uint64_t size, uint64_t align) {
    uint8_t* dst = alloc(size, align);
    if (size > 0 && src != nullptr) {
        std::memcpy(dst, src, static_cast<size_t>(size));
    }
    return dst;
}

uint8_t* VirtualStack::commit(uint8_t* m, uint8_t* ptr, uint64_t size, uint64_t align) noexcept {
    if (size == 0) {
        reset(m);
        return nullptr;
    }
    if (ptr < m || ptr >= sp_) {
        reset(m);
        return ptr;
    }
    const uintptr_t a = (align == 0) ? 1 : static_cast<uintptr_t>(align);
    const uintptr_t dst_u = (reinterpret_cast<uintptr_t>(m) + a - 1) & ~(a - 1);
    uint8_t* dst = reinterpret_cast<uint8_t*>(dst_u);
    if (dst != ptr) {
        std::memmove(dst, ptr, static_cast<size_t>(size));
    }
    sp_ = dst + static_cast<size_t>(size);
    return dst;
}

void VirtualStack::release() noexcept {
    if (base_) {
#if defined(_WIN32)
        VirtualFree(base_, 0, MEM_RELEASE);
#else
        munmap(base_, mapped_bytes_);
#endif
        base_ = nullptr;
        sp_ = nullptr;
        committed_ = nullptr;
        end_ = nullptr;
        capacity_ = 0;
        mapped_bytes_ = 0;
    }
}

} // namespace reverSilly::Lang::Utility
