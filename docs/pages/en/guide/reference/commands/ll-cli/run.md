---
description: "ll-cli-run - Run applications"
---
% ll-cli-run 1

## NAME

ll\-cli\-run - Run applications

## SYNOPSIS

**ll-cli run** [*options*] _app_ [*command*...]

## DESCRIPTION

The `ll-cli run` command can start a Linyaps application. This command supports running applications by name, or executing commands in the container instead of running the application.

Advanced users can use the [`ll-cli` runtime configuration](../../../extra/runtime_config.md) to persist environment variables, mounts, devices, and instances globally or for one application.

## OPTIONS

**-h, --help**
: Print help information and exit

**--help-all**
: Expand all help information

**--file** _FILES:FILE_...
: Pass files to the application running in the sandbox

**--url** _URLS_...
: Pass URLs to the application running in the sandbox

**--env** _ENV_...
: Set environment variables for the application (format: KEY=VALUE)

**--base** _REF_
: Specify the base environment used for application execution

**--runtime** _REF_
: Specify the runtime used for application execution

**--workdir** _PATH_
: Specify the application's working directory

**--extensions** _REF_...
: Specify extensions used for application execution (multiple extensions separated by commas)

**--enable-xdp**, **--disable-xdp**
: Enable or disable xdg-desktop-portal integration in the sandbox; if both are specified, the last option takes effect

**--enable-pipewire**
: Mount the PipeWire socket in the sandbox

**--enable-atspi**
: Mount the AT SPI socket in the sandbox

**--cdi-spec-dir** _DIR_...
: Specify CDI specification directories, defaulting to `/etc/cdi,/var/run/cdi`; separate multiple directories with commas

**--device** _DEVICE_...
: Add CDI devices, separated by commas

**--device-mode** _MODE_...
: Specify device modes; `passthru` is currently supported. Separate multiple modes with commas

**--instance** _NAME_
: Specify a container instance name to identify or reuse an instance

The D-Bus proxy is disabled by default (`dbus.session.enabled` and `dbus.system.enabled` in persistent configuration both default to `false`), in which case the host's real buses are mounted directly.

**--enable-dbus-proxy** _system,session_
: Enable `xdg-dbus-proxy` for the specified buses for this run. Buses are comma-separated and may be `session` and/or `system`. Overrides persistent configuration and `--disable-dbus-proxy`.

**--disable-dbus-proxy** _system,session_
: Disable `xdg-dbus-proxy` for the specified buses for this run and directly mount the host's real buses. Buses are comma-separated and may be `session` and/or `system`. A bus cannot appear in both the enable and disable lists.

**--session-bus-policy** _ACTION:VALUE,..._
: Set the session bus proxy policy for this run using comma-separated entries. Supported actions:
  - `see:NAME`, `talk:NAME`, `own:NAME`: grant see, talk, or own access to a name
  - `call:NAME=RULE`, `broadcast:NAME=RULE`: grant call or broadcast rules
  - `deny:NAME`: deny see/talk/own access to the name
  - `deny:see:NAME`, `deny:talk:NAME`, `deny:own:NAME`, `deny:call:NAME=RULE`, `deny:broadcast:NAME=RULE`: deny a specific category
  Effective only when the session bus proxy is enabled; otherwise entries are ignored with a warning.

**--system-bus-policy** _ACTION:VALUE,..._
: Set the system bus proxy policy for this run using the same syntax as `--session-bus-policy`. Effective only when the system bus proxy is enabled; otherwise entries are ignored with a warning.

**--dbus-verbose**
: Enable xdg-dbus-proxy message logging (`--log`) for both session and system buses; logs are written to `$XDG_RUNTIME_DIR/linglong/dbus/<first 16 bytes of containerID>/<session|system>.log` and the path is logged after startup. Overrides `verbose` in runtime configuration (effective only when the corresponding bus proxy is enabled).

**--debug**
: Start the application with gdbserver

**--debug-listen** _ADDR_ [*:2345*]
: Specify the gdbserver listen address; must be used with `--debug`

**--debug-debuginfod** _URLS_
: Specify debuginfod URLs for debugging; must be used with `--debug`

**--debug-symbol-dir** _DIR_
: Specify the directory from which GDB loads debug symbols; must be used with `--debug`

## POSITIONAL ARGUMENTS

**APP** _TEXT_ _REQUIRED_
: Specify the application name

**COMMAND** _TEXT_...
: Run commands in the running sandbox

## EXAMPLES

Run application by name:

```bash
ll-cli run org.deepin.demo
```

Execute commands in the container instead of running the application:

```bash
ll-cli run org.deepin.demo bash
ll-cli run org.deepin.demo -- bash
ll-cli run org.deepin.demo -- bash -x /path/to/bash/script
```

Enable the session bus proxy for this run only and grant access to the specified name:

```bash
ll-cli run --enable-dbus-proxy=session \
  --session-bus-policy=see:org.freedesktop.Notifications org.deepin.demo
```

Enable the system bus proxy for this run only and grant access to the specified name:

```bash
ll-cli run --enable-dbus-proxy=system \
  --system-bus-policy=talk:org.freedesktop.NetworkManager org.deepin.demo
```

Note: the final merged D-Bus policy is written into `RunContextConfig` and participates in container ID calculation. `--enable-dbus-proxy`/`--disable-dbus-proxy`, policy options, and `--dbus-verbose` produce a container ID based on the final policy, creating a new container; the same final policy reuses an existing container, and `--instance` remains the original instance identifier. When the corresponding bus proxy is disabled, policy options are ignored with a warning and do not change container identity. D-Bus options do not modify persistent runtime configuration. The new container appears as an extra row for the same application in `ll-cli ps`; use its `containerID` (or the first 12 characters) with `enter` / `kill`.

## SEE ALSO

**[ll-cli(1)](./ll-cli.md)**, **[ll-cli-ps(1)](./ps.md)**, **[ll-cli-enter(1)](./enter.md)**

## HISTORY

Developed in 2023 by UnionTech Software Technology Co., Ltd.
