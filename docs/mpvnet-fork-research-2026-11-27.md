# fork mpv.net：多语言 + 原生滤镜 + 最新内核 可行性研究

日期：2026-11-27　源码基线：mpv.net v7.1.2.0（`work/mpvnet-src`，main @ 2026-02）、mpv fork `mpv-src` 0.42.0-UNKNOWN

---

## 0. 结论

三件事都能做，且互相独立，可以分三期落地：

| 目标 | 可行性 | 主要工作量 | 硬阻塞 |
|---|---|---|---|
| 设置界面多语言 | 高 | 改 5 个文件 + 抽取脚本；274 条中文（可选再加 163 条选项名标题） | 无 |
| 原生滤镜 vf_playkit | 高 | 只换 `libmpv-2.dll` + 冒烟 | 需要 `hwdec=d3d11va` + gpu-next |
| 最新 mpv 内核 | 高 | 已经在手（0.42 自建） | 动态链接要平铺 153 个 DLL / 214 MB |

三条关键证据（都是本机实测，不是推测）：

1. **选项名零破坏**：`editor_conf.txt` 里 `file=mpv` 的 73 个设置，option 名在 0.42 的 `DOCS/man/options.rst` 中 **73/73 全部存在**（脚本 `work/mpvnet/option-compat2.ps1`）。
2. **ABI 面极小**：`src/MpvNet/Native/LibMpv.cs` 只声明 19 个入口，我们 `build-msys/libmpv-2.dll` 的 54 个导出全覆盖，缺失 0（`work/mpvnet/api-compat.ps1`）。
3. **vf_playkit 自给自足**：它自己 `LoadLibraryW` 代理与 `vdlssg.dll`（`mpv-src/video/filter/vf_playkit.c:583-669`），不依赖 CLI 专用的 `playkit_load_proxy()`（`player/main.c:466-488`），所以在 libmpv 宿主里直接可用。

---

## 1. fork 形态

### 1.1 上游基本情况

- 仓库 `mpvnet-player/mpv.net`，未归档，最后 push 2026-02-09，release v7.1.2.0（2026-01-09）。
- 许可证 **GPL v2**（`License.txt`，1991 版全文）。分发二进制即须提供完整对应源码——注意这包括我们自己的 `mpv-src` fork。
- 目标框架 `net10.0-windows7.0`（`src/MpvNet.Windows/MpvNet.Windows.csproj`），`PublishSingleFile=true`，输出名 `mpvnet`。
- 依赖极少：`src/Directory.Packages.props` 只有 3 个包（CommunityToolkit.Mvvm 8.4.0、NGettext 0.6.7、Microsoft.Xaml.Behaviors.Wpf 1.1.135）。
- 主窗口是 **WinForms**（`Program.cs:112`），设置/输入编辑器是 **WPF**，libmpv 走 P/Invoke，视频用 `--wid` 嵌入（`Player.cs:99-101`），不是 render API。这点决定了换内核的风险很低：mpv.net 不碰 VO 实现。

### 1.2 建议形态：独立仓库 + 上游 remote

不要把这个 C# 树塞进本仓库（`/work/` 已被 `.gitignore` 第 23 行排除，clone 在这里是本地草稿）。

建议：

```
mpvnet-playkit/            # 独立 git 仓库
   ├─ upstream = mpvnet-player/mpv.net
   └─ 我们只在 5 个文件上留改动 → 每月 rebase upstream/main 成本极低
dlssg-vfi/                 # 本仓库
   └─ tools/package_mpvnet.py   # 打发行包，引用 mpvnet-playkit 的 build 输出 + 我们的 libmpv
```

理由：mpv.net 更新频繁（`editor_conf.txt` 尤其），硬 fork 一个兄弟仓库比 monorepo 好合。若倾向"补丁集 overlay"（`git am` 一串 patch 到干净上游），代价是多维护一套 patch 队列，收益是升级自动——只有在我们要改超过 15 个文件时才值得。

### 1.3 构建环境

本机只有 **.NET SDK 8.0.401**，编不了 `net10.0-windows7.0`。需要装 .NET 10 SDK（`winget install Microsoft.DotNet.SDK.10` 或 dotnet-install 脚本），然后：

