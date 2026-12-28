# p0mgr —— P0 Windows 管理器（TK-S4-A）

宿主侧原生 Windows 应用：列出 guest 可启动应用（图标 / 名称 / 状态），双击即在对应虚拟屏的池窗上打开；
关窗即结束应用；`--launch <pkg>` 供桌面快捷方式直达。**C++ Win32 + MSVC + Dear ImGui（源码静态编入）+ Direct3D 11，无第三方运行时 DLL、无 .NET/MFC/ATL**，
同一份源码出 `arm64`（WoA 交付）与 `x64`（当前 x86_64 开发机联调）双 exe。

规约出处：`docs\当前\S4子工单\TK-S4-A-p0mgr-Windows管理器.md`（接口 1/2/3/4 为冻结协议，本文只做引用）。

## 目录

```
p0mgr/
├─ build.ps1              一键双目标构建（x64 + arm64），纯 cl/rc/link，静态 CRT
├─ src/                   管理器源码（Win32 + Dear ImGui + D3D11 / 清单 Per-Monitor-V2）
├─ third_party/imgui/     Dear ImGui v1.91.8 源码（MIT，静态编入）
│  ├─ common.*            字符串/路径/日志/base64/进程探测（含 m1-console 占用检测）
│  ├─ json.*              冻结协议子集的极简 JSON 收发
│  ├─ ipc.*               4 字节 LE 长度帧 + TCP / 命名管道（客户端 + 阻塞服务端）
│  ├─ agent.*             接口 1：Agent 目录（TCP 10.0.2.2:17003）
│  ├─ ctl.*               接口 2：p0ctl 管道（ENUM/SET_APP/CLEAR_APP/SHOW/HIDE/CAPTURE/LOADING_APP + CLOSE_REQ 事件）
│  ├─ serial.*            接口 3：串口 console（规范实现 = output\p0\m1-console.py 的行为移植）
│  ├─ engine.*            生命周期状态机（未运行 / Live / Snapshot）+ 2s 对账 + 单飞命令队列 + 编排
│  ├─ catalog.*           目录缓存 data\catalog.json + data\icons\（PNG 原图 + PNG-in-ICO）
│  ├─ shortcut.*          接口 4 的落地：IShellLinkW 写 .lnk（桌面 / 开始菜单\P0\）
│  ├─ ui.*                ImGui 主窗：标签页「应用 / 选项」（实例状态卡+应用列表/状态胶囊；虚拟机配置/遮罩/快捷方式/目录/数据），系统明暗主题
│  ├─ main.cpp            入口：无参 = GUI；`--launch <pkg>` / `--install-apk <path>` = 单实例转发后退出
│  ├─ p0mgr.rc / p0mgr.manifest
├─ mock/                  p0mock.exe：离线 mock 假服务端（验收用，不参与真机链路）
│  └─ icons_gen.h         由 tools/gen_mock_icons.py 生成的 5 个假应用图标（64×64 PNG，base64 内联）
├─ tools/gen_mock_icons.py  图标生成脚本（纯 stdlib，可重跑）
├─ tests/
│  ├─ run_acceptance.py   mock 验收驱动（85 条断言，全部为 PASS/FAIL）
│  └─ mock-launch.ps1     冷启脚本替身（记录"确实被 spawn 过"）
└─ bin/{x64,arm64}/       产物；运行时 `data/ logs/ snaps/` 落在 exe 同级
```

## 构建

```powershell
cd output\p0\p0mgr
powershell -ExecutionPolicy Bypass -File build.ps1            # x64 + arm64
powershell -ExecutionPolicy Bypass -File build.ps1 -Target arm64
```

- 工具链：VS 2019+ 的 MSVC（需含 `lib\arm64`，本机实测 14.51.36231 / VS18 Community）+ Windows SDK 10.0.26100。
  `build.ps1` 用 vswhere 定位、**直接拼 INCLUDE/LIB/PATH**（不调用 vcvarsall/reg）；`rc/link` 用宿主 x64 版
  （SDK 的 arm64 `rc.exe` 是 ARM 二进制，x64 上跑不了）。
- 链接 `/MT`（静态 CRT）→ 无 VCRUNTIME/MSVCP 依赖；产物依赖仅 kernel32/user32/gdi32/comctl32/shell32/ole32/
  oleaut32/advapi32/ws2_32/uuid（`dumpbin /dependents` 实测，验收脚本内含断言）。
- 资源：清单声明 **Common Controls v6 + Per-Monitor-V2 + longPathAware**（`rc` 编入，不用 mt.exe）。

## 运行

