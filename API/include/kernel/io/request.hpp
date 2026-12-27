
#pragma once

#include <memory.hpp>
#include <span.hpp>

#include <kernel/fwd/KDeviceId.hpp>
#include <kernel/fwd/KDevicePtr.hpp>
#include <kernel/io/in_flight_handle.hpp>
#include <kernel/io/request_flags.hpp>
#include <kernel/io/request_kind.hpp>

namespace kernel {
struct KDiskMediaInfo;

template<AsyncRequestKind Type>
struct AsyncIoRequestTraits;
template<typename Type>
struct AsyncIoRequestTraitsOf;

// Must be invoked inside `namespace kernel`.
#define DEFINE_ASYNC_IO_REQUEST_TRAITS(TYPE, PAYLOAD)                                    \
  template<>                                                                             \
  struct AsyncIoRequestTraits<TYPE> {                                                    \
    using PayloadType            = PAYLOAD;                                              \
    static constexpr size_t Size = sizeof(PAYLOAD);                                      \
    static void Destroy(void* ptr) noexcept {                                            \
      kstd::destroy_at(static_cast<PAYLOAD*>(ptr));                                      \
    }                                                                                    \
  };                                                                                     \
  template<>                                                                             \
  struct AsyncIoRequestTraitsOf<PAYLOAD> {                                               \
    using Traits                                   = kernel::AsyncIoRequestTraits<TYPE>; \
    static constexpr kernel::AsyncRequestKind Kind = TYPE;                               \
  }

struct BaseAsyncIoRequest {
  AsyncRequestKind kind;
  IoFlightHandle handle{};
  KDeviceId device{};
  AsyncRequestFlags requestFlags{AsyncRequestFlags::None};
  // Driver-owned until the driver completes the request; the IO manager
  // never reads them. For a driver queue: link and the dispatch device. The
  // device reference passed to dispatch stays valid until completion.
  BaseAsyncIoRequest* driverNext{nullptr};
  const KDevicePtr<KDevice>* driverDevice{nullptr};
  // Driver-owned: the child flight of a forwarding driver. Set it before the
  // dispatch call returns; CancelIo reads it to cancel the child.
  IoFlightHandle forwardedTo{};
};

template<AsyncRequestKind Kind>
struct BaseAsyncIoRequestT : BaseAsyncIoRequest {
  constexpr BaseAsyncIoRequestT() noexcept : BaseAsyncIoRequest{.kind = Kind} {}
};

inline constexpr auto IOREAD_V1_REQUEST_TYPE      = "IOREAD_V1"_request_type;
inline constexpr auto IOWRITE_V1_REQUEST_TYPE     = "IOWRITE_V1"_request_type;
inline constexpr auto IOFLUSH_V1_REQUEST_TYPE     = "IOFLUSH_V1"_request_type;
inline constexpr auto IOMEDIAINFO_V1_REQUEST_TYPE = "IOMEDIAINFO_V1"_request_type;
inline constexpr auto IOCONTROL_V1_REQUEST_TYPE   = "IOCONTROL_V1"_request_type;
inline constexpr auto IOQUIESCE_V1_REQUEST_TYPE   = "IOQUIESCE_V1"_request_type;

struct IORead : BaseAsyncIoRequestT<IOREAD_V1_REQUEST_TYPE> {
  uint64_t offset{0};
  kstd::span<uint8_t> buffer{};
};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOREAD_V1_REQUEST_TYPE, IORead);

struct IOWrite : BaseAsyncIoRequestT<IOWRITE_V1_REQUEST_TYPE> {
  uint64_t offset{0};
  kstd::span<const uint8_t> buffer{};
};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOWRITE_V1_REQUEST_TYPE, IOWrite);

struct IOFlush : BaseAsyncIoRequestT<IOFLUSH_V1_REQUEST_TYPE> {};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOFLUSH_V1_REQUEST_TYPE, IOFlush);

struct IOGetMediaInfo : BaseAsyncIoRequestT<IOMEDIAINFO_V1_REQUEST_TYPE> {
  KDiskMediaInfo* outInfo{nullptr};// Valid through IO manager completion notification
};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOMEDIAINFO_V1_REQUEST_TYPE, IOGetMediaInfo);

struct IODeviceControl : BaseAsyncIoRequestT<IOCONTROL_V1_REQUEST_TYPE> {
  uint32_t code{0};
  kstd::span<const uint8_t> input{};
  kstd::span<uint8_t> output{};
  size_t* outTransferred{nullptr};// Optional; written by the IO manager before notification
};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOCONTROL_V1_REQUEST_TYPE, IODeviceControl);

struct IOQuiesce : BaseAsyncIoRequestT<IOQUIESCE_V1_REQUEST_TYPE> {
  IoContextId scope{};// Invalid means all contexts on the device
};
DEFINE_ASYNC_IO_REQUEST_TRAITS(IOQUIESCE_V1_REQUEST_TYPE, IOQuiesce);

}// namespace kernel
