# 构建指南

## 构建依赖

构建如意玲珑（Linglong）前，请确保已安装以下依赖：

- cmake (>= 3.25.0)
- debhelper-compat (= 12)
- intltool
- libcap-dev
- libcli11-dev (>= 2.4.1)
- libcurl4-openssl-dev
- libdeflate-dev
- libelf-dev
- libexpected-dev (>= 1.0.0~dfsg-2~bpo10+1)
- libfmt-dev (>= 5.2.1；可选，未安装时使用随源码提供的 fmt)
- libfuse3-dev
- libglib2.0-dev
- libgmock-dev
- libgtest-dev
- liblz4-dev
- liblzma-dev
- libostree-dev
- libpcre2-dev
- libselinux1-dev
- libssl-dev
- libsystemd-dev（除非设置 `ENABLE_SYSTEMD=OFF`，否则必须安装）
- libyaml-cpp-dev (>= 0.6.2)
- libzstd-dev
- nlohmann-json3-dev (>= 3.5.0)
- pkg-config
- qt6-base-dev | qtbase5-dev
- qt6-base-private-dev | qtbase5-private-dev
- systemd
- uuid-dev
- zlib1g-dev

运行单元测试（`ll-tests`）还需要安装：

- `erofs-utils`（提供 `mkfs.erofs`，供 `LayerPackagerTest` 和 `UabFileTest` 测试套件初始化时使用）
- `squashfs-tools`（提供 `mksquashfs` 和 `unsquashfs`，用于 SquashFS UAB 测试）
- `libsquashfuse-dev`（提供 SquashFS FUSE 静态开发文件）
- `liblzo2-dev` 和 `zlib1g-dev`（UABX header 静态链接所需依赖）

`libgtest-dev` 和 `libgmock-dev` 仅在 `ENABLE_TESTING=ON` 时需要，该选项默认开启。如需启用 Wayland 安全上下文支持，还需安装 `libwayland-dev` 和 `wayland-protocols`，并在配置时设置 `LINGLONG_ENABLE_WAYLAND_SEC_CTX_SUPPORT=ON`。

如意玲珑使用 [CMake 预设]。构建并安装：

```bash
cmake --workflow --preset release
sudo cmake --install build-release
```

用于开发和调试：

```bash
export CMAKE_CXX_COMPILER_LAUNCHER="$(command -v ccache)"

# 配置、构建并测试
cmake --workflow --preset debug

# 仅配置
cmake --preset debug

# 仅构建
cmake --build --preset debug

# 仅测试
ctest --preset debug
```

[CMake 预设]: https://cmake.org/cmake/help/latest/manual/cmake-presets.7.html

`ENABLE_SYSTEMD` 默认为 `ON`，并且需要安装 libsystemd 开发文件；如果这些文件不可用，配置阶段会失败。如需构建不带 libsystemd 集成的版本：

```bash
cmake --preset debug -DENABLE_SYSTEMD=OFF
```

设置 `ENABLE_SYSTEMD=OFF` 后，将跳过 libsystemd 的检测和链接。生成的 `HAVE_SYSTEMD` 宏用于控制代码中的 libsystemd 集成。在此模式下，journal 日志请求会改用 stderr 输出，包括非 TTY 环境以及设置了 `LINYAPS_LOG_BACKEND=journal` 的情况。

## 打包

如意玲珑使用 [CPM.cmake] 在本地下载缺失的依赖。

如需严格使用本地已安装的依赖进行构建，请禁用 `ENABLE_CPM` 选项，以阻止 CPM.cmake 获取软件包：

```bash
cmake --preset release -DENABLE_CPM=OFF
```

设置 `CPM_USE_LOCAL_PACKAGES=1` 只会让 CPM.cmake 优先使用本地已安装的软件包；如果本地缺少某个依赖，该设置并不会禁止下载。

更多信息请参阅 [CPM.cmake] 的 README。

[CPM.cmake]: https://github.com/cpm-cmake/CPM.cmake

## 代码风格与 pre-commit

如意玲珑使用 [clang-format] 统一 C/C++ 代码风格，规则定义在仓库根目录的
clang-format 配置文件中。提交 C/C++ 改动前，请对修改过的文件运行 clang-format：

```bash
clang-format -i --sort-includes --style=file path/to/file.cpp
```

注意，`--sort-includes` 会按字母顺序重排 `#include` 行。如果手动添加的 include 顺序不正确，CI 检查会将其标记出来。只需先运行 clang-format，再提交格式化后的结果即可。

仓库还使用 [pre-commit] 执行一系列全仓库检查（行尾空白、文件末尾换行、YAML/JSON/XML 校验，以及针对 shell 脚本的 `shfmt`）。这些检查会通过 [pre-commit.ci] 在 pull request 中自动执行。如需在本地运行同样的检查，请先安装并注册钩子：

