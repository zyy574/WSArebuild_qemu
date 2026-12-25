# p0fsd（guest 侧用户态 FUSE 守护进程）

把宿主 p0mgr 文件共享服务（17007）的某个共享 root 挂成 guest 内的目录，使「同目录共享」成立：guest 的 `/sdcard/Download`（即 `/data/media/0/Download`，经 MediaProvider FUSE）与宿主「下载」目录是同一个目录，双向实时、可被 MediaStore 索引。

- 纯 C、freestanding（`-nostdlib -ffreestanding`），不依赖 libc/NDK 工具链，VS 自带 LLVM（clang + ld.lld）即可交叉编译。
- 直连 `/dev/fuse` 实现 FUSE 内核协议（minor 31）：INIT / LOOKUP / GETATTR / SETATTR（仅 SIZE→truncate）/ OPENDIR / READDIR / OPEN / READ / WRITE / FLUSH / FSYNC / RELEASE / CREATE / MKNOD（普通文件）/ MKDIR / UNLINK / RMDIR / RENAME / RENAME2 / STATFS / ACCESS / GETXATTR / LISTXATTR / FORGET / BATCH_FORGET / INTERRUPT / DESTROY；`SETXATTR` 等返回 ENOSYS。
- 网络侧复用 17007 帧协议（`u32LE len + u8 kind(1=CTRL JSON,2=DATA) + payload`）：首帧 `hello` 带 token，之后 ops 与流（open→DATA/CTRL 读写）。
- 挂载方式：`setns(/proc/1/ns/mnt)`（init mount namespace，使挂载经 `/data` 的 shared propagation 出现在 MediaProvider 的 `/mnt/pass_through/0/emulated/0` 与 `/storage/emulated/0`）→ 打开 `/dev/fuse` → `mount("p0fsd", <path>, "fuse", MS_NOSUID|MS_NODEV|MS_NOEXEC, "fd=N,rootmode=40770,user_id=10085,group_id=1023,allow_other,max_read=262144")`（**不能带 `fsname=` 选项**，否则内核返回 EINVAL）。`--unmount <path>` 在同一 ns 内 `umount2(MNT_DETACH)`。
- 目录/文件权限：dir 0770 / file 0660，uid 10085（`u0_a85`）/ gid 1023（`media_rw`），与 `/data/media/0` 下原有目录一致。

## 构建

```powershell
pwsh -NoProfile -File .\build.ps1            # all（x64 + arm64）
pwsh -NoProfile -File .\build.ps1 -Target x64
```

默认用 `C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\{clang.exe,ld.lld.exe}`，找不到时回退 PATH 里的 `clang`/`ld.lld`。产物 `p0fsd-x64`（x86_64 静态 ELF，约 40KB）、`p0fsd-arm64`（aarch64 静态 ELF，约 32KB），并复制到 `../p0mgr/bin/{x64,arm64}/`（p0mgr 的 `ResolveP0Fsd()` 会在此查找；也可用环境变量 `P0MGR_P0FSD_X64` / `P0MGR_P0FSD_ARM64` / `P0MGR_P0FSD` 覆盖，或放在管理器旁的 `tools/`）。

## 由 p0mgr 自动部署

p0mgr attach 后（「文件共享」总开关开启时）自动执行 `ShareProvision`：

1. 按 guest `uname -m` 选架构，校验 `su 0` 可用（无 root → 降级为只用 SAF，`fsdResult=no_root`）；
2. 与 guest `/data/local/tmp/p0fsd` 比对大小和 md5，不一致则经 TCP 18091 + guest `nc` 整文件推送（60s 超时），再 `chmod 755`、md5 复核；
3. 对 5 个预设挂载点逐个 `--unmount` 并 `kill -9` 残留 p0fsd（幂等清理），再按**当前启用**的预设逐个启动：
   `setsid /data/local/tmp/p0fsd --host 10.0.2.2 --port 17007 --token <tok> --root <rootId> --mount /data/media/0/<Dir> > /data/local/tmp/p0fsd-<rootId>.log 2>&1 < /dev/null &`
4. 探针验证（宿主写 `.__p0fs_probe__` → guest 经 `/storage/emulated/0/<Dir>/.__p0fs_probe__` 读回比对 → 删探针），并对已挂载根 `content call --uri content://media --method scan_file` 兜底索引；
5. 管理器退出链路（托盘彻底退出/关闭管理器）对 5 个路径 `--unmount`，把目录还原为 guest 本地目录；下次 attach 重新挂载。

## 参数

```text
p0fsd --host <ip> --port <17007> --token <32hex> --root <rootId> --mount <guestDir> [--ns <pid,默认1>]
p0fsd --unmount <guestDir> [--ns <pid,默认1>]
```

日志写 stderr：`p0fsd: MOUNTED (v2) <path>` / `p0fsd: unmounted` / `p0fsd: mount err=<errno>` / `p0fsd: net err=<errno>`。可用 `logcat` 无关，直接看启动时重定向的 `/data/local/tmp/p0fsd-<rootId>.log`。

## 限制

- 仅 Linux 6.6（Android 16 GSI，FUSE minor 31）验证；依赖 `/proc/1/ns/mnt` 的 `/data` shared propagation（MediaProvider 的 lower 经过 `/mnt/pass_through/0/emulated/0`）。
- 宿主 FileService 断开时对 FUSE 调用返回连接错误（不崩；重新 attach 后会重新挂载）。
- 单连接单 daemon；不支持文件锁、xattr（set 返回 ENOSYS）。