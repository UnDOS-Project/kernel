# Power: device power states, system suspend/shutdown and the POWER syscalls.
add_library(kernel_power OBJECT
        src/power_tree.cpp
        src/power_tree.hpp
        src/power_manager.cpp
        src/power_notify.cpp
        src/power_notify.hpp
        src/syscalls/POWER.cpp
)
undos_kernel_component(kernel_power Power)
target_link_libraries(kernel_power PRIVATE PnP_Interface)
