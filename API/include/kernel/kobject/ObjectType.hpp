#pragma once

#include <kernel/__core.hpp>
#include <kernel/static_identifier.hpp>

namespace kernel {

struct ObjectTypeTag {
  // Unique seed for ObjectType to minimize collisions with other potential StaticIdentifiers
  static constexpr uint64_t seed = 0x84222325cbf1291bull;
};

using ObjectType = StaticIdentifier<ObjectTypeTag>;

consteval ObjectType operator""_type(const char* s, size_t n) {
  return ObjectType::from_string(kstd::string_view{s, n});
}

inline constexpr auto TYPE_DRIVER               = "driver"_type;
inline constexpr auto TYPE_DEVICE               = "device"_type;
inline constexpr auto TYPE_BUS                  = "device_bus"_type;
inline constexpr auto TYPE_DIRECTORY            = "directory"_type;
inline constexpr auto TYPE_VMM                  = "vmm"_type;
inline constexpr auto TYPE_MODULE               = "module"_type;
inline constexpr auto TYPE_INTERRUPT            = "interrupt"_type;
inline constexpr auto TYPE_THREAD               = "thread"_type;
inline constexpr auto TYPE_PROCESS              = "process"_type;
inline constexpr auto TYPE_VOLUME_MOUNT         = "volume_mount"_type;
inline constexpr auto TYPE_FILE_SYSTEM          = "file_system"_type;
inline constexpr auto TYPE_SUBSYSTEM            = "subsystem"_type;
inline constexpr auto TYPE_MEMORY_SECTION       = "memory_section"_type;
inline constexpr auto TYPE_MAPPED_REGION        = "mapped_region"_type;
inline constexpr auto TYPE_CONFIGROOT_SECTION   = "configroot"_type;
inline constexpr auto TYPE_GRAPHICS_ADAPTER     = "graphics_adapter"_type;
inline constexpr auto TYPE_VIDEO_PRESENT_TARGET = "video_present_target"_type;
inline constexpr auto TYPE_SURFACE              = "surface"_type;
inline constexpr auto TYPE_TTY_SOURCE           = "tty_source"_type;
inline constexpr auto TYPE_TTY_SINK             = "tty_sink"_type;
inline constexpr auto TYPE_IO                   = "io"_type;
inline constexpr auto TYPE_EVENT                = "event"_type;
inline constexpr auto TYPE_PORT                 = "port"_type;
inline constexpr auto TYPE_PORT_CONNECTION      = "port_connection"_type;
inline constexpr auto TYPE_TIMER                = "timer"_type;
inline constexpr auto TYPE_WINDOW               = "window"_type;
inline constexpr auto TYPE_FONT                 = "font"_type;
inline constexpr auto TYPE_VIDEO_PRESENT_TOKEN  = "video_present_token"_type;
inline constexpr auto TYPE_VIDEO_PRESENT_SOURCE = "video_present_source"_type;

template<ObjectType T>
struct ObjectTypeOf;
template<typename T>
struct ObjectTraitOf;

// Must be invoked inside `namespace kernel`.
#define DEFINE_KOBJECT_TRAITS(OBJECTTYPEID, OBJECT)                \
  template<>                                                       \
  struct ObjectTypeOf<OBJECTTYPEID> {                              \
    using Type                   = OBJECT;                         \
    static constexpr size_t Size = sizeof(OBJECT);                 \
    static void Destroy(void* ptr) noexcept {                      \
      kstd::destroy_at(static_cast<OBJECT*>(ptr));                 \
    }                                                              \
  };                                                               \
  template<>                                                       \
  struct ObjectTraitOf<OBJECT> {                                   \
    using Trait                      = ObjectTypeOf<OBJECTTYPEID>; \
    static constexpr ObjectType Kind = OBJECTTYPEID;               \
  }

}// namespace kernel
