# seekleak CSV quick plot: prints per-sample columns min/max and the slope from first to last.
# ASCII only. Usage: powershell -NoProfile -ExecutionPolicy Bypass -File test\sim.ps1 -Name rel2-copy -Col 6
param([string]$Name = 'rel2-copy', [int]$Col = 6)
$dir = 'E:\code\dlssg-vfi\vk-interop\results\seekleak'
$csv = Join-Path $dir ($Name + '-vram.csv')
$rows = @()
foreach ($line in (Get-Content $csv)) {
  if ($line -match '^\s*[0-9]') {
    $p = $line -split "`t"
    if ($p.Count -gt $Col) { $rows += [double]$p[$Col] }
  }
}
if ($rows.Count -lt 4) { Write-Output 'too few samples'; exit }
Write-Output ('n=' + $rows.Count + ' first=' + $rows[0] + ' last=' + $rows[-1] + ' delta=' + [math]::Round($rows[-1] - $rows[0], 1))
$min = ($rows | Measure-Object -Minimum).Minimum
$max = ($rows | Measure-Object -Maximum).Maximum
Write-Output ('min=' + [math]::Round($min, 1) + ' max=' + [math]::Round($max, 1) + ' range=' + [math]::Round($max - $min, 1))
