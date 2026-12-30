---
description: "ll-builder-import - Import Linyaps layer or distribution UAB file to build repository"
---
% ll-builder-import 1

## NAME

ll-builder-import - Import Linyaps layer or distribution UAB file to build repository

## SYNOPSIS

**ll-builder import** [*options*] _file_

## DESCRIPTION

The `ll-builder import` command imports Linyaps layer files or distribution UAB files into the build repository. The format is detected from file content and structure, not from the file name extension; renaming a file, removing its extension, or using a wrong extension still imports it according to its actual content.

For distribution UAB files, the command verifies both digest layers and inner/outer metadata consistency, then imports every layer declared in `meta.layers` into the build repository. The command only imports layer contents declared in `meta.layers`; both digest layers are still verified. Executable UABX files are not supported and are rejected. For distribution UAB files, existing `channel:id/version/arch/module` entries are never overwritten; remove them with `ll-builder remove` first.

Files whose content cannot be recognized as either a layer or a distribution UAB are rejected with an error.

## OPTIONS

**-h, --help**
: Print help information and exit

**--help-all**
: Expand all help

**file** (required)
: Path to the layer or distribution UAB file to be imported

## EXAMPLES

Import layer file to build repository:

```bash
ll-builder import org.deepin.demo_binary.layer
```

Import distribution UAB file to build repository:

```bash
ll-builder import org.deepin.demo_1.0.0.0_x86_64_main.uab
```

Remove an existing reference before importing:

```bash
ll-builder remove main:org.deepin.demo/1.0.0.0/x86_64
ll-builder import org.deepin.demo_1.0.0.0_x86_64_main.uab
```

## SEE ALSO

**[ll-builder(1)](./ll-builder.md)**, **[ll-builder-export(1)](export.md)**, **[ll-builder-remove(1)](remove.md)**

## HISTORY

Developed in 2023 by UnionTech Software Technology Co., Ltd.
