# 小狼毫 0.18.0 配套宿主

这是为本机墨然生成的未签名 Release 构建，配套 librime 1.17.0 和 WinSparkle。`Activate-Weasel.ps1` 仅支持与脚本内原始 SHA-256 及 32/64 位 TSF 注册位置均一致的安装。其他版本请使用相应源码自行构建。脚本不改变输入法注册、系统时钟、自动更新或 UAC 设置。

| 交付文件 | 架构 | 在小狼毫安装目录中的名称 | 注册中的副本 |
| --- | --- | --- | --- |
| `WeaselServer.exe` | x64 | `WeaselServer.exe` | 无 |
| `rime.dll` | x64 | `rime.dll` | 无 |
| `weaselx64.dll` | x64 | `weaselx64.dll` | `System32\weasel.dll` |
| `weasel.dll` | x86 | `weasel.dll` | `SysWOW64\weasel.dll` |

## 使用

从普通 64 位 PowerShell 在完整包的 `host` 子目录运行。第一行只核对，第二行才替换。请先阅读上一级 `README.md`，用户方案另由 `activate.ps1` 管理。

```powershell
.\Activate-Weasel.ps1
.\Activate-Weasel.ps1 -Apply
```

脚本在 `%ProgramFiles%\Rime\weasel-0.18.0\msime-backups\v3-…` 中备份全部六个原文件并写入清单。完成逐文件替换后验证原件、备份和新文件，通过小狼毫的 `/quit` 正常退出原服务，再由桌面账户启动。不会强制关闭应用。已加载旧 TSF 的进程可能继续运行旧组件，直到该进程自然重启。使用旧组件的窗口没有新增的文档边界通知。

若文件被占用导致替换失败，脚本尝试恢复已经更换的文件。保留 `result.txt` 和目录内的文件以便核对。需要还原时先按上一级文档还原用户方案，再用该次升级打印的备份名运行。此模式可处理新旧文件并存的中断状态，遇到其他版本会停止。

```powershell
.\Activate-Weasel.ps1 -Restore '<v3-开头的宿主备份名>'
.\Activate-Weasel.ps1 -Restore '<v3-开头的宿主备份名>' -Apply
```

## 变更与兼容性

- 宿主对有效输入、选词、编辑、焦点和文档变化作废旧请求。重复高亮、首页向前翻页及未改变输入的修饰键保留原复核。迟到的位置更新不会抢回焦点。
- 在同一线程切换文档时，只有在新文档中实际输入才结束旧组合。切走后无输入直接切回会保留原组合。鼠标选择确定移出组合时终止旧拼码。旧回调只持有原文档与原组合，应用拒绝旧文档写锁时可能保留其可见预编辑。上屏后，TSF 报告的外部选区变化会截断旧上文。输入法自身的选区更新保留连续输入。应用未报告的编辑或光标移动仍无法识别。
- 处理 TSF 部分通知订阅、组合期间重入、候选字符串所有权、停用后的旧候选对象和禁用键盘状态。模块回调在进程内共用一个驻留引用。
- 更新 `rime.dll` 的直接原因是旧版在多观察者共享英文词条时，一次删除可能误删同码的第二项。新核心对两种用户词库均保留第二项。旧的 725 个命名导出全部保留，C API 槽位和原有词库格式相容。内部 C++ 对象布局有变动，未验证外接第三方 C++ 插件。构建信息和对照见 `core/README.md` 及 `core/validation`。
- 宿主的 17 个依赖 DLL、315 个导入和 72 个导出与本机旧版一致。两种 TSF 各自的 14 个依赖 DLL 和 54 个导出保持一致。导入移除 `Sleep` 与 `QueryPerformanceFrequency`，增加 `VariantInit` 与 `VariantClear`。在两种架构的 OLEAUT32 中核对了相应序号。

## 构建与验证

基于 Weasel `fc9113fc5cf682f8216e23f3b5902d63f4029d9b` 的工作树，使用 VS 2022、v143、MSVC 14.44.35207、Boost 1.84.0、静态 CRT 和 C++17。源码配套包提供主树、模型接入层和另附的 `rime-source.zip`。`LICENSE.txt` 为小狼毫许可，核心及依赖许可在 `core/LICENSES`。

x64 和 Win32 均通过 `async-ui`、`tsf-edits`、`tsf-candidate-list`、`tsf-compartment` 与 `tsf-lifetime`，随后每架构又各重复 5 轮。最后一项直接加载成品 DLL，每轮创建和释放 256 个实例，覆盖 128 次部分激活与其中 64 次重入停用。端到端测试链接真实宿主库、核心、Lua、墨然翻译器和两个模型，使用隔离的模拟客户端。未对个人应用窗口执行自动输入或视觉验收。
