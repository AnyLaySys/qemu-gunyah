# QEMU Gunyah
[Gunyah](https://docs.qualcomm.com/doc/80-70029-3SC/topic/virtualization.html)是高通主导并开源的Type-1型虚拟化技术  
**QEMU Gunyah**是对应虚拟化管理器,具有如下特点
### ✅完整设备支持
| 核心设备 | 实现设备 | 技术职责 |
| :--- | :--- | :--- |
| **存储** | `virtio-blk-pci` | 负责存储控制<br>异步I/O机制`AIO IO_Uring`<br>独立I/O线程`Object IOThread` |
| **显示** | `virtio-gpu-gl-pci` | 负责图形画面输出与OpenGL/VirGL图形渲染 |
| **输入** | `virtio-tablet-pci`<br>`virtio-keyboard-pci` | 负责基础交互,仿真绝对坐标平板与PCI键盘,传递键鼠指令 |
| **音频** | `virtio-snd-pci` | 负责音频流输入输出,将音频信号桥接至宿主机音频驱动 |
| **网络** | `virtio-net-pci` | 负责网络连接,将虚拟网卡桥接至宿主机以实现原生网络吞吐 |
### 🚀高效后端对接
| 核心设备 | 对接实现 | 技术职责 |
| :--- | :--- | :--- |
| **显示** | `AGL` | 通过Android原生窗口与EGL/OpenGL呈现VirGL画面 |
| **音频** | `AAudio` | 对接Android Audio,将音频流直通硬件混音器 |
| **网络** | `TAP` | 采用Linux标准`tap0`虚拟网卡接口,在宿主机创建网络隧道以实现原生网络吞吐 |
### 👍体积小巧轻量
工欲善其事,必先利其器.作为Gunyah专用虚拟化管理器,'取其精华,去其糟粕','麻雀虽小,五脏俱全'
# 使用
解压产物到任何目录(如/data/local/tmp/als/qemu-gunyah),任意终端(如`adb shell`),依次执行
```bash
su
```
```bash
ip link show tap0 >/dev/null 2>&1 || ip tuntap add dev tap0 mode tap; ip addr flush dev tap0; ip addr add 100.99.99.1/24 dev tap0; ip link set tap0 up; sysctl -w net.ipv4.ip_forward=1; while ip rule del from 100.99.99.0/24 lookup wlan0 2>/dev/null; do :; done; while ip rule del to 100.99.99.0/24 lookup main 2>/dev/null; do :; done; ip rule add pref 100 from 100.99.99.0/24 lookup wlan0; ip rule add pref 101 to 100.99.99.0/24 lookup main; while iptables -D INPUT -i tap0 -j ACCEPT 2>/dev/null; do :; done; while iptables -D FORWARD -i tap0 -o wlan0 -j ACCEPT 2>/dev/null; do :; done; while iptables -D FORWARD -i wlan0 -o tap0 -m state --state ESTABLISHED,RELATED -j ACCEPT 2>/dev/null; do :; done; iptables -I INPUT 1 -i tap0 -j ACCEPT; iptables -I FORWARD 1 -i tap0 -o wlan0 -j ACCEPT; iptables -I FORWARD 1 -i wlan0 -o tap0 -m state --state ESTABLISHED,RELATED -j ACCEPT; while iptables -t nat -D POSTROUTING -s 100.99.99.0/24 -o wlan0 -j MASQUERADE 2>/dev/null; do :; done; iptables -t nat -I POSTROUTING 1 -s 100.99.99.0/24 -o wlan0 -j MASQUERADE
```
```bash
printf "\033[2J\033[3J\033[H"; cd /data/local/tmp/als/qemu-gunyah && export LD_LIBRARY_PATH=/data/local/tmp/als/qemu-gunyah/lib:/system/lib64:/vendor/lib64 && ./qemu-system-aarch64 -L ./fw -bios edk2-aarch64-gunyah.fd -M virt,confidential-guest-support=prot0 -accel gunyah -cpu host -smp $(nproc) -m 4352M -object arm-confidential-guest,id=prot0,swiotlb-size=256M -object iothread,id=io0 -drive file=/data/local/tmp/als/qemu-gunyah/ubuntu-26.10-s2-gnome-arm64.img,format=raw,if=none,id=dr0,media=disk,cache=unsafe,aio=io_uring,discard=unmap -device virtio-blk-pci,drive=dr0,num-queues=$(nproc),iothread=io0,disable-legacy=on,disable-modern=off,bootindex=1 -netdev tap,id=usernet,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=usernet -device virtio-tablet-pci -device virtio-keyboard-pci -device virtio-gpu-gl-pci,xres=2376,yres=1080 -audiodev aaudio,id=aa -device virtio-snd-pci,audiodev=aa -display agl -serial mon:stdio
```
命令内容需据实修改,使用[App](https://github.com/AnyLaySys/als)获得画面.
# 沿革
丙午三月十六日,时**wasdwasd0105**先生隐于市,穷数月之功推演.大功告成之际,其慨然发一语:`我这算是前无古人了`.  
此语既出,石破天惊.时余闻之,自负深入此道已久,遂以古人自居,连番逼问,语带机锋.先自暗忖不过是chroot/proot凡相,后听闻非也,又窃以为不过crosvm而已.惊闻其为`qemu直接调用gunyah`,如遭雷轰,方知井外有天,遂紧密配合先生开展协同测试.先生倾囊相授,余受益匪浅,心自感激.  
然造化弄人,因工作缠身,精力渐分,此惊世之作暂缓更新.余一则志趣所向,二则使命所驱,每念及此,不忍明珠蒙尘.想此'前无古人'之薪火,岂可无'薪火相传'之拓土者?故本项目应运而生.  
成立以来,屡遭波折.幸天眷顾,团队同好不遗余力,建言献策,助余绘制蓝图与统筹推进,乃有下文.先刮臃去肿,又提优增效...先生依旧拨冗看望,在瓶颈之时指点迷津,助项目稳中求进.  
云山苍苍,江水泱泱,先生之风,山高水长.  
回首过往,展望未来.当前虽有初步成效,然任重道远,不容懈怠.未来团队将保持'一张蓝图绘到底,一以贯之抓落实'的战略定力,坚信'锲而不舍,金石可镂',持续努力,久久为功,让qemu-gunyah于方寸屏幕纵横捭阖的光辉理想照进现实!
### 鸣谢
[wasdwasd0105](https://github.com/wasdwasd0105):草创之际,全赖君光.若无先生,必无此章  
**以下排名不分先后,按首字母顺序排列**  
[Alhkxsj](https://github.com/Alhkxsj):建言献策,协同测试  
[Goldzxcbug](https://github.com/Goldzxcbug):匡扶危局,协同测试  
[loeveo](https://github.com/loeveo):匡扶危局,协同测试  
[longhanlop](https://github.com/longhanlop):协同测试  
[qeqenn](https://github.com/qeqenn):QALS前端,贡献代码,建言献策,协同测试  
[woaphone](https://github.com/woaphone):匡扶危局,建言献策,协同测试  
[XiaoChen515144](https://github.com/XiaoChen515144):协同测试

# Windows

Gunyah on Windows 11 ARM64, kept apart from the Android build in
[`Android/`](Android/).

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

Run the WSL commands from `Windows/` unless a command specifies another
directory. Build the VMM with `clang` and the MSVC ARM64 linker. Set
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
the Windows VM directory. See [graphics runtime setup](Windows/graphics/README.md) for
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
