# 发布流程

本文档说明 linyaps 的发布版本来源、受控发布入口、发布审计方式，以及仓库内门禁无法覆盖的残余风险。

## 版本真源

- 唯一发布版本来源是顶层 `CMakeLists.txt` 中 `project(linglong VERSION X.Y.Z)` 的 `VERSION` 字段。
- 发布前必须在发布 PR 中递增该版本，不能只创建 tag 或 GitHub Release。
- 发布版本必须为 `major.minor.patch`，并在发布提交中设置 `LINGLONG_RELEASE=ON`。
- `LINGLONG_VERSION` 缓存变量仍可用于本地或下游构建覆盖；该覆盖不改变源码版本真源。若外部构建使用 `-DLINGLONG_VERSION`，应在发布记录中注明实际覆盖值。

## 受控发布入口

- 发布必须通过针对 `master` 或 `release/**` 的 Pull Request 完成。
- PR 必须且只能带一个 `release/X.Y.Z` 标签，且 `X.Y.Z` 必须与目标提交 `CMakeLists.txt` 中的 `VERSION` 完全一致。
- 目标提交的 `LINGLONG_RELEASE` 必须为 `ON`。
- 发布说明必须同时包含对应的中文和英文标题（见下一节）。
- `.github/workflows/release-publish.yml` 在 `pull_request_target` 的 `labeled` 和 `closed` 事件上执行，覆盖 `master` 与 `release/**`：
  - `validate` job 只读，使用默认分支上的可信 `tools/check-release-version.sh` 校验目标提交的 `CMakeLists.txt`，并检查远端 tag/维护分支不存在及中英文发布说明标题。
  - `validate` 与 `publish` 均不执行目标提交中的脚本、CMake、Makefile 或 hook；目标 checkout 仅用于读取 `CMakeLists.txt` 与发布说明文本，`publish` 只使用 git 对象创建 tag 并推送。
  - 只有 PR 为 `closed` 且 `merged == true` 时，`publish` job 才运行；它在合入提交上创建 annotated tag，必要时创建 `release/X.Y` 分支，原子推送后创建 GitHub Release。
- 禁止在 GitHub UI 手工创建 tag 或 Release，禁止绕过 PR 门禁直接推送 tag。

## 发布说明约定

发布说明位于：

- 中文：`docs/pages/guide/start/release_note.md`
- 英文：`docs/pages/en/guide/start/release_note.md`

标题格式与现有抽取逻辑一致：

- `X.Y.0` 版本使用 `## X.Y 版本` 和 `## Version X.Y`。
- patch 版本使用 `## X.Y.Z 版本` 和 `## Version X.Y.Z`。

两个文件都必须提供对应标题，否则 `release-publish.yml` 的 `validate` 会失败。

## 维护分支

- `release/1.14` 等维护分支的发布 PR 同样必须使用唯一的 `release/X.Y.Z` 标签并通过版本校验。
- 默认分支上的 `release-publish.yml` 通过 `pull_request_target` 和 `branches: ['master', 'release/**']` 覆盖维护分支，不需要在每个维护分支复制工作流。
- 维护分支发布前应确认 `CMakeLists.txt` 的版本与目标 tag 一致，避免把不匹配的版本带入发布。

## 发布审计

`.github/workflows/release-audit.yml` 提供只读审计：

- 在 `release: published` 事件上自动审计新发布的 tag。
- 维护者可通过 `workflow_dispatch` 输入必填的 `tag` 进行按需复查。
- 审计 job 仅拥有 `contents: read` 权限，不创建、移动或删除 tag、分支或 Release。
- 审计调用与预发布门禁相同的 `tools/check-release-version.sh`；版本不一致或 `LINGLONG_RELEASE` 不为 `ON` 时，工作流失败，日志同时输出标签版本与实际 `CMAKE_VERSION`。
- 不设置定时全量巡检，避免不可变的历史缺陷持续产生噪音。

历史核对结果：

- tag `1.14.5` 的 `CMakeLists.txt` 版本为 `1.14.4`，审计预期失败并打印两者；这是不可变的历史发布缺陷，不重打、不移动、不删除该 tag。
- tag `1.14.6` 的 `CMakeLists.txt` 版本为 `1.14.6`，审计预期通过。
- `master` 当前版本 `1.15.0` 与 `release/1.14` 当前版本 `1.14.6` 不因本次门禁而反向修改。

## 残余风险与仓库外配置

- 仓库内 CI 无法阻止拥有写权限的用户直接在 GitHub UI 或通过 `git push` 创建轻量 tag。
- 建议仓库管理员在 GitHub 仓库的 Rulesets 中为 `refs/tags/*` 配置 tag 规则，限制创建、更新和删除权限，仅允许受控发布角色或 GitHub Actions 操作。
- 未配置该规则集时，手工创建的不匹配 tag 只能由 `release-audit.yml` 在 Release 发布后或维护者手动 `workflow_dispatch` 时发现，存在检测滞后风险。
- 官方打包或下游构建可能通过 `-DLINGLONG_VERSION` 覆盖版本；仓库内门禁只能校验源码真源，无法获知仓库外的覆盖值。

## `release.bash`

仓库根目录的 `release.bash` 是历史本地辅助脚本，不是受控发布入口。它不经过 PR 门禁，也不具备完整的远端 tag 冲突检查。其改进与 #2281 不在本次版本一致性门禁范围内。
