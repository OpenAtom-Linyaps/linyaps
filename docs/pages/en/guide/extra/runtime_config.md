---
description: "Run configuration location, load order, a full example, and the meaning of each field"
---
<!--
SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.

SPDX-License-Identifier: LGPL-3.0-or-later
-->

# ll-cli Runtime Configuration

The `ll-cli` runtime configuration adjusts application behavior and the container environment, including environment variables, mounts, devices, extensions, and desktop integration. It is intended for advanced users and system administrators who understand container and host security boundaries.

A runtime configuration can expose host files, directories, or devices to a container. Before writing one, verify that the source is trusted and grant only the access the application requires. Changes affect only programs launched afterward; exit existing application instances before testing a change.

This page describes runtime configuration loaded only by `ll-cli run`. `ll-builder run` and the helper containers used internally by `ll-builder` do not read these configurations; they use only the built-in default D-Bus policy plus project and extension `permissions.dbus`. See [ll-builder-run(1)](../reference/commands/ll-builder/run.md) for details.

## Configuration Locations

`ll-cli run <appid>` reads system-level and user-level configurations. A standard installation uses these paths:

| Level | Global configuration directory | Per-application configuration directory |
| --- | --- | --- |
| System | `/etc/linglong/` | `/etc/linglong/apps/<appid>/` |
| User | `$XDG_CONFIG_HOME/linglong/` | `$XDG_CONFIG_HOME/linglong/apps/<appid>/` |

If `XDG_CONFIG_HOME` is unset or empty, the user-level directory is `$HOME/.config/linglong/`.

Each directory supports one main configuration file and a set of drop-in files:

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

The main file is optional; you may create only `config.d/`. A drop-in must be an immediate child of `config.d/` and have a `.json` extension. Other files are ignored. File names are sorted lexicographically.

## Loading and Precedence

When an application runs, `ll-cli` loads configuration in the following order. Later entries have higher priority:

| Order | Configuration |
| --- | --- |
| 1 | System-wide global `config.json` |
| 2 | System-wide global `config.d/*.json`, in ascending file-name order |
| 3 | System application `apps/<appid>/config.json` |
| 4 | System application `apps/<appid>/config.d/*.json`, in ascending file-name order |
| 5 | User-wide global `config.json` |
| 6 | User-wide global `config.d/*.json`, in ascending file-name order |
| 7 | User application `apps/<appid>/config.json` |
| 8 | User application `apps/<appid>/config.d/*.json`, in ascending file-name order |
| 9 | Instance configuration selected by `--instance <name>` |

`<appid>` in an application directory must match the application ID passed to `ll-cli run`, for example `org.deepin.calculator`.

If any discovered JSON file is unreadable, has invalid syntax, uses an incorrect field type, or contains an invalid enum value, the run fails instead of skipping that file. After changing a configuration, check its JSON syntax with `jq empty <file>`.

System-level configuration is loaded before user-level configuration. Runtime configuration is suitable for defaults and machine-specific customization; it must not be treated as a mandatory policy for restricting user privileges. Merge behavior, override behavior, and command-line precedence are described under each field below.

## Complete Example

Configuration files must be JSON. Every top-level field is optional. This example shows all currently supported fields:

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

This example demonstrates the format only. Replace host paths, device identifiers, extension IDs, and versions with values that exist on the local machine. JSON strings are not expanded by a shell, so do not use `~`, `$HOME`, or `${HOME}` in paths.

## Field Reference

### `env`

Type: object; values must be strings.

Sets environment variables for container processes. Variables with different names are merged; a key in a later configuration overrides the same key in an earlier one. `ll-cli run --env KEY=VALUE` overrides a key of the same name from configuration files.

An empty object, `{}`, does not remove previously defined variables. To remove a variable, change or remove the earlier file that defines it, or set it to the desired new string in a later configuration.

```json
{
  "env": {
    "LANG": "zh_CN.UTF-8",
    "EXAMPLE_FEATURE": "enabled"
  }
}
```

