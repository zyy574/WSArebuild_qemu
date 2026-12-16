# TK-2 验证报告（AOSP GSI BP2A.250605.031.A3 x86_64 + TK-0 KernelSU）

日期：2026-12-15。分支：`output\p0\branches\gsi-ksu\`（GSI system.img + 沿用 TK-0
vendor（自建模块）/initrd + TK-0 `kernel-ranchu-ksu` 引用）。端口隔离：
serial 7202 / monitor 15465 / QMP 15476 / hostfwd 17555（蓝牙 7001 冻结不变）。
主干 `api36`、playstore-ksu、ksu-common 均未改动（仅只读引用其产物）。

## 产物清单

- `image\system.img`：GSI 原始 raw ext4（2,147,225,600 B，sha256
  3ff720a15bd1715be206ca954448e8fb0f6353477bf11eb451734cabc296262a）
- `image\vendor.img`：TK-0 分支 vendor 副本 + TK-2 补丁（fstab.ranchu GSI 化、
  ksu-gsi.rc、`/bin/su` 硬链接、build.prop +ro.uwb.supported=0；
  最终 sha256 见 `log\make-gsi-branch-final.txt`）
- `image\initrd.img`：TK-0 initrd 副本 + GSI fstab（system=/dev/block/vda
  PCI 直连、删 logical/product/system_ext/avb，bootconfig trailer 保留）
- `run\s1\ud-gsi.raw`：全新预格式化 ext4（6 GiB）预置 ksud+allowlist
- `launch.ps1`/`run.ps1`：由 `make-gsi-branch.ps1` 自 TK-0 模板生成
- `make-gsi-branch.ps1` + `scripts\patch-gsi-initrd.sh`
  + `scripts\patch-gsi-vendor.sh` + `scripts\make-gsi-userdata.sh`
  + `scripts\fstab.ranchu.gsi` + `scripts\ksu-gsi.rc`
- `scripts\`：TK-0 guest 工具副本（端口/路径适配）+ `guest-wifi-enable.sh`
- `detector\`：自建检测样本 `com.p0.tk2detect`（源码+构建脚本+APK）
- `p0mgr-bin\`：分支 p0mgr.exe + p0am.dex 副本（管理器实测用）

## 冷启换 GSI 最小步骤（make-gsi-branch.ps1）

1. `pwsh -File make-gsi-branch.ps1 [-GsiZip <新GSI zip>]`：校验 zip SHA-256、
   解压 system.img/build.prop/vbmeta、核对 user/debuggable=0/SDK、
   拷 TK-0 vendor/initrd、生成 launch/run 与 guest 工具、重打 fstab/initrd +
   vendor 补丁、新建预置 userdata（`-KeepUserdata` 跳过第 6 步）。
2. `pwsh -File launch.ps1` 冷启（内核默认引用 TK-0 kernel-ranchu-ksu）。
3. guest 内：`su 0 sh guest-wifi-enable.sh`（仅新 userdata 首启需要，
   wifi_on 落盘后持久）；KernelSU 管理器安装
   `scripts\install-manager.py`；hostime 部署 `scripts\deploy-hostime.py`
   （含清 stopped + deviceidle 白名单 + 起目录服务）。
4. 自检：`scripts\ksu-selfcheck.py --expect-debuggable 0 --expect-manager`。
   需要换 vendor/kernel 的情形：新 GSI 的 SDK/vendor API 与当前 ranchu
   vendor（API 36）不一致时——本流程只换 system；API 不齐须回到 TK-0
   评估内核/vendor 版本（make 脚本对 SDK!=36 有 WARN）。

## 验证结果（证据文件）

- 冷启：`sys.boot_completed=1`（serial_exec --wait-ready 实测）；
  `BOOT_COMPLETED_BROADCAST_COMPLETION_LATENCY_REPORTED`（BOOT_COMPLETED）
  见 `log\verify-gsi-display-input-1.txt`；launcher：
  `ResumedActivity: com.android.launcher3/.uioverrides.QuickstepLauncher`
  + 窗口存在（dumpsys window）。注：GSI QuickstepLauncher 不发
  `Displayed com.android.launcher3` 行（仅 FallbackHome 发，
  `log\tk2-detect-sample.txt` 同会话可见 FallbackHome Displayed），
  故以 ResumedActivity+窗口为出画面证据，偏差记录在已知限制。
  无 `p0-crash.txt`（branch log 无此文件）；QEMU 进程存活稳定。
- 四屏枚举：dumpsys display displayId 0/2/3/4、physicalPort 0-3
  （`log\verify-gsi-display-input-1.txt`，另一会话）；
  四触摸：dumpsys input AssociatedDisplayPort 0/1/2/3。
  边界：外接屏 2/3/4 committedState=UNKNOWN（GSI 框架下 ranchu HWC3
  未激活外接屏），见已知限制。
- KernelSU：`ksu-selfcheck.py` 7/7 PASS（`log\ksu-selfcheck-final.txt`：
  supercall 32767、su_compat on、`su 0 id` context=`u:r:ksu:s0`、
  `su -V`=32767、dmesg sucompat、ro.debuggable=0、管理器已装）；
  shell 标记由 vendor rc 在 boot_completed 时 exec mark refresh
  自动完成，重启后免手动标记（实测重启后 `su 0 id` 直接为 ksu 域）。
- 管理器：pm install Success + MainActivity 运行；dmesg crown 行因
  UWB 刷屏轮转未能捕获（TK-0 同款内核/管理器，crown 机制不变；
  pm install 期间可见 `KernelSU: manager uid unchanged, skip search!`）。
- hostime：部署 PASS（`log\deploy-hostime-final.txt`，HOSTIME-CURRENT
  True、rc=0）；管理器 attach 时 LIST 成功：
  `AGENT LIST ok apps=14 count=14`、`GUI_READY apps=14`
  （`p0mgr-bin\logs\p0mgr.log`；GSI 目录为 14 个应用，非 default 的 12）。
- AmHelper：`AMHELPER ready: PONG P0AM1 v3 uid=0`；`--launch` 时
  `AMHELPER start ... ok=1 result=0 cost≈50ms`，但 WAITSTART 超时回滚
  （外接屏 UNKNOWN，见已知限制）。
- 优雅关机：WM_CLOSE → `SERIAL poweroff cmd sent=1 suPrefix=[su 0]` →
  `INSTANCE stopped`（约 8s，p0mgr.log）；串口 `su 0 reboot -p` 亦实测。
- 快捷方式：`--mk-link desktop com.android.deskclock` 建 `.lnk`
  （`LINK created ... -> --launch com.android.deskclock`，测试文件已清理）。
- 冻结遮罩：host 侧 p0mgr/gfx 机制，TK-2 未改该栈（同 exe 同 host），
  本轮抽测冷启/attach/停机全流程；遮罩点击路径未做 GUI 自动化抽测
  （已知限制）。
- 检测样本（`detector\`，`log\tk2-detect-sample.txt`，app uid 10110）：
  Build.TAGS=release-keys、TYPE=user、testKeysFlag=false；
  `/system/bin/su` app 视角 exists=false、exec su Permission denied；
  `/data/adb` 目录 stat=true 但 ksud/ksu 子路径不可达。
  剩余检测面：ro.boot.qemu=1、ro.hardware=ranchu、generic
  fingerprint、/data/adb 目录存在性（GSI/模拟器固有特征，见已知限制）。
- 换包脚本实测：同一 GSI 全量重跑 make（新 userdata）+ 冷启 +
  wifi/管理器/hostime/自检 7/7 + LIST 14 复验通过
  （`log\make-gsi-branch-final.txt` 起）。

## 已知限制 / 边界

1. **外接屏激活**：display 2/3/4 committedState=UNKNOWN（GSI 框架 +
   ranchu vendor HWC3 组合下外接屏未被点亮）；四屏枚举与 host 侧
   4 窗口（ENUM windows=4）正常，但经管理器向外接屏拉起的 App
   （AmHelper start 返回 ok）不会在目标屏可见，WAITSTART 超时回滚。
   主屏（display 0）正常。需后续专项（composer/HWC 与 GSI 的模式集
   协商）才可能修复，不阻塞本工单其余验收。
2. **UWB 刷屏**：GSI 框架清单声明 IUwb 懒服务、ranchu vendor 无实现，
   servicemanager 每 ~0.5s 重试并刷串口（~15 行/s）。已试
   ro.uwb.supported=0 无效。副作用：logcat/dmesg 环形缓冲快速轮转
   （Displayed/crown 行易丢失）、串口脚本需有界 drain。
3. **logcat 服务**：vendor goldfish-logcat 与自建 gsi_logcat 均被
   init 拒绝 exec `/system/bin/logcat`（Permission denied，
   GSI sepolicy 下 init 无执行迁移）；`guest-logcat.txt` 恒空，
   取证走串口 shell `logcat -d`。
4. **catalog 服务保活**：BootReceiver 在 GSI 上可达但服务会被
   App Standby idle 在 ~80s 后停掉；deploy-hostime.py 已含
   清 stopped + deviceidle 白名单 + 手动拉服务步骤（新 userdata
   首启需要；白名单落盘后持久）。
5. **WiFi 首启**：GSI user 默认关 WiFi，新 userdata 首启需跑
   `guest-wifi-enable.sh`（wifi_on 持久，重启不需重跑）。
6. hostime process 的设备空闲冻结可能影响 IME 响应速度（白名单已加）。

## arm64 附录（非阻塞评估）

已下载 arm64 GSI（`downloads\aosp_arm64-...zip`，同 BP2A 版本）与
TK-0 的 aarch64 ksud/LKM 资源（ksu-common\downloads）。
若后续做 arm64：需 aarch64 ranchu 内核（TK-0 内核线对 aarch64
重编，含 KSU aarch64 集成）、aarch64 vendor/initrd（自建模块线对
aarch64）、QEMU 侧 aarch64 machine 支持（宿主 Windows WHPX 对
arm64 guest 的支持需先行探查），ksud 用 ksud-aarch64，
管理器 APK 本身通用。GSI system 替换与分支脚本流程可复用
（make-gsi-branch.ps1 只换 system + vendor 分支副本）。

## 2026-12-16 追加修复（UWB 刷屏 / 外接屏 / crown / attach 回归）

> 详细证据：`log\tk2-uwb-display-fix-20261216.md`、
> `log\uwbfix-serial-idle.txt`、`log\uwbfix-selfcheck.txt`、
> `log\uwbfix-install-manager.txt`、`log\uwbfix-hostime-deploy.txt`。
> 备份：`output\p0\backup\*TK2-0007*.bak`（含 pristine `system.img-TK2-2212.bak`）。

- **回退错误方向改动**：`image/system.img` 恢复为 GSI zip 原始镜像（sha256
  3ff720a15bd1715be206ca954448e8fb0f6353477bf11eb451734cabc296262a）；
  `make-gsi-branch.ps1` 移除 system matrix 补丁步骤，`patch-gsi-system.sh`
  已删除（备份在 backup）。vendor 的 `ro.uwb.supported=0`/删 UWB apex 保留。
- **UWB 刷屏根因（已修）**：不是 VINTF/manifest 声明，而是 GSI 的
  com.android.uwb system_server 模块因 vendor
  `/etc/permissions/android.hardware.uwb.xml` 上报 `android.hardware.uwb`
  feature 而启动 UwbService，卡在等待 IUwb/default。`patch-gsi-vendor.sh`
  现删除该权限 XML。验证：`pm list features|grep uwb` 空、`dumpsys -l|grep uwb`
  空、`dumpsys uwb` Can't find service、logcat 无 IUwb 请求；串口空闲 8s
  只有 2 行/74B（UWB 重试 0 行，原 ~15 行/s）；selfcheck 7/7 PASS。
- **外接屏根因纠正（已修）**：此前“DPC/HWC 熄灭外接屏/override UNKNOWN”为误判
  ——TK-0 默认镜像的 `mOverrideDisplayInfo` 同样 3×UNKNOWN，且 DPC/SF 在 GSI 上也
  一直 ON/ON。真正原因是 GSI 默认滑动锁屏：重启后 keyguard 显示，
  `dumpsys window displays` 外接屏 `mKeyguardDrawComplete=false`，所有任务
  `isSleeping=true`，`am start --display 2` 的任务立刻 STOPPED 不可见。
  修复：`guest-wifi-enable.sh` 增加
  `cmd lock_settings set-disabled --user 0 true`（持久化在 LockSettings；
  `settings put secure lockscreen.disabled` 无效）。冷启复验：
  `showing=false`、launcher `isSleeping=false`、deskclock 在 Display #2
  `state=RESUMED visible=true`；p0mgr `--launch deskclock` 0.4s 达
  `state=Live disp=2`；host p0-present total 267→662。
- **crown 捕获**：全新 userdata 装管理器（pm install Success）并重启后，
  dmesg 捕获 `KernelSU: Crowning manager: uid=10108`；管理器路径持久。
- **TK-0 attach 回归**：用本分支 p0mgr.exe/p0am.dex attach TK-0（7102/14476）：
  SERIAL probe PASS、ENUM windows=4、`PONG P0AM1 v3 uid=0`、
  `AGENT LIST ok apps=13`、`GUI_READY apps=13`；WM_CLOSE 优雅停机。
  GSI attach（`P0MGR_FREEZE_MASK=1`）：`freezeMask=1 push=1`、PONG、LIST 12
  （fresh userdata 未装 tk2detect、已部署 hostime）、`--launch` Live disp=2、
  优雅停机。

## 2026-12-16 00:52 主线转正记录

- 改前备份：`H://WSA-Rebuild-Backups//2026-12-16-mainline-api36-before-gsi-promote//`
  （`output\p0\api36` 全量 9.237GB/554 文件 + `output\p0\p0mgr\bin\x64`，含 `BACKUP-MANIFEST.txt` 与关键文件 SHA256）。
