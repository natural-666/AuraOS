# AuraOS 内核

> 事实清单。一条一个事实，不写背景、原因与演进过程。

## 一、目录

顶层文件：

- `Makefile` — 构建入口。
- `build_iso.sh` — ISO 打包脚本。
- `linker.ld` — 链接脚本，两段式布局：`.text.boot` 在 1MB，内核主体 `.text` 在 16MB，`__mb2_stage` 暂存区 32MB。
- `.clangd` — clangd 配置。
- 顶层头文件 7 个：`Aura内核唯一总契约头.h`、`AuraABI.h`、`Aura内核接口.h`、`capability.h`、`multiboot2.h`、`用户态访问.h`、`网络核心.h`。

`Aura内核/`（扁平单层，不建子目录）：

- 八大核心模块（已全部正名）：`Aura调度引擎.c`（调度器/三色圆/同步原语/裸机上下文切换）、`IPC与进程管理.c`（进程/任务生命周期）、`驱动接口与管理.c`（驱动模型）、`中断控制与架构.c`（中断/irq_chip/tasklet）、`网络协议栈模块.c`（ARP/IP/ICMP/UDP/TCP/socket）、`内存管理模块.c`（伙伴系统/page 元数据/slab）、`自检与安全权限.c`（能力/futex/审计）、`文件系统模块.c`（VFS）。
- 启动与入口：`启动引导.S`、`内核入口.c`、`CPU初始化.c`、`中断初始化.c`、`时钟初始化.c`。
- 内存子系统：`内存探测.c`（E820/早期位图）、`内存区域.c`（VMA/mmap/munmap）、`页表管理.c`（4K/2M 映射）、`内核堆.c`（slab）、`地址空间.c`（用户栈/堆窗分配）。
- 文件系统子系统：`磁盘FAT.c`（MBR/GPT、FAT16/32）、`块设备层.c`（块层）。
- 加载与接口：`aura加载器.c`、`内核导出符号.c`、`服务注册表.c`。
- 设置下发已下沉用户态：内核不再有 `系统设置.c`，改由 Aura 运行时读 `<家目录>/settings.json` + 哈希 `wallpaper.cfg`。
- 运行库：`运行库桩.c`。
- 手册：`内核手册.md`。

`驱动文件(x86-64)/`：

- `acpi.c`、`ahci.c`、`e1000e.c`、`fbcon.c`+`fbcon.h`、`gpu.c`、`nvme.c`、`ps2_km.c`、`time_rt.c`+`time_rt.h`、`usb_msc.c`、`usb_xhci.c`、`VGA初始化.c`、`设备枚举.c`。

`scripts/`：

- 构建/检查脚本、VM 脚本、`git-hooks/`、`审查规范.md`。

`字库源/`：

- `Aura字体.hdf`、`Aura表情.hdf`（各带 `.bak`）、`unicode.hdf`。

`limine/`：

- `BOOTX64.EFI`、`limine-uefi-cd.bin`、`limine-bios-cd.bin`、`limine-bios.sys`。

其余目录：`limine_src/` 三方源码树；`AuraOS生成/` 编译产物与串口日志；`.cache/` 本地缓存。

不存在 `安装与测试/` 目录。

## 二、构建

WSL 内执行：

```bash
# 在仓库根目录（含 内核源码/ 用户态源码/ 的那一层）执行：
cd 内核源码
make              # all：abi-check + AuraOS生成/Aura-kernel.bin + ../compile_commands.json
make iso          # 完整 ISO：AuraOS生成/AuraOS.iso
make iso-console  # 控制台 ISO：AuraOS生成/AuraOS-console.iso
make abi-check    # ABI 契约校验
```

- `iso` 执行 `bash build_iso.sh`；`iso-console` 执行 `CONSOLE_ONLY=1 bash build_iso.sh`。
- 产物：`AuraOS生成/AuraOS-kernel.elf` 346,120 B；`AuraOS生成/Aura-kernel.bin` 16,008,650 B。
- ISO 引导读 ELF；`.bin` 只用于反汇编/符号排查。
- 最近一次 clean build：0 error、72 warning。
- CFLAGS 关键项：`-ffreestanding -fno-builtin -fno-stack-protector -mno-red-zone -m64 -mcmodel=kernel -O1 -ffunction-sections -fdata-sections`。
- 头文件搜索：`-I$(SRC_DIR) -I"$(SRC_DIR)/驱动文件(x86-64)" -I$(BUILD_DIR) -I$(APP_DIR)`，依赖用 `-MMD -MP`。
- 链接：`ld -nostdlib -static -T linker.ld -z max-page-size=0x1000 --gc-sections`。
- `-ffunction-sections`/`-fdata-sections` 与 `--gc-sections` 成对启用。
- `make clean` 删 `.o`、`.d`、`.elf`、`.bin`、`.iso`、`fs_manifest.h` 与 `iso/`。

