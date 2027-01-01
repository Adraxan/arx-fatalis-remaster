#!/usr/bin/python3
"""Arx remaster: make all new textures from your own copy of the game, in one go.

Usage: make_all.py ARX_FATALIS_DIR [OUTPUT_DIR]
ARX_FATALIS_DIR: the folder with data.pak and data2.pak. OUTPUT_DIR: default "textures" beside the source code.
Then start the game with one more --data-dir OUTPUT_DIR.

Needs Python 3 with NumPy, ImageMagick 7 ("magick") and arxtool (cmake --build build --target arxtool; or set ARXTOOL).
It uses half the processor and takes hours. It can be stopped and started again: finished textures are kept.
The results contain art of the original game: keep them for yourself, do not share them.
"""
import os, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(TOOLS))


def tool(name, *args):
    """Run one of the other tools; returns whether it worked"""
    env = dict(os.environ, OMP_NUM_THREADS='1', OPENBLAS_NUM_THREADS='1')
    run = subprocess.run([sys.executable, os.path.join(TOOLS, name), *args], env=env, capture_output=True, text=True)
    if run.returncode:
        print(name, *args[2:], 'failed:', run.stderr.strip().split('\n')[-1], file=sys.stderr)
    return run.returncode == 0


def one(name, source, work, target):
    """One texture: made in the work folder, moved when it is complete"""
    if os.path.exists(os.path.join(target, name + '.png')):
        return True
    if not tool('make_textures.py', '--height-alpha', source, work, '=' + name):
        return False
    made = os.path.join(work, name + '.png')
    if os.path.exists(made):
        os.replace(made, os.path.join(target, name + '.png'))
    return True


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    game = sys.argv[1]
    output = os.path.abspath(sys.argv[2] if len(sys.argv) == 3 else os.path.join(ROOT, 'textures'))
    paks = {f.lower(): os.path.join(os.path.abspath(game), f) for f in os.listdir(game)}
    missing = [f for f in ('data.pak', 'data2.pak') if f not in paks]
    arxtool = os.environ.get('ARXTOOL') or os.path.join(ROOT, 'build', 'arxtool')
    if missing:
        sys.exit('Not in this folder: ' + ', '.join(missing))
    if not shutil.which('magick') or not shutil.which(arxtool):
        sys.exit('Missing: ' + ('ImageMagick 7 (magick)' if not shutil.which('magick') else arxtool))

    graph = os.path.join(output, 'remaster', 'graph')
    target = os.path.join(graph, 'obj3d', 'textures')
    unpacked, work = os.path.join(output, 'unpacked'), os.path.join(output, 'work')
    for folder in (target, unpacked, work):
        os.makedirs(folder, exist_ok=True)
    print('Unpacking the game files')
    subprocess.run([os.path.abspath(arxtool), 'unpak', paks['data.pak'], paks['data2.pak']], cwd=unpacked, check=True,
                   stdout=subprocess.DEVNULL)
    source = os.path.join(unpacked, 'graph', 'obj3d', 'textures')

    with open(os.path.join(TOOLS, 'textures.txt')) as file:
        names = file.read().split('\n')[:-1]
    failed = 0
    with ThreadPoolExecutor(max(1, (os.cpu_count() or 2) // 2)) as pool:
        for count, done in enumerate(pool.map(lambda name: one(name, source, work, target), names), 1):
            failed += not done
            print(f'\rTextures: {count} of {len(names)}', end='', flush=True)
    print('\nMenu, books and other looks of objects')
    failed += not tool('make_menu.py', unpacked, output)
    failed += not tool('make_ui.py', unpacked, output)
    failed += not tool('make_variants.py', source, target, target)
    if failed:
        sys.exit(f'{failed} failed. Start it again to try those once more.')
    shutil.rmtree(unpacked)
    shutil.rmtree(work)
    print('Done. Start the game with: --data-dir', output)


if __name__ == '__main__':
    main()