- 转正内容：`api36` 规范路径替换为 GSI/KSU 产物——`sdk\system-images\android-36\default\x86_64\system.img`
  ← 分支 GSI system.img；`vendor-patched120.img` ← 分支 vendor.img；`initrd-36s3` ← 分支 initrd.img；
  `build.prop` ← 分支 build.prop；`kernel-ranchu` ← `ksu-common\kernel-ranchu-ksu`；
  `run\s1\ud-base.raw`/`cache.img.qcow2`/`encryptionkey.img` ← 分支 `ud-gsi.raw`/`cache.img.qcow2`/`encryptionkey.img`。
  `api36\run-p0-lc2-36-s3f.ps1` 增加 `log_buf_len=4194304`（其余端口/路径/脚本保持主线规范：7002/14455/14466/hostfwd 15555）。
- 验收：主线管理器 `output\p0\p0mgr\bin\x64\p0mgr.exe` 默认配置冷启成功——QEMU 00:52:27→BOOT_COMPLETED 00:52:42（~15s）、
  `Displayed com.android.launcher3`、`showOpenGLSubwindow -> 1 (client 1280x720)`、presents 持续增长、无 p0-crash；
  `ro.build.type=user`、`release-keys`、无 uwb feature、`me.weishu.kernelsu`/`com.p0.hostime`/deskclock 已装；
  attach `freezeMask=1 push=1`、`ENUM windows=4`、`PONG P0AM1 v3 uid=0`、`LIST apps=12`、`--launch deskclock` → `Live disp=2/4`；
  管理器 WM_CLOSE 优雅停机。
