# 星猫键道 Windows 原生版

星猫键道独立 Windows 版本。采用原生 C++17 TSF 前端，提供 x64/x86 输入法 DLL，由一个 x64 Host 运行 librime。无需安装 Weasel，也不读取或修改 Weasel 的用户目录。

## 下载并安装

公开仓库：<https://github.com/Attiv/xmjd-windows>。

公开安装包和 SHA-256 校验值见 [GitHub Releases](https://github.com/Attiv/xmjd-windows/releases)（无需登录）。

1. 下载对应版本的 `windows-x64-setup.exe`。从 **0.1.5+41** 起，安装包允许 **Windows 10 22H2（内部版本 19045）和 Windows 11 x64**；更早的包仍要求 Windows 11 x64。Windows 10 21H2 及更早版本、32 位 Windows 和 ARM64 不在支持范围内。
2. 运行安装程序并允许管理员安装。程序自动安装并注册 x64/x86 输入法，无需安装开发工具或执行构建命令。
3. 安装结束后会以普通用户身份打开**星猫键道设置**。如果窗口没有出现，从开始菜单打开“星猫键道 → 星猫键道设置”。
4. 在设置里选择输入方案，点击**应用并部署**，等待词典编译完成；需要外部方案或换皮肤，见下面两节。
5. 返回普通桌面会话，在中文语言的键盘选项中添加或选择 **XMJD**，再用 **Win+Space** 切换。Win10 的入口是 **设置 → 时间和语言 → 语言 → 中文（简体，中国）→ 选项 → 添加键盘**。安装程序不修改默认输入法。
6. 首次使用要部署方案和词典，请等待初始化。必要时注销后重新登录，再切换到 XMJD。

安装程序目前没有商业代码签名证书。请从本仓库 Release 下载，并按附件中的 `SHA256SUMS.txt` 核对。Windows 可能显示未知发布者提示。

程序目录：`%ProgramFiles%\XMJD\<版本>`。用户数据独立保存在 `%LOCALAPPDATA%\XMJD`，包括 `SharedData`、`UserData`、`Staging`、`Backups`、`Logs`。正常运行使用普通用户权限；Host 不以管理员、受限令牌或 AppContainer 身份启动。

## 设置与方案选择

设置程序 `XMJDSettings.exe` 位于程序目录，开始菜单也有入口。它提供：

- **输入方案**：`星猫键道6`（主方案，形码）、`袖珍简化字拼音`、`LiangFen`。切换后会把所选方案放到列表首位，并重建 `%LOCALAPPDATA%\XMJD\UserData\Rime\default.custom.yaml` 的 `schema_list`。
- **应用并部署**：写入设置并让引擎重新编译词典。首次编译可能需要一分钟；部署期间不要连续按键。
- **重新部署**：方案文件被修改或词典异常时使用。
- **启动引擎**：查看/启动普通用户会话中的 `XMJDHost.exe`。
- **打开用户目录 / 打开日志 / 语言设置**：定位数据、查看诊断日志，或直接打开 Windows 的语言设置页。

运行中的输入法也可以用 **F4** 或 **Ctrl+grave** 呼出方案选单；切换后会在会话销毁时写回 `settings.ini`，新字段继续使用该方案。若刚切换方案，请切换一次窗口或重新输入，让输入法建立新会话。

设置程序必须以普通用户身份运行。未选择外部目录时，方案列表来自星猫自带与本地用户目录；选择外部目录后，方案列表只读所选目录。标记“勿选”的辅助方案不会显示。

## 方案来源（外部 Rime 方案目录）

1. 点**选择目录…**，选择根层同时包含 `default.yaml` 和 `*.schema.yaml` 的目录，例如 `F:\JD6`。不要选 `build`。
2. 所选目录是整套 Rime 方案的来源：包括 `default.custom.yaml`、各方案的自定义补丁、词典、Lua、OpenCC 和脚本依赖的其他文件。不与内置方案或旧用户目录中的配置混用。
3. 星猫从所选目录创建独立运行副本，编译缓存与本机的用户词库等运行数据写在 `%LOCALAPPDATA%\XMJD\UserData\ExternalRime`，不写入原目录，也不用原目录的旧 `build`。编辑原目录后，点**应用并部署**重新读取；删掉的源文件不会残留。
4. **改回内置方案**不会删除外部目录，也不会删除星猫为该目录保存的运行数据。源路径保存在 `settings.ini` 的 `scheme_source`。

## 上下文纠错

在星猫键道设置窗口底部点击 **上下文纠错…**，可开关功能、调节强度（0–100，默认 50）和领先倍数（1.0–3.0，默认 1.4），也可单独清除纠错学习记录。升级保留已保存的强度。保存后从下一个词起生效，不用重新部署。

- 普通短码纠错仅用于兼容的键道6 方案。输入 4–6 码时，同 Mac 版的本地模型根据光标前最多 64 字判断邻键误按、相邻两键颠倒或多按一个键。有效的精确匹配优先用作评分基准，学习记录可适度提高常选纠错的排名；两个结果都可信且分数接近时可同时提示。原候选顺序不变，不自动上屏。
- 「增强纠错」默认关闭，在同一设置窗口打开。支持两至六码：从当前方案的词库查询同前缀的完整词，六码还会考虑尚未显示的同码词。两、三码停顿约 150 毫秒后才查询，四至六码保留原有邻键和漏键纠错。只用本机模型，有把握时才把一项〔推荐〕放在第二，保留首选，不重复或自动上屏。设置从下一个词起生效，快速连打、移动光标或切换窗口不会应用旧结果。
- 整句连打沿用方案的引导键（随包方案用 `a`，`'` 留给动态词命令；若自定义方案已将 `'` 用作整句引导键，则照常用 `'`）。关闭追顶并开启流式输入（`translator/enable_sentence: true`）时也可以无引导直接打 `wlxxhedmxbk`。沿用 Rime 给出的真实词界，不改变引导键或顶功配置；没有完整整句首选时不猜分词。光标在句尾时，只判断当前末段，已选文字和句内前文作为上下文。开启增强纠错后，在空白编辑器依次输入 `awlxx`、空格、`hedm`、空格、`xbk`，停顿后可在「我想喝点想不开」后看到「我想喝点星巴克〔推荐〕」。选择才上屏；移动光标或继续输入会取消旧请求。
- 不用额外开启“长句模式”开关。其他使用 Rime 原生表码或拼音翻译器的方案也可以处理真实多词整句，末词须给出完整的 2–6 字母编码和可查的本方案词典。只用句内前文，对该词典做只读查询，不套用键道短码规则。例如内置拼音在开启增强纠错后输入 `woxianghediancha`，「我想喝点差」仍在第一位，第二位可以出现「我想喝点茶〔推荐〕」；单打 `cha` 不变。
- 随包码表示例：输入「好热啊，我想喝点」再打 `xbk`，首选为「想不开」，增强模式可推荐 `xbko`「星巴克」。随包的 `fswt` 已是「炸串」，不会重复标记；外部自定义表若把「炸串」编成 `fswto`，则按其真实编码判断。
- 可选的「单字纠错（两码，实验性）」默认关闭。打开后，两码停顿约 250 ms 才开始判断；只考虑精确匹配的单个汉字，并采用比词组更严格的置信门槛。继续输入会取消旧提示；首选和顶屏规则不变。
- 内置词库的单字示例：开启后，在普通编辑器输入「举头望明」，再误打 `gh` 并停顿，可选「月〔纠错〕」。
- 英文、已标记为密码或隐私的输入框、不给前文的应用、系统搜索等打包应用和管理员应用继续使用普通候选。前文不上传、不写入日志，学习记录用于降低重复误报。
- 内置词库可试「下雨了，你有没有」后输入 `dhef`（邻键错误）或 `dhsfa`（多按末尾 `a`），应提示「带伞〔纠错〕」。使用包含「丢魂丧胆」的 JD6 外部词库时，也可把强度调到 90 后测试 Mac 的 `dhsd` 示例。外部方案目录不会被改写。
- 若新装 Windows 缺少 [Visual C++ v14 x64 运行库](https://learn.microsoft.com/zh-cn/cpp/windows/latest-supported-vc-redist)，本地模型可能无法加载；普通输入仍可使用。


## 语音输入（API 转写）

从 0.1.5+33 起，可从 **星猫键道设置 → 语音输入…** 或开始菜单 **星猫键道 → 语音输入** 打开。

1. 填写转写接口的完整 URL、模型及 API 密钥。支持 Mac 版使用的 OpenAI 兼容 multipart 和 DashScope 千问转写；默认 Bearer 鉴权，接口要求时可勾选 **使用 X-API-Key**。密钥保存在当前用户的 Windows 凭据管理器。
2. 点击 **保存并启用** 后，把焦点放回目标应用。默认 `Ctrl+Alt+V` 开始录音，再按一次转写；也可以选 **按住说话**，松开即转写。按 `Esc` 可取消。语音窗口可最小化，关闭则停用快捷键。
3. 原来聚焦的标准 Win32 Edit 文本框及其文本和选区都没变时才尝试自动输入；其他可访问、非密码控件或切换了焦点时，结果只复制到剪贴板。若剪贴板忙或写入状态不确定，结果留在语音窗口，可手动复制。密码或不能确认安全的输入框不录音。

从 0.1.5+35 起，点快捷键旁的 **录制…** 自定义。可单按右 Ctrl，也可设置如右 Ctrl + V 的组合，左／右 Ctrl、Shift、Alt 分别识别。单修饰键在点按模式下松开才触发；用它搭配其他键或点击鼠标不会触发语音。按住说话时，单修饰键有短暂等待；中途用于其他操作会取消本次录音。升级保留原快捷键。

录音时提示条的波形随音量变化。默认连续静音 **3 秒**就结束并转写；在 **静音结束（秒）** 可改为 1–30 秒。期间再次说话会重新开始计算静音时长；没检测到说话则不上传。手动结束仍可用。

录音不落盘、单次最多 60 秒，只在明确触发语音时发送到配置的接口。离线识别和翻译暂未接入。

## 候选皮肤

候选窗按 `xmjd.candidate-style` v1 文档绘制，和 Mac 版**同一份 JSON**，可以直接互相导入导出：

- 内置：系统简约、星轨、经典竖排、紧凑横排、大字清晰、节庆流光。
- 选中即时生效，下一句输入就用新样式，不需要重新部署。
- **导入…**读入 Mac 版导出的皮肤；**导出…**把当前皮肤存成 JSON，复制到 Mac 版 `CandidateStyles` 目录即可使用。
- 开始菜单和 Windows 搜索由输入法引擎提供当前皮肤，和普通应用共用同一套候选绘制；图形合成不可用时优先保留皮肤和可读性，但不显示透明投影。
- 皮肤文件放在 `%LOCALAPPDATA%\XMJD\CandidateStyles`，当前生效的是 `active.json`，其余 `*.json` 作为可选预设；**目录**按钮直接打开。
- 皮肤支持横排/竖排、字号、行高、圆角、内外边距、透明度、最大宽度、编号与注释开关，以及浅色/深色两套配色和选中渐变色。系统深色模式由 `AppsUseLightTheme` 决定。
- 输入法是内嵌编码（编码显示在应用程序里），所以候选窗不重复画编码行；`showPreedit` 字段仍保留在文档里以兼容 Mac。
- 设置页右侧的**候选预览**和候选窗共用同一份绘制代码（`Native/Common/CandidatePainter.cpp`），看到的就是实际弹出的样子。可调参数：字体、布局、字号、行高、注音字号、最大宽度、内距、项距、横/竖内边距、圆角、项圆角、不透明度、编号/注释开关，以及 **7 个配色槽**（背景、文字、选中文字、序号/注释、高亮起、高亮止、底渐止）——点色块用系统取色器改，改完即写回 `active.json` 并刷新预览。
- 配色分浅色/深色两套。勾选**深色预览**后，预览和色块都切到深色那一套，此时改的就是深色配色；不勾时改浅色。
- 面板带一圈随 DPI 缩放的柔和投影（`candidateShadowMargin`），和 Mac 版候选窗一样有浮起感；窗口尺寸包含投影留白，定位和命中测试都按同一份 `shadowMargin` 换算。
- 候选窗上右键可以直接打开**设置**、用户目录和日志目录，不必再去开始菜单找。

## 自检与诊断

出问题不必先猜，下面这些入口会自己把证据写下来：

- `XMJDSettings.exe --self-test-ui` 打开设置页、校验全部控件存在，把界面截图写到 `Logs\ui-selftest.png`，并记录对话框和控件的实际像素尺寸（`Logs\settings.log`）。对话框按 DLU 布局，换字体或 DPI 后是否还放得下，只能这样实测。
- `XMJDSettings.exe --render-styles <目录>` 把六套内置皮肤按浅色/深色各渲染一张 PNG，用的是候选窗同一份绘制代码，用来核对皮肤效果。
- Host 每次初始化或重新部署都会跑一次 `k a d` 自检，把 `handled/commit/preedit/input/candidates` 写进 `Logs\engine-probe.log`；同一份结果还决定要不要重跑自检（`.engine-probe` 标记文件），版本或方案变了才重跑。
- 候选窗定位失败会写 `Logs\tip.log`（限流每秒最多一行），记录卡在 `text-ext`、`set-window-pos`、`paint` 还是 `show`。

## 卸载与重新安装
先切换到其他输入法，然后从 Windows 设置的“已安装的应用”卸载 XMJD。卸载先注销两种架构，成功后移除程序文件，保留用户数据。注销失败会停止文件删除，保留脚本和卸载入口供重试。已被应用加载的输入法 DLL 可能要重启后才能清除。

新版安装器会尝试卸载旧版本再注册新版，保留用户词库和设置。安装前建议先切到其他输入法并关闭使用星猫键道的应用；若系统界面仍加载旧 DLL，注销后重新登录。若 DLL 丢失或注册不完整，请先切换到其他输入法并退出使用它的应用，再用**同版本**安装包修复。在安装包所在目录的 PowerShell 执行：

```powershell
& '.\XMJD-0.1.5+37-windows-x64-setup.exe' /REPAIR
```

修复会核对现有安装的版本、固定目录和注册所有权，从安装包恢复程序文件，再重建双架构注册，保留用户数据。路径中有链接、存在未知文件、安装属于其他版本或所有权不匹配时会拒绝修复；文件仍被占用时先注销或重启再试。修复后可以重新使用或正常卸载。手动开发安装仍使用其 `scripts/unregister.ps1` 注销。不要直接删除仍在注册中的 DLL。

## 首次实机验收

请先在普通用户的记事本中测试，再测试常用编辑器。

- 中文编码、候选与数字/鼠标选词、空格、翻页、Esc、中文标点。
- 左右 Shift 的中英切换和组合确认；Ctrl+Shift 不应误判为单独 Shift；Caps Lock、Ctrl 快捷键、F4/Ctrl+grave 方案选单。
- 切换字段、窗口和输入法，确认不会重复上屏或把旧组合写入新字段。
- 32 位和 64 位应用、不同 DPI/多显示器、Host 首次启动与中断恢复。

任务栏只保留 Windows 的输入指示器（输入法标识及中/英模式），不再额外注册 Host 托盘图标。设置仍可从开始菜单打开。

系统搜索和开始菜单走 TSF，Host 只向相关的 Windows 系统包授予核验进程身份所需的查询权限。安装版支持同一 Windows 用户和登录会话中的管理员应用（包括部分游戏客户端）。输入引擎仍以普通权限运行；游戏里的输入法只能打字、选词和上屏，不能部署词库、关闭引擎或打开设置。

公开 CI 的编译、CTest、真实引擎和安装检查可以覆盖自动验证部分；实际 Windows 11 桌面中的 TSF 输入、应用兼容性、候选定位和按键延迟仍需要实机验收。Windows Server runner 的成功不代表所有桌面场景都已通过。

如需诊断，请在**普通** PowerShell 中执行：

```powershell
$installDirectory = "$env:ProgramFiles\XMJD\0.1.5+37"
& "$installDirectory\XMJDHost.exe" --health
```

`--health` 返回 `ok` 表示当前 Host 可用，`unavailable` 表示尚未就绪或没有运行。该命令只查询。没有运行中的 Host 时可执行 `--deploy`，成功输出 `deploy-ok`；不要在管理员窗口运行 Host。部署失败请保留错误码及 Logs/Staging，不要删除词库。

## 从源码构建

普通用户只需要上面的 EXE。开发构建需要 Windows x64、Visual Studio 2022/2026 的 C++ 桌面工具（含 x64/x86 工具及 SDK）、CMake 3.24 或更新版本、7-Zip 和 64 位 PowerShell。VS 2026 还要求 CMake 支持对应生成器。完整 checkout 必须保留 `Windows/` 与 `xmjd/xmjd.zip` 的相对位置。

在仓库根目录执行：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Windows\scripts\build.ps1
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Windows\scripts\package-installer.ps1
```

构建脚本检测已安装的 Visual Studio，校验锁定依赖与方案，构建 x64/Win32，分别运行 CTest，合并为带逐文件 SHA-256 清单的交付目录和 ZIP。CI 还运行真实 librime/Lua/OpenCC 候选和上屏测试。任何原生命令失败即停止。安装器使用固定 SHA-256 的 Inno Setup 6.5.4 编译器。

```text
Windows/out/build/x64/Release/         Host、x64 TIP、测试工具、运行时资源
Windows/out/build/x86/Release/         x86 TIP、测试工具
Windows/out/package/                  双架构开发交付及 ZIP
Windows/out/release/                  EXE 安装程序、对应源码及校验值
```

单架构构建使用 `-Architecture x64` 或 `x86`；完整交付必须使用默认 `all`。已有同名输出不会覆盖。校验交付支持目录或 ZIP，也可在其他平台的 PowerShell 执行：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Windows\scripts\build.ps1 -VerifyPackage ".\Windows\out\package\XMJD-0.1.5+37-windows-x64-x86-Release.zip"
```

开发安装需要管理员的 64 位 PowerShell：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Windows\scripts\install.ps1
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Windows\scripts\register.ps1 -InstallDirectory "$env:ProgramFiles\XMJD\0.1.5+37"
```

注册固定使用 HKLM 双位数 COM/TSF 视图。两种 TIP 从 HKLM Registry64 的 `Software\XMJD\HostExecutablePath` 读取 Host；完整注册还包含 `RegistrationComplete` 与带引号的登录启动项。重复完整注册不再执行；失败逆序回滚，包括失败的架构。路径所有权不匹配时拒绝修改。安装器不会启动提权 Host。

## 架构与依赖

TIP 只处理 TSF 编辑会话和候选 UI，通过同一登录会话的本地管道连接 Host。输入事务共享 50 ms 截止时间；不确定结果会使连接失效，不重放按键，不应用迟到回复。上下文、会话和候选 revision 独立校验，旧组合不转写新字段。候选支持应用接管 UI 和独立非激活窗口。

`librime.lock.json` 固定 librime **1.16.1**、core `de4700e9f6b75b109910613df907965e3cbe0567`、librime-lua `68f9c364a2d25a04c7d4794981d7c796b05ab627`、Lua **5.4.8**、OpenCC **1.1.9** 和工件/许可证哈希。Windows 原生代码按 GPLv3 分发；官方引擎含 GPL-3.0 的 octagram。Release 同时提供第三方对应源码和原始许可证，详见 `THIRD_PARTY_NOTICES.txt`。源码包脚本保留上游构建文件和准确提交来源。

语音目前仅支持 API 转写；离线语音、翻译、词库同步、自动更新、ARM64 尚未实现。`Windows/VERSION` 是 Windows 的唯一版本输入；Apple 平台不包含在此独立仓库中。
