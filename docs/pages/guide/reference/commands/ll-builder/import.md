---
description: "ll-builder-import - 导入如意玲珑 layer 或分发型 UAB 文件到构建仓库"
---
% ll-builder-import 1

## NAME

ll-builder-import - 导入如意玲珑 layer 或分发型 UAB 文件到构建仓库

## SYNOPSIS

**ll-builder import** [*options*] _file_

## DESCRIPTION

`ll-builder import` 命令用于导入如意玲珑 layer 文件或分发型 UAB 文件到构建仓库。命令根据文件内容与结构识别格式，不依赖文件名后缀；同一文件改名、去掉后缀或使用错误后缀后仍按实际内容导入。

对于分发型 UAB（distribution UAB），导入前会执行双层摘要校验与元数据一致性校验，并把 UAB 中 `meta.layers` 声明的全部 layer 导入构建仓库。导入只写入 `meta.layers` 声明的 layer 内容；双层摘要校验仍会执行。执行型 UABX 不受支持，会被明确拒绝。分发型 UAB 中同一 `channel:id/version/arch/module` 已存在于构建仓库时不会覆盖，需先使用 `ll-builder remove` 移除。

无法按内容识别为 layer 或分发型 UAB 的文件会报错并拒绝导入。

## OPTIONS

**-h, --help**
: 打印帮助信息并退出

**--help-all**
: 展开所有帮助

**file** (必需)
: 要导入的 layer 或分发型 UAB 文件路径

## EXAMPLES

导入 layer 文件到构建仓库：

```bash
ll-builder import org.deepin.demo_binary.layer
```

导入分发型 UAB 文件到构建仓库：

```bash
ll-builder import org.deepin.demo_1.0.0.0_x86_64_main.uab
```

若构建仓库中已存在相同引用，先移除再导入：

```bash
ll-builder remove main:org.deepin.demo/1.0.0.0/x86_64
ll-builder import org.deepin.demo_1.0.0.0_x86_64_main.uab
```

## SEE ALSO

**[ll-builder(1)](./ll-builder.md)**, **[ll-builder-export(1)](export.md)**, **[ll-builder-remove(1)](remove.md)**

## HISTORY

2023年，由 UnionTech Software Technology Co., Ltd. 开发
