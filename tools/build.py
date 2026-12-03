"""构建 quanta 并报告错误。"""
import subprocess, os

env = dict(os.environ)
env['PATH'] = r'C:\msys64\ucrt64\bin;' + env['PATH']
r = subprocess.run([r'C:\msys64\ucrt64\bin\cmake.exe', '--build', r'D:\Quanta\build', '-j', '8'],
                   capture_output=True, text=True, encoding='utf-8', errors='replace',
                   env=env, timeout=1200)
lines = (r.stdout + r.stderr).splitlines()
errs = [l for l in lines if 'error:' in l]
print('rc', r.returncode, '| errors', len(errs))
for e in errs[:15]:
    print('  ', e[:200])
if r.returncode == 0:
    print('\n'.join(lines[-3:]))
