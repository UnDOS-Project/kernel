
#pragma once


#include <__config.hpp>

#if __has_include(<kernel/__api.hpp>)
#include <kernel/__api.hpp>
extern "C" [[noreturn]] UNDOS_KERNEL_PUBLIC_V1API(void, KE_RUNTIME_Panic, const char *msg);
#else
extern "C" [[noreturn]] void KE_RUNTIME_Panic(const char *msg) noexcept;
#endif

namespace kstd {

[[noreturn]] inline void panic(const char* msg) {
  KE_RUNTIME_Panic(msg);
}

}