**便携发行包初始化门禁**：解压根目录存在 `wsarebuild.json` 时，`p0mgr.exe` 启动前校验初始化状态：必须有可解析且 `result=="ok"` 的 `data\setup-state.json` 且 `run\ud-userdata.qcow2` 存在（旧版安装器无 `setup-state.json` 时，需 `data\settings.json` 与 `run\ud-userdata.qcow2` 同时存在才放行）。未初始化直接运行管理器会弹窗提示“请先运行 WSArebuildSetup.exe / install.cmd”并以退出码 9 拒绝启动（`P0MGR_TEST=1` 时不弹窗；`--help`/`--mk-link` 不受限；开发树无 `wsarebuild.json` 不受影响）。`WSArebuildSetup.exe` 在全流程最后一步原子写入 `data\setup-state.json`（含版本、架构、GPU、WGL 渲染器、默认 Vulkan），卸载时删除该标记；setup 任一关键步骤失败会回滚本轮产物且不生成该标记与 `settings.json`。

| 用法 | 说明 |
| --- | --- |
| `p0mgr.exe` | GUI。**本体冷启不拉实例**：QEMU 已在跑 → attach；未跑 → 闲置（缓存目录照常显示，等快捷方式/GUI 打开应用或点“启动实例”才拉起）。关闭主窗口/Alt+F4 **隐藏到系统托盘**（进程、引擎 worker、单实例管道继续驻留，后台管理/回收/空闲超时继续运行）；托盘左键/双击恢复主窗，右键菜单可“彻底退出”；再次运行 `p0mgr.exe` 会恢复已有主窗而不是静默退出。 |
| `p0mgr.exe --launch <pkg>` | 单实例转发 `\\.\pipe\p0mgr`（载荷 `{"launch":"<pkg>"}`）；无实例时先拉起 GUI，等管道就绪 ≤10s 再转发，自身退 0。 |
| `p0mgr.exe --install-apk <path>` | 单实例转发安装 APK：host 经串口送到 guest `/data/local/tmp/p0install.apk` 后执行 `pm install -r`，日志写 `logs\p0mgr.log`；GUI 同名按钮走同一路径。 |
| `p0mgr.exe --mk-link desktop|startmenu <pkg>` | 调试/测试辅助：直接生成快捷方式（**不属于冻结 CLI 面**，主路径仍是右键菜单/按钮）。 |
| `p0mgr.exe --help` | 用法提示。 |

**串口所有权**：管理器运行期是 7002 的唯一客户端。启动时会检测 `m1-console.py`（按其 `--port` 与我们相同才算占用），
命中则报错退出、不强杀；探针（`echo __P0OK__` + marker）失败同样报错提示。

界面：Dear ImGui 多标签页。主页「应用」：实例状态卡片（启动/停止/重启实例）+ 工具栏（打开/停止/刷新列表/安装 APK）+ 应用列表（图标/名称/包名/状态胶囊；单击选中、双击打开、右键菜单）；「选项」：虚拟机配置、冻结画面固定遮罩（默认勾选）、创建快捷方式、刷新应用目录、数据/日志目录。

