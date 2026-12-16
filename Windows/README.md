# Windows

Gunyah on Windows 11 ARM64, kept apart from the Android build in
[`../Android`](../Android).

The Android QEMU accelerator uses `/dev/gunyah`. The Windows VMM uses the
WoA Gunyah driver through `\\.\Gh`. The driver and its shared header
live in `C:\DESIGN\WoA\src\qcom-gh`.

```
Windows/
├── vmm/                  qemu-system-aarch64.exe, a user-mode VMM
├── guest/                a bare-metal AArch64 guest for verification
├── tools/                DTB writer
└── build.sh              cross-build the VMM
```

## Why the code is split this way

Gunyah itself is reached by hypercalls, and those work from any EL1 context,
including a Windows kernel driver. Everything above the hypercall, however,
is policy: who may create a VM, what memory it gets, how its vCPUs are
scheduled. On Android that policy lives in a Linux driver; here it lives in
`qcom_gh.sys` for the parts that need kernel privilege (physical memory,
interrupt-free message queue access) and in `qemu-system-aarch64.exe` for the protocol.

The rule of thumb in this tree is that **only things that need kernel
privilege go into the driver**. Allocating a VMID, sharing a parcel,
configuring and starting the VM are plain RPC calls, so the VMM makes them.
That keeps a protocol mistake in user mode, where it produces an error
message instead of a bugcheck.

## Building

Build the driver with the Windows SDK and WDK in Windows CMD.

```cmd
cd /d C:\DESIGN\WoA
build.cmd qcom-gh
```

Build the VMM in WSL with `clang` and the MSVC ARM64 linker. Set
`GH_DRIVER_SRC` to override the directory containing the shared ABI header.

```bash
./build.sh
```

Override the toolchain locations with `GH_SDK_INC`, `GH_SDK_LIB`,
`GH_MSVC_ROOT` or `CLANG` if the layout differs.

The executable is `build/qemu-system-aarch64.exe`. Run the DTB self-test
with `python3 tools/mkdtb.py --selftest`.

## Installing on the test machine

The ARM64 package contains `qcom_gh.inf`, `qcom_gh.sys` and
`qcom_gh.cat` in `C:\DESIGN\WoA\out\drv\qcom-gh`.
The target needs test signing enabled and must trust the WoA signing certificate.

Copy the signed package to the target. In Administrator CMD, create the root
device on first install with `devgen.exe /add /bus ROOT /hardwareid ROOT\QCOM_GUNYAH`
using DevGen from the WDK. Run `pnputil.exe /add-driver qcom_gh.inf /install`
from the package directory. The device appears under **System devices** as
**Qualcomm Gunyah Virtualization Driver**.

Copy the VMM executable, the required firmware and the matching device tree to
the Windows VM directory. See [graphics runtime setup](graphics/README.md) for
the DLLs used by `virtio-gpu-gl-device`.

## Running the VMM

```cmd
cd /d C:\Users\ALS\gh
qemu-system-aarch64.exe -accel gunyah -machine virt -bios edk2-aarch64-gunyah.fd -display none -serial stdio
```

Run the VMM from an Administrator CMD.
At the EDK2 prompt, press a key to open the Boot Manager, then select
**EFI Internal Shell** with the arrow keys and Enter. Ctrl+C stops the VM.

The default UEFI device tree is `guest-uefi.dtb`. Disk boot reserves a
256 MiB restricted-DMA pool above guest RAM.

Generate the device trees in WSL as needed.

```bash
python3 tools/mkdtb.py build/guest-uefi.dtb --mem-base 0x880000000 --mem-size 0x8000000 --dma-size 0x10000000
python3 tools/mkdtb.py build/guest-linux.dtb --mem-base 0x880000000 --mem-size 0x100000000 --dma-size 0x10000000 --vcpus 4 --disk
```

Use `-kernel guest.bin`
for the bare-metal verification payload, or `-machine virt,pvmfw=FILE -dtb FILE`
for Android pVM firmware.

## Ubuntu over the serial console

Run from an Administrator CMD on the test device.

```cmd
cd /d C:\Users\ALS\gh
qemu-system-aarch64.exe -accel gunyah -machine virt -m 4G -bios edk2-aarch64-gunyah.fd -drive file=disks\pax\ubuntu-26.10-s2-xfce-arm64.img,format=raw,if=none,id=dr0 -device virtio-blk-device,drive=dr0 -nographic
```

Ubuntu disk boot defaults to 4 GiB of private RAM. The driver allocates
physical runs before VM startup and retries with smaller runs when memory
is fragmented. The serial console provides a login on `ttyAMA0`. The guest writes to the raw image.

### Ubuntu in a Windows window

Run this line in an Administrator CMD.