## 三、引导

- EFI-only，无 BIOS 启动路径。
- `build_iso.sh` 把 `limine/BOOTX64.EFI` 复制到 `EFI/BOOT/BOOTX64.EFI`。
- El Torito 启动项只有 `-eltorito-alt-boot -e limine/limine-uefi-cd.bin -no-emul-boot`。
- `limine-uefi-cd.bin` 是 FAT 镜像，内置 `EFI/BOOT/BOOTX64.EFI`。
- `limine.conf` 注入到 `::/EFI/BOOT/limine.conf` 与 `::/limine.conf`；ISO 根为 `boot/limine.conf`。
- 内核路径 `/boot/AuraOS-kernel.elf`。
- `limine-bios-cd.bin`、`limine-bios.sys` 留在 `limine/`，不参与打包。
- QEMU 无法装载该 ELF：limine 报 `PANIC: multiboot2: Could not find viable load address for executable`。

## 四、运行与测试

```bash
# WSL
make iso-console

# Windows
powershell -NoProfile -ExecutionPolicy Bypass -File 内核源码\工具\run_vbox_test.ps1 -Seconds 60
```

- `run_vbox_test.ps1` 默认 `-Seconds 90`。
- VM 参数：`--firmware efi --cpus 1 --memory 512 --graphicscontroller vboxvga`，AHCI(SATA)，`--uart1 0x3F8 4 --uartmode1 file <log>`。
- 串口日志：`build\agent_serial.log`（脚本）；`build\hun_serial3.log`（手工回路）。
- 截图：`scripts/shot_vm.sh` 经 QEMU monitor 输出 `/tmp/vm_shot.ppm`；该路径不能启动本内核。
- `VBoxManage` 需要完整文件访问权限，否则 COM 报 `E_ACCESSDENIED`。
- PowerShell 5.1 按 ANSI 读无 BOM 的 `.ps1`，脚本必须纯 ASCII。

## 五、地址空间与页表

- 启动页表：`PML4[0]` 下 4×PDPT/PD 以 2MB 大页覆盖物理 0–4GB，恒等映射。
- `PML4[511]` 高半区：物理 0–2GB 映射到 `0xffffffff80000000`。
- 应用区间 `[PROG_APP_LO=0x01800000, PROG_APP_HI=0x05000000)`，即 24MB–80MB。
- 每个应用实例建私有 PML4：`pt_create_app_space(keep, attr, keep_cnt, drop_lo, drop_hi)`。
- `PML4[511]` 共享内核高半区；`PML4[0]` 私有；`PDPT[0]`/`PDT[0]` 私有；`PDPT[1..511]` 共享。
- `keep[]` 登记镜像段、解释器窗、栈窗、堆窗；`attr[]` bit0=对 ring3 开放，bit1=用户动态区。
- 应用段从 2MB 大页拆成 4KB 页：`pt_map_4k_into` 检测 `PTE_HUGE` 后逐项拆分。
- `PTE_SHARED = 1ULL << 9`：共享内核页表页。
- `PTE_APP_FRAME = 1ULL << 10`：应用私有页帧。
- `pt_free_app_space` 只回收带 `PTE_APP_FRAME` 的叶页；恒等映射旧页、共享页、页表页不回收。
- 应用默认 ring0：`g_ring3_enabled = 0`。
- `ring3_set_enabled(1)` 且路径匹配 `g_ring3_path_filter` 时，`arch_enter_user` 经 `iretq` 进 CPL3。
- ring3 入口前 `tss_set_rsp0(ring3_kstack_top())`；`g_ring3_kstack` 为单个 16KB 缓冲，非每任务。
- 任务切换：`to->mm_root != 0` 时 `pt_switch(mm_root)`；`mm_root` 存在每层应用上下文。
- 应用镜像、栈窗、堆窗仍为恒等映射（VA=PA）。
- `mmap` 窗口 `[MMAP_AREA_LO=0x10000000, MMAP_AREA_HI=0x40000000)`，即 256MB–1GB。
- 每个 CR3 32 个 VMA 槽（`VMA_PER_TASK=32`）。
- `vma_mmap` 立即分配物理页并映射；`MAP_FIXED` 先预分配页帧、预建页表，再拆旧映射。
- `munmap` 从 PTE 取物理地址，按 `PTE_APP_FRAME` 归还 buddy。

## 六、调度

