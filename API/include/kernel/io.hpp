#pragma once

#include <expected.hpp>
#include <list.hpp>
#include <new.hpp>
#include <span.hpp>
#include <type_traits.hpp>
#include <utility.hpp>

#include <kernel/acquired_device.hpp>
#include <kernel/cfunc.hpp>
#include <kernel/device.hpp>
#include <kernel/fwd/IoContextId.hpp>
#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/io/cancel_result.hpp>
#include <kernel/io/completion_flags.hpp>
#include <kernel/io/completion_fn.hpp>
#include <kernel/io/producer.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KDeviceObject.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/kobject/KInterruptServiceRoutineObject.hpp>

namespace kernel {
using KDeviceBusResult        = kstd::expected<KDevicePtr<KDeviceBus>, kstd::error_code>;
using KDeviceResult           = kstd::expected<KDevicePtr<KDevice>, kstd::error_code>;
using KInterruptRoutineResult = kstd::expected<KObjectPtr<KInterruptServiceRoutineObject>, kstd::error_code>;

// Medium geometry reported by a block device (KDriverObject::GetMediaInfo).
struct KDiskMediaInfo {
  uint32_t sectorSize{0};
  uint64_t sectorCount{0};
  bool removable{false};
};

// Typed result of submitting an async request to the IO Manager.
using IoSubmitResult = kstd::expected<IoFlightHandle, kstd::error_code>;

using KIOObjectResult = kstd::expected<KObjectPtr<KIOObject>, kstd::error_code>;
}// namespace kernel

enum class CreateDeviceFlags : uint16_t {
  None            = 0,
  MultipleAllowed = 1 << 1,//< Treats name as a base name and appends a number to it to make it unique
};

inline CreateDeviceFlags operator|(CreateDeviceFlags lhs, CreateDeviceFlags rhs) { return static_cast<CreateDeviceFlags>(static_cast<uint16_t>(lhs) | static_cast<uint16_t>(rhs)); }
inline bool operator&(CreateDeviceFlags a, CreateDeviceFlags b) { return (static_cast<uint16_t>(a) & static_cast<uint16_t>(b)) != 0; }