```cmd
cd /d C:\Users\ALS\gh && qemu-system-aarch64.exe -accel gunyah -machine virt -m 4G -bios edk2-aarch64-gunyah.fd -drive file=disks\pax\ubuntu-26.10-s2-xfce-arm64.img,format=raw,if=none,id=dr0 -device virtio-blk-device,drive=dr0 -display win32 -device virtio-gpu-gl-device -serial none -netdev tap,id=net0 -device virtio-net-device,netdev=net0 -audiodev winmm,id=audio0 -device virtio-sound-device,audiodev=audio0
```

The window opens maximized with a 1920×1080 preferred guest mode at the host
monitor's refresh rate (120 Hz on the test device), a virtio keyboard and a
virtio tablet. EDID also offers a 60 Hz fallback. With `virtio-gpu-gl-device`,
Ubuntu uses its standard Mesa VirGL and Venus drivers. VirGL renders OpenGL
through D3D11 and Venus renders Vulkan through Turnip on the Adreno 830.
The 256 MiB host-visible GPU aperture backs Venus resources. The shared
scanout is sampled continuously at the DXGI swapchain's
refresh cadence, so GPU animation does not depend on mouse movement or
explicit damage notifications. The window waits for new frames and DXGI
readiness; minimizing it pauses presentation. Close the window to stop the VM.

The VMM automatically selects a single TAP-Windows adapter. If Windows has
multiple TAP adapters, append `,ifname={GUID}` to the `-netdev` value. Use
PowerShell to look up the GUID.

```powershell
Get-NetAdapter -InterfaceDescription '*TAP-Windows*' | Select-Object Name, InterfaceGuid
```

For Internet access, enable Windows Internet Connection Sharing on the
uplink and select the TAP adapter as the private connection. On the test
device, `WLAN` shares its connection with `Gunyah TAP`. Ubuntu uses DHCP
for its address, default route and DNS.

`winmm` uses the Windows default audio endpoints. Audio uses signed 16-bit
PCM in mono or stereo at 44.1 or 48 kHz. Recording uses the default input
when available.
On the Qualcomm SM8750 test device, Windows audio occasionally stops
completing buffers in both native Windows tests and the guest.

The disk boot uses `guest-linux.dtb` and `firmware/edk2-aarch64-gunyah.fd`.
Rebuild from the EDK2 source tree with the Gunyah IOMMU, virtio-mmio
queue sizing and optional RTC changes applied.

```bash
cd ~/edk2-aarch64-gunyah
make -C BaseTools
. edksetup.sh BaseTools
GCC5_AARCH64_PREFIX=aarch64-linux-gnu- build -a AARCH64 -t GCC5 -b RELEASE -p ArmVirtPkg/ArmVirtGunyah.dsc
cp Build/ArmVirtGunyah-AArch64/RELEASE_GCC5/FV/edk2-aarch64-gunyah.fd ~/qemu-gunyah/Windows/firmware/
```

## WSL 2

Build and install the WSL 2 Gunyah backend documented in `WoA/src/qcom-gh/app/wsl/README.md` to start the
Ubuntu distribution through the Microsoft WSL client.

## The guest payload

`guest/guest.S` is a freestanding AArch64 image. It prints five lines to the
PL011 at `0x09000000` and then performs PSCI `SYSTEM_OFF`. It also publishes
its observations into the shared page at `0x880000000` (exception level,
`MPIDR_EL1`, `CNTFRQ_EL0`, `CNTVCT_EL0`, bytes written to the UART, and a
magic value). Reading that page back from Windows is the proof that the
parcel is genuinely shared rather than merely "the guest printed something".

The image is linked at `0x880001000`, leaving the first page of guest physical
memory for the shared structure.

```bash
clang --target=aarch64-none-elf -ffreestanding -nostdlib -fuse-ld=lld \
  -Wl,-Ttext=0x880001000 -Wl,-e,_start guest/guest.S -o build/guest.elf
llvm-objcopy -O binary build/guest.elf build/guest.bin
python3 tools/mkdtb.py build/guest.dtb --mem-base 0x880000000 --mem-size 0x2000000
python3 tools/mkdtb.py build/guest-protected.dtb --mem-base 0x880000000 --mem-size 0x2000000 \
  --protected --fw-base 0x882000000 --fw-size 0x100000
```

## Notes on the ABI

Two details were easy to get wrong and are worth recording:

* **The RM RPC API byte is `0x21`**, not `0x11`: version 1 in the low nibble
  and two header words in the high nibble, matching
  `RM_RPC_API_VERSION | RM_RPC_HEADER_WORDS` in the Linux driver.
* **Requests whose payload is a single VMID are four bytes**, `{ u16 vmid;
  u16 padding }`. A two-byte payload is rejected with `RM_ERROR_INVALID`.
  This was the first real failure observed and is easy to misread as a
  permission problem.

## Current limits

- The Windows VMM runs one VM and one vCPU at a time.
- Disk boot supports one raw disk, one TAP interface, one sound card and a PL011 serial console.
