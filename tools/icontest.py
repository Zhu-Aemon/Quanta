import subprocess, os
env = dict(os.environ)
env['PATH'] = r'C:\msys64\ucrt64\bin;' + env['PATH']
cf = subprocess.run([r'C:\msys64\ucrt64\bin\pkg-config.exe', '--cflags', '--libs', 'cairo', 'fontconfig'],
                    capture_output=True, text=True, env=env).stdout.split()
b = subprocess.run([r'C:\msys64\ucrt64\bin\g++.exe', '-std=c++20', 'tools/iconprobe.cpp',
                    '-o', 'build/iconprobe.exe'] + cf, capture_output=True, text=True, env=env)
print('build rc', b.returncode)
print(b.stderr[-800:])
if b.returncode == 0:
    env['QUANTA_ASSET_DIR'] = 'D:/Quanta/assets'
    r = subprocess.run([r'D:\Quanta\build\iconprobe.exe'], capture_output=True, text=True, env=env)
    print(r.stdout)
    print('ERR', r.stderr[:400])
