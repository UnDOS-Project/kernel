#include "stdkrn.hpp"

#include "CommandLineParser.hpp"
#include "crt_init.hpp"
#include "konsole.hpp"

#include <kernel/configuration_manager.hpp>
#include <kernel/executive/init.hpp>
#include <kernel/gfx/gfx.hpp>
#include <kernel/initial/boot_device_vfs.hpp>
#include <kernel/initial/root_volume_selector.hpp>
#include <kernel/input/input_manager.hpp>
#include <kernel/io/adapters.hpp>
#include <kernel/io/flights.hpp>
#include <kernel/io/vfs.hpp>
#include <kernel/konsole.hpp>
#include <kernel/loader/driver_loader.hpp>
#include <kernel/loader/module_registry.hpp>
#include <kernel/loader/subsystem_loader.hpp>
#include <kernel/mm/vmm.hpp>
#include <kernel/ob/event_broadcaster.hpp>
#include <kernel/pnp/configuration_manager.hpp>
#include <kernel/pnp/pnp_manager.hpp>
#include <kernel/pnp/resource_manager.hpp>
#include <kernel/ps/process_image.hpp>
#include <kernel/ps/process_stdio.hpp>
#include <kernel/tty/tty_pump.hpp>
#include <kernel/user/user.hpp>

uint32_t g_page_size;

