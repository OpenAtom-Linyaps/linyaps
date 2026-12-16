---
description: "说明运行配置的位置、加载顺序、完整示例和字段含义"
---
<!--
SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.

SPDX-License-Identifier: LGPL-3.0-or-later
-->

# ll-cli 运行时配置

`ll-cli` 运行时配置用于调整应用运行行为或所在容器环境的配置，包括环境变量、挂载点、设备、扩展和桌面集成等。该功能面向熟悉容器与主机安全边界的高级用户和系统管理员。

运行时配置可以把主机文件、目录或设备暴露给容器环境。写入配置前应确认来源可信，并只授予应用必需的访问范围。配置变更只对之后运行的程序生效，测试变更前应先退出已有应用实例。

本页描述的运行时配置只由 `ll-cli run` 加载。`ll-builder run` 以及 `ll-builder` 内部使用的辅助容器不会读取这些配置，只使用内置默认 D-Bus 策略、项目 `permissions.dbus` 和扩展 `permissions.dbus`，详见 [ll-builder-run(1)](../reference/commands/ll-builder/run.md)。

## 配置位置

`ll-cli run <appid>` 会读取系统级和用户级配置。标准安装中的路径如下：

| 级别 | 全局配置目录 | 单个应用配置目录 |
| --- | --- | --- |
| 系统级 | `/etc/linglong/` | `/etc/linglong/apps/<appid>/` |
| 用户级 | `$XDG_CONFIG_HOME/linglong/` | `$XDG_CONFIG_HOME/linglong/apps/<appid>/` |

如果未设置或设置了空的 `XDG_CONFIG_HOME`，用户级目录为 `$HOME/.config/linglong/`。

每个目录支持一个主配置文件和一组 drop-in 文件：

```text
linglong/
├── config.json
├── config.d/
│   ├── 10-device.json
│   └── 50-local.json
└── apps/
    └── org.example.demo/
        ├── config.json
        └── config.d/
            ├── 20-mount.json
            └── 90-user.json
```

主配置文件不是必需的，可以只创建 `config.d/`。drop-in 必须是 `config.d` 的直接子文件，并以 `.json` 结尾，其他文件会被忽略，文件名按字典序排序。

## 加载和生效顺序

运行应用时，`ll-cli` 按以下顺序加载配置，越靠后的配置优先级越高：

| 顺序 | 配置 |
| --- | --- |
| 1 | 系统级全局 `config.json` |
| 2 | 系统级全局 `config.d/*.json`，按文件名升序 |
| 3 | 系统级应用 `apps/<appid>/config.json` |
| 4 | 系统级应用 `apps/<appid>/config.d/*.json`，按文件名升序 |
| 5 | 用户级全局 `config.json` |
| 6 | 用户级全局 `config.d/*.json`，按文件名升序 |
| 7 | 用户级应用 `apps/<appid>/config.json` |
| 8 | 用户级应用 `apps/<appid>/config.d/*.json`，按文件名升序 |
| 9 | `--instance <name>` 选中的实例配置 |

应用目录中的 `<appid>` 应与 `ll-cli run` 使用的应用 ID 一致，例如 `org.deepin.calculator`。

任意一个已发现的 JSON 文件无法读取、语法错误、字段类型错误或包含无效枚举值时，本次运行会失败，而不是跳过该文件。配置文件修改后可以使用 `jq empty <file>` 先检查 JSON 语法。

系统级配置先于用户级配置加载。运行时配置适合提供默认值和本机定制，不应被当作限制用户权限的强制安全策略。每个字段的合并、覆盖和命令行优先级在下文对应字段中说明。

## 完整配置示例

配置文件必须是 JSON。所有顶层字段都是可选的。以下示例展示当前支持的全部字段：