/**
 * @ingroup IO
 * @brief Method KE_IO_CreateDevice
 *
 * Creates a device object. The device name is OPTIONAL (Windows-style): a
 * non-empty name inserts the device into the \Device object namespace (used
 * only for stable singletons), while an empty name yields an unnamed device
 * that never enters the namespace and therefore cannot collide with siblings.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDeviceResult,
    KE_IO_CreateDevice,
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize, const kstd::string_view& baseDeviceName,
    kernel::DeviceType deviceType, CreateDeviceFlags flags = CreateDeviceFlags::None);

/**
 * @ingroup IO
 * @brief Method KE_IO_CreateBus
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDeviceBusResult,
    KE_IO_CreateBus,
    kernel::KObjectPtr<kernel::KDriverObject> driver, size_t deviceExtensionSize,
    const kstd::string_view& busName, CreateDeviceFlags flags = CreateDeviceFlags::None);

// Builds the device context in place (extension memory, already allocated).
using DeviceContextConstructor = void (*)(void*);

/**
 * @ingroup IO
 * @brief KE_IO_CreateDevice / KE_IO_CreateBus with a context constructor.
 *
 * construct (if set) runs on the extension and destroy is installed before
 * the device is published (\Device name, topology table), so nothing can
 * observe a half-built context. Used by KE_IO_Create*WithContext.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDeviceResult,
    KE_IO_CreateDeviceEx,
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    size_t deviceExtensionSize, const kstd::string_view& baseDeviceName,
    kernel::DeviceType deviceType, CreateDeviceFlags flags,
    DeviceContextConstructor construct, kernel::DataBuffer::Destructor destroy);

UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDeviceBusResult,
    KE_IO_CreateBusEx,
    kernel::KObjectPtr<kernel::KDriverObject> driver, size_t deviceExtensionSize,
    const kstd::string_view& busName, CreateDeviceFlags flags,
    DeviceContextConstructor construct, kernel::DataBuffer::Destructor destroy);

/**
 * @ingroup IO
 * @brief Method KE_IO_AttachFilterDevice
 *
 * Attaches sourceDevice on top of targetDevice's device stack and returns
 * the device that sourceDevice now sits on top of. Both devices must have
 * been created through KE_IO_Create*; IO records the link in its topology
 * table (see KE_IO_AcquireLowerDevice / KE_IO_AcquireUpperDevice).
 * InvalidArgument for null devices, self-attachment or a cyclic stack;
 * AlreadyAttached if sourceDevice is already in a stack.
 *
 * Requires thread context with the scheduler active. ISR and other
 * non-yielding deferred contexts must not call this method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDeviceResult,
    KE_IO_AttachFilterDevice,
    const kernel::KDevicePtr<kernel::KDevice>& sourceDevice, const kernel::KDevicePtr<kernel::KDevice>& targetDevice);

/**
 * @ingroup IO
 * @brief Method KE_IO_AttachChildDevice
 *
 * AlreadyAttached if the child already has a parent bus. InvalidArgument if
 * attaching it would create a parent-tree cycle.
 *
 * Requires thread context with the scheduler active. ISR and other
 * non-yielding deferred contexts must not call this method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_AttachChildDevice,
    const kernel::KDevicePtr<kernel::KDeviceBus>& bus, kernel::KDevicePtr<kernel::KDevice> child);

/**
 * @ingroup IO
 * @brief Method KE_IO_DetachChildDevice
 *
 * Removes child from bus's child list, clears its parent bus and removes its
 * \Device name (if any). Call after KE_PNP_ReportRemovedDevice.
 * InvalidArgument if child is not attached to bus.
 *
 * Requires thread context with the scheduler active. ISR and other
 * non-yielding deferred contexts must not call this method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_DetachChildDevice,
    const kernel::KDevicePtr<kernel::KDeviceBus>& bus, const kernel::KDevicePtr<kernel::KDevice>& child);

/**
 * @ingroup IO
 * @brief Gets a coherent parent-bus snapshot for a device.
 *
 * The returned pointer represents topology at capture time; it does not
 * prevent later changes or provide device lifetime protection. Requires
 * thread context with the scheduler active. ISR and other non-yielding
 * deferred contexts must not call this method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KDevicePtr<kernel::KDeviceBus>,
    KE_IO_GetParentBus,
    const kernel::KDevicePtr<kernel::KDevice>& device);

/**
 * @ingroup IO
 * @brief Gets the device stack containing device, from bottom to top.
 *
 * The returned list is a topology snapshot at capture time; it does not
 * prevent later changes or provide device lifetime protection. Requires
 * thread context with the scheduler active. ISR and other non-yielding
 * deferred contexts must not call this method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::list<kernel::KDevicePtr<kernel::KDevice>>,
    KE_IO_GetDeviceStack,
    const kernel::KDevicePtr<kernel::KDevice>& device);

/**
 * @ingroup IO
 * @brief Acquires a device by id.
 *
 * Returns an empty AcquiredDevice if the id is invalid, stale or unknown.
 * The acquire helpers below look the relation up in IO's topology table
 * under the topology mutex. Requires thread context with the scheduler
 * active.
 */
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireDevice, kernel::KDeviceId device);

// Parent bus of device's stack bottom (the bus that enumerated the PDO).
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireParentBus, kernel::KDeviceId device);

// Device directly below device in its stack.
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireLowerDevice, kernel::KDeviceId device);

// Device directly above device in its stack (the filter attached to it).
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireUpperDevice, kernel::KDeviceId device);

// Bottom of device's stack (its PDO); device itself if nothing is below it.
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireStackBottom, kernel::KDeviceId device);