namespace {
const char* MappedRegionBaseName(kernel::MappedMemoryRegionType type) {
  switch (type) {
    case kernel::MappedMemoryRegionType::Identity: return "Identity";
    case kernel::MappedMemoryRegionType::KernelCore: return "KernelCore";
    case kernel::MappedMemoryRegionType::HalModule: return "HalModule";
    case kernel::MappedMemoryRegionType::BootStack: return "BootStack";
    case kernel::MappedMemoryRegionType::BootInfo: return "BootInfo";
    case kernel::MappedMemoryRegionType::PagingStructures: return "PagingStructures";
    case kernel::MappedMemoryRegionType::None: break;
  }
  return "Unknown";
}

// Publishes Stage 1.5's mapped regions under \Memory so they remain
// inspectable (and the BootInfo region reclaimable) once BootInfoT is gone.
void RegisterBootMappedRegions(const kernel::BootInfoT& boot_info) {
  const auto memoryDirectory = KE_OB_GetMemoryDirectory();
  size_t pagingIndex         = 0;

  for (const auto& region: boot_info.mapped_memory) {
    if (region.type == kernel::MappedMemoryRegionType::None)
      continue;

    kstd::static_string<64> name;
    if (region.type == kernel::MappedMemoryRegionType::PagingStructures) {
      kstd::format(name, "PagingStructures{}", pagingIndex++);
    } else {
      name = MappedRegionBaseName(region.type);
    }

    auto object = kernel::CreateKObject<kernel::KMappedRegionObject>(name);
    if (!object) {
      KE_Print("Failed to create mapped region object {}: {}", name, object.error().message());
      HAL_PLATFORM_Panic("Failed to create mapped region object", __FILE__, __LINE__);
    }

    object.value()->regionType   = region.type;
    object.value()->physicalBase = region.physical_base;
    object.value()->virtualBase  = region.virtual_base;
    object.value()->length       = region.length;

    if (const auto status = KE_OB_InsertObject(memoryDirectory, *object)) {
      KE_Print("Failed to register mapped region {}: {}", name, status.message());
      HAL_PLATFORM_Panic("Failed to register mapped region", __FILE__, __LINE__);
    }
  }
}

// Releases the Stage 1.5 BootInfo pages back to the PMM. Everything still
// needed (symbols, command line) must already be copied out; the BootInfoT
// passed to kernel_core_main and any view into it are invalid afterwards.
void MemoryReclaim_BootStructures() {
  const auto memoryDirectory = KE_OB_GetMemoryDirectory();
  const auto region          = KE_OB_FindDirectChildOfType<kernel::KMappedRegionObject>(
      memoryDirectory, "BootInfo");
  if (!region)
    return;

  const size_t pages      = (region->length + g_page_size - 1) / g_page_size;
  const auto physicalBase = region->physicalBase;
  const auto virtualBase  = region->virtualBase;

  if (const auto status = KE_OB_RemoveObject(memoryDirectory, region)) {
    KE_Print("Failed to remove BootInfo region object: {}", status.message());
    HAL_PLATFORM_Panic("Failed to remove BootInfo region object", __FILE__,
                       __LINE__);
  }

  for (size_t i = 0; i < pages; ++i) {
    const auto page = virtualBase + i * g_page_size;
    HAL_VMM_UnmapPage(page);
    HAL_VMM_Flush(page);
  }

  HAL_PMM_FreeFrames(physicalBase, pages);
  KE_Print("Reclaimed {} boot info pages", pages);
}

void Make_CurrentControlSet_Hive() {
  // Link LocalMachine/CurrentControlSet -> /ControlSet001 as a volatile
  // in-memory symlink (never written to MACHI and preserved across the root
  // volume switch in PromoteBootHive).

  const auto localMachine = KE_CM_OpenRoot("LocalMachine");
  if (!localMachine) {
    KE_Print("Failed to open LocalMachine hive: {}", localMachine.error().message());
    HAL_PLATFORM_Panic("Failed to open LocalMachine hive\r\n", __FILE__, __LINE__);
  }

  const auto ccs = KE_CM_CreateKey(*localMachine, "CurrentControlSet",
                                   kernel::KConfigurationKeyAccess::ReadWrite | kernel::KConfigurationKeyAccess::OpenLink | kernel::KConfigurationKeyAccess::Volatile);
  if (!ccs) {
    KE_Print("Failed to create LocalMachine/CurrentControlSet: {}", ccs.error().message());
    HAL_PLATFORM_Panic("Failed to create CurrentControlSet symlink\r\n", __FILE__, __LINE__);
  }

  if (const auto status = KE_CM_SetKeyValueSymlink(*ccs, "/ControlSet001");
      status) {
    KE_Print(
        "Failed to link LocalMachine/CurrentControlSet to /ControlSet001: {}",
        status.message());
    HAL_PLATFORM_Panic("Failed to link CurrentControlSet\r\n", __FILE__,
                       __LINE__);
  }
}

kernel::AcquiredDevice AquireRootDevice(uint32_t requestedId, kstd::string_view rootFs) {
  kernel::KObjectPtr<kernel::KDeviceObject> rootDeviceObject{};

  const auto filesystem = KE_OB_FindDirectChildOfType<kernel::KFilesystemObject>(
      KE_OB_GetFilesystemDirectory(), rootFs);
  if (!filesystem || !filesystem->ProbeVolumeId) {
    HAL_PLATFORM_Panic("FAT volume-ID probe is unavailable\r\n", __FILE__, __LINE__);
  }

  const auto devices = KE_OB_SnapshotDeviceChildren();
  if (!devices) {
    KE_Print("Cannot list devices for root UUID: {}", devices.error().message());
    HAL_PLATFORM_Panic("Cannot resolve root UUID selector\r\n", __FILE__, __LINE__);
  }

  const auto result = kernel::root_volume_selector::FindVolumeById(*devices, requestedId, filesystem->ProbeVolumeId);
  switch (result.code) {
    case kernel::root_volume_selector::ResultCode::Selected:
      rootDeviceObject = result.deviceObject;
      KE_Print("Root UUID {:04x}-{:04x} selected volume '{}'", requestedId >> 16, requestedId & 0xffff, rootDeviceObject->name);
      break;

    case kernel::root_volume_selector::ResultCode::NoMatch:
      KE_Print("No FAT volume matches root UUID {:04x}-{:04x}", requestedId >> 16, requestedId & 0xffff);
      HAL_PLATFORM_Panic("Root UUID volume not found\r\n", __FILE__, __LINE__);

    case kernel::root_volume_selector::ResultCode::Ambiguous:
      KE_Print("Root UUID {:04x}-{:04x} matches {} FAT volumes", requestedId >> 16, requestedId & 0xffff, result.matchCount);
      HAL_PLATFORM_Panic("Root UUID volume is ambiguous\r\n", __FILE__, __LINE__);

    case kernel::root_volume_selector::ResultCode::ProbeError:
      KE_Print("Failed to probe volume '{}' for root UUID: {}", result.failingDeviceName, result.error.message());
      HAL_PLATFORM_Panic("Root UUID volume probe failed\r\n", __FILE__, __LINE__);
  }


  if (auto rootDevice = KE_IO_AcquireDevice(KE_IO_GetObjectDeviceId(*rootDeviceObject))) {
    return kstd::move(rootDevice);
  }

  KE_Print("Root device '{}' is gone", rootDeviceObject->name);
  HAL_PLATFORM_Panic("Root device not available\r\n", __FILE__, __LINE__);
}

struct RootDeviceOptions {
  uint32_t requestedId;
  kstd::static_string<16> rootFs;
  kstd::static_string<64> rootFsOptions;
};

RootDeviceOptions ParseRootDevice(const kernel::CommandLineParser& parser) {
  RootDeviceOptions ret;

  const auto rootSelector = parser.get("root", {});
  if (rootSelector.substr(0, 5) != "UUID=" || !kernel::root_volume_selector::ParseVolumeId(rootSelector.substr(5), ret.requestedId)) {
    HAL_PLATFORM_Panic("Root must be specified as UUID=XXXX-XXXX\r\n", __FILE__,
                       __LINE__);
  }

  ret.rootFs        = parser.get("rootfs", "FAT");
  ret.rootFsOptions = parser.get("rootops", {});

  return ret;
}
}// namespace

