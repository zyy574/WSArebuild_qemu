# HostIME Agent 目录服务（TK-S4-B）

在既有 `com.p0.hostime` APK 内新增的目录服务：宿主管理器（p0mgr）经它拉取 guest 的可启动应用清单。
不新起 APK、不新增权限（`INTERNET` 已有），签名沿用 `debug.keystore`，可直接 `pm install -r` 覆盖。

## 协议（与 TK-S4-A 接口 1 逐字一致，勿单方改）

- 传输：TCP，guest `0.0.0.0:17003`（宿主经 slirp + `hostfwd` 连；`10.0.2.2:17001` 是 HostIME 文本通道，`17002` 是安装期 servefile 临时口，两者都不占用）。
- 帧：uint32 LE 长度 N（不含前缀）+ N 字节 UTF-8。
- 请求：`LIST` / `PING`。
- 响应：`PING` → `PONG`；`LIST` →
  `{"apps":[{"pkg":"…","label":"…","component":"pkg/全类名","icon":"<base64 PNG>"}],"count":<n>}`；
  未知请求 → `{"error":"unknown request"}`。
- 单连接多轮请求（LIST/PING 可交替、可重复）；多连接顺序受理（同步 accept 循环，客户端连不上就排队）。
- 图标 PNG 固定 256×256（2026-12-15 由 64×64 提升，宿主 `catalog.cpp` 按 PNG 实际尺寸写 ICO；矢量/自适应图标直接在 256 画布绘制）：等比缩放后居中，不拉伸；某条图标渲染失败只让该条 `icon` 为空串，不拖垮整表。

## 目录内容规则

- 数据源：`PackageManager.queryIntentActivities(MAIN+CATEGORY_LAUNCHER, 0)`，按包去重，取该包第一个 LAUNCHER 活动。
- `pkg` = 包名；`label` = 活动 label（空→application label→包名）；`component` = `ComponentName.flattenToString()`（相对类名已补全）；`icon` = 活动图标（空→应用图标）的 256×256 PNG。
- 排除：①当前默认 HOME 活动所属包（运行时 `resolveActivity(MAIN+HOME, MATCH_DEFAULT_ONLY)` 解析，实测 `com.android.launcher3`，**不硬编码**）；②本应用 `com.p0.hostime`；③`com.android.systemui`。设置等系统应用保留。
- 排序：label 不区分大小写升序，同 label 再按 pkg（仅为本票稳定输出，协议未要求）。
- 已知限制：无 LAUNCHER 入口的应用不列（TK-A/计划 §8 R-S9 已记）。

## 实现要点

- `src\com\p0\hostime\P0CatalogServer.java`：独立 daemon 线程 + 同步 accept 循环，异常全捕获；端口被占 → logcat 记录 `bind/accept failed` 并 5s 退避重试，不影响 IME 进程。
- `P0HostIme.java`：`onCreate` 里先起目录服务（`sCatalogStarted` 单独把关，进程级单例），再走原有 17001 连接线程的既有守卫；目录服务启动包 try/catch，失败只记日志。
- `AndroidManifest.xml`：补 `<queries>`（`MAIN+LAUNCHER`、`MAIN+HOME`）——targetSdk 30 在 API 30+ 受包可见性限制，不加这两条 `queryIntentActivities` 只能看到极小一部分包；不加宽权限、不申请 `QUERY_ALL_PACKAGES`。
- `build-hostime.ps1` 无需改动增量（`javac` 已 glob 同目录 `*.java`，`d8` 吃整个 classes 目录）。

## HostIME 退格修复

`P0HostIme.onKeyDown` 里对 `KEYCODE_DEL` 走「显式转发」：`getCurrentInputConnection().deleteSurroundingText(1,0)` + `return true`（取无 InputConnection 时才落回 super）。

取舍（代码内已注释）：另一种「不消费、放回默认分发」在探针环境里等于什么都不删（该事件本来就到不了编辑器，这也是 bug 的成因），所以选显式删除。代价：一次按键删一个字符，忽略选区与组字区间；长按产生的重复 keyDown 会逐次删一个字符，与硬件退格的直觉一致。实测 `x` → 1 次 DEL → 空串，未出现双删。

