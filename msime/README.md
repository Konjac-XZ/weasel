# 墨然双模型重排 v3

本地同时加载水杉 rerank-v2 的 8M 和 25M。v3 是墨然推理与接入层的版本号，模型文件沿用上游原始权重。两个模型通过同一个原生调用读取候选、上下文和词频证据。8M 给出首选，25M 在后台复核。若 8M 未赶上预算，先沿用当前排序。只有在首选需要改变且输入仍然有效时才刷新，复核也可以恢复原首选。

| 角色 | 权重 | 计算方式 |
| --- | --- | --- |
| 首轮 | `rerank-6x256.safetensors` | 6 层，tanh GELU，首字和后续字符均计算目标字点积 |
| 复核 | `rerank-8x448.safetensors` | 8 层，普通 GELU，分块词表归一化，等长排序可消去共享前缀的公共项 |

## 运行方式

- `msime/budget_ms` 默认 10，范围 0 至 50。从进入原生双模型调用开始计时，包括读取 Lua 参数、入队和等待。整次按键还需要组词、Lua 处理、进程通信和界面更新，系统调度也会影响返回时间。
- `msime/prefill` 默认开启。上屏后两路利用各自现有线程预填上下文。相同前文可以跨按键继续预填。若还没有预填好，受预算限制的 8M 首轮可用末 8 字。对于正在预填的长上文，8M 可以在模型层之间优先处理一次首轮请求，再继续原来的计算。完整预填就绪后，同一请求不会继续复用短上文的结果。`msime/fast_cold_context` 设为 0 可关闭这一缩短策略。25M 和单独回退的 8M 始终使用完整可用前文。
- `msime/adaptive_review` 默认开启。在相同上下文下，间隔不超过 40 毫秒的连续前缀输入或退格可以合并复核。仅当 8M 同意原首选且分差足够时才推迟，启动期限从请求进入时算起，最迟 44 毫秒。窗口到期由工作线程自行启动。末键无需再敲一次，前一任务仍在运行时可能有额外排队。设为 false 可关闭。
- 默认扫描最多 32 项，逐模型保留前 9 个可评分位置，合并同文候选时保留证据最强的原始对象。整码匹配、固定词、置顶、快码及个人词频继续生效。按模型路径共享权重，每个排序器独立保留有限的 KV 和隐藏状态，支持追加、退格和回到先前分支。
- `msime/continuous_context` 默认开启。取本会话最近至多 64 字，保留汉字、中文标点及连续文字间的空格。数字、拉丁字母、换行和表情会截断前文。屏蔽片段在繁简转换前后均过滤。仅有标点时不解锁受保护的词。切换窗口、文档、编辑位置或进入敏感状态时丢弃旧请求并隔离前文。
- 神经重排使用 Rime 已有的上屏历史和当前选定分段，不读取应用文档。原有个人词频库独立工作。`msime_disabled` 和 `msime_personal_disabled` 可分别关掉重排与个人学习。`_no_learning`、`private`、`sensitive` 或 `password` 为真时两者都旁路。应用必须把相关事件或状态传给输入法，未报告的外部编辑和敏感字段无法保证识别。

## 启用与恢复

适用环境为 Windows x64、Lua 5.4 和已经接入 MSIME 的墨然，保留原方案的 `moran_blocked_candidates.lua`。配置需要唯一的 MSIME filter、history processor 和 `msime/native_module` 扁平设置。脚本保留原有位置和其他设置，切到 `msime_filter_v3.lua`、`msime_history_v3.lua` 和 `msime_native_v3.dll`，拒绝覆盖内容不同的同名文件。自定义目录请把 `$r` 设为实际 Rime 用户目录。其他配置布局参见 `msime.patch.example.yaml`。

在解压目录运行以下命令可检查部署前提。完整包的 `host` 子目录仅适配随附清单指定的小狼毫 0.18.0，详情见 `host/README.md`。仅从插件源码构建时没有该目录。已安装配套宿主的电脑只需运行用户配置脚本。