「选项 → 虚拟机配置」（持久化到 `data\settings.json`，字段 `memMb`/`cpuCores`/`eCores`/`runMode`/`idleTimeoutSec`/`smartIdleSec`/`dataMaxGb`/`zramAlg`/`zramPct`/`memPolicy`/`workingSetTrim`/`vulkanEnabled`，读-改-写保留其它字段）：
- **运行模式**：`ondemand`（默认，管理器启动**不**自启实例；所有受管屏无 Live/Snapshot 应用持续 `idleTimeoutSec` 后自动优雅关实例）／`always`（管理器启动即拉起实例，无窗口**也不**自动关闭；运行中从按需切到始终运行会立即拉起）。
- **最大内存 (MB)**：原“内存上限”，语义为 guest 最大内存与 balloon 上限（QEMU `-m`），默认 3072 MB、夹到 512–16384 MB。写入进程环境 `P0_QEMU_MEM_MB`（兼容启动脚本）和 `P0_BALLOON_MAX_MB`（显式 balloon 上限语义），`SpawnLauncher()` 冷启时由启动脚本继承（**下次启动实例时生效**）。
- **CPU 核心数（P 核 / E 核双簇）**：`cpuCores`（P 核）默认取本机 P 核总数且不超过 6，夹到 1..本机 P 核总数；`eCores`（E 核）默认取 `min(4, 本机 E 核总数)`，夹到 0..本机 E 核总数（非异构机型为 0）。管理器写入 `P0_QEMU_CPU_P_CORES`、`P0_QEMU_CPU_E_CORES` 和总数 `P0_QEMU_SMP_CORES`，launcher 落 QEMU `-smp cores=P+E`（ARM 对称 P=E 时用 `clusters=2,cores=P`）和 `P0_VCPU_CLUSTER_SPLIT=P:E`；host 侧 WHPX 用 ideal 提示按簇绑到 P/E 物理核（每物理核一个 vCPU，不启用 SMT），guest 侧前台 `top-app/foreground/foreground_window/camera-daemon` 绑定 big 簇、后台 `background/system-background/restricted` 绑定 little 簇。**下次启动实例时生效**。
- **ZRAM 压缩算法与容量**：算法选 `lz4`（默认，压缩/解压更快）／`zstd`（压缩比更高），容量按 guest 最大内存的百分比设置（`zramPct`，1–150%，默认 100%≈8GB 时 8192MB）；持久化到 `zramAlg`/`zramPct` 并注入环境 `P0_ZRAM_ALG`。因 Android init 会忽略内核 cmdline 的 `zram.comp_algorithm`（固定写 lz4），管理器在每次冷启 `boot_completed` 并 attach 完成后通过串口以 root 运行时重配 guest zram：`swapoff` → `reset` → 设置目标算法 → `disksize=内存×zramPct%（最低 128MB，最高 150%）` → `mkswap` → `swapon`。`P0MGR_ZRAM_SIZE_MB` 仍可作为绝对 MB 测试覆盖（同样受 150% 上限约束）。**下次冷启实例时生效**；attach 已有实例不重配。
- **内存管理偏好**（两档，已启用）：`smart`（默认，智能管理：无窗口启动完成后、连续 `P0MGR_SMART_IDLE_SEC` 秒（默认 90）无任何窗口时，以及任何应用结束后（含标题栏关闭与 `reconcile-exit`），5s 去抖执行 `drop_caches` + 独立 FPR；完整回收仅在宿主低内存时触发）／`minimize`（最小化内存占用：任何应用结束后 5s 去抖执行 `drop_caches`，随后无条件触发合并 FPR 的完整回收，另同样保留无窗口启动和 90 秒空闲触发）。**并发保护**：新的 `--launch` 请求会取消尚未执行的关窗 drop_caches/回收计时（`DROPCACHE cancel reason=launch`）；`minimize` 的 `close-minimize` 触发前若检测到仍有 Live/Snapshot 应用窗口（如关 A 后已启动 B、B 还没出窗口），记录 `RECLAIM skip reason=close-minimize visible_app=1` 并跳过，避免 balloon inflate 拖住新应用启动。持久化到 `memPolicy` 并注入环境 `P0_MEM_POLICY`，即时生效（无需重启实例）。
- **完整回收策略（动态反馈）**：先 `echo 1 > /proc/sys/vm/drop_caches`，再通过 QMP `balloon` inflate 加压（上限按总内存自动取 `memMb-500`，即任何内存大小都只保留不少于 500 MiB 的底线，不再使用固定 75% 比例；`P0MGR_RECLAIM_MAX_INFLATE_MB` 可覆盖但同样受 `memMb-500` 限制）：先按 guest `MemAvailable - 512 MiB`（`P0MGR_RECLAIM_JUMP_RESERVE_MB`）一次性首跳压入明确可压的部分（`P0MGR_RECLAIM_JUMP_TIMEOUT_MS` 默认 24000ms，等待 guest balloon 生效）；之后每步 128 MiB 粗压直到 guest `MemAvailable <= 300` MiB；再进入默认 128 MiB 的试探步进（`P0MGR_RECLAIM_PROBE_MB`），实际步长按 `MemAvailable - 40` 余量夹小避免越过底线，按宿主 QEMU WS 与 guest Cached+Mapped 下降量判断是否有效释放；弱释放则步长减半（最小 16 MiB），有释放恢复 128 MiB；连续 2 次弱释放 / `MemAvailable < 40` MiB / 达到最大压入 / 不再产生净释放时停止，无论何种停止原因都 deflate 回满 `memMb`；步间等待 `P0MGR_RECLAIM_SETTLE_MS` 默认 200ms。回收前先检查冷却（`P0MGR_RECLAIM_COOLDOWN_SEC` 默认 15s），过程中每 80ms 检查一次，若有新的用户任务（打开/关闭应用等）或出现新应用窗口/启动立即中止并 deflate（`host-low-pressure` 回收允许在有窗口时运行，不受窗口中止影响）。`P0MGR_RECLAIM=0` 可全局关闭完整回收。**virtio-balloon/FPR 默认启用策略：ARM64 与 x64 均默认开启（2026-12-23 起 x64 与 ARM 统一；可用 `P0MGR_BALLOON=0/1` 显式覆盖）。管理器会先清掉父进程继承的 `P0_BALLOON`，再按默认/覆盖注入，避免环境残留；balloon 缺失时 FPR/RECLAIM 仍会记录明确 skip 原因。**
- **温和层（ProcessMemoryPriority）**：实例 attach 成功后对 QEMU 进程调用 `SetProcessInformation(ProcessMemoryPriority)`，默认设为 `MEMORY_PRIORITY_LOW`，让 Windows 在系统内存压力下优先回收 QEMU 冷页，不主动清空工作集；日志 `MEMPRI run|fail|skip reason=attach ... before=... after=...`。`P0MGR_MEMORY_PRIORITY=low|verylow|normal|below_normal|off` 可覆盖（默认 `low`，`off` 禁用）。
- **无窗口暂停与工作集显式裁剪**：在 `boot-no-window`（冷启后无窗口策略动作完成）和 `idle-no-window`（连续 `P0MGR_SMART_IDLE_SEC` 无窗口策略动作完成）后，若仍无应用窗口/无 pending，向 QMP 发送 `stop` 暂停 vCPU；只有本次确实完成了完整 `RunMemoryReclaim`（minimize 策略且回收成功）才在 stop 后对 QEMU 调用一次 `EmptyWorkingSet` 回收宿主工作集，smart 策略仅做 drop_caches+FPR 不触发裁剪（日志 `WMTRIM skip reason=... after=stop full_reclaim=0`）。新启动/关闭/刷新/安装等操作会先 QMP `cont` 恢复。暂停期间跳过 guest 对账和回收，空闲自动关实例仍按 `idleTimeoutSec` 计时（超时直接 QMP quit）。日志 `VM_PAUSE stop reason=... status=paused confirmed=1`、`VM_RESUME cont reason=...`、`WMTRIM run|skip ... after=stop`。管理器选项页把“按需模式：无窗口自动关闭实例超时”（`idleTimeoutSec`，仅自动关实例）与“无窗口空闲回收/暂停延迟”（`smartIdleSec`，默认 90 秒，控制内存动作并暂停 VM）分开；还提供“清空 QEMU 宿主工作集（总开关）”（`workingSetTrim`，默认开启，立即生效）。`idle-no-window` 若因本轮无窗口周期内刚完成的完整回收处于冷却而被跳过，会记录 `RECLAIM reuse` 并仍按已完整回收执行暂停后的工作集清空，避免误跳过。`P0MGR_PAUSE_NO_WINDOW=0` 可关闭暂停，`P0MGR_WORKINGSET_TRIM=0` 可覆盖关闭工作集裁剪。注意工作集裁剪只是宿主工作集（`PrivateBytes` 不变），不是 guest 释放；guest 按页回收仍靠 balloon/FPR/reclaim。
- **Vulkan 加速与兼容修复（ARM64 默认按宿主 Vulkan 提供方决定；x64 默认按 GPU/WGL 能力决定）**：复选框「启用 Vulkan 加速」，持久化到 `vulkanEnabled` 并写入进程环境 `P0_GFX_VULKAN=1/0`；**下次启动实例时生效**。关闭时启动脚本继承 `P0_GFX_VULKAN=0`，同时 host gfxstream 关闭 Vulkan feature，且 ARM64 启动脚本把 guest 的 `androidboot.hardware.vulkan` 设为 `none`、`androidboot.qemu.cpuvulkan.version` 设为 `0`，避免 guest 仍暴露 `vulkan.ranchu.so` 但调用到空的 Vulkan 后端（会出现应用/Vulkan 初始化异常）；此时 `ro.hardware.vulkan=none`，应用看到零个 Vulkan 设备并回退 GLES。**x64**：`WSArebuildSetup.exe` 初始化时检测显卡适配器（DXGI）、WGL 渲染器与 GL 扩展：WGL 渲染器为 Intel（WGL + Vulkan 共享纹理直通未验证、大概率不可用）或 WGL 缺少 `GL_EXT_memory_object`/`GL_EXT_semaphore` 时默认关闭 Vulkan 并在报告/警告中提示；其余（已验证的 NVIDIA/AMD 路径）默认开启。**ARM64**：启动时通过宿主 Vulkan 探测区分兼容包 Vulkan（Microsoft D3DMappingLayers / Doze）与原生 Vulkan。存在兼容包 Vulkan（包括同时存在原生 Vulkan）时默认开启 Vulkan + 兼容修复（shim，`vulkanShimEnabled=true`）+ 兼容包 ICD（`vulkanIcd="compat"`，经 `VK_DRIVER_FILES`/`VK_ICD_FILENAMES` 强制指定 `dzn_icd.*.json`）；只有原生 Vulkan 时默认关闭 Vulkan（ARM64 原生 Vulkan 路径未测试；`WSArebuildSetup.exe` 初始化时会提示并询问是否尝试）；无 Vulkan 设备时默认关闭。选项页「Vulkan ICD（驱动）」下拉框可选择兼容包 Vulkan、原生 Vulkan（系统默认）或具体原生 ICD JSON、或自动（系统默认，不强制）；「启用兼容包 Vulkan 兼容修复（shim）」复选框仅在已开启 Vulkan 且当前选择为兼容包 Vulkan 时可选并生效（原生 Vulkan 不需要 shim），否则自动禁用并强制 `vulkanShimEnabled=false`。旧版 ARM64 `settings.json`（无 `vulkanDefaultV2` 标记）首次启动自动迁移一次并写回；**x64 不提供 shim/ICD 选项**。测试/部署可用环境变量 `P0MGR_VULKAN=0/1`、`P0MGR_VK_SHIM=0/1`、`P0MGR_VK_ICD=<compat|auto|native|路径>` 覆盖（仅 ARM64 生效后两项）。
- **空闲超时 (秒)**：按需模式无窗口多久自动关实例，`0`=禁用自动关闭；即时生效。空闲判定不发呆于冷启/attach/启动命令期间（`launching_` 非空时不计时）。