`KEYCODE_BACK` 行为未动（仍 `super`，根页 BACK 退出测试页，回归实测成立）。中文组字通道（17001）与 `TestActivity` 帧日志零改动。

## 验证（2026-12-14，api36 实例 3 屏）

| 项 | 结果 | 证据 |
| --- | --- | --- |
| 构建 | `build-hostime.ps1` 全流程 OK，签名 v2/v3 通过，APK 20952 B | `BUILD-OK` |
| 安装 | servefile 18211 + guest `nc` 取回 → `pm install -r` = `Success` | `/data/local/tmp/hostime.apk` 20952 B |
| 默认输入法 | 安装后为 `com.p0.hostime/.P0HostIme`；本轮开工时发现被并行探针改成 `com.android.inputmethod.latin/.LatinIME`，已 `ime set` 回并记录 | `ime current` |
| PING | 4 B LE 帧 `PONG` | `log\tkb-ping.bin` |
| LIST | `count=12` 且数组 12 项；含 Settings/Gallery/Calendar/Camera…；12 条图标全部 64×64 PNG、无空图标 | `log\tkb-list.bin`、`log\tkb-list2.bin` |
| 排除规则 | 表中无 `com.android.launcher3`（HOME 解析值）、`com.p0.hostime`、`com.android.systemui` | 同上 |
| 单连接多轮 | 同一连接 `PING`→`PONG`、`BOGUS`→`{"error":"unknown request"}`、`LIST`→68476 B | `log\tkb-multi.bin`（3 帧解析） |
| 退格 | `input -d 3 keyevent 52` 出 `x`（len=1）→ `keyevent 67` → `len=0` | `log\tkb-lc.txt` |
| BACK | 根页 `KEYCODE_BACK`（4）后 Display #3 顶层清空（测试页退出） | 同上传的 dumpsys 段 |
| 17001 无回归 | `connected to host 10.0.2.2:17001` 后持续可用（跨数分钟仅此一条，无异常/重连风暴） | logcat `P0HostIME` |

复现脚本（宿主侧，读一次 guest 推回的原始帧即可离线校验）：

- `output\p0\tkb-catalog-client.py`：按协议发 PING/未知名/LIST，校验 schema、count、组件全名、64×64 PNG、排除项。
- `output\p0\tkb-recv.py`：收 guest `nc 10.0.2.2 <port> < file` 推回的原始字节（guest→host 方向在现 AVD 可用）。

## 集成接缝（留给 Phase 4 收口，本票不改）

1. **宿主侧 17003 转发**：`run-p0-lc2-36-s3f.ps1` 目前只转发 5555/5554。管理器要连 guest 17003，需在 launch 脚本加
   `hostfwd=tcp:127.0.0.1:17003-10.0.2.16:17003`（本票验证时用 HMP `hostfwd_add` 运行时加、验完 `hostfwd_remove`，未写进脚本——改启动参数要触发启动案例，属集成收口）。
2. **host→guest 入站通路**：本轮实测在 `hostfwd` 已生效的前提下，宿主 TCP 能建连但收不到响应（guest 侧 `wlan0=10.0.2.16`、`eth0` DOWN；按 `adb-enable.ps1` 把 `eth0` 拉起来给 `10.0.2.15` 后仍同现象，adb 也同样 `offline`）。服务本身已用 guest 本地回环按同一协议验通，故这是网络/防火墙层问题，需集成阶段定方案（eth0 通路或经 slirp 的 wlan0 通路二选一）。
3. 17002/17003 互不冲突，勿把目录服务挪到 17002。

## 回滚

改动前备份：`output\p0\backup\P0HostIme.java-0125.bak`、`AndroidManifest.xml-0125.bak`、`build-hostime.ps1-0125.bak`。
回滚 = 还原这三个文件（并删 `P0CatalogServer.java`）→ 重跑 `build-hostime.ps1` → 按上面 servefile 流程重装。
