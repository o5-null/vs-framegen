# 收集最近 6 小时的系统崩溃/显卡驱动事件与相关应用错误
$ErrorActionPreference = 'SilentlyContinue'
$start = (Get-Date).AddHours(-6)

"=== System: Kernel-Power / BugCheck / nvlddmkm / Display / WHEA ==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start} |
  Where-Object { $_.ProviderName -match 'Kernel-Power|BugCheck|nvlddmkm|Display|WHEA|volmgr' } |
  Select-Object TimeCreated, Id, ProviderName, LevelDisplayName, @{n='Msg';e={ ($_.Message -replace "`r?`n",' ') }} |
  ForEach-Object { "{0} | id={1} | {2} | {3} | {4}" -f $_.TimeCreated, $_.Id, $_.ProviderName, $_.LevelDisplayName, $_.Msg.Substring(0,[Math]::Min(300,$_.Msg.Length)) }

"`n=== Application: 崩溃的 exe / WER ==="
Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=$start} |
  Where-Object { $_.ProviderName -match 'Application Error|Windows Error Reporting|Application Hang' -and $_.Message -match 'vk_cuda|mpv|vspipe|vsgpu' } |
  Select-Object TimeCreated, Id, ProviderName |
  ForEach-Object { "{0} | id={1} | {2}" -f $_.TimeCreated, $_.Id, $_.ProviderName }

"`n=== Application Error 详情（含故障模块）==="
Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=$start} |
  Where-Object { $_.ProviderName -eq 'Application Error' } |
  Select-Object -First 8 |
  ForEach-Object { "{0} :: {1}" -f $_.TimeCreated, (($_.Message -replace "`r?`n",' ')) }

"`n=== 启动记录（判断是否重启）==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start; Id=12,13,6005,6006,6008} |
  Select-Object -First 12 |
  ForEach-Object { "{0} | id={1} | {2} | {3}" -f $_.TimeCreated, $_.Id, $_.ProviderName, (($_.Message -replace "`r?`n",' ').Substring(0,[Math]::Min(120,$_.Message.Length))) }
