"""1080 上限 + 插帧 的端到端：检查 SR 输出尺寸与回转，并验证 2x/预缩路径。"""
import sys
sys.path.insert(0, r'E:\code\dlssg-vfi\vs-fg\test')
sys.path.insert(0, r'E:\code\dlssg-vfi\k7sfunc\src')
import re, subprocess

# 直接跑现有契约测试，避免重复造
for cmd in (
    [r'E:\code\dlssg-vfi\.venv\Scripts\python.exe', r'E:\code\dlssg-vfi\vs-fg\test\new_sr.py', 'h:1080', '0.4'],
    [r'E:\code\dlssg-vfi\.venv\Scripts\python.exe', r'E:\code\dlssg-vfi\vs-fg\test\new_sr.py', 'w:1920', '0'],
    [r'E:\code\dlssg-vfi\.venv\Scripts\python.exe', r'E:\code\dlssg-vfi\vs-fg\test\new_sr.py', 'dlaa', '0.3'],
):
    r = subprocess.run(cmd, capture_output=True, text=True)
    out = (r.stdout or '') + (r.stderr or '')
    keep = [ln for ln in out.splitlines() if re.search(r'(out=|degenerate|error|Error|FAIL|尺寸|大小)', ln)]
    print('$ ' + ' '.join(cmd[1:]))
    print('\n'.join(keep[-6:]) or out[-400:])
    print('exit', r.returncode)