### `disable_xdp`

Type: Boolean.

Controls XDG Desktop Portal integration in the sandbox:

- `false`: Attempt to enable Portal integration.
- `true`: Disable Portal integration.

An explicit value in a later configuration overrides an earlier value; omitting the field leaves the existing value unchanged. Command-line `--enable-xdp` or `--disable-xdp` takes precedence over every configuration file. If the application ID does not comply with Portal ID rules, `ll-cli` may disable integration automatically unless `--enable-xdp` is used explicitly.

### `enable_pipewire`

Type: Boolean.

When `true`, mounts the current user's PipeWire socket in the container so the application can use audio and video services. When `false`, this additional mount is not enabled.

An explicit value in a later configuration overrides an earlier value; omitting the field leaves the existing value unchanged. Command-line `--enable-pipewire` is applied last and can explicitly enable the feature. There is currently no corresponding command-line option to disable it explicitly.

### `device_mode`

Type: array of strings.

Sets device access modes. The only currently supported value is:

- `"passthru"`: Pass the host device directory through to the container instead of mounting only the default device nodes.

Values from multiple configuration files are appended in loading order without deduplication. An empty array, `[]`, does not clear earlier values. To remove passthrough mode, change or remove the earlier configuration that added `"passthru"`.

### `devices`

Type: array of strings or objects.

Selects devices to add to the container through CDI (Container Device Interface). A string uses the qualified reference `<kind>=<name>`. An object uses `name` for the qualified reference and `spec` to bind a specification file. `spec` can be absolute or relative to the directory containing the configuration file that declares the entry.

For example:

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

A string reference must exist in a CDI specification discoverable by `ll-cli`. An object reference must exist in its specified file, or the run fails.

Lists from ordinary configuration files append in loading order without deduplication during merging. An empty array, `[]`, does not clear devices added earlier; remove or change the earlier configuration to withdraw them. To disable generated defaults with an empty list, the final merged ordinary configuration must explicitly contain `"devices": []`. Without command-line devices, this selects no CDI devices.

A nonempty ordinary device list merges with defaults generated by `ll-cdi-drv`, with ordinary entries taking priority for the same qualified name. If the merged ordinary configuration has no `devices` field, generated defaults are used. When `--device` is supplied, the entire command-line device list overrides both ordinary configuration and generated defaults. See the [CDI integration guide](../reference/cdi_driver.md) for the complete selection rules.

### `mounts`

Type: array of mount objects.

Each mount object supports:

| Field | Required | Type | Description |
| --- | --- | --- | --- |
| `source` | Yes | String | Source path on the host |
| `destination` | Yes | String | Destination path in the container; an absolute path is recommended |
| `type` | Yes | String | OCI mount type |
| `options` | No | Array of strings | OCI mount options such as `"bind"`, `"rbind"`, `"ro"`, and `"rw"` |

Mounts from multiple configuration files are appended in loading order. An empty array, `[]`, does not clear earlier mounts, and mounts with the same `destination` are not overridden or deduplicated during merging. To remove a mount, change or remove the earlier configuration that defines it. `ll-cli run` currently has no option for adding these persistent mounts directly.

### `ext_defs`

Type: object. Each key is a Base, Runtime, or application reference to extend, and its value is an array of extension definitions.

A target key can be an application ID or include a version, such as `org.deepin.runtime.dtk/23.1.0`. Only definitions matching the ID and version of an actual runtime component participate in extension resolution.

Each extension definition supports:

| Field | Required | Type | Description |
| --- | --- | --- | --- |
| `name` | Yes | String | ID of an installed extension package |
| `version` | Yes | String | Extension version to resolve; an empty string allows any version |
| `directory` | Yes | String | Directory where the extension is mounted in the container |
| `allow_env` | No | Object of strings | Environment variables the extension may modify and their original default values |

If `allow_env` is absent, every environment variable declared by the extension can take effect. If present, it also serves as an allowlist: variables not listed are ignored. When the original environment variable is empty, the mapped value acts as the extension's default when replacing `$ORIGIN`.

