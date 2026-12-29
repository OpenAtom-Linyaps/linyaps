---
description: "ll-cli-install - Install applications or runtimes"
---
% ll-cli-install 1

## NAME

ll\-cli\-install - Install applications or runtimes

## SYNOPSIS

**ll-cli install** [*options*] _app_

## DESCRIPTION

The `ll-cli install` command is used to install Linyaps applications. This command supports installing applications or runtimes through application names, .layer files, or .uab files.

An install by name searches only `main` when you omit the channel. For example, `ll-cli install org.example.App` is equivalent to `ll-cli install main:org.example.App`. A local file supplies its own channel.

Installing the same application from another channel asks you to confirm the switch, regardless of version. The new installation replaces the current one and receives future updates from the new channel. The `-y` flag confirms the switch automatically.

Adding a module also defaults to `main`. For an application installed from `beta`, use `ll-cli install beta:org.example.App --module=develop`. Adding a module never switches channels.

By default, `ll-cli install` removes only dependencies that become unused as a result of this installation or replacement. Run `ll-cli prune` to remove unused dependencies across the repository.

## OPTIONS

**-h, --help**
: Print help information and exit

**--help-all**
: Expand all help

**--module** _MODULE_
: Install specified module

**--repo** _REPO_
: Install from specified repository

**--force**
: Force installation of specified application version

**-y**
: Automatically answer yes to all questions

**--no-auto-prune**
: Do not automatically remove unused dependencies after installation

## POSITIONAL ARGUMENTS

**APP** _TEXT_ _REQUIRED_
: Specify application name, can also be .uab or .layer file

## EXAMPLES

Install application through application name:

```bash
ll-cli install org.deepin.demo
```

Install application through Linyaps .layer file:

```bash
ll-cli install demo_0.0.0.1_x86_64_binary.layer
```

Install application through Linyaps .uab file:

```bash
ll-cli install demo_x86_64_0.0.0.1_main.uab
```

Install specified module of application:

```bash
ll-cli install org.deepin.demo --module=binary
```

Install specified version of application:

```bash
ll-cli install org.deepin.demo/0.0.0.1
```

Install application through specific identifier:

```bash
ll-cli install stable:org.deepin.demo/0.0.0.1/x86_64
```

## SEE ALSO

**[ll-cli(1)](./ll-cli.md)**, **[ll-cli-uninstall(1)](uninstall.md)**, **[ll-cli-upgrade(1)](upgrade.md)**, **[ll-cli-list(1)](list.md)**

## HISTORY

Developed in 2023 by UnionTech Software Technology Co., Ltd.
