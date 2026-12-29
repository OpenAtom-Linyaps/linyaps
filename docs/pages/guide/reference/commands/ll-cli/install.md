---
description: "ll-cli-install - 安装应用程序或运行时"
---
% ll-cli-install 1

## NAME

ll\-cli\-install - 安装应用程序或运行时

## SYNOPSIS

**ll-cli install** [*options*] _app_

## DESCRIPTION

`ll-cli install` 命令用来安装如意玲珑应用。该命令支持通过应用名、.layer 文件或 .uab 文件安装应用程序或运行时。

按名称安装时，省略渠道只会查找 `main`。例如，`ll-cli install org.example.App` 等价于 `ll-cli install main:org.example.App`。从文件安装时使用包内声明的渠道。

安装其他渠道的同一应用会请求确认切换渠道，无论目标版本高低。确认后，新渠道的应用将替换当前应用，后续更新也将使用新渠道。使用 `-y` 会自动确认切换。

补装模块也默认使用 `main`。如果已安装的应用来自 `beta`，请使用 `ll-cli install beta:org.example.App --module=develop`。补装模块不会切换应用渠道。

默认只清理因本次安装或替换而不再需要的依赖。要清理整个仓库中未使用的依赖，请运行 `ll-cli prune`。

## OPTIONS

**-h, --help**
: 打印帮助信息并退出

**--help-all**
: 展开所有帮助

**--module** _MODULE_
: 安装指定模块

**--repo** _REPO_
: 从指定的仓库安装

**--force**
: 强制安装指定版本的应用程序

**-y**
: 自动对所有问题回答是

**--no-auto-prune**
: 安装后不自动清理未使用的依赖

## POSITIONAL ARGUMENTS

**APP** _TEXT_ _REQUIRED_
: 指定应用名，也可以是 .uab 或 .layer 文件

## EXAMPLES

通过应用名安装应用程序：

```bash
ll-cli install org.deepin.demo
```

通过如意玲珑.layer文件安装应用程序：

```bash
ll-cli install demo_0.0.0.1_x86_64_binary.layer
```

通过如意玲珑.uab文件安装应用程序：

```bash
ll-cli install demo_x86_64_0.0.0.1_main.uab
```

安装应用的指定模块：

```bash
ll-cli install org.deepin.demo --module=binary
```

安装应用的指定版本：

```bash
ll-cli install org.deepin.demo/0.0.0.1
```

通过特定标识安装应用程序：

```bash
ll-cli install stable:org.deepin.demo/0.0.0.1/x86_64
```

## SEE ALSO

**[ll-cli(1)](./ll-cli.md)**, **[ll-cli-uninstall(1)](uninstall.md)**, **[ll-cli-upgrade(1)](upgrade.md)**, **[ll-cli-list(1)](list.md)**

## HISTORY

2023年，由 UnionTech Software Technology Co., Ltd. 开发
