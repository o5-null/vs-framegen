# 本机 WinDbg / cdb 调试工具（2026-12-15）

用户本机**已安装 WinDbg**（Microsoft Store 版），之前文档里「本机无 cdb / windbg」的说法作废。

## 路径

| 用途 | 路径 |
| --- | --- |
| WinDbg 图形界面（App Execution Alias） | `%LOCALAPPDATA%\Microsoft\WindowsApps\WinDbgX.exe` |
| 安装包目录 | `C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\` |
| 命令行调试器 x64 | `C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\amd64\cdb.exe` |
| cdb 版本 | 10.0.29708.1000 |

确认方法：`Get-AppxPackage *WinDbg*` 得到 `InstallLocation`，内部 `amd64\cdb.exe`。
`cdb.exe` 不在 PATH，需写全路径；也可用 `WinDbgX.exe` 拖入 `.dmp`。

## 已用过的命令

```powershell
$cdb = "C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\amd64\cdb.exe"
# 看异常与调用栈
& $cdb -z "$env:LOCALAPPDATA\CrashDumps\mpv.exe.40736.dmp" -c ".ecxr; k 30; q"
# 完整分析
& $cdb -z "<dump>" -c "!analyze -v; .ecxr; kb; lm; q"
```

- `.dmp` 默认位置：`%LOCALAPPDATA%\CrashDumps\`（WER LocalDumps 自动生成）；项目里另有
  `E:\code\dlssg-vfi\work\dump\mpv.exe.*.dmp`。
- `!analyze -v` 首次会走微软符号服务器（`srv*`），偶发慢；只要栈时用 `k` 就够。

## 本次用途（2026-12-15）

XeSS-FG 播放闪退的转储 `%LOCALAPPDATA%\CrashDumps\mpv.exe.40736.dmp`
（`Access violation c0000005`，发生在 `ExitProcess` 的 DLL 卸载阶段，
`sm86_backend+0x30367` ← `nvngx_dlssg!NVSDK_NGX_VULKAN_Shutdown1+...`），
是崩溃后退出进程时的二次访问冲突；主因看引擎日志 `dlssg_sm86.log`，见
`docs\xessfg-play-crash-2026-12-15.md`。
