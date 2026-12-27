# IO: I/O objects and streams, VFS, DMA and the IO syscalls.
add_library(kernel_io OBJECT
        src/io.cpp
        src/io_async.cpp
        src/device_producers.cpp
        src/device_topology.cpp
        src/io_object.cpp
        src/vfs_mount.cpp
        src/vfs_file.cpp
        src/vfs_operations.cpp
        src/vfs_sync.cpp
        src/vfs_file_ops.cpp
        src/dma_manager.cpp
        src/syscalls/IO.cpp
)
undos_kernel_component(kernel_io IO)