```powershell
dotnet restore src/MpvNet.sln
dotnet build src/MpvNet.sln -c Debug      # 输出 src/MpvNet.Windows/bin/Debug/
powershell lang/create-mo-files.ps1       # 直接写进 bin/Debug/Locale/<lang>/LC_MESSAGES/mpvnet.mo
```

上游 CI 用的是 `msbuild` + `nuget restore`（`.github/__workflows__ currently flawed/build.yml`），`dotnet build` 等价可用。降级到 net8 不划算：代码可能用到 C# 14 语法，改 TFM 会引入 LangVersion 与 API 差异。

---

## 2. 目标一：设置界面多语言

### 2.1 现状：菜单已译，两个编辑器整窗未译

| 区域 | 状态 | 证据 |
|---|---|---|
| 右键主菜单、MsgBox 框架 | 已译 | `src/MpvNet/InputHelp.cs:169` `Add(b, new (_("Config"), _("Show Config Editor"), ...))` |
| Config Editor（设置）整窗 | **未译** | `ConfWindow.xaml.cs` 里 `Translation.` 出现 0 次；标题/帮助裸赋值 |
| Input Editor 整窗 | **未译** | `InputWindow.xaml` 全部硬编码英文 |
| 设置项名称/帮助/选项描述 | **未译** | 来自嵌入式资源 `Resources/editor_conf.txt`（1192 行，纯英文） |

现有机制：gettext/.po + 仓库内 vendored 的 `src/NGettext.Wpf`。`Translator.Current = new WpfTranslator()`（`Program.cs:21`）→ `CompositionRoot.Compose("mpvnet", culture, Folder.Startup + "Locale")` → 加载 `<exe>/Locale/<lang>/LC_MESSAGES/mpvnet.mo`。应用代码统一用 `src/MpvNet/Global.cs:12-13` 的两个助手：

```csharp
public static string _(string value) => Translator.Current!.Gettext(value);
public static string _p(string context, string value) => Translator.Current!.GetParticularString(context, value);
```

`GlobalUsings.cs:8` 有 `global using static MpvNet.Global;`，所以全仓直接写 `_("...")`。**XAML 里一个 `{loc:Gettext}` 都没有**，这是要新增的。

### 2.2 译什么、绝对不译什么

`Conf.LoadConf` 把 editor_conf 的每个 section 读成 `Setting`，读的键只有 `name / file / directory / help / url / width / option-name-width / type`，`option` 的值按**首个空格**拆成 `Name` + `Help`（`src/MpvNet.Windows/Conf.cs:27-33`）。

| 字段 | 能否翻译 | 原因 |
|---|---|---|
| `name` | **不能** | 它就是 mpv 选项名，`GetContent` 直接写进 mpv.conf（`ConfWindow.xaml.cs:364`） |
| `file` / `default` | 不能 | 决定写哪个文件、默认值比较 |
| `option` 的值部分 | 不能 | 是字面值 `auto`/`nvdec`/`2`；但**前半个空格后的描述可以**，103 条有描述 |
| `help` | 能 | 150 条 |
| `directory` | 能 | 21 个不同路径，直接决定左侧树 |
| option 的 `Text` | 不能动 | `OptionSettingOption.Text => _text ?? Name`，默认项只加 " (Default)" |

所以最小的可译集合 ≈ **150 help + 103 option 描述 + 21 目录 = 274 条/语言**。

代价是：中文用户看到的**选项标识仍是英文**（`hwdec`、`scale`、`vd-lavc-threads`）。这在同类软件里是常态（mpv 选项名本身就是 API），但如果你要"全中文"，就需要下面的 `title` 扩展。

### 2.3 实施步骤

**第 1 步：XAML chrome（11 处）**

根标签加命名空间，然后替换字面量：

```xml
xmlns:loc="clr-namespace:NGettext.Wpf;assembly=NGettext.Wpf"
...
Title="{loc:Gettext 'Config Editor'}"
```

- `ConfWindow.xaml`：`Title`(:13)、`HintText="Find a setting (Ctrl+F)"`(:49)、`Text="Menu"`(:109)、右键 5 项(:121/127/132/138/143)。
- `InputWindow.xaml`：`Title`(:10)、`HintText`(:38)、列头 Name/Input/Command(:95/102/139)。
- `ConfWindow.xaml.cs:471` 的 MessageBox 用 `_("Changed theme settings require mpv.net being restarted.")`。

