# Windows ARM64 graphics runtime

The VMM loads `libgh-venus.dll` and `gh-turnip.dll` from its executable
directory. Build them below and deploy them beside `qemu-system-aarch64.exe`.
Install the ARM64 MSVC runtime on the target or provide its DLLs beside
the executable.

## Build Turnip

The WoA `build.cmd qcom-gpu` target prepares Mesa 26.3.2 with its Windows
Turnip sources and ARM64 Meson cross file in `out/mesa`. In WSL, run these
commands from `qemu-gunyah/Windows`. The copy keeps the Gunyah host-memory
patch in a separate Mesa build.

```sh
woa=/mnt/c/DESIGN/WoA
work="$PWD/build/graphics"
patches="$PWD/graphics/patches"
mkdir -p "$work"
cp -a "$woa/out/mesa/source-26.3.2" "$work/mesa"
git -C "$work/mesa" apply --ignore-whitespace "$patches/turnip-host-memory.patch"
meson setup "$work/turnip" "$work/mesa" --cross-file "$woa/out/mesa/cross.ini" \
    --buildtype=release --wrap-mode=nofallback --force-fallback-for=zlib,DirectX-Headers \
    -Dplatforms=windows -Dvulkan-drivers=freedreno -Dfreedreno-kmds=windows \
    '-Dgallium-drivers=[]' -Dllvm=disabled -Dglx=disabled -Degl=disabled \
    -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
    -Dshader-cache=disabled -Dexpat=disabled -Dzlib=enabled -Dzstd=disabled \
    -Dbuild-tests=false -Dspirv-tools=disabled '-Dtools=[]' -Ddefault_library=static
ninja -C "$work/turnip" src/freedreno/vulkan/vulkan_freedreno.dll
cp "$work/turnip/src/freedreno/vulkan/vulkan_freedreno.dll" build/gh-turnip.dll
```

## Build Venus

Use LLVM MinGW with the ARM64 Windows compiler on `PATH` and PyYAML
installed for Meson's build-machine Python. Use the variables from the
Turnip steps above.

```sh
git clone https://github.com/cmspam/winq-emu-virglrenderer.git "$work/virglrenderer"
git -C "$work/virglrenderer" checkout e80354b8f5a0dedc62374b905a181874682659cc
git -C "$work/virglrenderer" apply "$patches/virglrenderer-windows.patch"
git -C "$work/virglrenderer" apply "$patches/virglrenderer-guest-wsi.patch"
cp "$patches/gh_blob.c" "$work/virglrenderer/src/venus/"
cat >"$work/llvm-mingw-arm64.ini" <<'EOF'
[binaries]
c = 'aarch64-w64-mingw32-clang'
ar = 'aarch64-w64-mingw32-ar'
strip = 'aarch64-w64-mingw32-strip'
windres = 'aarch64-w64-mingw32-windres'

[host_machine]
system = 'windows'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
EOF
meson setup "$work/venus" "$work/virglrenderer" --cross-file "$work/llvm-mingw-arm64.ini" \
    '-Dplatforms=[]' -Dvenus=true '-Ddrm-renderers=[]' -Dtests=false \
    "-Dc_args=-I'$work/mesa/include' -I'$work/mesa/include/vulkan'"
ninja -C "$work/venus" src/libgh-venus.dll
cp "$work/venus/src/libgh-venus.dll" build/libgh-venus.dll
```

## Runtime

Boot Ubuntu with its distribution kernel and Mesa packages. The Windows VMM
implements the VirGL commands used by GNOME. The bundled Windows Venus
renderer implements binary sync-file semaphore import with queue submissions
and uses Wayland shared-memory presentation for windowed Vulkan. Rendering
still runs on Adreno through Turnip.

If Windows cannot allocate guest memory, restart Windows before retrying.
The normal guest uses 4 GiB RAM, a 256 MiB DMA pool and, with Venus enabled,
a separate 256 MiB GPU aperture.

The Windows frontend advertises a 1920x1080 EDID whose preferred refresh
matches the active host monitor, with a 60 Hz fallback. Shared scanout memory
can change in place while the guest keeps the same framebuffer, so it must
be sampled at each host refresh even without RESOURCE_FLUSH commands.
DXGI's frame-latency event paces presentation, with at most one queued frame;
the window sleeps between frames and stops presenting while minimized.
The Vulkan presenter creates the composition swapchain through the Turnip
instance already loaded by the Windows display driver. The bundled Turnip
instance imports the guest aperture and writes into shared swapchain images
on the GPU. Fences order DXGI acquisition, the GPU copy, and presentation.
If the Vulkan composition swapchain cannot be created, the D3D11 copy path
continues sampling the same hardware-rendered Venus framebuffer.

For diagnostics, set `GH_DISPLAY_STATS=1` before starting the VMM. Each log
line reports the elapsed milliseconds, explicit scanout updates, successful
presents, backpressure retries and mouse moves. A static mouse should not
prevent presents; application FPS and host presentation FPS are independent.