「选项」页所有设置项（冻结画面遮罩 + 虚拟机配置）统一走**页尾「设置操作」**：改动先进本地草稿，编辑期间**不做逐帧夹取**（否则会干扰 `InputInt` 逐字输入，CPU 核心数框曾因此无法键入），草稿与引擎值不一致时页尾出现「应用设置 / 放弃修改」两个按钮——「应用设置」一次性提交整页所有字段（夹取仅在提交时做：内存 512–16384 / CPU 1–64 / 超时 0–86400）并落盘，「放弃修改」从引擎重载草稿丢弃全部未提交改动；无差异时显示「已应用（无待提交的修改）」。
打开、停止、刷新列表、桌面快捷方式、开始菜单快捷方式。状态列显示 `未运行 / 运行中·屏N / 快照·屏N`。
第二行是实例管理：状态行（未启动 / 启动中 / 运行中 PID+已运行时间 / 已连接，1s 刷新）+
“启动实例 / 停止实例（先串口 `su 0 reboot -p` 让 guest 干净关机，15s 无响应退 QMP quit，再 5s 退 TerminateProcess；重启、宿主关机 WM_QUERYENDSESSION/WM_ENDSESSION 走同流程）/ 重启实例”按钮（按状态自动使能）。**关闭管理器窗口（WM_CLOSE）只隐藏到托盘，不退出进程也不停 QEMU 实例；所有后台管理功能（2s 对账、窗口/应用生命周期、内存回收/工作集裁剪、按需空闲超时等）继续运行；隐藏期间不渲染 ImGui/D3D、不 Present。** 托盘右键“彻底退出”：未运行实例直接退出；有运行实例时弹三选一确认——是=优雅关闭实例并退出（复用同一停止链路，日志 reason=`tray-exit`）、否=仅退出管理器保留实例运行、取消=返回托盘；停止失败会提示并留在托盘。宿主关机/注销仍走原 `ShutdownForHostExit`，不弹托盘确认。
外部手动拉起的实例会被自动收养 attach；QEMU 进程消失时自动清账到“未启动”；冷启改为
快捷方式/GUI 打开应用时触发（spawn `..\api36\launch-36-s3f.ps1`，脚本 stdout 落 `logs\launcher-out.txt`、stderr 落 `logs\launcher-err.txt`）。
冷启期间每个打开的应用独立走 p0ctl `LOADING_APP`（manager 从 catalog 取 label/icon 后逐一下发），QEMU 各自立刻建 P0AppFrame 加载窗（遮罩+256px 图标+“正在启动中...”滚动条），真实画面揭示时原地切换，不换窗口；不再依赖单一 `P0_LOADING_PKG/TITLE/ICON` 环境变量，所以先开的多个 App 都有加载窗。
快照窗为管理器自有顶层窗（客户区 1280×720 + 36px 标题条，图标+标题+关闭、返回置灰），点正文 = 换入，
X = `force-stop` + 删快照窗。