时序问题要处理：`WpfTranslator.InitNGettextWpf()` 只在第一次 `Gettext`/`GetParticularString` 时 `CompositionRoot.Compose`（`WpfTranslator.cs:37-44`），而 XAML 的 `{loc:Gettext}` 直接读静态 `Localizer`。若窗口在首次 `_()` 之前就被解析，轻则拿到空串（`Translation._` 是 `Localizer?.Gettext(...) ?? ""`），重则 `NullReferenceException`。保险做法：`Program.cs:21` 之后立刻调一次 `Translator.Current.Gettext("")` 完成初始化，或在 `WpfTranslator` 构造器里 Init。

**第 2 步：editor_conf 文本在加载时包一层翻译**

改 `src/MpvNet.Windows/Conf.cs`，`LoadConf` 读出后：

```csharp
setting.Help = _p("conf-help", rawHelp);                       // 150 条
setting.Directory = _p("conf-dir", rawDirectory);              // 21 条
option.Help = _p("conf-option", rawOptionHelp);                // 103 条
```

用 `_p`（pgettext）而不是 `_` 的原因：裸 msgid 会撞车——"Video"、"Auto"、"Preset" 这类词在菜单与设置里含义不同，靠 context 分开才能各译各的。另外**保留原文**（`setting.HelpRaw`），下一步要用。

**第 3 步：搜索框不能因为翻译就废掉**

`SearchTextChanged()`（`:395-422`）只有两种模式：命中 `FilterStrings` 里的 `"<目录>:"` 就按目录过滤，否则逐控件 `ISettingControl.Contains(text)`。而 `StringSettingControl.Contains`（`StringSettingControl.xaml.cs:43-55`）查的是**显示文本**（Title/Help/Value）。后果：

- 帮助翻成中文后，用户搜 "hwdec" 仍能命中（name 是英文），但搜 "scaler" 命不中了。
- 目录翻成中文后，构造函数里 `SearchText = "General:"`（:46）失配，进入文本搜索模式，界面一打开是空的。
- `ShowMpvNetSpecificSettings` 靠 `SearchText = "mpv.net"`（:541）——它其实是搜帮助里写的 "mpv.net 专有"，帮助翻译后就失效。

修法：
1. `Contains()` 同时匹配 `HelpRaw`/`Name`（原文）与显示文本，三个控件（String/Option/ComboBox）都要改。
2. 默认搜索改成 `_p("conf-dir", "General") + ":"`，或在 `FilterStrings` 里存"原文→译文"映射。
3. `mpv.net` 专有项改用 `setting.File == "mpvnet"` 判定，不再靠搜字符串。
4. 注意 `App.Settings.ConfigEditorSearch` 会把搜索串持久化，切语言后旧串失配——只会退化为文本搜索，无崩溃，可不处理。

**第 4 步：抽取流程（关键工程点）**

`lang/update-po-and-pot-files.ps1` 现在的做法是：重新生成 `cs-files.txt`（全部 `*.cs`）→ `xgettext -k_ -k_n:1,2 -k_p:1c,2 -k_pn:1c,2,3 --language=c#` → `msgmerge` 更新 `lang/po/*.po`。

好消息：**`_p` 已经是已知关键字**（`-k_p:1c,2`）。
坏消息：`editor_conf.txt` 不是 `.cs`，xgettext 扫不到那 274 条。

加一步生成伪源码即可（不改 xgettext 调用）：

```powershell
# 把 editor_conf.txt 的可译字段转成 _p(...) 调用，输出 work/setting-strings.cs
# 再加进 cs-files.txt，xgettext 就当成普通 C# 串抽走
```

生成物只用于抽取、不进编译（放 `work/` 下，被 gitignore），这样 editor_conf.txt 仍是唯一事实源，不会出现"两个地方都要改"。

**第 5 步（可选）：加 `title` 键，让选项名也能中文显示**

这是本 fork 相对上游的**唯一功能性扩展**，也是"设置界面真的变中文"的关键：

- `Conf.cs` 多读一个键 `title`（缺省回落到 `name`）。
- `StringSettingControl.xaml.cs:22` 改成 `TitleTextBox.Text = stringSetting.Title ?? stringSetting.Name;`。
- **写回逻辑一个字都不能动**：`GetContent` 用的仍是 `setting.Name`。
- 搜索同时匹配 `Name` 与 `Title`。
- editor_conf.txt 每个 section 加一行 `title = ...`，163 条。