// Top of device's stack; device itself if nothing is attached above it.
UNDOS_KERNEL_PUBLIC_V1API(kernel::AcquiredDevice, KE_IO_AcquireStackTop, kernel::KDeviceId device);

// Removal gate (used by PnP). After BeginDeviceRemoval every KE_IO_Acquire*
// on device fails; returns false if device is unknown or already removing.
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_IO_BeginDeviceRemoval, kernel::KDeviceId device);
// Reads a \Device object's device id under the topology lock (detach clears
// it under the same lock), so the two-word id is never observed torn.
UNDOS_KERNEL_PUBLIC_V1API(kernel::KDeviceId, KE_IO_GetObjectDeviceId, const kernel::KDeviceObject& object);
// Clears a \Device object's device id under the same lock.
UNDOS_KERNEL_PUBLIC_V1API(void, KE_IO_ClearObjectDeviceId, kernel::KDeviceObject& object);
// True if any device of device's vertical stack is permanent: removal of
// that stack is always refused (PnP reports InvalidState).
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_IO_IsStackPermanent, kernel::KDeviceId device);
// Why KE_IO_BeginStackRemoval claimed (or didn't claim) a stack.
namespace kernel {
enum class StackClaim : uint8_t { Claimed,
                                  AlreadyRemoving,
                                  Permanent,
                                  Unknown };
}
// Claims device's whole stack (bottom first) in one step under the topology
// lock: every gate is closed and marked Removed, or none is. Empty if the
// device is unknown, any device of the stack is already being removed, or
// any is permanent; `outcome` (optional) says which, decided under the same
// lock as the claim so a concurrent attach can't change the answer.
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::list<kernel::KDevicePtr<kernel::KDevice>>,
    KE_IO_BeginStackRemoval,
    kernel::KDeviceId device,
    kernel::StackClaim* outcome);
// Sets device's pnpState under the topology lock unless its removal has begun
// (Removed is sticky); returns false if refused. Used by PnP's start path so
// a start that finishes late cannot overwrite Removed.
UNDOS_KERNEL_PUBLIC_V1API(bool, KE_IO_SetPnpState, const kernel::KDevicePtr<kernel::KDevice>& device, kernel::KPnpState state);
// Waits until device's in-flight acquisitions/I/O drop to heldByCaller (the
// acquisitions the removing thread itself holds, so it never waits on itself).
UNDOS_KERNEL_PUBLIC_V1API(void, KE_IO_WaitForDeviceRundown, const kernel::KDevice& device, uint32_t heldByCaller);

// PDO at the bottom of device's stack; empty if nothing is below device.
[[nodiscard]] inline kernel::AcquiredDevice KE_IO_AcquireStackPdo(kernel::KDeviceId device) {
  auto bottom = KE_IO_AcquireStackBottom(device);
  if (!bottom || bottom->id == device) return {};
  return bottom;
}

