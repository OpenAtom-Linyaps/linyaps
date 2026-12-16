---
description: "ll-cli-run - 运行应用程序"
---
% ll-cli-run 1

## NAME

ll\-cli\-run - 运行应用程序

## SYNOPSIS

**ll-cli run** [*options*] _app_ [*command*...]

## DESCRIPTION

`ll-cli run` 命令可以启动一个如意玲珑应用。该命令支持通过应用名运行应用程序，也可以在容器中执行命令而不是运行应用程序。

高级用户可以通过 [`ll-cli` 运行时配置](../../../extra/runtime_config.md)为全局或单个应用持久设置环境变量、挂载、设备和实例。

## OPTIONS

**-h, --help**
: 打印帮助信息并退出

**--help-all**
: 展开所有帮助

**--file** _FILES:FILE_...
: 将文件传递到沙盒中运行的应用程序

**--url** _URLS_...
: 将URL传递到沙盒中运行的应用程序

**--env** _ENV_...
: 为应用程序设置环境变量（格式：KEY=VALUE）

**--base** _REF_
: 指定应用程序运行使用的基础环境

**--runtime** _REF_
: 指定应用程序运行使用的运行时

**--workdir** _PATH_
: 指定应用程序的工作目录

**--extensions** _REF_...
: 指定应用程序运行使用的扩展（多个扩展用逗号分隔）

**--enable-xdp**, **--disable-xdp**
: 启用或禁用沙盒内的 xdg-desktop-portal 集成；同时指定时以最后一个选项为准

**--enable-pipewire**
: 将 PipeWire 套接字挂载到沙盒中

**--enable-atspi**
: 将 AT SPI 套接字挂载到沙盒中

**--cdi-spec-dir** _DIR_...
: 指定 CDI 规范目录，默认为 `/etc/cdi,/var/run/cdi`，多个目录用逗号分隔

**--device** _DEVICE_...
: 添加 CDI 设备，多个设备用逗号分隔

**--device-mode** _MODE_...
: 指定设备模式；当前支持 `passthru`，多个模式用逗号分隔

**--instance** _NAME_
: 指定容器实例名称，以便复用或标识实例

D-Bus 代理默认关闭（持久化配置中的 `dbus.session.enabled` 和 `dbus.system.enabled` 默认均为 `false`），此时直接挂载宿主机真实总线。

**--enable-dbus-proxy** _system,session_
: 为本次运行启用指定总线的 `xdg-dbus-proxy`，多个总线用逗号分隔，可用值为 `session` 和 `system`；覆盖持久化配置和 `--disable-dbus-proxy`

**--disable-dbus-proxy** _system,session_
: 为本次运行禁用指定总线的 `xdg-dbus-proxy` 并直接挂载宿主机真实总线，多个总线用逗号分隔，可用值为 `session` 和 `system`；同一总线不能同时出现在启用和禁用列表中

**--session-bus-policy** _ACTION:VALUE,..._
: 为本次运行设置会话总线代理策略，多个条目用逗号分隔；支持以下动作：
  - `see:NAME`、`talk:NAME`、`own:NAME`：授予查看、通信、拥有名称的权限
  - `call:NAME=RULE`、`broadcast:NAME=RULE`：授予调用或广播规则
  - `deny:NAME`：拒绝该名称的 `see`/`talk`/`own` 权限
  - `deny:see:NAME`、`deny:talk:NAME`、`deny:own:NAME`、`deny:call:NAME=RULE`、`deny:broadcast:NAME=RULE`：按类别拒绝
  仅在会话总线代理启用时生效，否则会被忽略并输出告警

**--system-bus-policy** _ACTION:VALUE,..._
: 为本次运行设置系统总线代理策略，语法与 `--session-bus-policy` 相同；仅在系统总线代理启用时生效，否则会被忽略并输出告警

**--dbus-verbose**
: 为会话总线和系统总线的 xdg-dbus-proxy 开启消息日志（传递 `--log`），日志写入 `$XDG_RUNTIME_DIR/linglong/dbus/<containerID 前 16 字节>/<session|system>.log` 并在启动后输出日志路径；覆盖运行配置中的 `verbose`（仅在对应总线代理启用时生效）

**--debug**
: 使用 gdbserver 启动应用

**--debug-listen** _ADDR_ [*:2345*]
: 指定 gdbserver 监听地址；必须与 `--debug` 一起使用

**--debug-debuginfod** _URLS_
: 指定调试时使用的 debuginfod URL；必须与 `--debug` 一起使用

**--debug-symbol-dir** _DIR_
: 指定 GDB 加载调试符号的目录；必须与 `--debug` 一起使用

## POSITIONAL ARGUMENTS

**APP** _TEXT_ _REQUIRED_
: 指定应用程序名

**COMMAND** _TEXT_...
: 在正在运行的沙盒中运行命令

## EXAMPLES

通过应用名运行应用程序：

```bash
ll-cli run org.deepin.demo
```

在容器中执行命令而不是运行应用程序：

```bash
ll-cli run org.deepin.demo bash
ll-cli run org.deepin.demo -- bash
ll-cli run org.deepin.demo -- bash -x /path/to/bash/script
```

仅为本次运行启用会话总线代理，并允许访问指定名称：

```bash
ll-cli run --enable-dbus-proxy=session \
  --session-bus-policy=see:org.freedesktop.Notifications org.deepin.demo
```

仅为本次运行启用系统总线代理，并允许访问指定名称：

```bash
ll-cli run --enable-dbus-proxy=system \
  --system-bus-policy=talk:org.freedesktop.NetworkManager org.deepin.demo
```

注意：最终合并后的 D-Bus 策略会写入 `RunContextConfig` 并参与容器 ID 计算；`--enable-dbus-proxy`/`--disable-dbus-proxy`、策略选项和 `--dbus-verbose` 会按最终策略生成新的容器 ID，从而新建容器；相同最终策略会复用已有容器，`--instance` 仍作为原实例标识保留。对应总线代理未启用时，策略选项会被忽略并输出告警，不会改变容器 ID。D-Bus 选项不会改变运行配置中的持久策略。新建的容器会在 `ll-cli ps` 中显示为同一应用的额外一行，可使用其 `containerID`（或前 12 位前缀）执行 `enter` / `kill`。

## SEE ALSO

**[ll-cli(1)](./ll-cli.md)**, **[ll-cli-ps(1)](./ps.md)**, **[ll-cli-enter(1)](./enter.md)**

## HISTORY

2023年，由 UnionTech Software Technology Co., Ltd. 开发