工作量对比：274 条 vs 437 条/语言。

**第 6 步：po 与语言表**

- 已有 9 个语言（bg/de/fr/ja/ko/pl/ru/tr/zh_CN）。我们只需保证 `zh_CN.po` 完整；其它语言留 msgid 原文也能跑（gettext 回落到英文）。
- 已有语言不用改代码。要加新语言（比如 `chinese-taiwan`）需三处同步：`WpfTranslator.Languages` 表、`editor_conf.txt` 的 `language` option 列表、`lang/po/<lang>.po`。

### 2.4 已知坑

| 坑 | 说明 |
|---|---|
| 翻译时序 | `Localizer` 懒初始化，XAML 先解析会拿到空串（`Translation._` 在 Localizer 为 null 时返回 `""`）——必须提前 Init |
| 换行 | help 里的 `\n` 是字面转义（`Conf.cs:59-60` 负责替换），po 里必须原样保留 |
| 同名 msgid | "Video"/"Auto"/"Preset"/"Menu" 多处出现，必须用 context 区分，否则一处译错全错 |
| 默认项标记 | `Text = Name + " (Default)"` 是代码拼的；要中文得改成 `Name + _(" (Default)")` 并进 pot |
| 语言切换 | mpv.net 本来就要重启（editor_conf 的 help 自己写着），所以不必做运行时热切换 |

---

## 3. 目标二：原生滤镜 vf_playkit

### 3.1 它现在的能力

`mpv-src/video/filter/vf_playkit.c`，注册名 `playkit`，参数：

```
multi(默认6, 上限 6) log outfmt dll proxy_dir matrix full_range pipe
```

`multi` 被 `MPCLAMP(multi-1, 1, PK_MAX_OUT=5)` 钳到 2..6（`:42`、`:511`）。

用法：`vf=playkit:multi=4`（`proxy_dir` 缺省取 dll 所在目录，`:583-669` 自己 `LoadLibraryW` 代理、`LoadLibraryExW` vdlssg.dll、取 `vdlssg_bridge_{create,process,destroy}`）。

### 3.2 前提条件（决定它能不能在 mpv.net 里跑起来）

```
:429-442  if (!info->hwdec_devs) → 报错 "no hwdec device information"
          hwdec_devices_get_by_imgfmt_and_type(..., IMGFMT_D3D11, AV_HWDEVICE_TYPE_D3D11VA)
          if (!hwctx) → 报错 "no D3D11VA device"
```

- **必须** `hwdec=d3d11va`（`auto`/`auto-safe` 在 Windows 上通常会选到它，但显式写更稳；`auto-copy` 会退化成 CPU 帧直接失败）。
- VO 必须能吃 D3D11 帧：`vo=gpu-next` + 默认 `gpu-context=d3d11`（mpv.net 不覆盖 vo，走默认即满足）。
- `outfmt` 必须留空：`:1464-1468` 明确拒绝把硬件帧转成其它格式。
- 与 `vapoursynth` 滤镜**不能串**：VS 走 CPU 帧，playkit 要 D3D11 帧。两者按引擎二选一，不能同时进 vf 链。

### 3.3 在 mpv.net 里的落点

技术上零障碍——mpv.net 只是 libmpv 宿主，`vf` 是普通属性。真正的问题是**怎么给用户一个设置入口**，而且这个问题与上一轮评估（把 VS 参数搬进设置界面）是同一个：`vf=playkit:multi=4:dll=...` 是**一条字符串属性**，而 mpv.net 的 Config Editor 一个 `Setting` 只对应 mpv.conf 里的一行 `name = value`。

两条路：

- **A. 单行 StringSetting**：在 editor_conf 加 `name = vf`、`file = mpv`、`help = ...`。可行但是 UX 灾难（用户要自己拼过滤器语法，且会和用户的其它 vf 冲突）。
- **B. 在 mpv 侧加真选项**（上一轮评估里的"方案 B"）：`--playkit-multi`、`--playkit-proxy-dir` 等，由 mpv 内部拼成 vf。这样 Config Editor 天然能管（一选项一行），但要在 `mpv-src` 加选项表 + 一条"选项变化 → 重设 vf"的逻辑，且 vf_playkit 的参数模型是"过滤器参数"不是"全局选项"，需要写转换层。

