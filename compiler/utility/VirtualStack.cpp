#include "VirtualStack.h"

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

size_t round_up_page(size_t n, size_t page) noexcept {
    if (n == 0) return page;
    return (n + page - 1) & ~(page - 1);
}

} // namespace

VirtualStack::VirtualStack(size_t reserve_bytes) {
    const size_t page = os_page_size();
    const size_t usable = round_up_page(reserve_bytes, page);
    const size_t total = usable + page; // trailing guard page

#if defined(_WIN32)
    void* mem = VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        throw std::runtime_error("VirtualStack: VirtualAlloc failed");
    }
    DWORD old_prot = 0;
    if (!VirtualProtect(static_cast<uint8_t*>(mem) + usable, page, PAGE_NOACCESS, &old_prot)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        throw std::runtime_error("VirtualStack: VirtualProtect guard page failed");
    }
#else
    void* mem = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        throw std::runtime_error("VirtualStack: mmap failed");
    }
    if (mprotect(static_cast<uint8_t*>(mem) + usable, page, PROT_NONE) != 0) {
        munmap(mem, total);
        throw std::runtime_error("VirtualStack: mprotect guard page failed");
    }
#endif

    base_ = static_cast<uint8_t*>(mem);
    sp_ = base_;
    end_ = base_ + usable;
    capacity_ = usable;
    mapped_bytes_ = total;
}

VirtualStack::~VirtualStack() {
    release();
}

VirtualStack::VirtualStack(VirtualStack&& other) noexcept
    : base_(std::exchange(other.base_, nullptr)),
      sp_(std::exchange(other.sp_, nullptr)),
      end_(std::exchange(other.end_, nullptr)),
      capacity_(std::exchange(other.capacity_, 0)),
      mapped_bytes_(std::exchange(other.mapped_bytes_, 0)) {}

VirtualStack& VirtualStack::operator=(VirtualStack&& other) noexcept {
    if (this != &other) {
        release();
        base_ = std::exchange(other.base_, nullptr);
        sp_ = std::exchange(other.sp_, nullptr);
        end_ = std::exchange(other.end_, nullptr);
        capacity_ = std::exchange(other.capacity_, 0);
        mapped_bytes_ = std::exchange(other.mapped_bytes_, 0);
    }
    return *this;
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
    sp_ = reinterpret_cast<uint8_t*>(aligned + static_cast<uintptr_t>(size));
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
        end_ = nullptr;
        capacity_ = 0;
        mapped_bytes_ = 0;
    }
}

} // namespace reverSilly::Lang::Utility
