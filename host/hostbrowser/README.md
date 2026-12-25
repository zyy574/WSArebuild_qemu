# HostBrowser（com.p0.hostbrowser）

浏览器内链直通的 guest 侧配套组件：当 Android 应用用 VIEW Intent 打开 `http/https` 链接时，由系统默认浏览器角色把链接交给 `HostBrowserActivity`，Activity 通过宿主 p0mgr 的 17006 端口短连接桥接请求宿主机默认浏览器打开，随后立即结束（不驻留、不保留最近任务）。

## 构建

在 `host/` 目录下准备 `rro-tools/`（build-tools 30、JDK 8、JRE 17、platform-34 `android.jar`，与 hostime 相同），然后：

```powershell
pwsh -NoProfile -File .\build-hostbrowser.ps1
```

产出 `hostbrowser.apk`（纯 dex、架构无关，首次构建会生成 `debug.keystore`）。

## 安装与默认浏览器角色

```sh
pm install -r /data/local/tmp/hostbrowser.apk
cmd role add-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser
```

缺少默认浏览器角色时，p0mgr attach 后会在总开关开启时自动补上（不抢占已存在的第三方默认浏览器）。镜像中没有其他合格浏览器时，系统也会自动把它作为 fallback 角色持有者加回；此时"取消默认浏览器"不会立即生效，可改为关闭 p0mgr 的直通总开关或卸载组件。

## 行为边界

- 只处理 `VIEW` + `http/https`；WebView 内部跳转不经过该组件。
- 协议、长度（≤8192 字节）、控制字符/UTF-8 在宿主桥再次校验，不合法直接拒绝并 Toast。
- 宿主不可达/超时约 1.5s 后回退到设备上其他 Android 浏览器（若有），否则 Toast 提示；Activity 总会结束。
- 宿主的 `P0MGR_BROWSER=0` 可临时禁用直通，guest 收到 `disabled` 后走同样的回退逻辑。