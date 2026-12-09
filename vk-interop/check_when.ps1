# 01:00~01:40 期间仓库内被修改的文件（定位 BSOD 0x50 时在跑什么）
$ErrorActionPreference = 'SilentlyContinue'
$lo = [datetime]'2026-12-08 01:00'
$hi = [datetime]'2026-12-08 01:40'
$files = Get-ChildItem E:\code\dlssg-vfi -Recurse -File |
         Where-Object { $_.LastWriteTime -gt $lo -and $_.LastWriteTime -lt $hi -and $_.FullName -notmatch '\\\.git\\' }
"count=" + $files.Count
$files | Sort-Object LastWriteTime | Select-Object -Last 20 LastWriteTime, FullName |
  ForEach-Object { "{0:HH:mm:ss}  {1}" -f $_.LastWriteTime, $_.FullName }

"=== Minidump ==="
if (Test-Path C:\Windows\Minidump) {
  Get-ChildItem C:\Windows\Minidump\*.dmp | ForEach-Object { "{0}  {1} MB" -f $_.Name, [math]::Round($_.Length/1MB,1) }
} else { "无 C:\Windows\Minidump 目录" }