UNDOS_KERNEL_API_DEF [[noreturn]] void
kernel_core_main(const kernel::BootInfoT& boot_info) noexcept {
  kernel::crt::run_global_constructors();
  g_page_size = boot_info.page_size;

  // region Early INIT, no memory manager
  HAL_PLATFORM_Init(boot_info, KE_VMM_GetKernelAddressSpace());
  if (!kernel::crt::global_constructors_ok()) {
    HAL_PLATFORM_Panic("Kernel global constructors did not run\r\n", __FILE__,
                       __LINE__);
  }

  KE_Print("UnDOS Kernel INIT with page size {}", g_page_size);
  KE_Print("Command line: {}", boot_info.command_line);

  kernel::vmm::init();
  kernel::objectmanager::init();
  kernel::vmm::late_init();
  // endregion

  const kernel::CommandLineParser parser(boot_info.command_line);
  const auto rootDeviceOptions = ParseRootDevice(parser);

  // region Kernel start no real config, no full scheduler, might not have drivers
  RegisterBootMappedRegions(boot_info);
  kernel::module::RegisterBootModules(boot_info);
  MemoryReclaim_BootStructures();
  kernel::ps::SetImageLoader(kernel::driver::LoadUserImage);
  HAL_VMM_FinalizeInit();
  kernel::sched::init_bsp();
  kernel::dispatch::init();
  HAL_PLATFORM_InitializeSystemTimer();
  HAL_CPU_EnableInterrupts();
  kernel::event::init();
  
  kernel::io::InitFlights();
  
  kernel::pnp::init();
  kernel::resource::init();
  kernel::input::init();
  kernel::vfs::init();
  kernel::initial::init_boot_device_volume(rootDeviceOptions.requestedId);
  kernel::configuration_manager::init();
  // endregion
  
  // Symlink our current control set
  
  Make_CurrentControlSet_Hive();

  // Configure flight table before any IO starts using it
  kernel::io::ConfigureFlightTable();

  // Start loading drivers; still not fully initialized
  kernel::driver::LoadBootDrivers();
  HAL_PLATFORM_AfterObjectManager();

  // The HIVE decides which bus drivers hang off ROOT (LocalMachine/Enum/Root,
  // e.g. bus_pci then bus_isa). Each report cascades through the PnP manager:
  // bind bus driver -> StartDevice -> enumerate children -> bind their drivers.
  kernel::pnp::EnumerateRootFromHive();

  // Device processing (bind/start/enumerate/class-trigger) now happens
  // asynchronously on the PnP worker thread; wait for the queue to fully
  // drain so the root-fs lookup below still sees a fully-started tree.
  KE_PNP_WaitForQuiescence();

  // Legacy fallbacks (Root ATA channels) bind only after every Boot bus and
  // its children (a PCI IDE function with compatibility LogConf) arbitrated,
  // so they get only ranges that no enumerated device owns.
  kernel::pnp::EnumerateRootFromHive(kernel::pnp::RootStartPhase::BootFallback);
  KE_PNP_WaitForQuiescence();

  // Bring every CPU the HAL reports online. On a uniprocessor HAL this is a
  // no-op and online_count() stays 1.
  kernel::smp::start_secondary_cpus();
  KE_Print("SMP: {} of {} CPU(s) online", kernel::cpu::online_count(),
           HAL_PLATFORM_GetCpuCount());

    
  // region Mount real root filesystem
  // Disconnect the HIVE from early boot FS
  if (const auto status = kernel::configuration_manager::PrepareRootVolumeSwitch();
      status) {
    KE_Print("Failed to prepare configuration hive for root switch: {}", status.message());
    HAL_PLATFORM_Panic("Cannot switch root while configuration hive is in use\r\n", __FILE__, __LINE__);
  }

  // Get rid of the root
  if (KE_VFS_Unmount("/")) {
    HAL_PLATFORM_Panic("Failed to unmount BootDeviceVolume from root\r\n", __FILE__, __LINE__);
  }

  // Hold the selected root volume across mount and hive promotion.
  const auto rootDevice = AquireRootDevice(rootDeviceOptions.requestedId, rootDeviceOptions.rootFs);

  if (const auto ec = KE_VFS_Mount(rootDevice.Ptr(), rootDeviceOptions.rootFs, "/", rootDeviceOptions.rootFsOptions)) {
    KE_Print("Failed to mount root filesystem: {}", ec.message());
    HAL_PLATFORM_Panic("Failed to mount root filesystem\r\n", __FILE__, __LINE__);
  }

  // The root filesystem is mounted now: retain the existing index for the
  // same device, or load the selected volume's hive before normal startup.
  if (const auto status = kernel::configuration_manager::PromoteBootHive(rootDevice.Ptr());
      status) {
    KE_Print("Failed to promote LocalMachine hive: {}", status.message());
    HAL_PLATFORM_Panic("Failed to promote configuration hive\r\n", __FILE__,
                       __LINE__);
  }
  // endregion

  // region Load real drivers, loaders, personalities, subsystems
  // Now that LocalMachine is rebound onto the writable root mount, load
  // drivers that don't need to be present to mount the root fs (e.g. the
  // VGA driver): declared with Start=Automatic instead of Start=Boot.
  // Subsystems load first so drivers can import their exports.
  kernel::subsystem::LoadAutomaticStartSubsystems();
  kernel::driver::LoadAutomaticStartDrivers();

  // Register the native ELF loader subsystem, a long-lived singleton used to
  // bootstrap user processes (see KE_USER_CreateProcess).
  if (const auto created = kernel::CreateKObject<kernel::KSubsystemObject>("NativeElfLoader")) {
    const auto& native_elf_loader  = *created;
    native_elf_loader->loader_path = "/System/ELoader.elf";
    if (KE_OB_InsertObject(KE_OB_GetSubsystemDirectory(), native_elf_loader)) {
      KE_Print("Failed to register NativeElfLoader subsystem");
    }
  } else {
    KE_Print("Failed to allocate NativeElfLoader subsystem");
  }

  // Start init once PnP has bound every driver, so it sees all devices.
  KE_PNP_WaitForQuiescence();

  // Everything a real bus or the registry could report has now been bound, so
  // the last-resort pass can tell whether its job is still vacant. Today the
  // only such job is the console: load the fallback display driver (gfx_vga)
  // only when no accelerated driver registered a display.
  if (kernel::gfx::wait_for_drivers();
      kernel::gfx::has_video_present_targets()) {
    KE_Print("Last-resort drivers: a display is already registered, skipping");
  } else {
    KE_Print("Last-resort drivers: no display registered, loading fallbacks");
    kernel::driver::LoadLastResortDrivers();
    KE_PNP_WaitForQuiescence();
    // PnP queues Started notifications; the event pump still has to enumerate
    // the fallback adapter. Userland selects the initial graphics mode.
    kernel::gfx::wait_for_drivers();
  }

  if (const auto status = kernel::gfx::init(); status) {
    KE_Print("GFX init failed: {}", status.message());
    HAL_PLATFORM_Panic("GFX init failed", __FILE__, __LINE__);
  }

  if (const auto status = kernel::user::init(); status) {
    KE_Print("USER init failed: {}", status.message());
    HAL_PLATFORM_Panic("USER init failed", __FILE__, __LINE__);
  }
  // endregion

  // region Userspace we go!
  KE_Print("Loading init...");// < This will be the last line printed to HAL_Debug_FirmwarePrint
  // Tell the console subsystem we're going to start usermode so it needs to
  // unhook the HAL_Debug_FirmwarePrint
  kernel::console::UsermodeWillStart();
  // TTY Needs to be started before any IO starts using it
  kernel::tty::detail::StartPumpThread();

  // Start initial process
  if (const auto process = KE_USER_CreateProcess("/System/init.elf");
      !process) {
    KE_Print("Failed to start init: {}", process.error().message());
    HAL_PLATFORM_Panic("Failed to start init", __FILE__, __LINE__);
  }
  // endregion

  KE_SCHED_Terminate();
  __builtin_unreachable();
}
