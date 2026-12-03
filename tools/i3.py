import subprocess, os

env = dict(os.environ)
env['PATH'] = r'C:\msys64\ucrt64\bin;' + env['PATH']
cf = subprocess.run([r'C:\msys64\ucrt64\bin\pkg-config.exe', '--cflags', '--libs', 'cairo', 'fontconfig'],
                    capture_output=True, text=True, env=env).stdout.split()
b = subprocess.run([r'C:\msys64\ucrt64\bin\g++.exe', '-std=c++20', 'tools/icon3.cpp',
                    '-o', 'build/icon3.exe'] + cf + ['-lgdi32'],
                   capture_output=True, text=True, env=env)
print('build rc', b.returncode)
print(b.stderr[-900:])
if b.returncode == 0:
    r = subprocess.run([r'D:\Quanta\build\icon3.exe'], capture_output=True, text=True, env=env)
    print(r.stdout)
    print('ERR', r.stderr[:400])
