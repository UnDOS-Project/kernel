
#pragma once

#include <kernel/__core.hpp>
#include <kernel/fwd/KObjectPtr.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <expected.hpp>
#include <span.hpp>

namespace kernel {
struct KProcessObject;
using CreateProcessResult = kstd::expected<KObjectPtr<KProcessObject>, kstd::error_code>;
}

// Empty arguments preserve the boot-time CreateProcess(path) contract.
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#endif
extern "C" UNDOS_KERNEL_PUBLIC_V1API(
    kernel::CreateProcessResult,
    KE_USER_CreateProcess,
    const kstd::string_view &exec_path, const kstd::string_view &arguments = {});
extern "C" UNDOS_KERNEL_PUBLIC_V1API(
    kernel::CreateProcessResult,
    KE_USER_CreateProcessWithHandles,
    const kstd::string_view &exec_path, const kstd::string_view &arguments,
    kstd::span<const kernel::ProcessHandleTable::EntryView> handles);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
