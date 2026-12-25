# HostFiles（com.p0.hostfiles）

宿主文件共享的 guest 侧配套组件：Android SAF DocumentsProvider（authority `com.p0.hostfiles.documents`），把宿主 p0mgr 的文件共享服务（127.0.0.1:17007，guest 用 `10.0.2.2:17007` 访问）暴露成系统文件选择器 / 文件管理里的一个 provider，docId 形如 `<rootId>:<pct-encoded 相对路径>`，读写经 17007 的流式会话（CTRL JSON + DATA 帧）转发到宿主共享目录。

除 SAF 外，默认开启的「下载」目录还会由 p0mgr 推下去的 `p0fsd`（见 `host/p0fsd/`）在 guest 内挂到 `/data/media/0/Download`，使 `/sdcard/Download` 与宿主「下载」目录变成同一个目录（双向实时）；其余预设/自定义目录仅 SAF。

## 连接配置

p0mgr attach 后会自动安装本 APK 并把连接参数写入 app 私有文件：

`/data/data/com.p0.hostfiles/files/share.json`（owner=app uid，mode 600）

```json
{"v":1,"host":"10.0.2.2","port":17007,"token":"<32 位 hex，由 p0mgr 生成/经 P0MGR_SHARE_TOKEN 指定>"}
```

`ShareConfig` 读该文件（2s mtime 缓存），缺失时回退 `/sdcard/Android/data/com.p0.hostfiles/files/share.json`。授权由 `appops set com.p0.hostfiles MANAGE_EXTERNAL_STORAGE allow` 完成（清单里声明了该权限；p0mgr 自动执行）。

## 构建

在 `host/` 目录下准备 `rro-tools/`（build-tools 30、JDK 8、platform-34 `android.jar`，与 hostime/hostbrowser 相同），然后：

```powershell
pwsh -NoProfile -File .\build-hostfiles.ps1
```

产出 `hostfiles.apk`（纯 dex、架构无关，首次构建会生成 `debug.keystore`）。放到管理器可发现的 `p0mgr/tools/hostfiles.apk`（或 `p0mgr/bin/<arch>/..` 等 search 路径）即可自动安装。

## 源码

- `P0ShareProvider.java`：DocumentsProvider（queryRoots/queryDocument/queryChildDocuments/openDocument/createDocument/deleteDocument/renameDocument），经 `ShareClient` 的 17007 流读写。
- `ShareClient.java`：17007 帧协议（`u32LE len + u8 kind + payload`，kind 1=CTRL JSON / 2=DATA），`hello`/`roots`/`stat`/`list`/`create`/`unlink`/`rmdir`/`rename`/`truncate`/`statfs`/`open` + 流 `read`/`write`/`truncate`/`fsync`/`close`。
- `ShareConfig.java`：读取 share.json。
- `ShareStatusActivity.java`：诊断页（配置/连接状态）。

## 行为边界

- 仅转发到 p0mgr 配置里启用的 root；只读 root 的写在宿主侧被拒绝（`read_only`）。
- 宿主不可达时返回错误，不缓存文件内容。
- 删除在宿主侧默认进 Windows 回收站（可在管理器关闭）。