```bash
pip install pre-commit          # 或运行：apt install pre-commit
pre-commit install              # 在 .git/hooks/ 中注册 Git 钩子
```

此后，每次执行 `git commit` 都会运行已配置的钩子。如果某个钩子重新格式化了文件，提交会被阻止；此时只需 `git add` 格式化后的文件，然后再次提交。如需在不安装钩子的情况下运行检查：

```bash
pre-commit run --all-files
pre-commit run clang-format --files path/to/file
```

如果 PR 中的 [pre-commit.ci] 检查失败，可以在 PR 中评论 `pre-commit.ci autofix`（或添加相应标签），让机器人修复并推送格式化结果；也可以在本地修复后推送。`shfmt` 检查（shell 脚本格式化）仅在 CI 中强制执行，本地无需安装；按照现有 shell 文件风格编写即可，也可以交给 pre-commit.ci 修复。

[clang-format]: https://clang.llvm.org/docs/ClangFormat.html
[pre-commit]: https://pre-commit.com/
[pre-commit.ci]: https://pre-commit.ci/

## 国际化（i18n）管理

如意玲珑使用 GNU gettext 工具链和 Transifex 平台进行国际化。

### 翻译流程

```mermaid
graph TD
    A[标记源代码] --> B[生成 POT 模板]
    B --> C[创建或更新 PO 文件]
    C --> D[翻译 PO 文件]
    D --> E[编译 MO 文件]
    E --> F[运行时使用]
    C --> G[上传到 Transifex]
    G --> H[译者协作]
    H --> C
```

### 1. 环境准备

#### 1.1 安装 Transifex CLI

```bash
wget https://github.com/transifex/cli/releases/download/v1.6.17/tx-linux-amd64.tar.gz
tar -xzf tx-linux-amd64.tar.gz -C $HOME/.local/bin/
tx -v  # 验证版本
```

#### 1.2 配置 Transifex

1. 创建 `~/.transifexrc`：

```plaintext
[https://www.transifex.com]
rest_hostname = https://rest.api.transifex.com
api_hostname = https://api.transifex.com
hostname = https://www.transifex.com
token = <your-transifex-token>
```

2. 配置项目的 `.tx/config`：

```plaintext
[main]
host = https://www.transifex.com

[o:linuxdeepin:p:linyaps:r:6e861fdc8edf8f03ac6f0b629a022f2f]
file_filter = po/<lang>.po
source_file = po/en_US.po
source_lang = en_US
type = PO
```

### 2. 翻译文件管理

#### 2.1 生成 POT 模板

```bash
# 在构建目录中执行
make pot  # 生成 po/linyaps.pot
```

#### 2.2 更新 PO 文件

```bash
make po              # 更新所有 PO 文件
make linyaps_zh_CN.po  # 更新指定语言
```

#### 2.3 翻译协作

1. 将翻译文件推送到 Git 仓库：

```bash
git add po/linyaps.pot po/en_US.po
git push origin your-branch
```

将 `your-branch` 替换为你正在使用的分支。

2. 将翻译文件上传到 Transifex：

```bash
tx push -a # 推送所有语言
tx push --translation -f --languages zh_CN # 推送指定语言
```

**提示：** 通常我们只推送当前系统语言的翻译，其他语言由译者在 Transifex 上协作完成。

3. 下载翻译：

```bash
tx pull -a  # 所有语言
tx pull -l zh_CN  # 指定语言
```

### 3. 编译与测试

1. 将 PO 编译为 MO：

```bash
msgfmt po/zh_CN.po -o share/locale/zh_CN/LC_MESSAGES/linyaps.mo
```

2. 测试翻译：

```bash
LANG=zh_CN.UTF-8 ll-cli --help
```

### 最佳实践

1. 字符串标记：

```cpp
// 使用 gettext 宏
#include <libintl.h>
#define _(str) gettext(str)

printf(_("Hello World"));
```

2. 翻译上下文：

```cpp
/// TRANSLATORS: System username, max 20 chars
printf(_("User"));

// 复数形式
printf(ngettext("%d file", "%d files", count), count);
```

3. 质量检查：

```bash
# 检查未翻译的字符串
msgfmt --statistics po/zh_CN.po

# 校验格式
msgfmt -cv po/zh_CN.po
```

4. 协作规范：
   - 保留源码上下文
   - 避免使用变量占位符（例如 `%s`）
   - 保持术语一致
   - 中文使用全角标点

5. 定期同步：
   - 每周更新 Transifex 上的 POT
   - 每月拉取一次完整翻译
   - 发布前测试：

```bash
for lang in $(cat po/LINGUAS); do
  LANG=$lang.UTF-8 ll-cli --help > /dev/null || echo "$lang test failed"
done
```

6. 常见问题：
   - 翻译过期：使用 `msgmerge`
   - 格式错误：检查引号和特殊字符
   - 变量顺序：使用位置参数（`%1$s`）
   - 长度限制：中文通常更短