```powershell
$r = Join-Path $env:APPDATA 'Rime'
.\activate.ps1 -UserDir $r
.\host\Activate-Weasel.ps1
```

确认两项检查通过后，从普通的 64 位桌面 PowerShell 执行。宿主脚本在备份和替换系统组件时请求管理员权限，之后以原桌面权限重新启动输入法。重新部署会短暂中断输入。已加载旧版 TSF 的应用在下次启动后切换到新版本。

```powershell
.\host\Activate-Weasel.ps1 -Apply
.\activate.ps1 -UserDir $r -Apply -Deploy
```

备份位置由两份脚本分别打印。需要恢复时先还原用户方案，之后还原宿主。若切换后又手工改过配置，脚本会停止以保护编辑。恢复不删除历史、个人词库或新版本文件。

```powershell
.\activate.ps1 -UserDir $r -RestoreFrom '<用户配置备份目录>' -Apply -Deploy
.\host\Activate-Weasel.ps1 -Restore '<v3-开头的宿主备份名>' -Apply
```

启用墨然的会话会启动 `rime-msime-8M-v3` 和 `rime-msime-async-25M-v3`。双路复核依赖宿主的 `weasel_async`。缺少异步接口或 25M 时回退到 8M，缺少 8M 时由 25M 异步复核。两路不可用时保留已有排序。`msime/async` 设为 false 可只用 8M，`msime/dual` 设为 false 且保留 async 可只让 25M 重排并以 8M 作为故障回退。旧版 `model_4m` 设置仍受支持。

## 从源码构建

此 fork 的 `codex/sentence-search-release` 分支包含小狼毫和墨然接入层。配套核心保存在同一仓库的 `codex/moran-v3-core` 分支，子模块锁定具体提交，含 Lua 和 Octagram 源码。全新签出请先执行以下命令。

```powershell
git clone -b codex/sentence-search-release https://github.com/Konjac-XZ/weasel.git
cd weasel
git submodule update --init --recursive
```

如需重建核心，在仓库根目录运行 `./rebuild-core.ps1 -RimeDeps <对应架构的依赖目录> -BoostRoot <Boost目录>`。使用 VS 2022、Boost 1.84.0 和 librime 1.17.0 的 33e7814 Windows MSVC 依赖包。默认构建 x64，32 位构建另加 `-Arch Win32`。宿主构建与安装限制见 [WEASEL.md](WEASEL.md)。

从源码的 `msime` 目录运行。使用 Windows x64 Rust MSVC 工具链、C++ Build Tools 和 Rust 1.89 或更新版本。`build.ps1` 在 `target/stage-v3` 下生成含模型、许可与校验清单的插件包。默认下载并核对两款模型的 SHA-256，本地已有原始模型与缓存依赖时追加 `-ModelDir '<权重目录>' -Offline`。构建不会改动在用配置。

```powershell
.\build.ps1
cargo test --locked --release
cargo test --locked --release --all-features --manifest-path vendor/chinese-ime-lm/Cargo.toml
```

四款实物权重的数值检查需要另备老款 `sentence-model.safetensors` 和 `sentence-model-desktop.safetensors`。同目录放入两份新权重后执行。

```powershell
$env:MSIME_MODEL_DIR = '<四款模型目录>'
$env:MSIME_NEURAL_MODEL_DIR = $env:MSIME_MODEL_DIR
$env:MSIME_TEST_MODEL = Join-Path $env:MSIME_MODEL_DIR 'rerank-8x448.safetensors'
cargo test --locked --release --lib -- --include-ignored
cargo test --locked --release --all-features --manifest-path vendor/chinese-ime-lm/Cargo.toml --test golden -- --ignored
```

本机实测与限制见 `VALIDATION.md`。源码中的 `tests/README.md` 介绍真实墨然离线回放和宿主集成测试。上游版本、推理移植和许可见 `UPSTREAM.md`。
