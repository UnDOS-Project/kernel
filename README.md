# UnDOS kernel

The kernel provides the executive, process, memory, I/O, and graphics services.
Its CMake project also builds the native ELF loader and the network subsystem.
It produces their images, artifact manifests, and `kernel-headers.zip`.

For standalone development, use the [CLion Docker presets](Docs/CLion.md).
CMake downloads a pinned ABI when the sibling checkout is absent.
For an offline source build with a sibling `undos-abi/` checkout, run from
the parent directory:

```sh
docker run --rm --pull always --network=none \
  --mount "type=bind,src=$(pwd -P),dst=/src" \
  -w /src ghcr.io/undos-project/toolchain:latest sh -c '
    cmake -S kernel -B build/ci/kernel \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=/src/kernel/cmake/i686-toolchain.cmake &&
    cmake --build build/ci/kernel --parallel 4
  '
```

GitHub Actions checks out the public ABI without a separate dependency token.
If the toolchain package is private, grant the kernel repository Actions read
access in its package settings. Pull requests from forks cannot use a private
toolchain package; make the package public to build those pull requests. Local
builds also need registry read access.

Tag builds publish `kernel.elf`, `ELoader.elf`, `network.elf`, and
`kernel-headers.zip` to a GitHub release.
The ZIP contains `API/`, `KStd/`, and `cmake/`. Extract it into a sibling
`kernel/` directory to build drivers, the HAL, or subsystems without the kernel
source. These builds also require a compatible sibling `undos-abi/` checkout
and the i686 cross-toolchain. Use headers from the same kernel build as the
target image; compatibility between revisions is not yet verified.
