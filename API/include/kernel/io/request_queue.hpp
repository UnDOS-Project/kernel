#pragma once

#include <kernel/KDispatcherHeader.hpp>
#include <kernel/cfunc.hpp>
#include <kernel/io.hpp>
#include <kernel/io/completion_flags.hpp>
#include <kernel/io/producer.hpp>
#include <kernel/io/request.hpp>
#include <kernel/kerror.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <kernel/scheduler.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::io {

// FIFO of dispatched requests that one driver thread runs in submission order.
// A driver uses it to run blocking transfer routines outside the submitter's
// thread: dispatch queues the request and returns, and the worker completes
// it. FIFO order keeps a flush behind the writes submitted before it. Use one
// queue per unit of hardware that runs one transfer at a time (for example
// one ATA channel), so that independent units transfer in parallel.
//
// States:
// - Inline (initial, or thread creation failed as in hosted tests): Submit
//   runs the request on the dispatching thread.
// - Running: a worker thread, registered as a producer of the device given
//   to Start. Removal of that device stops it if the driver did not.
// - Stopped: Submit completes the request with DeviceNotReady.
class DriverRequestQueue {
 public:
  // Runs one request and must complete it through KE_IO_Complete.
  using ProcessFn = cfunc<void(const KDevicePtr<KDevice>&, BaseAsyncIoRequest&)>;

  constexpr DriverRequestQueue() noexcept = default;
  DriverRequestQueue(const DriverRequestQueue&)            = delete;
  DriverRequestQueue& operator=(const DriverRequestQueue&) = delete;

  // Thread context. Starts the worker for `owner`; a running queue is kept.
  // When no thread can be created the queue stays Inline and returns the
  // error. When `owner` is being removed the queue is Stopped.
  kstd::error_code Start(const KDevicePtr<KDevice>& owner, ProcessFn process,
                         ThreadPriority priority = ThreadPriority::Normal) noexcept {
    if (State() == QueueState::Running) return {};
    process_  = process;
    producer_ = KDeviceProducer{.stop = &StopProducer, .context = this, .name = "driver request queue"};
    if (const auto status = KE_IO_RegisterProducer(owner, producer_); status) {
      SetState(QueueState::Stopped);
      return status;
    }
    {
      IrqSpinLockGuard guard(lock_);
      stopping_ = false;
    }
    KE_EVENT_Reset(ready_);
    auto worker = KE_SCHED_CreateThread(&Worker, this, priority);
    if (!worker) {
      KE_IO_UnregisterProducer(producer_);
      SetState(QueueState::Inline);
      return worker.error();
    }
    thread_ = kstd::move(*worker);
    SetState(QueueState::Running);
    return {};
  }

  // Thread context; never from the worker itself. Runs the queued requests,
  // stops the worker and waits for its exit. Later submissions complete with
  // DeviceNotReady until the next Start.
  void Stop() noexcept {
    KE_IO_UnregisterProducer(producer_);
    StopWorker();
  }

  [[nodiscard]] bool HasWorker() const noexcept { return State() == QueueState::Running; }

  void Submit(const KDevicePtr<KDevice>& device, BaseAsyncIoRequest& req) noexcept {
    QueueState state;
    {
      IrqSpinLockGuard guard(lock_);
      state = stopping_ ? QueueState::Stopped : state_;
      if (state == QueueState::Running) {
        req.driverNext   = nullptr;
        req.driverDevice = &device;
        if (tail_) tail_->driverNext = &req;
        else head_ = &req;
        tail_ = &req;
      }
    }
    if (state == QueueState::Running) KE_EVENT_Signal(ready_, false);
    else if (state == QueueState::Inline) process_(device, req);
    else KE_IO_Complete(req.handle, KernelError::DeviceNotReady, 0, IoCompletionFlags::None);
  }

 private:
  enum class QueueState : uint8_t { Inline, Running, Stopped };

