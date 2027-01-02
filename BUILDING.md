# 3FP 构建与发布规范

本文件是 3FP 的构建、测试、发布与临时产物放置的唯一规范入口。所有开发、自动化脚本和 AI 操作都必须遵守；不要修改根 `README.md`（该文件明确禁止 AI 修改）。

## 1. 唯一构建/发布入口

在仓库根目录（例如 `C:\PLAN\3FCompare\pr82-screenshot-wt`）执行：

```powershell
# 构建（默认 Debug；正式构建用 Release）
pwsh -NoProfile -ExecutionPolicy Bypass -File .\tools\构建3FP.ps1 -Configuration Release

# 回归测试
pwsh -NoProfile -ExecutionPolicy Bypass -File .\tools\run_regression.ps1 -SkipSeek
# 带 GPU/真实硬件回归（需要显卡、ffmpeg、vcvars64）：
pwsh -NoProfile -ExecutionPolicy Bypass -File .\tools\run_regression.ps1

# 3FP 单文件正式发布（唯一发布方式）
pwsh -NoProfile -ExecutionPolicy Bypass -File .\tools\发布3FP.ps1 -Configuration Release -SkipDependencyPreparation
```

- 不允许用 `dotnet publish` 手工拼装发布产物，也不允许手工复制/改名 exe 冒充发布。
- 依赖准备由 `tools\准备*.ps1`、`tools\Resolve-NativeDependencies.ps1` 负责；需要跳过时只允许使用 `发布3FP.ps1 -SkipDependencyPreparation`，前提是原生依赖已准备且 `FFF.Native.dll` 为当前源码重建。
- 发布前必须确认 `FFF.Native\x64\Release\FFF.Native.dll` 与当前源码一致（发布脚本会构建并校验）。

## 2. 正式产物位置

3FP 的单文件发布固定输出到：

```text
<仓库根>\publish\win-x64\FFF.Player.exe
<仓库根>\publish\win-x64\FFF.Player.exe.sha256
```

规范：

- `publish\win-x64\` 是交付包目录，**只允许存在这两个文件**；不允许 `FFF.Player.Settings.json`、播放进度、日志、DLL、模块、ticket、`product-frameworks.txt` 等任何其他文件。
- `publish\win-x64.product-frameworks.txt` 是发布脚本在交付包目录**外侧**生成的 TFM 配对账本，不是交付物，不得复制进 `win-x64\`。
- `FFF.Player.exe.sha256` 必须与 `Get-FileHash publish\win-x64\FFF.Player.exe -Algorithm SHA256` 一致；对外交付和写入报告时必须使用这个哈希。
- `发布3FP.ps1` 发布完成后会自动清理 `publish\win-x64\` 中除 exe 和 `.sha256` 外的文件，并断言目录内恰好只有这两个文件；清理失败（例如 exe 正被占用）时发布会报错，不允许忽略。
- 发布 smoke 只能在 `%TEMP%` 的独立临时副本中运行，不能在 `publish\win-x64\` 里直接启动，避免生成设置/进度/日志污染交付目录。

## 3. 中间产物与临时实验产物

- 常规编译产物只在工程自己的 `bin\`、`obj\`、`x64\<Configuration>\` 等被 `.gitignore` 忽略的目录内。
- **禁止**在仓库根目录留下 `.obj`、`.exe`、`.dll`、`.pdb`、`.log`、`debug.log` 等编译或调试残留。
- 所有探针、一次性编译、截图、窗口测试、临时脚本，统一放到仓库外测试区：
  - 工作文件：`<项目根>\3fp-tests\_work\<主题>\`
  - 可复核日志/测量结果：`<项目根>\3fp-bench\results\opt_exp\`
  - 编译探针时把当前目录切到该主题目录，或显式指定 `/Fo:`，不要把 `.obj` 生成到仓库根。
- 临时副本、提取的 DLL 目录、截图中转文件用完即删；需要保留的证据只保留文本日志/最终报告。
- 测试不能以注释、理论推导或帧率读数替代真实实现与端到端验证；测试结果必须可复查。

## 4. 发布前检查清单

1. 工作树中确认没有把 exe/dll/obj/log/截图误放入源码目录或 `publish\`。
2. 构建 0 警告 0 错误；相关回归全部通过（至少运行受影响套件与 `--pr57-fixes-regression` 等现有回归）。
3. 执行唯一发布脚本，记录发布日志与 SHA-256。
4. 校验 `publish\win-x64\` 恰好只有 `FFF.Player.exe` 和 `FFF.Player.exe.sha256`，且哈希一致。
5. 在 `%TEMP%` 临时副本启动冒烟，确认进程存活、窗口正常，退出后删除副本。
6. 把本次哈希与验证结论写入对应发布报告（如 `3fp-bench\report\...`）。

## 5. 使用副本规则

发布产物交付给用户后，如果用户实际从其他目录启动（例如快捷方式、文件关联或工具目录中的副本），必须：

1. 先完全退出旧的 `FFF.Player` 进程（旧进程会锁定 exe，并继续运行旧代码）。
2. 用本次 `publish\win-x64\FFF.Player.exe` 覆盖实际启动路径下的 exe。
3. 对该路径重新计算 SHA-256，确认与 `publish\win-x64\FFF.Player.exe.sha256` 一致。
4. 从该路径重新启动验证；不能只看代码或发布目录就认为用户已经运行到新版本。

## 6. 文档边界

- 不新增 `docs/`、组件 README 或过程分析文档（`.gitignore` 默认忽略）；除本规范文件外，需要新增文档必须先取得仓库所有者明确同意。
- 根 `README.md` 只允许人工维护，AI 不得修改。