```json
{
  "env": {
    "EXAMPLE_MODE": "desktop",
    "HTTP_PROXY": "http://127.0.0.1:7890"
  },
  "disable_xdp": false,
  "enable_pipewire": true,
  "device_mode": [
    "passthru"
  ],
  "devices": [
    "vendor.example/device=gpu0"
  ],
  "mounts": [
    {
      "source": "/srv/example-data",
      "destination": "/data",
      "type": "bind",
      "options": [
        "rbind",
        "ro"
      ],
      "src_type": "dir"
    }
  ],
  "ext_defs": {
    "org.deepin.runtime.dtk/23.1.0": [
      {
        "name": "org.example.runtime.extension",
        "version": "23.1.0",
        "directory": "/opt/extensions/org.example.runtime.extension",
        "allow_env": {
          "LD_LIBRARY_PATH": ""
        }
      }
    ]
  },
  "dbus": {
    "session": {
      "enabled": true,
      "strict": false,
      "filter": true,
      "verbose": false,
      "see": [
        "org.freedesktop.Notifications"
      ],
      "talk": [
        "org.freedesktop.portal.Desktop"
      ],
      "own": [
        "org.example.demo"
      ],
      "deny": {
        "talk": [
          "org.freedesktop.portal.Settings"
        ]
      }
    },
    "system": {
      "enabled": true,
      "talk": [
        "org.freedesktop.NetworkManager"
      ]
    }
  },
  "instances": {
    "development": {
      "env": {
        "EXAMPLE_DEBUG": "1"
      },
      "mounts": [
        {
          "source": "/home/user/example-source",
          "destination": "/workspace",
          "type": "bind",
          "options": [
            "rbind",
            "rw"
          ],
          "src_type": "dir"
        }
      ]
    }
  }
}
```

这个示例仅用于展示格式。主机路径、设备标识、扩展 ID 和版本必须替换为本机实际存在的值。JSON 字符串不会进行 shell 展开，因此不要在路径中使用 `~`、`$HOME` 或 `${HOME}`。

## 字段说明

### `env`

类型：对象，值必须是字符串。

为容器进程设置环境变量。不同名称的变量会合并，后加载配置中的同名键覆盖先加载配置；`ll-cli run --env KEY=VALUE` 又会覆盖配置文件中的同名键。

空对象 `{}` 不会删除已经定义的变量。要撤销变量，应修改或移除定义它的较早配置文件，或者在后续配置中将其设为所需的新字符串值。

```json
{
  "env": {
    "LANG": "zh_CN.UTF-8",
    "EXAMPLE_FEATURE": "enabled"
  }
}
```

### `disable_xdp`

类型：布尔值。

控制沙箱中的 XDG Desktop Portal 集成：

- `false`：尝试启用 Portal 集成。
- `true`：禁用 Portal 集成。

后加载配置中明确设置的值覆盖先加载配置；省略该字段不会改变已有值。命令行的 `--enable-xdp` 或 `--disable-xdp` 优先于所有配置文件。如果应用 ID 不符合 Portal ID 规则，`ll-cli` 可能自动禁用集成，除非显式使用 `--enable-xdp`。

### `enable_pipewire`

类型：布尔值。

设为 `true` 时，将当前用户的 PipeWire socket 挂载到容器，以便应用使用音视频服务；设为 `false` 时不启用该额外挂载。

后加载配置中明确设置的值覆盖先加载配置；省略该字段不会改变已有值。命令行 `--enable-pipewire` 最后应用，可以覆盖配置并显式启用；当前命令行没有对应的显式禁用参数。

### `device_mode`

类型：字符串数组。

设置设备访问模式。当前唯一支持的值是：

- `"passthru"`：把主机设备目录传递给容器，而不是只挂载默认设备节点。

多个配置文件中的值按加载顺序追加且不去重。空列表 `[]` 不会清除之前的值；要撤销透传模式，应修改或移除加入 `"passthru"` 的较早配置。

### `devices`

类型：数组，元素可以是字符串或对象。

选择通过 CDI（Container Device Interface）加入容器的设备。字符串使用完整设备引用 `<kind>=<name>`；对象通过 `name` 指定完整设备引用，并通过 `spec` 绑定规范文件。`spec` 可以是绝对路径，也可以相对于声明该项的配置文件所在目录。