  QueueState State() const noexcept {
    IrqSpinLockGuard guard(lock_);
    return state_;
  }
  void SetState(QueueState state) noexcept {
    IrqSpinLockGuard guard(lock_);
    state_ = state;
  }

  static void StopProducer(void* context) { static_cast<DriverRequestQueue*>(context)->StopWorker(); }

  void StopWorker() noexcept {
    {
      IrqSpinLockGuard guard(lock_);
      if (state_ != QueueState::Running) {
        state_ = QueueState::Stopped;
        return;
      }
      stopping_ = true;
    }
    KE_EVENT_Signal(ready_, false);
    while (KE_SCHED_WaitForHeader(thread_->exitHeader, WAIT_INFINITE)) {}
    thread_ = nullptr;
    IrqSpinLockGuard guard(lock_);
    state_    = QueueState::Stopped;
    stopping_ = false;
  }

  // Exits when stopping and the queue is empty. The thread signals its exit
  // after this returns, so Stop never frees the queue under the worker.
  static void Worker(void* arg) {
    auto& self = *static_cast<DriverRequestQueue*>(arg);
    for (;;) {
      BaseAsyncIoRequest* req = nullptr;
      bool exit               = false;
      {
        IrqSpinLockGuard guard(self.lock_);
        req = self.head_;
        if (req) {
          self.head_ = req->driverNext;
          if (!self.head_) self.tail_ = nullptr;
        } else {
          exit = self.stopping_;
        }
      }
      if (exit) return;
      if (!req) {
        if (KE_SCHED_WaitForHeader(self.ready_, WAIT_INFINITE)) KE_SCHED_Yield();
        continue;
      }
      // Completion lets the IO manager recycle `req`; read the device first.
      const auto* device = req->driverDevice;
      req->driverNext    = nullptr;
      self.process_(*device, *req);
    }
  }

  mutable SpinLock lock_;
  BaseAsyncIoRequest* head_{nullptr};
  BaseAsyncIoRequest* tail_{nullptr};
  QueueState state_{QueueState::Inline};
  bool stopping_{false};
  // Auto-reset and sticky: a signal sent while the worker runs a request is kept.
  KDispatcherHeader ready_{.signalled = false, .manualReset = false};
  ProcessFn process_{};
  KObjectPtr<KThreadObject> thread_{};
  KDeviceProducer producer_{};
};

// ProcessFn for a block driver whose sync routines have the *Inline helper
// shapes. Each routine runs on the queue worker and completes the request.
template<auto Read, auto Write, auto GetMediaInfo, auto Flush>
void ProcessBlockRequest(const KDevicePtr<KDevice>& device, BaseAsyncIoRequest& req) noexcept {
  if (req.kind == IOREAD_V1_REQUEST_TYPE) ReadInline<Read>(device, static_cast<IORead&>(req));
  else if (req.kind == IOWRITE_V1_REQUEST_TYPE) WriteInline<Write>(device, static_cast<IOWrite&>(req));
  else if (req.kind == IOMEDIAINFO_V1_REQUEST_TYPE) GetMediaInfoInline<GetMediaInfo>(device, static_cast<IOGetMediaInfo&>(req));
  else if (req.kind == IOFLUSH_V1_REQUEST_TYPE) FlushInline<Flush>(device, static_cast<IOFlush&>(req));
  else KE_IO_Complete(req.handle, KernelError::Unsupported, 0, IoCompletionFlags::None);
}

// Dispatch entry that hands the request to the queue `Resolve` returns for
// the device, or completes it with DeviceNotReady when there is none.
template<auto Resolve, typename ReqT>
void QueueRequest(const KDevicePtr<KDevice>& device, ReqT& req) noexcept {
  if (auto* queue = Resolve(device)) queue->Submit(device, req);
  else KE_IO_Complete(req.handle, KernelError::DeviceNotReady, 0, IoCompletionFlags::None);
}

}// namespace kernel::io
