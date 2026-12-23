---
description: "ll-builder-repo - 显示和管理仓库"
---
% ll-builder-repo 1

## NAME

ll-builder-repo - 显示和管理仓库

## SYNOPSIS

**ll-builder repo** [*options*] _subcommand_

## DESCRIPTION

`ll-builder repo` 命令用于显示和管理如意玲珑仓库。

## OPTIONS

**-h, --help**
: 打印帮助信息并退出

**--help-all**
: 展开所有帮助

## SUBCOMMANDS

**show**
: 显示仓库信息

**add** _name_ _url_ [*options*]
: 添加新的仓库配置

**remove** _alias_
: 移除仓库配置

**update** _alias_ _url_
: 更新仓库 URL

**set-default** _alias_
: 设置默认仓库名称

**set-priority** _alias_ _priority_
: 设置仓库优先级

**enable-mirror** _alias_ [*options*]
: 启用仓库镜像

  **--region** _REGION_
  : 镜像区域代码，例如 CN、US。设置后会将该参数作为查询参数追加到 mirrorlist URL

**disable-mirror** _alias_
: 禁用仓库镜像

## EXAMPLES

显示仓库信息：

```bash
ll-builder repo show
```

添加新的仓库：

```bash
ll-builder repo add myrepo https://repo.example.com
```

添加仓库并设置别名：

```bash
ll-builder repo add myrepo https://repo.example.com --alias myalias
```

移除仓库：

```bash
ll-builder repo remove myalias
```

更新仓库 URL：

```bash
ll-builder repo update myalias https://new-repo.example.com
```

设置默认仓库：

```bash
ll-builder repo set-default myalias
```

设置仓库优先级：

```bash
ll-builder repo set-priority myalias 100
```

启用仓库镜像：

```bash
ll-builder repo enable-mirror myalias
```

指定区域启用仓库镜像：

```bash
ll-builder repo enable-mirror myalias --region CN
```

禁用仓库镜像：

```bash
ll-builder repo disable-mirror myalias
```

## SEE ALSO

**[ll-builder(1)](./ll-builder.md)**

## HISTORY

2023年，由 UnionTech Software Technology Co., Ltd. 开发
