# seekleak quick report. ASCII only (PS 5.1 reads BOM-less files as ANSI).
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File test\report.ps1 -Name rel2-copy
param([string]$Name = 'rel2-copy')
$dir = 'E:\code\dlssg-vfi\vk-interop\results\seekleak'
$csv = Join-Path $dir ($Name + '-vram.csv')
$log = Join-Path $dir ($Name + '-mpv.log')
$err = Join-Path $dir ($Name + '-stderr.txt')
if (Test-Path $csv) {
  $lines = Get-Content $csv
  Write-Output ('rows=' + $lines.Count)
  $lines | Select-Object -First 3 | Write-Output
  Write-Output '...'
  $lines | Select-Object -Last 4 | Write-Output
} else {
  Write-Output ('missing ' + $csv)
}
if (Test-Path $log) {
  Write-Output '--- mpv log hits ---'
  Select-String -Path $log -Pattern 'Filter error|Disabling filter|teardown:' |
    Select-Object -First 10 | ForEach-Object { $_.Line } | Write-Output
}
if (Test-Path $err) {
  Write-Output ('--- stderr bytes=' + (Get-Item $err).Length + ' ---')
  Select-String -Path $err -Pattern 'error|fail|WARN|import memId' |
    Select-Object -First 6 | ForEach-Object { $_.Line } | Write-Output
}