/**
 * @ingroup IO
 * @brief Gets a coherent subtree order for power transitions.
 *
 * For each device stack, the children of every bus in that stack come first,
 * followed by the stack from top to bottom. The returned list is a topology
 * snapshot at capture time; it does not prevent later changes or provide
 * device lifetime protection. Requires thread context with the scheduler
 * active. ISR and other non-yielding deferred contexts must not call this
 * method.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::list<kernel::KDevicePtr<kernel::KDevice>>,
    KE_IO_GetDeviceTreeOrder,
    const kernel::KDevicePtr<kernel::KDevice>& root);

// region Blocking adapters
// Each entry point below submits one flight through the matching *Async API
// and waits for its notification. Drivers have no synchronous I/O path. Call
// these only from a thread that can wait: never from an ISR, a DPC, or a
// completion callback (the completion worker gets InvalidState).
/**
 * @ingroup IO
 * @brief Method KE_IO_ReadDevice
 *
 * Byte-offset block read: submit and wait. Returns KernelError::Unsupported
 * when the device's driver has no ReadAsync handler.
 *
 * @param device the device to read from
 * @param offset the offset to read from
 * @param buffer the buffer to read into
 * @param transferred out parameter for the number of bytes transferred
 * @return any error that occurred during the read operation; transferred could still be non zero on error indicating a read started
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_ReadDevice,
    const kernel::KDevicePtr<kernel::KDevice>& device, uint64_t offset, kstd::span<uint8_t> buffer, size_t& transferred);

/**
 * @ingroup IO
 * @brief Method KE_IO_WriteDevice
 *
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_WriteDevice,
    const kernel::KDevicePtr<kernel::KDevice>& device, uint64_t offset, kstd::span<const uint8_t> buffer, size_t& transferred);

/**
 * @ingroup IO
 * @brief Method KE_IO_GetMediaInfo
 *
 * Queries the sector size, sector count and removable flag of the medium in
 * the device. Unsupported when the driver has no GetMediaInfoAsync handler;
 * removable-media drivers return DeviceNotReady when no medium is present.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_GetMediaInfo,
    const kernel::KDevicePtr<kernel::KDevice>& device, kernel::KDiskMediaInfo& info);

/**
 * @ingroup IO
 * @brief Method KE_IO_FlushMedia
 *
 * Writes the device's volatile write cache to the medium. A driver without a
 * FlushAsync handler has nothing to flush, so the call succeeds.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_FlushMedia,
    const kernel::KDevicePtr<kernel::KDevice>& device);

/**
 * @ingroup IO
 * @brief Method KE_IO_ControlDevice
 *
 * Control request: submit and wait. Returns KernelError::Unsupported when
 * the driver has no DeviceControlAsync handler.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_ControlDevice,
    const kernel::KDevicePtr<kernel::KDevice>& device, uint32_t code,
    kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t& transferred);

// endregion

// region ASYNC
// Submission, completion, notification, cancellation (deferred while dispatch
// runs), and scoped quiesce are implemented. See Docs/WritingADriver.md.
// Rejection returns an error without notification. Acceptance returns a valid
// handle and delivers one notification, possibly before submit returns. Only
// the IO manager stores onComplete. Caller buffers remain valid until notification.
// Completion waits for dispatch/cancel calls to exit; notification runs in
// thread context outside IO locks. Slot reuse follows notification, not merely
// KE_IO_Complete. These entry points do not provide a late-wait result API.
/**
 * @ingroup IO
 * @brief Method KE_IO_ReadDeviceAsync
 *
 * Submits an asynchronous byte-offset block read request tracked in the IO
 * Manager's `FlightSlot` table. Retains device acquisition and rundown
 * protection across the flight; caller-backed `buffer` memory must remain
 * valid until completion retires. Rejected submissions return an error and do
 * not invoke `onComplete`.
 *
 * @param device Target device identifier to read from.
 * @param context Caller-supplied I/O context identifier for grouping or waits.
 * @param offset Byte offset within the device to read from.
 * @param buffer Destination buffer span for the incoming bytes.
 * @param flags Request dispatch flags (e.g., priority or DMA hints).
 * @param onComplete Callback delivered once before slot reuse, in thread context.
 * @param cookie Caller state passed unchanged to `onComplete`; must stay valid until it runs.
 * @return A valid `IoFlightHandle` for an accepted flight, or an error code on
 * rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_ReadDeviceAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    uint64_t offset,
    kstd::span<uint8_t> buffer,
    kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete,
    void* cookie);

/**
 * @ingroup IO
 * @brief Method KE_IO_WriteDeviceAsync
 *
 * Submits an asynchronous byte-offset block write request tracked in the IO
 * Manager's `FlightSlot` table. Retains device acquisition and rundown
 * protection across the flight; caller-backed `buffer` memory must remain
 * valid until completion retires. Rejected submissions return an error and do
 * not invoke `onComplete`.
 *
 * @param device Target device identifier to write to.
 * @param context Caller-supplied I/O context identifier for grouping or waits.
 * @param offset Byte offset within the device to write to.
 * @param buffer Source buffer span containing the bytes to write.
 * @param flags Request dispatch flags (e.g., priority or DMA hints).
 * @param onComplete Callback delivered once before slot reuse, in thread context.
 * @param cookie Caller state passed unchanged to `onComplete`; must stay valid until it runs.
 * @return A valid `IoFlightHandle` for an accepted flight, or an error code on
 * rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_WriteDeviceAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    uint64_t offset,
    kstd::span<const uint8_t> buffer,
    kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete,
    void* cookie);

/**
 * @ingroup IO
 * @brief Method KE_IO_GetMediaInfoAsync
 *
 * Asynchronously queries the sector size, sector count, and removable flag of
 * the medium currently in `device`. Returns `KernelError::Unsupported` when
 * the driver has no handler; `outInfo` must remain valid until completion
 * retires.
 *
 * @param device Target device identifier to query.
 * @param context Caller-supplied I/O context identifier for grouping or waits.
 * @param outInfo Output structure populated with medium geometry on success.
 * @param flags Request dispatch flags.
 * @param onComplete Callback delivered once before slot reuse, in thread context.
 * @param cookie Caller state passed unchanged to `onComplete`; must stay valid until it runs.
 * @return A valid `IoFlightHandle` for an accepted flight, or an error code on
 * rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_GetMediaInfoAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    kernel::KDiskMediaInfo* outInfo,
    kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete,
    void* cookie);

/**
 * @ingroup IO
 * @brief Method KE_IO_FlushMediaAsync
 *
 * Asynchronously flushes the device's volatile write cache to the medium. A
 * driver without a flush handler has nothing to flush, so submission may
 * complete immediately with success.
 *
 * @param device Target device identifier to flush.
 * @param context Caller-supplied I/O context identifier for grouping or waits.
 * @param flags Request dispatch flags.
 * @param onComplete Callback delivered once before slot reuse, in thread context.
 * @param cookie Caller state passed unchanged to `onComplete`; must stay valid until it runs.
 * @return A valid `IoFlightHandle` for an accepted flight, or an error code on
 * rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_FlushMediaAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete,
    void* cookie);

/**
 * @ingroup IO
 * @brief Method KE_IO_ControlDeviceAsync
 *
 * Submits an asynchronous device-control (ioctl) request tracked in the IO
 * Manager's `FlightSlot` table. Caller-backed `input`, `output`, and optional
 * `outTransferred` storage must remain valid until completion retires.
 *
 * @param device Target device identifier to control.
 * @param context Caller-supplied I/O context identifier for grouping or waits.
 * @param code Driver-defined control code.
 * @param input Input payload span passed to the driver.
 * @param output Output buffer span for driver response data.
 * @param outTransferred Optional pointer receiving bytes written to `output`.
 * @param flags Request dispatch flags.
 * @param onComplete Callback delivered once before slot reuse, in thread context.
 * @param cookie Caller state passed unchanged to `onComplete`; must stay valid until it runs.
 * @return A valid `IoFlightHandle` for an accepted flight, or an error code on
 * rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_ControlDeviceAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    uint32_t code,
    kstd::span<const uint8_t> input,
    kstd::span<uint8_t> output,
    size_t* outTransferred,
    kernel::AsyncRequestFlags flags,
    kernel::IoCompletionFn onComplete,
    void* cookie);

/**
 * @ingroup IO
 * @brief Method KE_IO_Complete
 *
 * Single driver completion choke point for an in-flight `FlightSlot`. Claims
 * completion at most once using generation-checked handle matching, latches the
 * result, and schedules thread-context notification after dispatch and cancel
 * calls return. The slot retires after notification returns. Duplicate or stale handles are
 * rejected without changing another flight; duplicate completions are diagnosed.
 *
 * @param handle Generation-checked flight handle identifying the request.
 * @param status Completion status code for the operation.
 * @param transferred Number of bytes transferred; may be non-zero even on error.
 * @param flags Completion metadata flags (e.g., ISR/DPC origin or cancellation).
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_IO_Complete,
    kernel::IoFlightHandle handle,
    kstd::error_code status,
    size_t transferred,
    kernel::IoCompletionFlags flags);

/**
 * @ingroup IO
 * @brief Method KE_IO_CancelAsync
 *
 * Requests cancellation of a single in-flight operation in the IO Manager's
 * tracking table and delegates to the driver's `CancelIo` callback when
 * present. Cancellation is advisory; a committed or non-cancellable flight
 * still completes once through `KE_IO_Complete`.
 *
 * @param handle Generation-checked flight handle of the request to cancel.
 * @return Cancellation outcome indicating whether the flight was cancelled,
 * already completing, unknown, or unsupported.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoCancelResult,
    KE_IO_CancelAsync,
    kernel::IoFlightHandle handle);

/**
 * @ingroup IO
 * @brief Method KE_IO_QuiesceDeviceAsync
 *
 * Closes admission for `device` (scoped by `context` when valid), requests
 * driver quiescence/cancellation, then drains flights and pending notifications.
 * The quiesce flight itself is excluded from the drain. Missing cancellation
 * support requires natural completion, not forced retirement.
 * Removal uses an internal retained transaction after the device gate closes;
 * this public entry point cannot reacquire a device already being removed.
 * Admission remains closed; scoped quiescence is not a device power transition.
 *
 * @param device Target device identifier to quiesce.
 * @param context Optional I/O context scope, or invalid to drain all flights.
 * @param onComplete Completion callback delivered once draining finishes.
 * @param cookie Caller state passed unchanged to `onComplete`.
 * @return A valid `IoFlightHandle` for an accepted quiesce operation, or an
 * error code on rejection.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::IoSubmitResult,
    KE_IO_QuiesceDeviceAsync,
    kernel::KDeviceId device,
    kernel::IoContextId context,
    kernel::IoCompletionFn onComplete,
    void* cookie);
// endregion

/**
 * @ingroup IO
 * @brief Method KE_IO_ConnectInterrupt
 *
 * Builds a KInterruptServiceRoutineObject wrapping `routine`/`context`,
 * connects it to the HAL-specific interrupt source `irq`, and returns it.
 * The HAL defines valid identifiers and controller behavior. The caller
 * (typically the driver's AddDevice or StartDevice) MUST keep the returned
 * KObjectPtr alive for as long as
 * the interrupt should stay connected -- e.g. by storing it in the
 * driver's device extension -- since dropping it frees a live ISR object.
 * Lines may be shared: the first registration activates the HAL source and
 * later compatible registrations join its callback snapshot. Fails with
 * OutOfMemory on allocation failure, or the registration error (e.g.
 * ResourceConflict) when the HAL rejects the source connection; a failed
 * connection rolls back only the attempted registration.
 * The registration is tracked against `device`. If the driver does not
 * disconnect it in RemoveDevice, the IO manager disconnects it after a
 * successful removal, before the device resources are released.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KInterruptRoutineResult,
    KE_IO_ConnectInterrupt,
    const kernel::KDevicePtr<kernel::KDevice>& device, uint32_t irq,
    kernel::cfunc<void(const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject>&, void*)> routine,
    void* context);

/**
 * @ingroup IO
 * @brief Method KE_IO_DisconnectInterrupt
 *
 * Removes one specific (irq, isr) registration; other handlers sharing the
 * line are unaffected. The HAL source is disconnected through
 * HAL_INTR_DisconnectInterrupt only when the final handler is removed.
 * Waits for any in-flight invocation of this handler to finish before
 * returning, so the caller may free the routine's context afterwards.
 * Calling it from the handler's own dispatch callback is rejected (logged)
 * rather than self-deadlocking.
 * Does not free the KObjectPtr itself -- that happens when the caller's
 * last reference to it is dropped.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_IO_DisconnectInterrupt,
    uint32_t irq,
    const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject>& isr);

/**
 * @ingroup IO
 * @brief Method KE_IO_RegisterProducer
 *
 * Registers a driver-owned producer (worker thread, timer, generic DPC)
 * against `device`. After a successful removal of the device, the IO manager
 * calls `producer.stop` if the driver did not unregister it before. Interrupts
 * connected with KE_IO_ConnectInterrupt are tracked without this call.
 * Fails with DeviceNotReady when the device rundown has started, and with
 * InvalidState when `producer` is already registered or has no stop routine.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    kstd::error_code,
    KE_IO_RegisterProducer,
    const kernel::KDevicePtr<kernel::KDevice>& device,
    kernel::KDeviceProducer& producer);

/**
 * @ingroup IO
 * @brief Method KE_IO_UnregisterProducer
 *
 * Removes a producer registration. Does not call `stop`. A producer that is
 * not registered is ignored.
 */