- **C. fork 里加一个专属设置页**（推荐）：不复用 Config Editor 的数据模型，直接写一个 WPF 页面（Multi=2..6 的 ComboBox、proxy_dir 的文件夹选择、日志开关），落到 mpv.conf 的一行 `vf=` 或独立的 `mpvnet.conf` 键。代价是多一个窗口，收益是彻底摆脱 editor_conf 的行模型，以后 VS 的 `multi/scene/pre_h/duplicate` 也能放进来。

选 C 时，`editor_conf.txt` 保持原样（避免与上游冲突），我们的选项全部走 `mpvnet.conf` + `App.ProcessProperty` 新分支。

### 3.4 需要实测的（换内核后）

1. `wid` 嵌入 + `hwdec=d3d11va` + playkit 是否出帧、是否掉帧（playkit 是同步滤镜，会吃掉 VO 的并行度）。
2. 生成帧的时间戳是否正确（`:1589-1599` 按 `(cur.pts - prev.pts)/multi` 均分，掉帧场景要验）。
3. 双 GPU 机器上 D3D11 设备与 VO 是否同一块卡。
4. 与 `--video-sync=display-resample` 等时钟策略的搭配。

---

## 4. 目标三：最新 mpv 内核

### 4.1 兼容性证据（三条，全部本机实测）

| 检查项 | 方法 | 结果 |
|---|---|---|
| 73 个 `file=mpv` 设置项 | 逐个在 `mpv-src/DOCS/man/options.rst` 找 `--<name>` | **73/73 存在**（0.41→0.42 无改名/删除） |
| 19 个 P/Invoke 入口 | `objdump -p build-msys/libmpv-2.dll` 对照 `LibMpv.cs` 的 extern 名 | **19/19 导出**（dll 共 54 个导出） |
| 视频/窗口路径 | 读代码 | 走 `--wid` 嵌入，不用 render API，VO 实现变更不影响 mpv.net |

另外 mpv.net 只 P/Invoke 这 19 个函数，全部是 `client.h` 的稳定 API（`mpv_create`/`mpv_command`/`mpv_get_property`/`mpv_observe_property`/`mpv_wait_event` …），`mpv_client_api_version` 都没调——API 版本演进对它透明。

CI 里上游自己的注释也支持这个判断："In principle, only update this binary file when significant feature changes occur"——即官方也把 libmpv 当稳定二进制替换。

### 4.2 替换动作

```powershell
# 官方包是自包含单文件；我们的是动态链接
copy mpv-src\build-msys\libmpv-2.dll  <mpvnet>\libmpv-2.dll
# 再平铺依赖（见 4.3）
```

### 4.3 打包代价：153 个 DLL / 214 MB

MSYS2 CLANG64 的构建是**动态链接**的（`mpv-src/scripts/package_windows.py` 开头的注释就是这个问题的答案），要跟着平铺。对照已有的 `mpv.net-playkit-2026.11.26` 发行包（`docs/mpv-net-playkit-2026-11-26.md:196-198`）：

| 项 | 官方 mpv.net 包 | 换成我们的 libmpv |
|---|---|---|
| `libmpv-2.dll` | **111.7 MB**（自包含单文件） | 15.3 MB |
| 需要平铺的依赖 | 0 | **153 个 DLL / 214.4 MB** |
| libmpv 部分小计 | 111.7 MB | 229.7 MB |
| mpvnet 整包 | 967.5 MB | ≈ 1085 MB（+12%） |

最大的几个依赖：libx265-217 20.2 MB、avcodec-63 18.6、libaom 9.3、libshaderc_shared 8.5、libSvtAv1Enc-4 7.8、python315 7.5、avfilter-12 6.2。

净增只有 118 MB，因为它替掉的是一个 112 MB 的静态自包含库。三个选择：

