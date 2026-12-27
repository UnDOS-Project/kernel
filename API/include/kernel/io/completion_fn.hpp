
#pragma once

#include <kernel/cfunc.hpp>
#include <kernel/fwd/IoContextId.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/io/cancel_result.hpp>
#include <kernel/io/completion_flags.hpp>
#include <kernel/io/in_flight_handle.hpp>
#include <kernel/io/request_id.hpp>

namespace kernel {

// Drivers ALWAYS call KE_IO_Complete(handle, ...); they never invoke caller callbacks.
// `cookie` is the value the caller passed at submission. It lets the caller
// find its state even when notification runs before submit returns.
using IoCompletionFn = cfunc<void(
    void* cookie,
    IoFlightHandle handle,
    kstd::error_code status,
    size_t transferred,
    IoCompletionFlags flags)>;

}// namespace kernel
