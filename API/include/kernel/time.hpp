
#pragma once
#include <kernel/__core.hpp>

#include <chrono.hpp>
#include <stdint.h>

/**
 * @ingroup TIME
 * @brief Method KE_TIME_SetIncrement
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_TIME_SetIncrement,
    kstd::chrono::nanoseconds nanoseconds);

/**
 * @ingroup TIME
 * @brief Method KE_TIME_UpdateSystemTime
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(void, KE_TIME_UpdateSystemTime);

/**
 * @ingroup TIME
 * @brief Method KE_TIME_GetSystemTime
 *
 */
UNDOS_KERNEL_PUBLIC_V1API([[nodiscard]] kstd::chrono::nanoseconds, KE_TIME_GetSystemTime);

/** Attempts two ordered 32-bit reads of the system counter. */
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_TIME_TrySnapshotSystemTime, uint64_t &nanoseconds);