Different target keys are merged. If the same target key appears in multiple configurations, its extension definitions are appended in loading order, not overridden or deduplicated by `name`. An empty array, `[]`, does not clear definitions added earlier. To remove a definition, change or remove the earlier configuration. Extensions specified with command-line `--extensions` are added at runtime and do not remove matching definitions from `ext_defs`. Optional extensions that are not installed are skipped.

### `dbus`

Type: object. Configures the `xdg-dbus-proxy`-based D-Bus access policy for this run. It may contain a `session` (session bus) and/or a `system` (system bus) object.

Each bus object supports the following fields:

| Field | Type | Description |
| --- | --- | --- |
| `enabled` | Boolean | Defaults to `false`. Set to `true` to enable `xdg-dbus-proxy` and apply this bus policy; when `false`, the proxy is not started and the host's real bus is mounted directly. |
| `strict` | Boolean | Defaults to `false`. Whether a proxy startup failure is an error; when `false`, a warning is logged and the bus falls back to a direct mount. |
| `filter` | Boolean | Defaults to `true`. When `false`, `--filter` is not passed to the proxy and a warning is logged; name filtering does not happen and `verbose` does not produce message-level filter logs. |
| `verbose` | Boolean | Defaults to `false`. When `true`, `--log` is passed to the proxy and the proxy's stdout/stderr is redirected to a log file. |
| `address` | String | Upstream bus address in `unix:path=...` form. When empty, the host environment variable is used; the system bus then falls back to `unix:path=/var/run/dbus/system_bus_socket`. |
| `see` / `talk` / `own` | Array of strings | Bus names the application may see, talk to, or own. |
| `call` / `broadcast` | Array of strings | Call or broadcast rules in `NAME=RULE` form. |
| `deny` | Object | Contains `see`/`talk`/`own`/`call`/`broadcast` arrays whose entries are removed by name-level or rule-level semantics after all grants are merged (see below). |
| `extra_args` | Array of strings | Extra arguments appended to the `xdg-dbus-proxy` command line in order, without deduplication. |

`enabled` defaults to `false` for both `session` and `system`, so no `xdg-dbus-proxy` is started by default. Instead, the host's real session and system buses are mounted directly when the corresponding bus sockets are available; proxy grants, `deny`, `verbose`, and other proxy fields have no effect in this mode. The proxy is disabled by default. Persistent configuration can explicitly enable a bus with `"enabled": true`, and `--enable-dbus-proxy=session,system` / `--disable-dbus-proxy=session,system` can temporarily override the switch for the current run; `--session-bus-policy` / `--system-bus-policy` and `--dbus-verbose` do not change this switch. When the proxy is disabled, other D-Bus command-line options are ignored with a warning, and specifying them does not change the container identity or create a new container.

When the proxy is enabled, the built-in defaults are based on the target application ID `<appid>`: the session bus grants `own` for `<appid>`, `<appid>.*`, and `org.mpris.MediaPlayer2.<appid>`, and `talk` for `<appid>`, `<appid>.*`, and `org.freedesktop.portal.*`; `see`, `call`, and `broadcast` are empty by default. The system bus has no default grants, so even with the system proxy enabled nothing is mounted for it and `DBUS_SYSTEM_BUS_ADDRESS` is not set unless system grants are explicitly configured; setting a system `address` without grants still does not expose the bus. Permissions declared by an application package under `permissions.dbus` are grants only; they cannot set `enabled`, `strict`, `filter`, `verbose`, `address`, `deny`, or `extra_args`. See the [Linyaps package specification](../building/linyaps_package_spec.md) for details.

Configuration, application permissions, and command-line options are merged in this fixed order (later entries have higher priority):

1. Built-in default policy (grants based on `<appid>`)
2. `permissions.dbus` from the target application layer's `info.json`
3. `permissions.dbus` from extension layers
4. The four runtime configuration levels and the instance selected by `--instance` (system-wide → system application → user-wide → user application → instance)
5. Command-line `--enable-dbus-proxy`/`--disable-dbus-proxy` → policy entries in `--session-bus-policy`/`--system-bus-policy` → `--dbus-verbose`