例如：

```json
{
  "devices": [
    "nvidia.com/gpu=gpu0",
    {
      "name": "vendor.example/gpu=render",
      "spec": "/etc/cdi/vendor.yaml"
    }
  ]
}
```

字符串引用的设备必须存在于 `ll-cli` 能发现的 CDI 规范中；对象引用的设备必须存在于指定文件中，否则运行会失败。

多个普通配置文件中的列表按加载顺序追加，合并阶段不去重。空列表 `[]` 不会清除之前加入的设备；要撤销这些设备，应修改或移除定义它们的较早配置。要通过空列表禁用自动启用项，需要最终合并后的普通配置显式包含 `"devices": []`；此时未指定命令行设备就不会选择任何 CDI 设备。

普通配置中非空的设备列表与 `ll-cdi-drv` 自动启用项合并，普通配置中的同名项优先。合并后的普通配置没有 `devices` 字段时，使用自动启用项。若命令行提供了 `--device`，则使用整组命令行设备，覆盖普通配置和自动启用项。完整选择规则见 [CDI 适配指南](../reference/cdi_driver.md)。

### `mounts`

类型：挂载对象数组。

每个挂载对象支持：

| 字段 | 必需 | 类型 | 说明 |
| --- | --- | --- | --- |
| `source` | 是 | 字符串 | 主机上的源路径 |
| `destination` | 是 | 字符串 | 容器内的目标路径，推荐使用绝对路径 |
| `type` | 是 | 字符串 | OCI 挂载类型 |
| `options` | 否 | 字符串数组 | OCI 挂载选项，例如 `"bind"`、`"rbind"`、`"ro"`、`"rw"` |

多个配置文件中的挂载按加载顺序追加。空列表 `[]` 不会清除之前的挂载，同一 `destination` 的挂载也不会在合并阶段相互覆盖或去重；要撤销挂载，应修改或移除定义它的较早配置。当前没有直接添加这些持久挂载的 `ll-cli run` 命令行参数。

### `ext_defs`

类型：对象。键是需要扩展的 Base、Runtime 或应用引用，值是扩展定义数组。

目标键可以是应用 ID，也可以带版本，例如 `org.deepin.runtime.dtk/23.1.0`。只有与实际运行组件 ID 和版本匹配的定义才会参与扩展解析。

每个扩展定义支持：

| 字段 | 必需 | 类型 | 说明 |
| --- | --- | --- | --- |
| `name` | 是 | 字符串 | 已安装扩展包的 ID |
| `version` | 是 | 字符串 | 要解析的扩展版本；空字符串表示不限定版本 |
| `directory` | 是 | 字符串 | 扩展在容器中的挂载目录 |
| `allow_env` | 否 | 字符串对象 | 允许扩展修改的环境变量及其默认原值 |

未设置 `allow_env` 时，扩展声明的所有环境变量都可以生效。设置后，它同时充当白名单：未列出的变量会被忽略。映射值在原环境变量为空时作为扩展替换 `$ORIGIN` 的默认值。

不同目标键会合并。同一目标键在多个配置中出现时，其扩展定义按加载顺序追加，而不是按 `name` 覆盖或去重；空数组 `[]` 不会清除之前加入的定义。要撤销定义，应修改或移除较早配置。命令行 `--extensions` 指定的扩展会在运行时额外加入，不会删除 `ext_defs` 中匹配的定义。未安装的可选扩展会被跳过。

### `dbus`

类型：对象。为本次运行配置基于 `xdg-dbus-proxy` 的 D-Bus 代理访问策略，包含可选的 `session`（会话总线）和 `system`（系统总线）两个子对象。