- 注意：首次冷启失败（`init_user0_failed` 重启环）原因是 userdata 已复制但 `encryptionkey.img` 未同步；同步后正常。

## 2026-12-16 01:35 主线转正后管理器收口（闪退/三项功能）

- **闪退回桌面根因**：`dumpsys activity activities` 尾部全局 `ResumedActivity:` 汇总行被误判成 `Display #4`
  的 top，导致同一包在两块屏重复 RECON、窗口每 2s 重建。AmHelper/engine 的 TOPS 解析改为忽略尾部汇总行，
  并禁止同一 pkg 同时归属两个 display。
- **WM_CLOSE 不再关 QEMU**：`ui.cpp` 的 WM_CLOSE 只 `DestroyWindow`，不再调用 `ShutdownForHostExit`；
  `engine.cpp::Stop` 先 `agent_.RequestStop()` 打断最长 90s 的 Agent LIST/accept，再 join worker。
  实测 WM_CLOSE 后管理器立即退出、QEMU 仍在，且日志无 `ShutdownForHostExit/SERIAL poweroff/QMP quit`。
- **每个应用都有加载窗**：manager 冷启 `PostLaunch` 排队，worker 在 boot 前后逐一下发 p0ctl `LOADING_APP`；
  QEMU 侧每次命令建独立 P0AppFrame 加载窗（遮罩+256px 图标+滚动条），揭示时原地切换。
  实测 Settings/Clock/Files 三条 `LOADING_APP sent` 与三条 `[p0-appframe] loading shown`，随后分别 Live disp=2/3/4。
- **安装 APK**：GUI“安装 APK”按钮与 `--install-apk <path>` 都走单实例转发；host→guest `/data/local/tmp/p0install.apk`
  → `pm install -r`，日志 `INSTALL ... Success`。
- **证据与验收**：最终启动案例 boot 23.4s、`client 1280x720`/`showOpenGLSubwindow -> 1`、
  launcher3 RECON（GSI 不发 `Displayed`，按既定偏差口径）、presents 计数增长、60s 存活窗口无 crash、
  install Success、WM_CLOSE 后 QEMU 存活；`p0mgr` mock 85/85 PASS。
  两次无效尝试（并发 `--launch` 触发 3 GUI/QEMU；日志口径过窄）已归档
  `output\p0\log\threefix-0123-final\attempt-*`，不计为产品回归。最终判定输出保存在
  `output\p0\log\threefix-0123-final\final-validation-result.txt`（随后 mock 复用了 p0mgr.log，
  故另存 `mock-p0mgr-after-final.log`；QEMU 侧日志未覆盖）。
  备份：`output\p0\backup\*-0113.bak`、`*-0132.bak`。
