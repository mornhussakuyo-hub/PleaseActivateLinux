# PleaseActivateLinux

把 Windows 右下角的“激活 Windows / 转到设置以激活 Windows”水印移植到 Linux。

效果：

![](assets/screenshot.png)

水印会根据 `/etc/os-release` 自动生成发行版文案：

```text
激活 Arch Linux
转到“设置”以激活Arch Linux
```

如果发行版名称本身不含 `Linux`，会自动追加 `Linux`，例如 `Ubuntu Linux`。

## 特性

- 灰色文字固定在屏幕右下角。
- 多显示器环境下，每个显示器都会显示一份水印。
- 透明、无边框、不进任务栏、不抢焦点、鼠标穿透。
- 通过 `acl show` 和 `acl hide` 显示或隐藏。
- 用户级 systemd 服务会在异常退出时自动恢复。

## 限制

当前实现面向 X11。Wayland 出于安全设计，不允许普通程序像 Windows 系统一样在所有应用之上绘制全局水印；在 Wayland 会话中请切换到 X11 会话运行。

## 构建

需要开发包：`x11`、`xrandr`、`xrender`、`xfixes`、`cairo`、`pangocairo`。

```sh
make
```

## 安装并自启动

默认安装到 `~/.local/bin`，并安装用户级 systemd 服务：

```sh
make install-user-service
```

如果你的桌面环境没有把 X11 环境变量导入到 systemd 用户管理器，执行一次：

```sh
systemctl --user import-environment DISPLAY XAUTHORITY XDG_SESSION_TYPE XDG_CURRENT_DESKTOP
systemctl --user restart please-activate-linux.service
```

## 使用

```sh
acl show      # 显示水印，守护进程未运行时会自动启动
acl hide      # 隐藏水印
acl toggle    # 切换显示状态
acl status    # 查看状态
acl reload    # 重新读取发行版文案并重建水印
acl quit      # 退出守护进程
```

如果已经安装过旧版服务，更新后需要重新安装并重载用户级 systemd 单元：

```sh
make install-user-service
```

卸载：

```sh
make uninstall
```
