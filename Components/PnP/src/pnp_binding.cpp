#include <kernel/ob/event_broadcaster.hpp>
#include <kernel/pnp/pnp_manager.hpp>

#include <kernel/configuration_manager.hpp>
#include <kernel/resource.hpp>
#include <kernel/resource_arbiter.hpp>
#include <mutex.hpp>

#include "pnp_internal.hpp"

using namespace kernel::pnp::detail;

namespace {
// Device-interest (class-trigger) registry: drivers that want to be attached as
// an upper filter whenever a device of a given type is started.
struct DeviceInterest {
  kernel::DeviceType type{kernel::device_type::Unknown};
  kernel::KObjectPtr<kernel::KDriverObject> driver;
};

// Guards s_deviceInterests/s_registeredDrivers, which are now read from the
// PnP worker thread while potentially still mutated from the boot thread as
// drivers load.
kernel::Mutex s_registryLock;
kstd::list<DeviceInterest> s_deviceInterests;
kstd::list<kernel::KObjectPtr<kernel::KDriverObject>> s_registeredDrivers;
}// namespace

static kernel::KObjectPtr<kernel::KDriverObject> FindDriverForHardwareId(const kstd::string_view &hwid) {
  kstd::unique_lock guard(s_registryLock);
  for (const auto &driver: s_registeredDrivers) {
    if (driver->name == hwid) {
      return driver;
    }
  }

  return nullptr;
}