1. **平铺**（最省事）：复用 `package_windows.py` 的 `SYSTEM_DLLS` 白名单与平铺逻辑，把 153 个 DLL 拷到 mpvnet.exe 同级。风险：同名冲突（引擎包里的 `version.dll` 代理**不能**放根目录，否则会顶替系统同名库被全进程加载）。
2. **静态构建 libmpv**：目标就是把 229.7 MB 压回 ~112 MB 的单文件，与官方形态一致。多一轮 msys 构建 + ffmpeg 静态配置成本，长期最优。
3. **混合**：只把 ffmpeg / libplacebo / shaderc 静态化（这三个占 214 MB 里的大头）。

建议先走 1 验证功能，P3 阶段再做 2。

三个选择：

1. **平铺**（最省事）：复用 `package_windows.py` 的 `SYSTEM_DLLS` 白名单与平铺逻辑，把 153 个 DLL 拷到 mpvnet.exe 同级。风险：同名 DLL 冲突（如 `version.dll` 代理是给引擎包用的，不能放根目录）。
2. **静态构建 libmpv**：`-Ddefault_library=static` + 静态 ffmpeg，目标 ~50 MB 单文件。要多一轮 msys 构建成本，但产物与官方形态一致，长期最优。
3. **混合**：ffmpeg/placebo 静态，其余动态。

建议先走 1 验证功能，P3 阶段再做 2。

### 4.4 版本差异要看的

- 0.42 相对 0.41 的 CLI/属性变化：本机选项名检查已覆盖编辑器全部 73 项；剩下要看的是 mpv.net 在 `Player.Init` 里硬编码的那批属性（`media-controls`、`autocreate-playlist`、`input-media-keys`、`osd-duration`、`screenshot-directory`），这些在 0.42 仍在。
- mpv.net 的默认 `--config=yes` + `config-dir` 会把用户 mpv.conf 也吃掉，注意两套配置的优先级（mpvnet.conf 由 .NET 读，mpv.conf 由 libmpv 读）。

---

## 5. 分期建议

| 期 | 内容 | 产出 | 估时（AI 辅助） |
|---|---|---|---|
| P1 | 多语言骨架（XAML + Conf.cs + 搜索 + 抽取脚本）+ zh_CN 274 条 | 设置界面中文（选项名仍英文） | 1.5 天 |
| P2 | 换 libmpv 0.42 + 平铺依赖 + playkit 冒烟 | 我们能跑 vf_playkit 的 mpvnet | 1 天 |
| P3 | `title` 扩展（163 条）/ 专属 PlayKit 设置页 | 全中文界面 + 补帧参数可视化 | 2-3 天 |

P1 与 P2 可并行（不同文件集：P1 全在 `src/MpvNet.Windows`，P2 只碰打包脚本与 libmpv）。

---

## 6. 许可与发行

- **GPLv2**：分发我们的 mpvnet 二进制，必须同时提供完整对应源码（含 `mpv-src` 我们改的那部分、mpvnet 我们的改动）。仓库可以分开，但发布页要能拿到。
- **引擎包不可随包分发**（`docs/licensing.md` 第 4 节已定结论）：`dlss45/xessfg/vfg` 侧的代理与解锁属于本机修改，`nvngx_dlssg.dll` 属 SDK 目标码、禁止独立分发。所以发行包只带 `vf_playkit` + 我们的 `vdlssg.dll` 源码，引擎包让用户按文档自备。
- VS（VapourSynth）侧同理：脚本可发，`vsscript.dll` 等外部运行库不进包。

---

## 7. 待决

1. fork 形态：独立仓库（推荐）还是本仓库内 patch 集？
2. 多语言范围：只译帮助/目录（274 条），还是加 `title` 把选项名也中文化（437 条）？
3. playkit 设置入口：复用 Config Editor（方案 A/B）还是做专属页（方案 C，推荐）？
4. 打包：先平铺 153 DLL 验证，还是直接做静态 libmpv？

---

## 附：本次新增的检查脚本（`work/`，不入库）

| 脚本 | 作用 |
|---|---|
| `conf-stats.ps1` | 统计 editor_conf.txt 的可译量（163 设置 / 150 help / 272 option，其中 103 带描述） |
| `option-compat2.ps1` | 按 `file=` 分组，逐个在 0.42 的 options.rst 里查 mpv 选项名 |
| `api-compat.ps1` | 用 objdump 对比 LibMpv.cs 的 extern 与 libmpv-2.dll 的导出 |
| `dll-stats.ps1` | 统计动态链接需要的 DLL 数量与体积 |