## 关键实现要点（踩过的坑，写给后来者）

1. **命名管道必须双侧 OVERLAPPED**。Windows 同步（非 overlapped）句柄的 I/O 在同一 file object 上被串行化：
   读线程阻塞在 `ReadFile` 时，另一线程写事件会卡住（实测 5s 后 ERROR_NO_DATA）。管理器客户端与 mock 服务端
   都改成 overlapped + 每次操作独立事件（**不能共用一个事件**，否则写完成会唤醒读等待，`GetOverlappedResult`
   报 996/ERROR_IO_INCOMPLETE）。
2. **帧格式统一**：4 字节 LE 长度 + UTF-8 JSON；事件（CLOSE_REQ / SNAPSHOT_CLICK / BACK_KEY）与响应共用同一管道，靠是否含 `event` 键区分。
3. **对账**：每 2s 一条组合命令 `su 0 dumpsys activity activities | grep -E "Display #|topResumedActivity"`，
   按 `Display #<id>` 分段取 `topResumedActivity=ActivityRecord{… <pkg>/<cls> …}` 的包名；guest 事实覆盖账面：
   Live 屏 top 不是账面 app 且该包无他屏 task → 走 close 收尾（根返回退出）；Snapshot 包顶到屏 → 转 Live。
   **退出判定分两档**：QEMU appframe 标题栏左上角返回键按下时，QEMU 除给 guest 发 evdev KEY_BACK 外还经 p0ctl 上报
   `BACK_KEY` 事件，管理器记 `backKey_[disp]=(pkg, 时刻)`。有返回键证据（同屏、同 pkg、5s 内）→ 短确认
   （`kExitStableMs=1200` + 下一轮 + 临关强制重扫）就关；无返回键证据（真机上跑分软件切 Activity/启动瞬间 tops 常整块缺屏）
   → 必须连续做退出候选满 `P0MGR_EXIT_SILENT_MS`（默认 8000）+ 临关重扫仍无 top 才关。另外刚绑定、还没在本屏
   见过 owner 为 top 的窗口（`topSeen_` 未记录）不参与退出判定（交给启动路径）。