每个子对象支持以下字段：

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `enabled` | 布尔值 | 默认 `false`。设为 `true` 时启用 `xdg-dbus-proxy` 并应用该总线的访问策略；为 `false` 时不启动代理，直接挂载宿主机真实总线 |
| `strict` | 布尔值 | 默认 `false`。代理启动失败时是否直接报错；为 `false` 时记录告警并回退为直接挂载真实总线 |
| `filter` | 布尔值 | 默认 `true`。为 `false` 时不向代理传递 `--filter`，并输出告警；此时不进行名称过滤，`verbose` 也不会产生消息级过滤日志 |
| `verbose` | 布尔值 | 默认 `false`。为 `true` 时向代理传递 `--log`，并将代理 stdout/stderr 重定向到日志文件 |
| `address` | 字符串 | 上游总线地址，采用 `unix:path=...` 形式；为空时使用宿主环境变量中的地址，系统总线再回退到 `unix:path=/var/run/dbus/system_bus_socket` |
| `see` / `talk` / `own` | 字符串数组 | 允许应用查看、通信或拥有的总线名称 |
| `call` / `broadcast` | 字符串数组 | 调用或广播规则，格式为 `NAME=RULE` |
| `deny` | 对象 | 包含 `see`/`talk`/`own`/`call`/`broadcast` 数组，在所有授权合并完成后按名称级或规则级语义移除对应条目（见下文） |
| `extra_args` | 字符串数组 | 追加到 `xdg-dbus-proxy` 命令行的额外参数，按出现顺序追加且不去重 |

`session` 和 `system` 的 `enabled` 默认均为 `false`，因此默认不启动 `xdg-dbus-proxy`，而是在对应总线 socket 可用时直接挂载宿主机真实会话总线和系统总线；此时代理策略、`deny`、`verbose` 等字段不生效。默认关闭，可以在持久化配置中将对应总线显式设置为 `"enabled": true`，也可以用命令行 `--enable-dbus-proxy=session,system` / `--disable-dbus-proxy=session,system` 临时覆盖本次运行的开关；`--session-bus-policy` / `--system-bus-policy` 和 `--dbus-verbose` 不会改变这个开关。代理关闭时，命令行传入的其他 D-Bus 选项会被忽略并输出告警，且不会因此改变容器 ID 或创建新容器。

启用代理时，默认策略以当前应用 ID `<appid>` 为基准：会话总线默认允许 `own` `<appid>`、`<appid>.*`、`org.mpris.MediaPlayer2.<appid>`，默认允许 `talk` `<appid>`、`<appid>.*`、`org.freedesktop.portal.*`；`see`、`call`、`broadcast` 默认均为空。系统总线默认没有任何授权，因此即使启用了系统总线代理也不会挂载系统总线或设置 `DBUS_SYSTEM_BUS_ADDRESS`；只有显式添加系统总线授权时才按需暴露，仅设置 `address` 而没有授权仍不会暴露。应用包在 `permissions.dbus` 中声明的权限只作为授权基线，不能设置 `enabled`、`strict`、`filter`、`verbose`、`address`、`deny` 或 `extra_args`，详见 [玲珑应用打包规范](../building/linyaps_package_spec.md)。

运行配置、应用权限与命令行选项的合并顺序固定如下（越靠后优先级越高）：

1. 内置默认策略（基于 `<appid>` 的默认授权）
2. 目标应用层 `info.json` 的 `permissions.dbus`
3. 扩展层的 `permissions.dbus`
4. 四级运行配置及 `--instance` 选中的实例配置（系统全局 → 系统应用 → 用户全局 → 用户应用 → 实例）
5. 命令行 `--enable-dbus-proxy`/`--disable-dbus-proxy` → `--session-bus-policy`/`--system-bus-policy` 中的策略项 → `--dbus-verbose`

