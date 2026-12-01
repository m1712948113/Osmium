# Osmium v1.1.3 更新日志

发布日期：2026-12-01

## 修复：Windows 11 锁屏界面无法输入密码、画面冻结

- 修复被控端为 Windows 11、主控端为 Windows 10 时，锁屏界面下拉或点击密码输入框后远程画面卡死、无法输入密码的问题。
- 原因：Windows 锁屏和 UAC 提权界面运行在 Winlogon 安全桌面上。普通用户权限的宿主进程无法通过 DXGI Desktop Duplication 捕获安全桌面，`AcquireNextFrame` 会返回 `DXGI_ERROR_ACCESS_LOST`，随后重新初始化 `DuplicateOutput` 会返回 `E_ACCESSDENIED`，视频流停在最后一帧，客户端看起来就是“冻屏”。
- 修复方式：由 SYSTEM 权限的 Osmium 输入代理使用 DXGI Desktop Duplication 捕获安全桌面，通过共享内存发布给宿主程序；锁屏期间宿主自动切换到该画面源，解锁后自动恢复普通桌面复制。
- 同一套机制同时覆盖 UAC 提权弹窗、Ctrl+Alt+Del 安全桌面等场景。
- 安全桌面捕获只在检测到锁屏 / 安全桌面且客户端在线时启用，平时不占用额外 CPU。

## 修复：1.1.3 首版锁屏会话回归

- 修复锁屏界面手动断开后无法正常重连、重连后鼠标键盘失效的问题。
- 修复安全桌面捕获线程在客户端断开后仍占用 Winlogon 桌面、影响 Parsec 等其他远控软件在锁屏界面操作的问题。
- 宿主不再信任旧输入代理残留的共享内存状态；只有收到新鲜、完整的安全桌面帧时才切换到安全桌面画面源，否则自动回退到普通 DXGI 捕获。
- 安全桌面捕获改为 DXGI 实现，不再使用 GDI BitBlt，避免阻塞桌面切换。
- 输入线程打开 Winlogon 桌面时改用 `DF_ALLOWOTHERACCOUNTHOOK + GENERIC_ALL`（与 Sunshine 的做法一致）。
- 新增 USB HID 虚拟键盘：锁屏/UAC 密码框走真实 HID 键盘设备注入，不再依赖会被 LogonUI 过滤的 SendInput。
- 虚拟键盘改由 SYSTEM 输入代理挂载，避免用户态进程没有权限操作 VHCI 驱动；输入代理日志写入 `C:\ProgramData\Osmium\ServiceProfile\logs\input-agent.log`。
- 修复输入代理未初始化 Winsock 导致虚拟 USB 设备服务器启动失败的问题。
- 修复 `OpenInputDesktop` 在 Winlogon 安全桌面先失败并提前返回、导致没有执行 `SetThreadDesktop` 的问题；锁屏键盘现在会正确切到安全桌面。
- 新安装和从旧版本升级时默认开启“允许远程输入控制”（`HostAllowInputControl = true`），避免连接后只能观看、鼠标键盘全部无效。

## 其他改进

- 降低锁屏 / 安全桌面状态下重复初始化 DXGI 造成的日志刷屏。
- 安装包版本号更新为 1.1.3（修订构建 813ef5d）。

## 安装说明

- 支持 Windows 10 2004+ / Windows 11 x64。
- 锁屏输入需要安装并运行 Osmium 系统服务（安装包默认安装）；未安装系统服务时只能看到锁屏前最后一帧。
- 升级安装可直接覆盖旧版本，无需卸载；安装后建议重启一次被控机，让新的 SYSTEM 输入代理加载。
