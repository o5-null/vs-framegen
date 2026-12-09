# 7 天内的致命硬件错误、BSOD 明细与转储文件
$ErrorActionPreference = 'SilentlyContinue'
$start = (Get-Date).AddDays(-7)

"=== WHEA 事件（7 天）==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start; ProviderName='Microsoft-Windows-WHEA-Logger'} |
  Select-Object -First 15 |
  ForEach-Object {
    $x = [xml]$_.ToXml()
    $d = ($x.Event.EventData.Data | ForEach-Object { "$($_.Name)=$($_.'#text')" }) -join '; '
    "{0} | id={1} | {2}" -f $_.TimeCreated, $_.Id, $d.Substring(0,[Math]::Min(400,$d.Length))
  }

"`n=== Kernel-Power 41 明细（7 天）==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start; Id=41} |
  Select-Object -First 10 |
  ForEach-Object {
    $x = [xml]$_.ToXml()
    $d = ($x.Event.EventData.Data | ForEach-Object { "$($_.Name)=$($_.'#text')" }) -join '; '
    "{0} | {1}" -f $_.TimeCreated, $d
  }

"`n=== BugCheck 1001 ==="
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$start; Id=1001} |
  Select-Object -First 10 |
  ForEach-Object { "{0} | {1}" -f $_.TimeCreated, (($_.Message -replace "`r?`n",' ').Substring(0,[Math]::Min(300,$_.Message.Length))) }

"`n=== 转储文件 ==="
Get-ChildItem C:\Windows\Minidump -ErrorAction SilentlyContinue | Select-Object -Last 8 Name, Length, LastWriteTime | Format-Table -AutoSize | Out-String
Get-Item C:\Windows\MEMORY.DMP -ErrorAction SilentlyContinue | Select-Object FullName, Length, LastWriteTime | Format-List | Out-String

"`n=== 当前 CPU / 温度相关 ==="
(Get-CimInstance Win32_Processor | Select-Object Name, MaxClockSpeed, NumberOfCores, LoadPercentage | Format-List | Out-String)