UNDOS_KERNEL_PUBLIC_V1API(
    void,
    KE_IO_UnregisterProducer,
    kernel::KDeviceProducer& producer);


UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KIOObjectResult,
    KE_IO_CreateTtySinkStream,
    const kernel::tty::VttyPtr& vtty,
    const kstd::string_view& name = {});

UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KIOObjectResult,
    KE_IO_CreateTtySourceStream,
    const kernel::tty::VttyPtr& vtty,
    const kstd::string_view& name = {});

UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KIOObjectResult,
    KE_IO_CreateDeviceStream,
    const kernel::KDevicePtr<kernel::KDevice>& device,
    kernel::KIOObject::OpenMode mode = kernel::KIOObject::OpenMode::ReadWrite,
    const kstd::string_view& name    = {});

UNDOS_KERNEL_PUBLIC_V1API(
    kernel::KIOObjectResult,
    KE_IO_FromObject,
    const kernel::KObjectPtr<kernel::KObject>& obj);


// KDeviceId entry points for holders outside the driver (VFS, GDI, handles):
// each acquires the device for the duration of the call, and fails with
// DeviceNotReady if the id is stale or the device is gone.
inline kstd::error_code KE_IO_ReadDevice(kernel::KDeviceId device, uint64_t offset, kstd::span<uint8_t> buffer, size_t& transferred) {
  transferred    = 0;
  const auto dev = KE_IO_AcquireDevice(device);
  if (!dev) return kernel::KernelError::DeviceNotReady;
  return KE_IO_ReadDevice(dev.Ptr(), offset, buffer, transferred);
}