4. **单飞**：所有串口/管道命令由唯一 worker 线程排队执行（用户命令与对账共用），保证 SET_APP → SHOW → am start 的序。
5. **启动校验 ≤2s**：`am start` 后轮询对账，2s 内该屏 top==pkg 才置 Live；否则 HIDE + force-stop + CLEAR_APP + 状态回滚。
6. **池满**：选 LRU 活屏 victim → `CAPTURE` 成功才换入（失败中止、账面不动）→ victim 转 Snapshot 并开快照窗。
7. **图标**：Agent 给 256×256 PNG（矢量/自适应直接按 256 渲染），manager 按 PNG 实际宽高封装为 **PNG 压缩 ICO 条目**（Vista+），
   ListView 用 `LoadImage` 直接从该 .ico 取 HICON；QEMU 另以 256px 载入 `iconBig` 供遮罩/加载窗大图绘制；加载失败时用 GDI 画"色块+首字"兜底（不引任何库）。
8. **生命周期 v2（per-app 窗口）**：QEMU 侧每 app 一个常驻框架窗（终身绑定，永不销毁/转让）；
   屏幕 GL 子窗在 app 绑定时迁入其框架、冻帧时摘回持有人框架，冻住的 app 在自己框架内
   画抓取 BMP（标题栏不变）。管理器侧快照窗已退役，只管账本；快照 app 拉起优先回原屏
   （被占则换出占用者回自己框架）。BMP 加载须归一化 top-down（负 biHeight）并在 DC 存活期内 SetDIBits。
9. **任务栏身份**：app 框架创建时预置 AUMID（`P0.app.<pkg>`，出生即独立按钮），
   每个 app 在任务栏是独立按钮、互不堆叠。
10. **按需渲染（低 GPU 占用）**：旧主循环每轮无条件下 `NewFrame → Render → Present(1,0)`，管理器闲置也按屏幕刷新率持续整窗渲染，弱 GPU 上长期占用 20–30%。现改为事件驱动：仅窗口消息/引擎状态变化（1s 轮询兜底）/输入后的短时连帧（250ms）/触摸惯性/停止实例加载圈/文本输入/按住控件时出帧；静止且未连接实例时完全不出帧，已连接时仅 1s 刷一次“已运行时间”；最小化时阻塞等消息（CPU/GPU 均为 0）；隐藏到托盘同样跳过渲染/Present（每秒刷新托盘提示并泵消息）。退出日志 `UI exit frames=<n> elapsedMs=<ms>` 可量化；`P0MGR_FRAME_DEBUG=1` 打印出帧原因。
11. **触控支持（WM_TOUCH）**：主窗 `RegisterTouchWindow(..., TWF_WANTPALM)` 后由 `WM_TOUCH` 接管触摸（不再依赖系统提升的鼠标消息）。单指按下/拖动起点所在的可滚动 ImGui 窗口（含祖先，如 `##applist`/选项页）：超过 8×DPI 阈值即取消待点击（注入 FarPos+ButtonUp）并 1:1 拖动 `ScrollTarget.y`，松手按速度惯性衰减（`exp(-4.5t)`，<30px/s 停）；轻点/双击则向 ImGui 注入 `TouchScreen` 源的鼠标按下/抬起事件，复用原按钮/行选中/双击打开逻辑；仅跟踪第一触点。`P0MGR_TOUCH_LOG=1` 可观察 `TOUCH down/drag/fling/tap`。
12. **关窗后 drop_caches + 策略回收**：用户关闭应用窗口后，等该应用的 `force-stop` 完成并静默 5s（去抖，期间再关窗会重置 5s），向 guest 执行一次 `echo 1 > /proc/sys/vm/drop_caches`；`P0MGR_DROPCACHE=0` 可关闭，`P0MGR_DROPCACHE_DELAY_MS` 可覆盖延迟（默认 5000ms）；停止/断链时取消待办定时器。5s 去抖 `drop_caches` 完成后：`minimize` 策略在无其他应用窗口/无待处理启动时继续完整回收（balloon/zram，见上；并发保护见上）；`smart` 策略仅在 guest `MemAvailable < P0MGR_RECLAIM_PRESSURE_MB`（默认 512）时继续完整回收，否则记录 `RECLAIM skip`。`smart` 另在无窗口冷启完成、连续 90 秒（`P0MGR_SMART_IDLE_SEC`）无窗口时触发 `drop_caches` + 完整回收（每个无窗口 episode 一次，出现任意 app 窗口即取消启动触发并重置计时）。
13. **串口命令完成标记同步**：命令包装末尾用 `echo __M1""END__`（回显本身不含连续 marker），完成判定改为回显/输出中 marker 行计数，并过滤包装命令行本身；避免旧版因回显里的 marker + 提示符导致长命令提前返回、后续响应串位（曾表现为 zram 配置 ok=0、drop_caches 读到 zram 输出）。