标量字段（`enabled`、`strict`、`filter`、`verbose`、`address`）由后加载的配置覆盖；同一总线同一类别的授权按首次出现顺序去重并集；`extra_args` 按出现顺序追加。`deny` 条目（包括命令行 `--no-*`）在所有授权合并完成后才应用。`see`、`talk`、`own` 是总线名称列表，拒绝条目先删除完全相等的名称，并按基名做双向通配符删除：拒绝 `org.example.App` 会同时移除授权 `org.example.App.*`，拒绝 `org.example.App.*` 会同时移除精确授权 `org.example.App`；如果拒绝条目是通配符授权的子项（例如拒绝 `org.example.Demo`、授权 `org.example.*`），由于 `xdg-dbus-proxy` 不支持否定规则，会保留通配符授权并输出告警说明该拒绝未精确生效。`call`、`broadcast` 是 `NAME=RULE` 规则列表，拒绝条目只按完整 `NAME=RULE` 字符串精确匹配删除，不做基名或部分匹配；例如拒绝 `org.example=org.example.Interface.Method@/org/example` 不会移除通配符规则授权 `org.example.*=*`，若有同名或通配符重叠的授权残留则输出告警并保留授权。

代理的 socket 位于 `$XDG_RUNTIME_DIR/linglong/dbus/<containerID 前 16 字节>/<session|system>`，目录权限为 `0700`；`XDG_RUNTIME_DIR` 缺失或为空时使用 `common::xdg::getXDGRuntimeDir()` 的回退目录 `/tmp/linglong-runtime-$UID`。容器中只挂载对应的单个 socket 文件，并设置 `DBUS_SESSION_BUS_ADDRESS` 或 `DBUS_SYSTEM_BUS_ADDRESS` 为容器内路径。socket 路径长度必须小于 108 字节，超长时直接报错，不截断也不回退。

当 `verbose` 为 `true` 时，代理日志写入 `$XDG_RUNTIME_DIR/linglong/dbus/<containerID 前 16 字节>/<session|system>.log`（权限 `0600`），并在就绪后通过 info 日志输出该路径。日志路径和 socket 目录随容器 ID 隔离。命令行 `--dbus-verbose` 会将 session 和 system 的 `verbose` 同时设为 `true`，覆盖运行配置中的值。

在运行配置中设置 `dbus` 只影响之后新建的容器；复用已有容器时保持原有代理策略。最终合并后的 D-Bus 策略会写入 `RunContextConfig` 并参与容器 ID 计算；因此持久化配置、应用/扩展权限或有效的命令行 D-Bus 选项导致最终策略变化时，容器 ID 会随之变化并创建新容器，相同策略则复用已有容器。`--instance` 始终作为原实例标识保留，不会被 D-Bus 选项替换。代理未启用时，其他 D-Bus 选项会被忽略并输出告警，也不会影响容器 ID。具体选项见 [ll-cli-run(1)](../reference/commands/ll-cli/run.md)。

### `instances`

类型：对象。键是实例名称，值仍是一个运行时配置对象，支持本页列出的全部顶层字段。

不同实例名称会合并。同名实例分散在多个主配置和 drop-in 中时，其内部字段按照各字段自己的规则递归合并。空对象 `{}` 不会清除较早定义的实例。

实例用于为同一应用准备不同运行方案：

```json
{
  "env": {
    "MODE": "normal"
  },
  "instances": {
    "development": {
      "env": {
        "MODE": "debug"
      },
      "enable_pipewire": true
    }
  }
}
```

普通运行使用 `"MODE": "normal"`：

```bash
ll-cli run org.example.demo
```

指定 `--instance <name>` 时，会先完成系统级与用户级配置合并，再把对应实例的配置合并到结果末尾。因此实例中的标量和同名环境变量具有最高的配置文件优先级，列表则继续追加。选择实例后，示例中的 `MODE` 变为 `debug`：

```bash
ll-cli run --instance development org.example.demo
```

## 最小示例

只为一个应用增加只读目录挂载时，可创建：

```bash
mkdir -p "${XDG_CONFIG_HOME:-$HOME/.config}/linglong/apps/org.example.demo/config.d"
```

然后写入 `50-data.json`：

```json
{
  "mounts": [
    {
      "source": "/srv/example-data",
      "destination": "/data",
      "type": "bind",
      "options": [
        "rbind",
        "ro"
      ]
    }
  ]
}
```

退出已有实例后重新运行应用：

```bash
ll-cli run org.example.demo
```
