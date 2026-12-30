"""Stages the Content Manager as a folder that runs without an installed Python:

  python -I tools/cm_bundle.py <out folder> [--exe build-win/f1ce_content_manager.exe] [--python 3.13.5]

<out folder>/
  f1ce_content_manager.exe
  cm_tools/        cm_backend.py, season_pack.py and the modules it imports, wad_names.txt, blender_decals.py
  cm_tools/_vendor the Python wheels the audio tools need (miniaudio, lameenc; Windows, for the embedded Python)
  python/          the official embeddable Python for Windows (python.org, downloaded once into tools/.cache/)

  python -I tools/cm_bundle.py --vendor tools/_vendor   only the wheels, for running the tools from the repository

Copy the folder's contents next to the launcher (the program opens its own folder's MODS / PLAYER_HELMETS), or zip
it. Linux / Steam Deck: the program uses the system's python3 (SteamOS has one), so only the exe and cm_tools/ (the
audio tools then need pip install miniaudio lameenc).
"""
import argparse
import hashlib
import io
import shutil
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
FILES = ['cm_backend.py', 'season_pack.py', 'build_cache.py', 'sg.py', 'gtf.py', 'entities.py', 'dynamics.py', 'wad.py', 'wad_names.txt',
         'blender_decals.py', 'audio.py', 'commentary_gbr06.txt', 'track_merge.py', 'car_lods.py', 'car_damage.py',
         'car_geometry.py', 'suspension_anim.py']
DEFAULT_PYTHON = '3.13.5'
WHEELS = ['miniaudio==1.73', 'lameenc==1.9.0', 'cffi==2.1.1']   # (cffi: miniaudio's _cffi_backend)


def embeddable(version):
    """The zip of the embeddable Python (cached in tools/.cache)."""
    name = f'python-{version}-embed-amd64.zip'
    cached = TOOLS / '.cache' / name
    if not cached.exists():
        url = f'https://www.python.org/ftp/python/{version}/{name}'
        print(f'downloading {url}')
        with urllib.request.urlopen(url, timeout=120) as r:
            data = r.read()
        cached.parent.mkdir(exist_ok=True)
        cached.write_bytes(data)
    data = cached.read_bytes()
    print(f'{name}: {len(data) // 1024} KB, sha256 {hashlib.sha256(data).hexdigest()}')
    return data


def vendor(dest, version):
    """The WHEELS for the embeddable Python (Windows x64) extracted into dest (downloaded once into tools/.cache)."""
    cache = TOOLS / '.cache' / 'wheels'
    cache.mkdir(parents=True, exist_ok=True)
    tag = ''.join(version.split('.')[:2])
    for spec in WHEELS:
        name = spec.split('==')[0]
        if not list(cache.glob(f'{name}-{spec.split("==")[1]}-*cp{tag}*win_amd64.whl')):
            subprocess.run([sys.executable, '-m', 'pip', 'download', spec, '--no-deps', '--only-binary=:all:',
                            '--python-version', version, '--platform', 'win_amd64', '-d', str(cache), '-q'], check=True)
    dest = Path(dest)
    if dest.exists():
        shutil.rmtree(dest)
    for spec in WHEELS:
        name, ver = spec.split('==')
        whl = next(cache.glob(f'{name}-{ver}-*cp{tag}*win_amd64.whl'))
        with zipfile.ZipFile(whl) as z:
            z.extractall(dest, [m for m in z.namelist() if '.dist-info/' not in m])
        print(f'{whl.name}: extracted')


def main(argv):
    if len(argv) == 2 and argv[0] == '--vendor':
        vendor(argv[1], DEFAULT_PYTHON)
        return 0
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--exe', default=str(TOOLS.parent / 'build-win' / 'f1ce_content_manager.exe'))
    ap.add_argument('--python', default=DEFAULT_PYTHON, help='embeddable Python version (Windows)')
    ap.add_argument('--no-python', action='store_true', help='Linux: the system python3 is used')
    a = ap.parse_args(argv)
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    exe = Path(a.exe)
    if not exe.exists():
        sys.exit(f'{exe} is missing: build the f1ce_content_manager target first')
    shutil.copy2(exe, out / exe.name)
    tools = out / 'cm_tools'
    if tools.exists():
        shutil.rmtree(tools)
    tools.mkdir()
    for f in FILES:
        shutil.copy2(TOOLS / f, tools / f)
    if not a.no_python:
        vendor(tools / '_vendor', a.python)
        py = out / 'python'
        if py.exists():
            shutil.rmtree(py)
        with zipfile.ZipFile(io.BytesIO(embeddable(a.python))) as z:
            z.extractall(py)
        if not (py / 'pythonw.exe').exists():
            sys.exit('the embeddable Python has no pythonw.exe')
    size = sum(f.stat().st_size for f in out.rglob('*') if f.is_file())
    print(f'{out}: {size // (1024 * 1024)} MB')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