## 测试（mock 离线验收）

```powershell
# 需先用 build.ps1 出 x64 产物
python tests\run_acceptance.py          # 退出码 0 = 全绿；报告同时写 tests\acceptance-run.log
```

`p0mock.exe` 一次进程内提供四路假服务：假 Agent（TCP 17103，5 个假应用带 PNG 图标）、假 p0ctl（`\\.\pipe\p0ctl_mock`，
四池窗 dispGuest 0/2/3/4（gfx 0/6/7/8；disp0 屏蔽不派应用，业务池 2/3/4），可按需让 CAPTURE 返回 ERR、记录 SET_FREEZE_MASK/SET_MAIN_SHIELD）、假串口（TCP 7102，可脚本化 `boot_completed` 序列与各屏 top）、
控制通道（TCP 17104，行分隔 JSON：`ping/state/settop/cleartop/failcapture/bootseq/emit/quit`，**仅测试用**）。
每条请求都写 JSONL trace（`bin\x64\mock-trace.jsonl`），断言即基于 trace 顺序 + 管理器结构化日志。

覆盖（85 条断言，逐项 PASS/FAIL）：

1. 单实例（双开只留一 GUI）+ attach 编排（ENUM、HIDE 全池窗 4 个、SET_MAIN_SHIELD、LIST→catalog、图标落盘）
2. `SET_APP → SHOW → am start` 命令序；屏取自 {2,3,4}（主屏 0 屏蔽）；对账后 Live
3. 三应用占三块不同副屏
4. 重复打开已 Live → 只 SHOW、不重发 am start
5. CLOSE_REQ 事件 → `am force-stop → HIDE → CLEAR_APP`，状态回 NotRunning
6. 根返回退出：有 `BACK_KEY` 返回键证据 → 短确认 close 收尾；无返回键证据（top 缺失）→ 静默期（`P0MGR_EXIT_SILENT_MS`）满后才 close，短窗口内不误杀
7. 池满 → LRU victim + `CAPTURE` 先于 SET_APP，快照 BMP 生成、快照窗创建、新 app 置 Live
8. `CAPTURE` 返回 ERR → SWAP_ABORT，不下发 am start（账面不动）
9. 冷启编排：GUI 本体冷启闲置不拉实例（无 spawn）；`--launch` 起 APP 才 spawn 启动脚本（替身记录）、`boot_completed` 轮询（0→1 至少 2 次）、boot 后启动目标 app
10. 快捷方式：.lnk 目标/参数/工作目录/图标 + ICO 头与 PNG 条目 + **双击（ShellExecute .lnk）触发转发**
11. 零依赖自查：静态 CRT、无第三方 DLL、源码无 MFC/ATL/.NET 头、arm64 产物 PE 机器类型 = 0xAA64