inline kstd::error_code KE_IO_WriteDevice(kernel::KDeviceId device, uint64_t offset, kstd::span<const uint8_t> buffer, size_t& transferred) {
  transferred    = 0;
  const auto dev = KE_IO_AcquireDevice(device);
  if (!dev) return kernel::KernelError::DeviceNotReady;
  return KE_IO_WriteDevice(dev.Ptr(), offset, buffer, transferred);
}

inline kstd::error_code KE_IO_GetMediaInfo(kernel::KDeviceId device, kernel::KDiskMediaInfo& info) {
  info           = {};
  const auto dev = KE_IO_AcquireDevice(device);
  if (!dev) return kernel::KernelError::DeviceNotReady;
  return KE_IO_GetMediaInfo(dev.Ptr(), info);
}

inline kstd::error_code KE_IO_FlushMedia(kernel::KDeviceId device) {
  const auto dev = KE_IO_AcquireDevice(device);
  if (!dev) return kernel::KernelError::DeviceNotReady;
  return KE_IO_FlushMedia(dev.Ptr());
}

inline kstd::error_code KE_IO_ControlDevice(kernel::KDeviceId device, uint32_t code,
                                            kstd::span<const uint8_t> input, kstd::span<uint8_t> output, size_t& transferred) {
  transferred    = 0;
  const auto dev = KE_IO_AcquireDevice(device);
  if (!dev) return kernel::KernelError::DeviceNotReady;
  return KE_IO_ControlDevice(dev.Ptr(), code, input, output, transferred);
}

