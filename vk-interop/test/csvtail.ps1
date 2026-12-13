# seekleak CSV 头尾打印（参数在脚本里改，避免 -File 传参的编码问题）
$name = 'rel1-copy'
$n = 4
$dir = 'E:\code\dlssg-vfi\vk-interop\results\seekleak'
$path = Join-Path $dir ($name + '-vram.csv')
$lines = Get-Content $path
"rows=$($lines.Count)"
$lines | Select-Object -First $n
"..."
$lines | Select-Object -Last $n
$err = Join-Path $dir ($name + '-stderr.txt')
if (Test-Path $err) {
  '--- stderr hits ---'
  Select-String -Path $err -Pattern 'Filter error|freeFilter|importCount|FAIL|WARN|import table' |
    Select-Object -First 15 | ForEach-Object { $_.Line }
}