测试期允许的环境变量覆盖（**只为让 mock 与真实链路共存**，默认值即冻结值）：
`P0MGR_AGENT_HOST/PORT`、`P0MGR_SERIAL_PORT`、`P0MGR_CTL_PIPE`、`P0MGR_SELF_PIPE`、
`P0MGR_FORCE_ATTACH`（强制 attach，mock 用）、`P0MGR_FORCE_COLD`（已弃用：不再影响启动行为）、`P0MGR_LAUNCH_SCRIPT`、`P0MGR_BOOT_TIMEOUT_SEC`、`P0MGR_QMP_PORT`（停止实例的 QMP 端口，默认 14466）、`P0MGR_TEST`（关掉模态弹窗）、`P0MGR_FREEZE_MASK`（1/0 覆盖冻结画面模式：1=固定遮罩空白底+图标不抓帧，0=真实冻帧；默认读 data\settings.json 的 freezeMask，false）、`P0MGR_QEMU_MEM_MB`（覆盖最大内存 MB）、`P0MGR_QEMU_CPU_CORES`（覆盖 CPU 核心数）、`P0MGR_RUN_MODE`（`always`/`ondemand` 覆盖运行模式）、`P0MGR_IDLE_TIMEOUT_SEC`（覆盖空闲超时秒数，0=禁用；便于缩短超时做自动关验证）、`P0MGR_ZRAM_ALG`（`lz4`/`zstd` 覆盖 ZRAM 算法）、`P0MGR_MEM_POLICY`（`smart`/`minimize` 覆盖内存管理偏好）、`P0MGR_VULKAN`（`1`/`0` 覆盖全局 Vulkan 开关）、`P0MGR_RECLAIM=0`（禁用完整回收）、`P0MGR_RECLAIM_MAX_INFLATE_MB`、`P0MGR_RECLAIM_JUMP_RESERVE_MB`（首跳安全余量，默认 512）、`P0MGR_RECLAIM_JUMP_TIMEOUT_MS`（首跳等待上限，默认 24000）、`P0MGR_RECLAIM_COARSE_MB`（默认 128）、`P0MGR_RECLAIM_PROBE_MB`（默认 128）、`P0MGR_RECLAIM_COARSE_AVAIL_MB`（默认 300）、`P0MGR_RECLAIM_FLOOR_MB`（默认 40）、`P0MGR_RECLAIM_SETTLE_MS`（默认 200）、`P0MGR_RECLAIM_COOLDOWN_SEC`（默认 15）、`P0MGR_RECLAIM_PRESSURE_MB`（默认 512，smart 关窗阈值）、`P0MGR_SMART_IDLE_SEC`（默认读 `data\settings.json` 的 `smartIdleSec`，默认 90；无窗口多久触发 idle-no-window 内存动作并暂停，0=禁用；env 覆盖设置）、`P0MGR_ZRAM_SIZE_MB`（绝对 MB 测试覆盖；默认按 `zramPct`=100% 计算，最高 150%）、`P0MGR_MEMORY_PRIORITY`（默认 `low`；`verylow` 更激进，`off` 禁用 QEMU 内存优先级温和层）、`P0MGR_WORKINGSET_TRIM`（默认读 `data\settings.json` 的 `workingSetTrim`，默认 1；=0 禁用无窗口暂停后的 QEMU 工作集显式裁剪，env 覆盖设置）、`P0MGR_PAUSE_NO_WINDOW`（默认 1；=0 禁用无窗口回收完成后的 QMP stop 暂停）、`P0MGR_EXIT_SILENT_MS`（无返回键证据的退出静默确认时长，默认 8000；测试用 3500）。以上 VM/策略覆盖优先级高于 `data\settings.json`。

分支本地默认值：可在 exe 同目录 `data\env.txt` 写 `KEY=VALUE`（每行一条，`#` 注释），
启动时由 `LoadEnvDefaults()` 读入并设置对应环境变量；**外部已显式设置的同名环境变量优先**。
分支目录（如 `branches\gsi-ksu\p0mgr-bin\data\env.txt`）放了该支线的启动脚本、串口/QMP 端口与
self pipe，因此直接双击该分支的 `p0mgr.exe` 默认即连本支线。
界面第二行右侧新增复选框「冻结画面用固定遮罩（不抓帧）」（持久化到 `data\settings.json`，attach/切换经 p0ctl `SET_FREEZE_MASK` 下发）。
> 注意：验收默认把 p0ctl 指到 `\\.\pipe\p0ctl_mock`——运行中的 QEMU（TK-C 已实现 p0ctl）会占用 `\\.\pipe\p0ctl`，
> 同名多进程实例会让客户端连到真 QEMU。自管道（`\\.\pipe\p0mgr`）保持默认名，快捷方式双击才能命中驻留实例。

## 与真机链路的边界

- TK-C 合入后 `ENUM/SET_APP/CLEAR_APP/SHOW/HIDE` 已可对真 QEMU 使用（本机 QEMU 实测 ENUM 回 3 窗）；`CAPTURE` 待 TK-D 导出，
  当前真机走 ERR 分支 → 池满换入会中止（符合工单"TK-D 未合入期"的预期行为）。
- TK-B 未合入前，Agent 目录 LIST 失败会退回本地缓存并提示；图标缺失用兜底色块。
- 集成验收（真 QEMU + 真 Agent + 快照抓取）由协调人在五票齐后按计划 Phase 4 执行，不在本票内。
