# 转储、TDR、驱动版本与崩溃前运行线索
$ErrorActionPreference = 'SilentlyContinue'
$start = (Get-Date).AddDays(-7)

"=== Minidump 列表 ==="
Get-ChildItem C:\Windows\Minidump\*.dmp | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize | Out-String
Get-Item C:\Windows\MEMORY.DMP | Select-Object FullName, Length, LastWriteTime | Format-List | Out-String

"=== 显示驱动 TDR / nvlddmkm 错误事件（7 天）==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start} |
  Where-Object { $_.ProviderName -match 'nvlddmkm|Display' -and $_.LevelDisplayName -match '错误|警告|Error|Warning' } |
  Select-Object -First 20 |
  ForEach-Object { "{0} | id={1} | {2} | {3}" -f $_.TimeCreated, $_.Id, $_.ProviderName, (($_.Message -replace "`r?`n",' ').Substring(0,[Math]::Min(200,$_.Message.Length))) }

"=== 显卡驱动版本 ==="
Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, DriverDate, Status | Format-List | Out-String

"=== 是否安装调试工具 ==="
foreach ($p in @('C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\kd.exe',
                 'C:\Program Files\Windows Kits\10\Debuggers\x64\kd.exe',
                 'C:\Program Files\WindowsApps')) {
  if (Test-Path $p) { "存在: $p" }
}
where.exe kd.exe 2>$null
where.exe windbg.exe 2>$null

"=== 01:20~01:40 前后应用侧活动（mpv/vspipe/vk_cuda）==="
Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=[datetime]'2026-12-08 01:00'; EndTime=[datetime]'2026-12-08 01:40'} |
  Where-Object { $_.Message -match 'mpv|vspipe|vk_cuda|nvlddmkm' } |
  Select-Object -First 10 |
  ForEach-Object { "{0} | id={1} | {2} | {3}" -f $_.TimeCreated, $_.Id, $_.ProviderName, (($_.Message -replace "`r?`n",' ').Substring(0,[Math]::Min(220,$_.Message.Length))) }

"=== WHEA 历史（30 天，只列时间与错误源）==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddDays(-30)} |
  Where-Object { $_.ProviderName -match 'WHEA|BugCheck' } |
  Select-Object TimeCreated, Id, ProviderName, LevelDisplayName |
  ForEach-Object { "{0} | id={1} | {2} | {3}" -f $_.TimeCreated, $_.Id, $_.ProviderName, $_.LevelDisplayName }
