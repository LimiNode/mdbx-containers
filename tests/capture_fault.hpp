#pragma once
#ifndef MDBX_CONTAINERS_HEADER_CAPTURE_FAULT_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_CAPTURE_FAULT_HPP_INCLUDED

// Include once per single-threaded fault-injection executable.
#include <cstddef>
#include <cstdlib>
#include <new>

namespace {

std::size_t g_fault_size = 0;
unsigned g_fault_remaining = 0;

void* allocate(std::size_t size) {
    if (g_fault_remaining && size == g_fault_size && --g_fault_remaining == 0) {
        throw std::bad_alloc();
    }
    if (void* ptr = std::malloc(size ? size : 1)) return ptr;
    throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
#if __cplusplus >= 201402L || defined(_MSC_VER)
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
#endif

#endif // MDBX_CONTAINERS_HEADER_CAPTURE_FAULT_HPP_INCLUDED