Scalar fields (`enabled`, `strict`, `filter`, `verbose`, `address`) are overridden by later configurations. Grants for the same bus and category are unioned and deduplicated in first-seen order, while `extra_args` are appended in order. `deny` entries (including command-line `--no-*`) are applied after all grants are merged. `see`, `talk`, and `own` are bus name lists: a deny entry removes exact matching names and also performs base-name wildcard deletion in both directions; denying `org.example.App` also removes the `org.example.App.*` grant, and denying `org.example.App.*` also removes the exact `org.example.App` grant. If a deny entry is a child of a wildcard grant (for example denying `org.example.Demo` while granting `org.example.*`), the wildcard grant is kept and a warning is logged that the deny cannot be applied precisely, because `xdg-dbus-proxy` has no negation rules. `call` and `broadcast` are `NAME=RULE` rule lists: a deny entry removes only grants whose complete `NAME=RULE` string is exactly equal, without base-name or partial matching. For example, denying `org.example=org.example.Interface.Method@/org/example` does not remove the wildcard rule grant `org.example.*=*`; if a remaining grant shares a name or wildcard overlap with the deny, a warning is logged and the grant is kept.

The proxy socket is located at `$XDG_RUNTIME_DIR/linglong/dbus/<first 16 bytes of containerID>/<session|system>` with directory mode `0700`; when `XDG_RUNTIME_DIR` is missing or empty, the fallback directory `/tmp/linglong-runtime-$UID` from `common::xdg::getXDGRuntimeDir()` is used. Only the single socket file is mounted into the container, and `DBUS_SESSION_BUS_ADDRESS` or `DBUS_SYSTEM_BUS_ADDRESS` is set to the in-container path. The socket path must be shorter than 108 bytes; longer paths fail with an error instead of being truncated or falling back.

When `verbose` is `true`, proxy logs are written to `$XDG_RUNTIME_DIR/linglong/dbus/<first 16 bytes of containerID>/<session|system>.log` (mode `0600`), and the path is logged via an info message after the proxy becomes ready. Socket directories and log paths are isolated per container ID. The command-line `--dbus-verbose` sets `verbose` to `true` for both session and system buses, overriding the runtime configuration.

The final merged D-Bus policy is written into `RunContextConfig` and participates in container ID calculation. When persistent configuration, application/extension permissions, or effective command-line D-Bus options change the final policy, the container ID changes and a new container is created; the same policy reuses an existing container. `--instance` always remains the instance identifier and is no longer replaced by D-Bus options. When the proxy is not enabled, other D-Bus options are ignored with a warning and do not affect container identity. See [ll-cli-run(1)](../reference/commands/ll-cli/run.md) for the options.

### `instances`

Type: object. Each key is an instance name, and each value is another runtime configuration object supporting every top-level field on this page.

Different instance names are merged. If an instance with the same name is spread across multiple main files and drop-ins, its fields are merged recursively according to the rules for each field. An empty object, `{}`, does not clear an instance defined earlier.

Instances provide different runtime profiles for one application:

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

A normal run uses `"MODE": "normal"`:

```bash
ll-cli run org.example.demo
```

With `--instance <name>`, system-level and user-level configuration is merged first, then the selected instance configuration is merged at the end. Scalars and environment variables with the same name in the instance therefore have the highest configuration-file priority, while lists continue to be appended. After selecting the instance, `MODE` in the example becomes `debug`:

```bash
ll-cli run --instance development org.example.demo
```

## Minimal Example

To add a read-only directory mount for one application, create:

```bash
mkdir -p "${XDG_CONFIG_HOME:-$HOME/.config}/linglong/apps/org.example.demo/config.d"
```

Then write `50-data.json`:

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

Exit existing instances, then launch the application again:

```bash
ll-cli run org.example.demo
```