- `SCHED_POLICY_FAIR=0`、`SCHED_POLICY_SOFT=1`、`SCHED_POLICY_HARD=2`。
- 三色：`TRICOLOR_RED=HARD`、`TRICOLOR_GREEN=SOFT`、`TRICOLOR_BLUE=FAIR`；`TRICOLOR_SLOTS=1024`。
- `sched_add_task(tid, pri, entry, arg)` 无条件置 `policy = SCHED_POLICY_FAIR`。
- `pri` 只影响时间片 `base_slice` 与相位步长 `ring_step`，不影响 `policy`。
- 改策略只有两个入口：`sched_rt_admit`、`sched_set_policy`。
- `sched_rt_admit` 仅对 HARD 做利用率准入：单核 `Σ wcet/period ≤ 0.9`（`HRT_UTIL_LIMIT_Q15=29491`）。
- HARD 绑定记账核 `acct_cpu`；`cpu_affinity` 与入队核都取该核。
- 降级：HARD 声明失实 → SOFT；SOFT 超时 → FAIR；连续违约 `RT_MISS_LIMIT=5` → FAIR。
- 应用档位由加载器定：`APP_PRI_DESKTOP=0`、`APP_PRI_APP=1`；越界收敛为 `APP_PRI_APP`。
- 应用以 `APP_PRI_APP` 拉起，只落蓝手（FAIR）。

## 七、ABI

- `g_kernel_exports[]` 268 条，名字去重后仍 268。
- 符号名即 ABI：加载器按 `strcmp` 查表并重定位。
- 未注册名称返回 `-38`（ENOSYS）。
- `syscall` 入口：`rax` 放调用号，参数 `rdi/rsi/rdx/r10/r8/r9`，返回负值 `-errno`。
- `int 0x80` 保留历史参数约定。
- 服务注册：`0x5008` SVC_REGISTER、`0x5009` SVC_UNREGISTER；未注册者调用薄壳返回 `-38`。

## 八、文件系统

- VFS 为内存态：superblock/inode/dentry/file 均在内存。
- 重启不保存，无持久化写回。
- `disk_init` 失败时系统继续以纯内存 VFS 运行。
- 磁盘后端：ATA PIO、AHCI、NVMe、USB MSC，统一经 `块设备层.c` 块层。
- FAT16/32 挂载与 MBR/GPT 分区表解析在 `磁盘FAT.c`。

## 九、用户态隔离既有约定

- `用户态访问.h` 提供 `access_ok`、`access_ok_any`、`access_ok_stack`。
- `copy_from_user`/`copy_to_user`/`clear_user` 返回未拷贝字节数，0=成功。
- `get_user_*`/`put_user_*` 用于标量出入参；`strnlen_user`/`strncpy_from_user` 带长度上限。
- 编译期同源断言：`UACCESS_APP_LO == PROG_APP_LO`、`UACCESS_APP_HI == PROG_APP_HI`、`PROG_HEAP_LIMIT <= UACCESS_APP_STACK_HI`。
- 应用私有页表按实例建立；切 CR3 由 `pt_switch` 完成。
- ring3 默认关闭；开启粒度是按路径过滤的单个应用。
- `syscall` 指令入口不换栈；进 CPL3 使用 `iretq` 帧。

## 十、审查条目状态

| # | 条目 | 状态 | 当前证据 |
|---|------|------|----------|
| 1 | `磁盘FAT.c` 簇大小写栈数组溢出 | 未修 | `cluster_write`: `uint8_t sec[512*8]`；`cap = g_fat.sectors_per_cluster * 512`；`memset` 按 `min(cap,4096)` 截断，`memcpy(sec,data,len)` 用未截断的 `cap`；挂载只拒绝 `sectors_per_cluster == 0` |
| 2 | AHCI / NVMe / USB 向 DMA 传虚拟地址 | 已修 | AHCI `AURA_DMA(cl/fis/ct/buf)`；NVMe `AURA_DMA(asq/acq/dma)`；xHCI `AURA_DMA(p/buf/last)`；`AURA_DMA(p) = aura_virt_to_phys(p)` |
| 3 | `mmap` 文件映射假实现 | 已改为显式拒绝 | `vma_mmap` 对 `fd >= 0` 直接返回 `-EINVAL`；文件映射仍未实现，但不再记 `fd/off` 后映射新页 |
| 4 | `mmap` 路径无 NX 位 | 未修 | 页表叶项只组合 `PTE_PRESENT`/`PTE_WRITABLE`/`PTE_USER`/`PTE_APP_FRAME`，无 `PTE_NX`（bit63） |
| 5 | `VGA初始化.c` 本地 `AURA_HIGHHALF_OFFSET_LOCAL` | 未修 | `#define AURA_HIGHHALF_OFFSET_LOCAL 0xffffffff80000000ULL`；`pt_page_ptr`、`pt_map_4k_into`、`pt_create_app_space` 使用该本地宏，与单一入口 `AURA_HIGHHALF_OFFSET` 约定冲突 |