template<typename T>
kstd::expected<kernel::KDevicePtr<kernel::KDevice>, kstd::error_code> KE_IO_CreateDeviceWithContext(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    const kstd::string_view& deviceName,
    kernel::DeviceType deviceType, CreateDeviceFlags flags = CreateDeviceFlags::None) {
  kernel::DataBuffer::Destructor destroy = nullptr;
  if constexpr (!kstd::is_trivially_destructible_v<T>) destroy = kernel::DataBuffer::Destroy<T>;
  return KE_IO_CreateDeviceEx(kstd::move(driver), sizeof(T), deviceName, deviceType, flags, [](void* p) { new (p) T(); }, destroy);
}

template<typename T>
kstd::expected<kernel::KDevicePtr<kernel::KDeviceBus>, kstd::error_code> KE_IO_CreateBusWithContext(
    kernel::KObjectPtr<kernel::KDriverObject> driver,
    const kstd::string_view& busName = {}, CreateDeviceFlags flags = CreateDeviceFlags::None) {
  kernel::DataBuffer::Destructor destroy = nullptr;
  if constexpr (!kstd::is_trivially_destructible_v<T>) destroy = kernel::DataBuffer::Destroy<T>;
  return KE_IO_CreateBusEx(kstd::move(driver), sizeof(T), busName, flags, [](void* p) { new (p) T(); }, destroy);
}