// Windows 2000 CriticalDeviceDatabase analogue: maps a hardware ID such as
// PCI\VEN_1013&DEV_00B8 to a driver name through
// LocalMachine/CriticalDeviceDatabase/<hwid>/Service. '\' and '&' in the
// hardware ID are stored as '#' in the key name, and letters are uppercased
// (bus enumerators may format hex digits in either case).
// When the mapped driver is not registered, its service name is returned in
// `serviceOut` so the caller can demand-load it.
static kernel::KObjectPtr<kernel::KDriverObject> FindDriverInCriticalDeviceDatabase(const kstd::string_view &hwid,
                                                                                    kstd::string *serviceOut) {
  kstd::string keyName;
  keyName.resize(hwid.size());
  for (size_t i = 0; i < hwid.size(); ++i) {
    const char c = hwid[i];
    keyName[i] = (c == '\\' || c == '&') ? '#' : (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A')
                                                                        : c;
  }

  const auto localMachine = KE_CM_OpenRoot("LocalMachine");
  if (!localMachine) {
    KE_Print("PnP: CriticalDeviceDatabase: cannot open LocalMachine: {}", localMachine.error().message());
    return nullptr;
  }

  const auto cddb = KE_CM_OpenKey(*localMachine, "CriticalDeviceDatabase");
  if (!cddb) {
    KE_Print("PnP: no CriticalDeviceDatabase key: {}", cddb.error().message());
    return nullptr;
  }

  const auto entry = KE_CM_OpenKey(*cddb, kstd::string_view(keyName.data(), keyName.size()));
  if (!entry) {
    return nullptr;// most hardware IDs have no entry
  }

  const auto serviceKey = KE_CM_OpenKey(*entry, "Service");
  if (!serviceKey) {
    KE_Print("PnP: CriticalDeviceDatabase entry {} has no Service", hwid);
    return nullptr;
  }

  const auto size = KE_CM_GetKeyValueStringSize(*serviceKey);
  if (!size) {
    KE_Print("PnP: CriticalDeviceDatabase entry {} has an invalid Service: {}", hwid, size.error().message());
    return nullptr;
  }

  kstd::string service;
  service.resize(*size);
  if (const auto read = KE_CM_GetKeyValueString(*serviceKey, kstd::span(service.data(), service.size())); !read) {
    KE_Print("PnP: CriticalDeviceDatabase entry {} has an unreadable Service: {}", hwid, read.error().message());
    return nullptr;
  }

  while (!service.empty() && service[service.size() - 1] == '\0')
    service.resize(service.size() - 1);

  const kstd::string_view serviceName(service.data(), service.size());
  const auto driver = FindDriverForHardwareId(serviceName);
  KE_Print("PnP: CriticalDeviceDatabase maps {} -> {}{}", hwid, serviceName,
           driver ? "" : " (driver not registered)");

  if (!driver && serviceOut) {
    *serviceOut = service;
  }

  return driver;
}

// The hardware ID list: one ID, or several separated by '\n', most
// specific first (e.g. PCI ...&SUBSYS_..&REV_.., then ...&DEV_.., then CC_..).
static kstd::string_view HardwareIdOf(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  if (!pdo->hardwareId.empty())
    return pdo->hardwareId;
  if (pdo->driverObject && pdo->driverObject->GetHardwareId)
    return pdo->driverObject->GetHardwareId(pdo);
  return {};
}

// Relative path under LocalMachine/Enum (e.g. "Root/COM1",
// "ISAPNP/CTL0025/12345678_00", "PCI/VEN_1013#DEV_00B8/00_02_0").
static kstd::string_view InstancePathOf(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  if (!pdo->instanceId.empty())
    return pdo->instanceId;
  if (pdo->driverObject && pdo->driverObject->GetInstanceId)
    return pdo->driverObject->GetInstanceId(pdo);
  return {};
}

static kstd::string_view TrimAscii(kstd::string_view text) {
  while (!text.empty() && (text[0] == ' ' || text[0] == '\t'))
    text = text.substr(1);
  while (!text.empty() && (text[text.size() - 1] == ' ' || text[text.size() - 1] == '\t'))
    text = text.substr(0, text.size() - 1);
  return text;
}

kstd::error_code kernel::pnp::detail::ReadHiveString(
    const kernel::KConfigurationKeyPtr &parent,
    const kstd::string_view &name,
    kstd::string &out) {
  const auto key = KE_CM_OpenKey(parent, name);
  if (!key) return key.error();
  const auto size = KE_CM_GetKeyValueStringSize(*key);
  if (!size) return size.error();
  out.resize(*size);
  if (out.size() != *size) return kernel::KernelError::OutOfMemory;
  const auto copied = KE_CM_GetKeyValueString(*key, kstd::span(out.data(), out.size()));
  if (!copied) return copied.error();
  while (!out.empty() && out[out.size() - 1] == '\0')
    out.resize(out.size() - 1);
  return {};
}

bool kernel::pnp::detail::IsEnumKeyDisabled(const kernel::KConfigurationKeyPtr &enumKey) {
  const auto key = KE_CM_OpenKey(enumKey, "Disabled");
  if (!key) return false;
  if (const auto b = KE_CM_GetKeyValueBool(*key)) return *b;
  if (const auto u = KE_CM_GetKeyValueUInt32(*key)) return *u != 0;
  kstd::string text;
  if (!ReadHiveString(enumKey, "Disabled", text)) {
    const kstd::string_view v = TrimAscii(kstd::string_view(text.data(), text.size()));
    return v == "1" || v == "true" || v == "True" || v == "TRUE" ||
           v == "yes" || v == "Yes" || v == "YES";
  }
  return false;
}

kstd::error_code kernel::pnp::detail::ParseHiveUInt32(const kstd::string_view &raw, uint32_t &out) {
  const kstd::string_view text = TrimAscii(raw);
  if (text.empty()) return kernel::KernelError::InvalidFormat;

  size_t i = 0;
  uint32_t base = 10;
  if (text.length() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    base = 16;
    i = 2;
  }
  if (i >= text.length()) return kernel::KernelError::InvalidFormat;

  uint32_t value = 0;
  for (; i < text.length(); ++i) {
    const char c = text[i];
    uint32_t digit;
    if (c >= '0' && c <= '9') {
      digit = static_cast<uint32_t>(c - '0');
    } else if (base == 16 && c >= 'a' && c <= 'f') {
      digit = static_cast<uint32_t>(c - 'a' + 10);
    } else if (base == 16 && c >= 'A' && c <= 'F') {
      digit = static_cast<uint32_t>(c - 'A' + 10);
    } else {
      return kernel::KernelError::InvalidFormat;
    }
    if (value > (UINT32_MAX - digit) / base) return kernel::KernelError::ArithmeticOverflow;
    value = value * base + digit;
  }

  out = value;
  return {};
}

kstd::error_code kernel::pnp::detail::ParseHiveRange(const kstd::string_view &raw, uint32_t &start, uint32_t &end) {
  const kstd::string_view text = TrimAscii(raw);
  const auto dash = text.find('-');
  if (dash == kstd::string_view::npos) return kernel::KernelError::InvalidFormat;
  if (const auto error = ParseHiveUInt32(text.substr(0, dash), start); error) return error;
  if (const auto error = ParseHiveUInt32(text.substr(dash + 1), end); error) return error;
  return end >= start ? kernel::KernelError::Success : kernel::KernelError::OutOfRange;
}

template<typename Fn>
static kstd::error_code ForEachCommaToken(const kstd::string_view list, Fn &&fn) {
  size_t start = 0;
  while (start < list.size()) {
    size_t end = start;
    while (end < list.size() && list[end] != ',') ++end;
    const kstd::string_view token = TrimAscii(list.substr(start, end - start));
    if (!token.empty()) {
      if (const auto err = fn(token); err) return err;
    }
    start = end + 1;
  }
  return {};
}

static kernel::KConfigurationKeyPtr OpenDeviceEnumKey(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const kstd::string_view path = InstancePathOf(pdo);
  if (path.empty()) return nullptr;

  const auto localMachine = KE_CM_OpenRoot("LocalMachine");
  if (!localMachine) return nullptr;
  auto current = KE_CM_OpenKey(*localMachine, "CurrentControlSet/Enum");
  if (!current) return nullptr;

  size_t start = 0;
  while (start < path.size()) {
    size_t end = start;
    while (end < path.size() && path[end] != '/' && path[end] != '\\') ++end;
    if (end > start) {
      current = KE_CM_OpenKey(*current, path.substr(start, end - start));
      if (!current) return nullptr;
    }
    start = end + 1;
  }
  return *current;
}

// Parses per-instance resource override values (IoPorts, Memory, Irq, Dma;
// comma-separated lists supported; IoDecode=10 marks every IoPorts range as
// ISA 10-bit decode) from `enumKey/LogConf` (or directly under
// `enumKey` when no `LogConf` subkey exists) into a fixed
// IoResourceRequirementsList. Returns nullptr when none of the four values exist.
static kstd::expected<kernel::IoResourceRequirementsList *, kstd::error_code>
BuildLogConfRequirements(const kernel::KConfigurationKeyPtr &enumKey) {
  if (!enumKey) return nullptr;

  kernel::KConfigurationKeyPtr resKey = enumKey;
  if (const auto logConf = KE_CM_OpenKey(enumKey, "LogConf")) {
    resKey = *logConf;
  }

  kstd::string ioPorts, memory, irqStr, dmaStr;
  const auto ioErr = ReadHiveString(resKey, "IoPorts", ioPorts);
  if (ioErr && ioErr != kernel::KernelError::NotFound) return kstd::unexpected(ioErr);
  const auto memErr = ReadHiveString(resKey, "Memory", memory);
  if (memErr && memErr != kernel::KernelError::NotFound) return kstd::unexpected(memErr);
  const auto irqErr = ReadHiveString(resKey, "Irq", irqStr);
  if (irqErr && irqErr != kernel::KernelError::NotFound) return kstd::unexpected(irqErr);
  const auto dmaErr = ReadHiveString(resKey, "Dma", dmaStr);
  if (dmaErr && dmaErr != kernel::KernelError::NotFound) return kstd::unexpected(dmaErr);

  if (ioErr && memErr && irqErr && dmaErr) return nullptr;

  const auto created = KE_RES_CreateRequirementsList(kernel::device_type::Unknown);
  if (!created) return kstd::unexpected(created.error());
  auto *req = *created;

  const auto added = KE_RES_AddAlternative(req);
  if (!added) {
    KE_RES_FreeRequirementsList(req);
    return kstd::unexpected(added.error());
  }
  auto *alt = *added;

  kstd::error_code err{};

  if (!ioErr) {
    // IoDecode=10: a legacy ISA card that decodes only address bits 9:0.
    // Absent or 16: full decode.
    uint16_t ioFlags = 0;
    kstd::string ioDecode;
    if (const auto decodeErr = ReadHiveString(resKey, "IoDecode", ioDecode); !decodeErr) {
      const kstd::string_view sv = TrimAscii(kstd::string_view(ioDecode.data(), ioDecode.size()));
      if (sv == "10") ioFlags = kernel::resource_flags::kPortDecode10Bit;
      else if (sv != "16") err = kernel::KernelError::InvalidFormat;
    } else if (decodeErr != kernel::KernelError::NotFound) {
      err = decodeErr;
    }
    if (!err) {
      err = ForEachCommaToken(kstd::string_view(ioPorts.data(), ioPorts.size()),
                              [&](const kstd::string_view token) -> kstd::error_code {
                                uint32_t start = 0, end = 0;
                                if (const auto p = ParseHiveRange(token, start, end); p) return p;
                                if (end - start == UINT32_MAX) return kernel::KernelError::ArithmeticOverflow;
                                if (const auto portErr = KE_RES_AddPort(alt, start, end - start + 1, kernel::ResourceOption::Fixed, kernel::ResourceShare::DeviceExclusive); portErr) return portErr;
                                return ioFlags ? KE_RES_SetLastDescriptorFlags(alt, ioFlags) : kstd::error_code{};
                              });
    }
  }

  if (!err && !memErr) {
    err = ForEachCommaToken(kstd::string_view(memory.data(), memory.size()),
                            [&](const kstd::string_view token) -> kstd::error_code {
                              uint32_t start = 0, end = 0;
                              if (const auto p = ParseHiveRange(token, start, end); p) return p;
                              if (end - start == UINT32_MAX) return kernel::KernelError::ArithmeticOverflow;
                              return KE_RES_AddMemory(alt, start, end - start + 1, kernel::ResourceOption::Fixed, kernel::ResourceShare::DeviceExclusive);
                            });
  }

  if (!err && !irqErr) {
    kernel::ResourceShare irqShare = kernel::ResourceShare::DeviceExclusive;
    kstd::string irqShareStr;
    if (!ReadHiveString(resKey, "IrqShare", irqShareStr)) {
      const kstd::string_view sv(irqShareStr.data(), irqShareStr.size());
      if (sv == "Shared" || sv == "shared") {
        irqShare = kernel::ResourceShare::Shared;
      }
    }
    err = ForEachCommaToken(kstd::string_view(irqStr.data(), irqStr.size()),
                            [&](const kstd::string_view token) -> kstd::error_code {
                              uint32_t irq = 0;
                              if (const auto p = ParseHiveUInt32(token, irq); p) return p;
                              return KE_RES_AddInterrupt(alt, irq, kernel::ResourceOption::Fixed, irqShare);
                            });
  }

  if (!err && !dmaErr) {
    err = ForEachCommaToken(kstd::string_view(dmaStr.data(), dmaStr.size()),
                            [&](const kstd::string_view token) -> kstd::error_code {
                              uint32_t dma = 0;
                              if (const auto p = ParseHiveUInt32(token, dma); p) return p;
                              return KE_RES_AddDma(alt, dma, kernel::ResourceOption::Fixed, kernel::ResourceShare::DeviceExclusive);
                            });
  }

  if (err) {
    KE_RES_FreeRequirementsList(req);
    return kstd::unexpected(err);
  }
  return req;
}

UNDOS_KERNEL_API_DEF kernel::OpenDeviceParametersResult KE_PNP_OpenDeviceParametersKey(
    const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  if (!device) return kstd::unexpected(kernel::KernelError::InvalidArgument);

  kernel::KDevicePtr<kernel::KDevice> target = device;
  const auto acquiredPdo = KE_IO_AcquireStackPdo(device->id);
  if (acquiredPdo && acquiredPdo.Ptr()) {
    target = acquiredPdo.Ptr();
  }

  const auto enumKey = OpenDeviceEnumKey(target);
  if (!enumKey) return kstd::unexpected(kernel::KernelError::NotFound);
  return KE_CM_OpenKey(enumKey, "Device Parameters");
}

// Calls fn(id) for each ID in a hardware ID list until it returns true.
template<typename Fn>
static bool ForEachHardwareId(const kstd::string_view list, Fn &&fn) {
  size_t start = 0;
  while (start < list.size()) {
    size_t end = start;

    while (end < list.size() && list[end] != '\n') {
      ++end;
    }

    if (end > start && fn(list.substr(start, end - start))) {
      return true;
    }

    start = end + 1;
  }

  return false;
}

// The most specific ID, for log messages.
static kstd::string_view PrimaryHardwareId(const kstd::string_view list) {
  size_t end = 0;
  while (end < list.size() && list[end] != '\n') ++end;
  return list.substr(0, end);
}

kstd::error_code KE_PNP_RegisterDriver(const kernel::KObjectPtr<kernel::KDriverObject> &driver) noexcept {
  if (!driver)
    return kernel::KernelError::InvalidArgument;
  kstd::unique_lock bind(s_bindLock);
  
  {
    kstd::unique_lock guard(s_registryLock);
    for (const auto &registered: s_registeredDrivers) {
      if (registered == driver)
        return kernel::KernelError::AlreadyExists;
    }
    s_registeredDrivers.push_back(driver);
  }

  // Re-queue unbound devices this driver now matches, by name or by the
  // CriticalDeviceDatabase service cached when they were parked.
  bool requeued = false;
  {
    kstd::unique_lock guard(s_queueLock);
    kstd::list<PnpWorkItem> stillParked;
    for (auto &item: s_unboundDevices) {
      const auto parked = KE_IO_AcquireDevice(item.pdo);
      if (!parked) continue;// device is gone: drop the item
      const auto hwid = HardwareIdOf(parked.Ptr());
      const bool match = (!item.service.empty() && driver->name == kstd::string_view(item.service.data(), item.service.size())) ||
                         ForEachHardwareId(hwid, [&](const kstd::string_view id) { return driver->name == id; });
      if (match) {
        KE_Print("PnP: driver {} arrived, re-examining {}", driver->name, PrimaryHardwareId(hwid));
        s_workQueue.push_back(kstd::move(item));
        requeued = true;
      } else {
        stillParked.push_back(kstd::move(item));
      }
    }
    s_unboundDevices = kstd::move(stillParked);
  }
  if (requeued)
    KE_EVENT_Signal(s_workAvailable, false);
  return {};
}

namespace kernel::pnp::detail {
// StoppedConflicting devices waiting for a colliding release, and the
// releases made while a ConflictWatch is open (all guarded by s_queueLock).
kstd::list<ConflictingDevice> s_conflictingDevices;
namespace {
struct WatchedRelease {
  uint64_t sequence = 0;
  kstd::vector<ConflictWindow> ranges;
};
uint64_t s_releaseSequence = 0;
uint32_t s_openWatches = 0;
kstd::list<WatchedRelease> s_watchedReleases;

// Same rules as the arbiter: same type, a colliding range (ISA aliases
// included), and not both Shared.
bool AnyCollides(const kstd::vector<ConflictWindow> &wanted, const kstd::vector<ConflictWindow> &released) {
  for (const auto &w: wanted)
    for (const auto &r: released) {
      if (w.type != r.type) continue;
      if (w.share == ResourceShare::Shared && r.share == ResourceShare::Shared) continue;
      if (resource::RangesCollide(w.type, w.start, w.end, w.flags, r.start, r.end, r.flags)) return true;
    }
  return false;
}
}// namespace

ConflictWatch::ConflictWatch() {
  kstd::unique_lock guard(s_queueLock);
  ++s_openWatches;
  sequence = s_releaseSequence;
}

ConflictWatch::~ConflictWatch() {
  kstd::unique_lock guard(s_queueLock);
  if (--s_openWatches == 0) s_watchedReleases.clear();
}

void ParkConflictingDevice(const PnpWorkItem &item, kstd::vector<ConflictWindow> windows, const ConflictWatch &watch) {
  PnpWorkItem parked = item;
  parked.conflictRetry = true;
  bool requeued = false;
  {
    kstd::unique_lock guard(s_queueLock);
    for (const auto &release: s_watchedReleases) {
      if (release.sequence > watch.sequence && AnyCollides(windows, release.ranges)) {
        requeued = true;
        break;
      }
    }
    if (requeued) {
      s_workQueue.push_back(kstd::move(parked));
    } else {
      for (const auto &waiting: s_conflictingDevices)
        if (waiting.item.pdo == item.pdo) return;
      s_conflictingDevices.push_back(ConflictingDevice{.item = kstd::move(parked), .windows = kstd::move(windows)});
    }
  }
  if (requeued)
    KE_EVENT_Signal(s_workAvailable, false);
}

void RetryConflictingDevices(const CmResourceList &released) {
  kstd::vector<ConflictWindow> ranges;
  for (const auto descriptor: released.descriptors)
    ranges.push_back({.type = descriptor->type,
                      .share = descriptor->share,
                      .flags = descriptor->flags,
                      .start = descriptor->start,
                      .end = resource::SpanEnd(descriptor->start, descriptor->length)});
  bool requeued = false;
  {
    kstd::unique_lock guard(s_queueLock);
    ++s_releaseSequence;
    kstd::list<ConflictingDevice> stillParked;
    for (auto &parked: s_conflictingDevices) {
      // Drop removed devices and devices that left StoppedConflicting.
      const auto device = KE_IO_AcquireDevice(parked.item.pdo);
      if (!device || device.Ptr()->pnpState != KPnpState::StoppedConflicting) continue;
      if (!AnyCollides(parked.windows, ranges)) {
        stillParked.push_back(kstd::move(parked));
        continue;
      }
      s_workQueue.push_back(kstd::move(parked.item));
      requeued = true;
    }
    s_conflictingDevices = kstd::move(stillParked);
    if (s_openWatches != 0 && !ranges.empty())
      s_watchedReleases.push_back(WatchedRelease{.sequence = s_releaseSequence, .ranges = kstd::move(ranges)});
  }
  if (requeued)
    KE_EVENT_Signal(s_workAvailable, false);
}
}// namespace kernel::pnp::detail

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_RegisterDeviceInterest(
    kernel::DeviceType type,
    const kernel::KObjectPtr<kernel::KDriverObject> &driver) noexcept {
  if (!driver || type == kernel::device_type::Unknown)
    return kernel::KernelError::InvalidArgument;
  if (!driver->AddDevice) {
    KE_Print("KE_PNP_RegisterDeviceInterest: ERROR Driver {} does not implement AddDevice, cannot register interest", driver->name);
    return kernel::KernelError::Unsupported;
  }

  kstd::unique_lock guard(s_registryLock);
  s_deviceInterests.emplace_back(type, driver);
  return {};
}

static void TriggerDeviceStateChanged(const kernel::KDevicePtr<kernel::KDevice> &fdo) {
  if (fdo && fdo->pnpState == kernel::KPnpState::Started) {
    const auto status =
        kernel::event::broadcast(fdo, kernel::event::make_event_code(KE_PNP_EventCategory(), kernel::pnp::DeviceEvent::Started));
    if (status) {
      KE_Print("PnP started event broadcast failed: {}", status.message());
    }
  }
}

static void MarkStartFailed(const kernel::KDevicePtr<kernel::KDevice> &device) {
  const auto stack = KE_IO_GetDeviceStack(device);
  for (const auto &current: stack)
    (void) KE_IO_SetPnpState(current, kernel::KPnpState::StoppedStartFailed);
}

// Assigns `requirements` to `pdo`. On failure the PDO becomes Stopped, or
// StoppedConflicting and parked until a release collides with its windows.
static kstd::error_code AssignOrPark(const kernel::pnp::detail::PnpWorkItem &item,
                                     const kernel::KDevicePtr<kernel::KDevice> &pdo,
                                     kernel::IoResourceRequirementsList *requirements) {
  using namespace kernel::pnp::detail;
  const ConflictWatch watch;
  const auto status = KE_RES_AssignResources(pdo, requirements);
  if (!status) return status;
  const bool conflict = status == kernel::KernelError::ResourceConflict;
  (void) KE_IO_SetPnpState(pdo, conflict ? kernel::KPnpState::StoppedConflicting : kernel::KPnpState::Stopped);
  if (conflict) ParkConflictingDevice(item, RequirementWindows(requirements), watch);
  return status;
}

// Attaches every driver that registered interest in the given FDO's device type
// as an upper filter (AddDevice) and starts it. This is the class-trigger that
// loads a secondary driver (e.g. volmgr) when a device type appears.
static void TriggerDeviceInterest(const kernel::KDevicePtr<kernel::KDevice> &fdo) {
  if (!fdo)
    return;

  // Bare PDOs with no function driver stay NotStarted (see ProcessDevice).
  if (fdo->pnpState != kernel::KPnpState::Started && fdo->pnpState != kernel::KPnpState::NotStarted) {
    KE_Print("WARN: Device {} is not started: future versions will discard trigger", fdo->Name());
  }

  kstd::unique_lock guard(s_registryLock);
  for (const auto &interest: s_deviceInterests) {
    if (interest.type != fdo->deviceType) {
      continue;
    }
    const auto &driver = interest.driver;
    if (!driver || !driver->AddDevice) [[unlikely]] {
      // This shouldn't happen as checks in KE_PNP_RegisterDeviceInterest prevent this
      continue;
    }

    const auto previousStack = KE_IO_GetDeviceStack(fdo);
    const auto previousTop = previousStack.empty() ? fdo : previousStack.back();
    
    if (const auto addStatus = driver->AddDevice(driver, fdo); !addStatus) {
      KE_Print("PnP: Attached interest driver {} to device (type hash 0x{x})", driver->name, fdo->deviceType.value);
      const auto stack = KE_IO_GetDeviceStack(fdo);
      const auto attached = stack.empty() ? kernel::KDevicePtr<kernel::KDevice>{} : stack.back();
      if (!attached || attached.get() == previousTop.get()) continue;
      if (attached->driverObject.get() != driver.get()) {
        KE_Print("PnP: interest driver {} did not attach its own device", driver->name);
        MarkStartFailed(fdo);
        return;
      }
      if (!KE_IO_SetPnpState(attached, kernel::KPnpState::Starting)) return;// removal won
      if (driver->StartDevice) {
        if (const auto status = driver->StartDevice(attached); status) {
          KE_Print("PnP: StartDevice failed for interest driver {}: {}", driver->name, status.message());
          MarkStartFailed(fdo);
          return;
        }
      }

      // AddDevice may have stacked its own filter FDO on top of fdo; that
      // top-of-stack device is the one actually started above, so mark it
      // (and fdo itself) as Started to keep pnpState accurate.
      if (!KE_IO_SetPnpState(attached, kernel::KPnpState::Started)) return;// removal won
      (void) KE_IO_SetPnpState(fdo, kernel::KPnpState::Started);

      // Broadcast that this driver/device has started (things like the GFX subsystem want to execute things after)
      TriggerDeviceStateChanged(fdo);
    } else {
      KE_Print("PnP: AddDevice failed for interest driver {}: {}", driver->name,
               addStatus.message());
    }
  }
}

void kernel::pnp::detail::ProcessDevice(const PnpWorkItem &item) {
  // A queued item can outlive its device: acquiring by id drops it cleanly.
  const auto acquiredPdo = KE_IO_AcquireDevice(item.pdo);
  if (!acquiredPdo) return;
  const auto &pdo = acquiredPdo.Ptr();
  // Identification: prefer the explicit hardwareId field (set on root/legacy
  // PDOs that have no driver), otherwise fall back to the enumerating driver's
  // GetHardwareId callback.
  const kstd::string_view hwids = HardwareIdOf(pdo);
  const kstd::string_view hwid = PrimaryHardwareId(hwids);
  if (hwid.empty()) {
    KE_Print("KE_PNP_ReportNewDevice: PDO {} has no hardware ID.", pdo->Name());
    return;
  }

  // A conflict retry restarts the lifecycle. It is stale if the device left
  // StoppedConflicting, and refused once removal has claimed it.
  if (item.conflictRetry) {
    if (pdo->pnpState != KPnpState::StoppedConflicting) return;
    if (!KE_IO_SetPnpState(pdo, KPnpState::NotStarted)) return;
  }

  // Already bound (e.g. reported again by a bus rescan): nothing to do. A
  // re-queued parked device may read Started only because a class-trigger
  // filter started on its bare PDO; it still has no function driver.
  if (pdo->pnpState != KPnpState::NotStarted && !item.triggersRun) {
    return;
  }

  // Optional per-instance hive entry under LocalMachine/Enum/<instanceId>.
  const auto enumKey = OpenDeviceEnumKey(pdo);
  if (enumKey && IsEnumKeyDisabled(enumKey)) {
    KE_Print("PnP: {} is disabled in Enum/{}", hwid, InstancePathOf(pdo));
    (void) KE_IO_SetPnpState(pdo, KPnpState::Stopped);
    return;
  }

  // Owns the requirements list for every exit path.
  struct RequirementsOwner {
    IoResourceRequirementsList *list = nullptr;
    ~RequirementsOwner() { KE_RES_FreeRequirementsList(list); }
  } req;
  // The PDO holds a grant made by this call.
  bool granted = false;

  // Root presence stage. A root entry's probe port is read only after PnP has
  // reserved the entry's LogConf grant and only inside it; a conflict, a port
  // outside the grant, or an absent device never reaches a driver.
  if (!pdo->driverObject && InstancePathOf(pdo).substr(0, 5) == "Root/") {
    const auto plan = ResolveRootProbe(enumKey);
    if (plan.kind != RootProbePlan::Kind::None) {
      const auto logConfReq = BuildLogConfRequirements(enumKey);
      if (!logConfReq) {
        KE_Print("PnP: invalid LogConf for {}: {}", hwid, logConfReq.error().message());
        return;
      }
      req.list = *logConfReq;
      if (const auto status = AssignOrPark(item, pdo, req.list)) {
        KE_Print("PnP: {} not probed: reserving its resources failed: {}", hwid, status.message());
        return;
      }
      granted = true;
      if (IsRemovalInProgress(pdo->id)) {
        KE_RES_ReleaseResources(pdo);
        return;
      }
      if (!RunRootProbe(pdo, plan)) {
        KE_Print("PnP: {} ({}) not detected", InstancePathOf(pdo), hwid);
        KE_RES_ReleaseResources(pdo);
        (void) KE_IO_SetPnpState(pdo, KPnpState::Stopped);
        return;
      }
    }
  }

  kstd::string instanceService;
  const bool hasInstanceService =
      enumKey && !ReadHiveString(enumKey, "Service", instanceService) && !instanceService.empty();

  // Matching, and parking when nothing matches, happen atomically with
  // respect to driver registration (see s_bindLock).
  KObjectPtr<KDriverObject> driver;
  kstd::string demandService;
  {
    kstd::unique_lock bind(s_bindLock);
    if (hasInstanceService) {
      // Per-instance Service override takes precedence over CriticalDeviceDatabase.
      const kstd::string_view svc(instanceService.data(), instanceService.size());
      driver = FindDriverForHardwareId(svc);
      if (!driver) demandService = instanceService;
    } else {
      // IDs are tried most specific first: by driver name, then through the
      // CriticalDeviceDatabase.
      ForEachHardwareId(hwids, [&](const kstd::string_view id) {
        driver = FindDriverForHardwareId(id);
        return static_cast<bool>(driver);
      });
      if (!driver) {
        ForEachHardwareId(hwids, [&](const kstd::string_view id) {
          driver = FindDriverInCriticalDeviceDatabase(id, &demandService);
          return driver || !demandService.empty();
        });
      }
    }
    if (!driver) {
      // Parked devices stay NotStarted; a matching driver re-queues them.
      // Class triggers are deferred while a demand load is pending, so they
      // run once, on the bound device.
      kstd::unique_lock guard(s_queueLock);
      s_unboundDevices.push_back(PnpWorkItem{.parent = item.parent,
                                             .pdo = item.pdo,
                                             .service = demandService,
                                             .triggersRun = item.triggersRun || demandService.empty(),
                                             .removal = {}});
    }
  }

  if (!driver) {
    // A parked device holds no resources: it is probed again when re-queued
    // (the single PnP worker cannot process it before this returns).
    if (granted) KE_RES_ReleaseResources(pdo);
    if (!demandService.empty()) {
      KE_Print("PnP: No driver for {} yet; demand-loading {}", hwid,
               kstd::string_view(demandService.data(), demandService.size()));
      // Outside s_bindLock: the load registers the driver, which takes that
      // lock and re-queues this parked device.
      RequestDriverLoad(demandService);
    } else if (!item.triggersRun) {
      KE_Print("PnP: No driver for {}; continuing with class triggers", hwid);
      TriggerDeviceInterest(pdo);
    }
    return;
  }

  if (!driver->AddDevice) {
    if (granted) KE_RES_ReleaseResources(pdo);
    return;
  }

  const auto enumerator = pdo->driverObject;
  if (!granted) {
    // Per-instance LogConf overrides bus-reported resource requirements.
    const auto logConfReq = BuildLogConfRequirements(enumKey);
    if (!logConfReq) {
      KE_Print("PnP: invalid LogConf for {}: {}", hwid, logConfReq.error().message());
      return;
    }
    if (*logConfReq) {
      req.list = *logConfReq;
    } else if (enumerator && enumerator->QueryResourceRequirements) {
      const auto requirements = enumerator->QueryResourceRequirements(pdo);
      if (!requirements) {
        KE_Print("PnP: failed to query resource requirements for {}: {}", hwid,
                 requirements.error().message());
        return;
      }
      req.list = *requirements;
    }

    // Arbitration comes before any driver code: a device whose ranges are
    // held by another device never reaches AddDevice or StartDevice.
    if (const auto resourceStatus = AssignOrPark(item, pdo, req.list)) {
      KE_Print("PnP: assigning resources for {} failed: {}", hwid, resourceStatus.message());
      return;
    }
    granted = true;
  }

  if (IsRemovalInProgress(pdo->id)) {
    KE_Print("PnP: {} is being removed; not binding", hwid);
    KE_RES_ReleaseResources(pdo);
    return;
  }

  // Binding. AddDevice only attaches; detection belongs in StartDevice.
  const auto previousStack = KE_IO_GetDeviceStack(pdo);
  const auto previousTop = previousStack.empty() ? pdo : previousStack.back();
  if (const auto addStatus = driver->AddDevice(driver, pdo); addStatus) {
    KE_Print("PnP: AddDevice failed for {}: {}", hwid, addStatus.message());
    KE_RES_ReleaseResources(pdo);
    (void) KE_IO_SetPnpState(pdo, KPnpState::Stopped);
    return;
  }
  const auto stack = KE_IO_GetDeviceStack(pdo);
  const auto fdo = stack.empty() ? KDevicePtr<KDevice>{} : stack.back();
  if (!fdo || fdo.get() == previousTop.get() || fdo->driverObject.get() != driver.get()) {
    KE_Print("PnP: driver {} did not attach its own device", driver->name);
    KE_RES_ReleaseResources(pdo);
    MarkStartFailed(pdo);
    return;
  }
  KE_Print("PnP: Bound driver {} to device {}", driver->name, hwid);

  // The enumerator routes the granted resources to the child (e.g. program a
  // PCMCIA window); if it cannot, the function driver must not run.
  bool applied = false;
  if (enumerator && enumerator->ApplyChildResources) {
    if (const auto applyStatus = enumerator->ApplyChildResources(pdo); applyStatus) {
      KE_Print("PnP: enumerator could not apply resources for {}: {}", hwid, applyStatus.message());
      KE_RES_ReleaseResources(pdo);
      (void) KE_IO_SetPnpState(pdo, KPnpState::Stopped);
      return;
    }
    applied = true;
  }

  // Refused: removal claimed the stack first; never start it. Removal
  // releases the grant once the stack has drained.
  if (!KE_IO_SetPnpState(pdo, KPnpState::Starting)) {
    KE_Print("PnP: {} is being removed; not starting", hwid);
    return;
  }

  // Start Device. The event/dispatch layer was removed in favour of raw
  // method calls (see note in pnp.hpp); StartDevice is invoked directly.
  if (driver->StartDevice) {
    if (const auto status = driver->StartDevice(fdo); status) {
      KE_Print("PnP: StartDevice failed for driver {} on {}: {}", driver->name, hwid, status.message());
      MarkStartFailed(pdo);
      // Free the grant so another device or a fallback can take it, but only
      // once nothing routes it to this child any more.
      if (applied) {
        if (!enumerator->ReleaseChildResources) {
          KE_Print("PnP: {} keeps its resources reserved: its enumerator cannot revert their routing", hwid);
          return;
        }
        if (const auto revert = enumerator->ReleaseChildResources(pdo); revert) {
          KE_Print("PnP: {} keeps its resources reserved: reverting their routing failed: {}", hwid, revert.message());
          return;
        }
      }
      KE_RES_ReleaseResources(pdo);
      return;
    }
  }

  // Removal may have claimed the stack while StartDevice ran:
  // Removed is sticky, so a late start never resurrects it, and we
  // must not enumerate children or announce the start.
  if (!KE_IO_SetPnpState(pdo, KPnpState::Started)) return;

  // AddDevice may have stacked a function device object (FDO) on top
  // of the PDO; StartDevice actually starts that top-of-stack device,
  // so its own pnpState must be marked Started too (otherwise it is
  // never flagged as started and the class-trigger warns spuriously).
  if (!KE_IO_SetPnpState(fdo, KPnpState::Started)) return;

  // If the driver attached a Bus-type FDO, auto-enumerate its children.
  if (fdo->deviceType == device_type::Bus) {
    if (const auto enumerateStatus = KE_PNP_EnumerateBus(fdo.As<KDeviceBus>())) {
      KE_Print("PnP child enumeration failed for {}: {}", hwid,
               enumerateStatus.message());
    }
  }

  // Broadcast that this driver/device has started (things like the GFX subsystem want to execute things after)
  TriggerDeviceStateChanged(fdo);

  // Class-trigger: attach any driver that registered interest in the
  // (just-started) function device object's type as an upper filter.
  // Skipped when they already ran on the bare, parked PDO.
  if (!item.triggersRun)
    TriggerDeviceInterest(fdo);
}
