#!/usr/bin/env python3
"""Builds, checks and publishes the PortMaster release of NFSUG1 (docs/RELEASING.md).

  release.py check                       the package sources (launcher, port.json, gameinfo.xml, licenses)
  release.py build   [--out dist]        build the armhf binary in Docker WITHOUT the embedded executable, package
                                         it, verify the zip and write its checksum
  release.py package --binary FILE       package an armhf binary you built yourself (must not embed the executable)
  release.py verify  ZIP [--sha256 FILE] what the release workflow runs on the published zip
  release.py publish [--out dist]        create a draft GitHub release (tag v<version>) with the zip and checksum;
                                         needs the gh CLI, logged in. --publish-now publishes it at once.

The game code is generated from the player's own Speed.exe (tools/recompiler/generate.py), so GitHub cannot build the
binary: `build` runs on your machine. A release binary must not contain Speed.exe (NFSU_EMBED_EXE=OFF): verify
refuses a zip whose binary does. Stdlib only; `build` needs Docker with the nfsu-portmaster-armhf image
(docker build -t nfsu-portmaster-armhf -f portmaster/Dockerfile.armhf portmaster, done here when it is missing).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ElementTree
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ZIP_NAME = 'nfsug1.zip'
PORT_DIR = 'nfsug1'
LAUNCHER = 'NFSUG1.sh'
IMAGE = 'nfsu-portmaster-armhf'
BUILD_DIR = 'build-release'

# Files of the package (inside nfsug1/ unless noted): source in the repository -> name in the zip.
PACKAGE_FILES = [
    ('assets/glyphs_handheld.bin', 'glyphs.bin'),
    ('portmaster/nfsug1/nfsu.cfg', 'nfsu.cfg'),
    ('portmaster/port.json', 'port.json'),
    ('portmaster/gameinfo.xml', 'gameinfo.xml'),
    ('portmaster/README.md', PORT_DIR + '.md'),
]
OPTIONAL_FILES = [('portmaster/screenshot.jpg', 'screenshot.jpg'), ('portmaster/cover.jpg', 'cover.jpg')]
# What the zip must hold, and what it must never hold (the player's game).
REQUIRED = [LAUNCHER] + [PORT_DIR + '/' + n for n in ('nfsu.armhf', 'glyphs.bin', 'nfsu.cfg', 'port.json',
                                                       'gameinfo.xml', PORT_DIR + '.md')]
GAME_FILE = re.compile(r'\.(exe|dll|sys|mad|abk|bun|lzc|mus|asf|ugd)$|(^|/)gamedata/', re.I)
# The PE stub every Windows executable starts with: in the binary only when Speed.exe is embedded in it.
EMBEDDED_EXE_MARK = b'This program cannot be run in DOS mode'


def path(*parts):
    return os.path.join(ROOT, *parts)


def version():
    with open(path('cmake', 'linux.cmake'), encoding='utf-8') as f:
        found = re.search(r'set\(NFSU_VERSION\s+"([^"]+)"\)', f.read())
    if not found:
        sys.exit('cmake/linux.cmake: NFSU_VERSION not found')
    return found.group(1)


def sha256_of(file_path):
    h = hashlib.sha256()
    with open(file_path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def run(command, **kwargs):
    print('+', ' '.join(command))
    subprocess.run(command, check=True, **kwargs)


# ---- check: the package sources ------------------------------------------------------------------------------------

def check_sources():
    problems = []
    script = path('portmaster', LAUNCHER)
    with open(script, 'rb') as f:
        data = f.read()
    if not data.startswith(b'#!/bin/bash'):
        problems.append(LAUNCHER + ': does not start with #!/bin/bash')
    if b'\r' in data:
        problems.append(LAUNCHER + ': has CR line endings (PortMaster needs LF)')
    try:
        port = json.load(open(path('portmaster', 'port.json'), encoding='utf-8'))
        if port.get('name') != ZIP_NAME or port.get('items') != [LAUNCHER, PORT_DIR]:
            problems.append('port.json: name or items do not match the package')
        for key in ('title', 'porter', 'desc', 'inst', 'arch'):
            if not port.get('attr', {}).get(key):
                problems.append('port.json: attr.%s is empty' % key)
    except (OSError, ValueError) as error:
        problems.append('port.json: %s' % error)
    try:
        ElementTree.parse(path('portmaster', 'gameinfo.xml'))
    except (OSError, ElementTree.ParseError) as error:
        problems.append('gameinfo.xml: %s' % error)
    licenses = path('portmaster', PORT_DIR, 'licenses')
    if not (os.path.isdir(licenses) and os.listdir(licenses)):
        problems.append('portmaster/nfsug1/licenses: no license files')
    for source, _ in PACKAGE_FILES:
        if not os.path.isfile(path(*source.split('/'))):
            problems.append('%s is missing' % source)
    return problems


def cmd_check(_):
    problems = check_sources()
    for p in problems:
        print('FAIL', p)
    print('version', version())
    print('package sources: %s' % ('%d problems' % len(problems) if problems else 'ok'))
    return 1 if problems else 0


# ---- package ---------------------------------------------------------------------------------------------------------

def add_file(z, source, name, mode, text=False):
    with open(source, 'rb') as f:
        data = f.read()
    if text:
        data = data.replace(b'\r\n', b'\n')
    info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))     # the same bytes every time
    info.external_attr = (0o100000 | mode) << 16
    info.compress_type = zipfile.ZIP_DEFLATED
    z.writestr(info, data)


def package(binary, out):
    problems = check_sources()
    if problems:
        sys.exit('\n'.join(['the package sources have problems:'] + problems))
    if not os.path.isfile(binary):
        sys.exit('%s: no such file' % binary)
    os.makedirs(out, exist_ok=True)
    zip_path = os.path.join(out, ZIP_NAME)
    with zipfile.ZipFile(zip_path, 'w', zipfile.ZIP_DEFLATED) as z:
        add_file(z, path('portmaster', LAUNCHER), LAUNCHER, 0o755, text=True)
        add_file(z, binary, PORT_DIR + '/nfsu.armhf', 0o755)
        for source, name in PACKAGE_FILES + [f for f in OPTIONAL_FILES if os.path.isfile(path(*f[0].split('/')))]:
            add_file(z, path(*source.split('/')), PORT_DIR + '/' + name, 0o644,
                     text=name.endswith(('.cfg', '.json', '.xml', '.md')))
        licenses = path('portmaster', PORT_DIR, 'licenses')
        for name in sorted(os.listdir(licenses)):
            add_file(z, os.path.join(licenses, name), '%s/licenses/%s' % (PORT_DIR, name), 0o644, text=True)
    digest = sha256_of(zip_path)
    with open(zip_path + '.sha256', 'w', encoding='utf-8', newline='\n') as f:
        f.write('%s  %s\n' % (digest, ZIP_NAME))
    print('%s  %d bytes  sha256 %s' % (zip_path, os.path.getsize(zip_path), digest))
    return zip_path


def cmd_package(args):
    zip_path = package(os.path.abspath(args.binary), args.out)
    return verify(zip_path, zip_path + '.sha256')


# ---- build (Docker, on the machine that has the game's generated code) ------------------------------------------------

def cmd_build(args):
    generated = path('src', 'nfsu', 'generated')
    if not (os.path.isdir(generated) and any(n.endswith('.cpp') for n in os.listdir(generated))):
        sys.exit('src/nfsu/generated is empty: run tools/recompiler/generate.py with your Speed.exe first (README)')
    if subprocess.run(['docker', 'image', 'inspect', IMAGE], stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL).returncode != 0:
        run(['docker', 'build', '-t', IMAGE, '-f', path('portmaster', 'Dockerfile.armhf'), path('portmaster')])
    build = (
        'cmake -S . -B {b} -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake -DCMAKE_BUILD_TYPE=Release '
        '-DNFSU_EMBED_EXE=OFF && ninja -C {b} && arm-linux-gnueabihf-strip -o {b}/nfsu.release.armhf {b}/nfsu.armhf'
    ).format(b=BUILD_DIR)
    run(['docker', 'run', '--rm', '-v', ROOT + ':/src', '-w', '/src', '--entrypoint', 'sh', IMAGE, '-c', build])
    zip_path = package(path(BUILD_DIR, 'nfsu.release.armhf'), args.out)
    return verify(zip_path, zip_path + '.sha256')


# ---- verify ----------------------------------------------------------------------------------------------------------

def verify(zip_path, sha_path=None):
    failures = []

    def check(ok, text):
        print(('ok   ' if ok else 'FAIL ') + text)
        if not ok:
            failures.append(text)

    z = zipfile.ZipFile(zip_path)
    names = z.namelist()
    for name in REQUIRED:
        check(name in names, 'has %s' % name)
    check(not any(GAME_FILE.search(n) for n in names), 'holds no game files (no .exe, game data or gamedata/)')
    size = os.path.getsize(zip_path)
    check(size < 90 * 1024 * 1024, 'zip is %.1f MB (PortMaster limit 90 MB)' % (size / 1048576.0))
    if LAUNCHER in names:
        launcher = z.read(LAUNCHER)
        check(launcher.startswith(b'#!/bin/bash') and b'\r' not in launcher, 'launcher: #!/bin/bash, LF endings')
        check(bool(z.getinfo(LAUNCHER).external_attr >> 16 & 0o100), 'launcher is executable')
    binary_name = PORT_DIR + '/nfsu.armhf'
    if binary_name in names:
        binary = z.read(binary_name)
        elf = binary[:4] == b'\x7fELF' and binary[4] == 1 and binary[5] == 1 and \
            int.from_bytes(binary[18:20], 'little') == 0x28
        check(elf, 'nfsu.armhf is a 32-bit little-endian ARM ELF')
        check(1 << 20 < len(binary) < 40 << 20, 'nfsu.armhf is %.1f MB' % (len(binary) / 1048576.0))
        check(EMBEDDED_EXE_MARK not in binary, 'nfsu.armhf does not embed Speed.exe (NFSU_EMBED_EXE=OFF)')
    if PORT_DIR + '/port.json' in names:
        try:
            port = json.loads(z.read(PORT_DIR + '/port.json'))
            check(port.get('name') == ZIP_NAME and port.get('items') == [LAUNCHER, PORT_DIR],
                  'port.json names the package and its items')
        except ValueError:
            check(False, 'port.json is valid JSON')
    if PORT_DIR + '/gameinfo.xml' in names:
        try:
            ElementTree.fromstring(z.read(PORT_DIR + '/gameinfo.xml'))
            check(True, 'gameinfo.xml parses')
        except ElementTree.ParseError:
            check(False, 'gameinfo.xml parses')
    if sha_path:
        recorded = open(sha_path, encoding='utf-8').read().split()[0].lower()
        check(recorded == sha256_of(zip_path), 'sha256 file matches the zip')
    print('verify: %s' % ('%d failures' % len(failures) if failures else 'all checks passed'))
    return 1 if failures else 0


def cmd_verify(args):
    return verify(args.zip, args.sha256)


# ---- publish ---------------------------------------------------------------------------------------------------------

def notes(tag):
    previous = subprocess.run(['git', 'describe', '--tags', '--abbrev=0', '--match', 'v*', tag + '^'],
                              cwd=ROOT, capture_output=True, text=True)
    span = (previous.stdout.strip() + '..HEAD') if previous.returncode == 0 else 'HEAD'
    log = subprocess.run(['git', 'log', '--no-merges', '--pretty=- %s', span], cwd=ROOT, capture_output=True,
                         text=True).stdout.strip()
    return (
        '## NFSUG1 %s\n\n'
        'Need for Speed Underground for PortMaster (armhf handhelds), built from the PC game\'s own code.\n\n'
        '**Install:** copy `NFSUG1.sh` and the `nfsug1` folder from `nfsug1.zip` into your `ports` folder (or put the '
        'zip in `ports/autoinstall`), then copy your installed PC game into `ports/nfsug1/gamedata/`.\n\n'
        '**You need** your own copy of the game, patched to version 1.4, with a no-DVD `Speed.exe` (US or European). '
        'This release contains no game files, not even the executable, so it cannot run EA\'s copy-protected retail '
        '`Speed.exe`. If you need that, build the port yourself with `NFSU_EMBED_EXE=ON` for your own use (README).\n\n'
        '### Changes\n%s\n\n'
        'SHA-256 of `nfsug1.zip`: see `nfsug1.zip.sha256`.\n' % (tag[1:], log or '- first release')
    )


def cmd_publish(args):
    zip_path = os.path.join(args.out, ZIP_NAME)
    if not os.path.isfile(zip_path):
        sys.exit('%s: run `release.py build` first' % zip_path)
    if verify(zip_path, zip_path + '.sha256'):
        sys.exit('the zip does not verify; not publishing')
    dirty = subprocess.run(['git', 'status', '--porcelain'], cwd=ROOT, capture_output=True, text=True).stdout.strip()
    if dirty and not args.allow_dirty:
        sys.exit('the working tree has uncommitted changes (the binary should come from a committed state); '
                 'commit them, or pass --allow-dirty')
    tag = args.tag or 'v' + version()
    notes_file = os.path.join(args.out, 'release-notes.md')
    with open(notes_file, 'w', encoding='utf-8', newline='\n') as f:
        f.write(notes(tag))
    command = ['gh', 'release', 'create', tag, zip_path, zip_path + '.sha256', '--title', 'NFSUG1 ' + tag[1:],
               '--notes-file', notes_file, '--target', 'main']
    if not args.publish_now:
        command.append('--draft')
    run(command, cwd=ROOT)
    print('%s %s: the release workflow (.github/workflows/release.yml) verifies it when it is published'
          % (tag, 'published' if args.publish_now else 'created as a draft'))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('check').set_defaults(run=cmd_check)
    p = sub.add_parser('build')
    p.add_argument('--out', default=path('dist'))
    p.set_defaults(run=cmd_build)
    p = sub.add_parser('package')
    p.add_argument('--binary', required=True)
    p.add_argument('--out', default=path('dist'))
    p.set_defaults(run=cmd_package)
    p = sub.add_parser('verify')
    p.add_argument('zip')
    p.add_argument('--sha256')
    p.set_defaults(run=cmd_verify)
    p = sub.add_parser('publish')
    p.add_argument('--out', default=path('dist'))
    p.add_argument('--tag')
    p.add_argument('--publish-now', action='store_true')
    p.add_argument('--allow-dirty', action='store_true')
    p.set_defaults(run=cmd_publish)
    args = parser.parse_args()
    sys.exit(args.run(args))


if __name__ == '__main__':
    main()