// Returns the driver context (device extension) of device as T. The only
// sanctioned way to reach a device's driver-owned data.
template<typename T>
T* KE_IO_GetDeviceContext(const kernel::KDevice& device) {
  return device.deviceExtension.template as<T>();
}

// Overload for pointer-like handles: KDevicePtr<U>, AcquiredDevice, KDevice *.
template<typename T, typename P>
  requires requires(const P& p) { static_cast<const kernel::KDevice&>(*p); }
T* KE_IO_GetDeviceContext(const P& device) {
  return KE_IO_GetDeviceContext<T>(static_cast<const kernel::KDevice&>(*device));
}

namespace kernel::io {
// Async dispatch for a driver routine that finishes on the dispatching thread.
// The routine runs inside dispatch and its result goes through KE_IO_Complete
// before dispatch returns, so the IO manager contract stays async. Use these
// only when the routine does not wait for another flight. A driver that must
// wait for hardware should queue the request and complete it later instead.
template<auto Fn>
void ReadInline(const KDevicePtr<KDevice>& device, IORead& req) noexcept {
  size_t transferred = 0;
  const auto status  = Fn(device, req.offset, req.buffer, transferred);
  KE_IO_Complete(req.handle, status, transferred, IoCompletionFlags::None);
}

template<auto Fn>
void WriteInline(const KDevicePtr<KDevice>& device, IOWrite& req) noexcept {
  size_t transferred = 0;
  const auto status  = Fn(device, req.offset, req.buffer, transferred);
  KE_IO_Complete(req.handle, status, transferred, IoCompletionFlags::None);
}

template<auto Fn>
void GetMediaInfoInline(const KDevicePtr<KDevice>& device, IOGetMediaInfo& req) noexcept {
  KE_IO_Complete(req.handle, Fn(device, *req.outInfo), 0, IoCompletionFlags::None);
}

template<auto Fn>
void FlushInline(const KDevicePtr<KDevice>& device, IOFlush& req) noexcept {
  KE_IO_Complete(req.handle, Fn(device), 0, IoCompletionFlags::None);
}

template<auto Fn>
void ControlInline(const KDevicePtr<KDevice>& device, IODeviceControl& req) noexcept {
  size_t transferred = 0;
  const auto status  = Fn(device, req.code, req.input, req.output, transferred);
  KE_IO_Complete(req.handle, status, transferred, IoCompletionFlags::None);
}
}// namespace kernel::io
