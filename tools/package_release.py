"""Makes the ZIP file for a GitHub release: python tools/package_release.py

Needs build/moh_vanguard.exe (tools/build.py), the launcher (sh tools/build_rust.sh launcher) and build/extracted. The version is
the one in launcher/Cargo.toml. Refuses to pack
missing DLLs, the game program or folder names of this PC. Needs numpy.
"""
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
import zipfile

import numpy as np

from build import find_clang

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = os.path.join(ROOT, 'launcher', 'target', 'x86_64-pc-windows-gnullvm', 'release')
README = """Medal of Honor: Vanguard - unofficial PC port, version {version}

1. Unpack this ZIP file into a folder you can write to (not Program Files).
2. Start Launcher.exe. Windows may warn about an unknown program: More info, Run anyway.
3. Choose your own disc image (.iso) of the USA release, SLUS-21597, and press Play.

The image is not included, and nobody here can tell you where to download it: make it from your own disc.
Other releases (Europe, Japan) and modified or compressed images do not work.

Needs Windows 10 (1903) or 11, 64-bit, and a graphics card with Vulkan or Direct3D 12. If the launcher does not open,
install the WebView2 runtime from Microsoft; Windows 11 has it.

Saves are in the folder memcard, settings in moh.ini. To move to a newer version,
copy these two into its folder.
If something goes wrong, moh.log and crash.log say what the game did.

The code of the port is free software under the GNU General Public License 3 or later (LICENSE.txt). Its source:
https://github.com/dimas3007/moh-vanguard-recompiled

This is a fan project, not made or supported by Electronic Arts. The game and its names belong to their owners.
"""


WEBVIEW2 = """Copyright (C) Microsoft Corporation. All rights reserved.

Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
following conditions are met:

   * Redistributions of source code must retain the above copyright notice, this list of conditions and the following
disclaimer.
   * Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following
disclaimer in the documentation and/or other materials provided with the distribution.
   * The name of Microsoft Corporation, or the names of its contributors may not be used to endorse or promote products
derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE."""


def fail(why):
    sys.exit('NOT PACKED: ' + why)


def notices():
    """Licence texts of everything linked into the two programs."""
    out = ['Third-party software in this package, with the licence texts.\n']
    seen, missing = {}, []
    for crate in ('render', 'launcher'):
        meta = json.loads(subprocess.run(['cargo', 'metadata', '--format-version', '1', '--locked', '--offline', '--filter-platform',
                                          'x86_64-pc-windows-gnullvm'], cwd=os.path.join(ROOT, crate), capture_output=True, check=True).stdout)
        for p in meta['packages']:
            if p['source']:
                seen[p['name'], p['version']] = p
    texts = {}
    for (name, version), p in sorted(seen.items()):
        folder = os.path.dirname(p['manifest_path'])
        files = [f for f in sorted(glob.glob(os.path.join(folder, '*'))) if os.path.isfile(f)
                 and re.match(r'(licen[cs]e|copying|notice|unlicense)', os.path.basename(f), re.I)]
        if not files:
            missing.append('%s %s' % (name, version))
        out.append('%s %s: %s  %s' % (name, version, p['license'] or 'see text', p['repository'] or ''))
        for f in files:
            t = open(f, encoding='utf8', errors='replace').read().strip()
            texts.setdefault(t, []).append('%s %s' % (name, version))
    llvm = os.path.dirname(os.path.dirname(find_clang()))
    rust = subprocess.run(['rustc', '--print', 'sysroot'], capture_output=True, text=True, check=True).stdout.strip()
    mingw = os.path.join(llvm, 'x86_64-w64-mingw32', 'share', 'mingw32')
    for name, f in (('LLVM runtime libraries', os.path.join(llvm, 'LICENSE.TXT')),
                    ('MinGW-w64 runtime', os.path.join(mingw, 'COPYING.MinGW-w64-runtime.txt')),
                    ('winpthreads', os.path.join(mingw, 'COPYING.winpthreads.txt')),
                    ('Rust standard library', os.path.join(rust, 'share', 'doc', 'rust', 'licenses', 'MIT.txt')),
                    ('Rust standard library', os.path.join(rust, 'share', 'doc', 'rust', 'licenses', 'Apache-2.0.txt'))):
        if not os.path.isfile(f):
            fail('licence text of the %s is missing: %s' % (name, f))
        texts.setdefault(open(f, encoding='utf8', errors='replace').read().strip(), []).append(name)
    texts[WEBVIEW2] = ['WebView2Loader.dll (Microsoft Edge WebView2 SDK)']
    out.append('\nThe crates without a licence file of their own (%s) are under the licence named above.' % ', '.join(missing))
    for t, names in texts.items():
        out.append('\n%s\n%s\n%s\n' % ('=' * 78, ', '.join(names), '=' * 78) + t)
    return '\n'.join(out)


def check_private(name, data):
    """No folder of this PC, and not the account name after a slash."""
    user = os.path.basename(os.path.expanduser('~'))
    folders = [ROOT, os.path.dirname(ROOT), os.path.expanduser('~'), os.environ.get('CARGO_HOME'), '/' + user]
    low = data.lower()
    for f in filter(None, folders):
        for form in {f, f.replace('\\', '/'), f.replace('/', '\\'), f.replace('\\', '\\\\')}:
            for enc in ('utf8', 'utf-16-le'):
                if form.lower().encode(enc) in low:
                    fail('%s contains the folder or name %s' % (name, form))


def check_dlls(files):
    """Every DLL the programs start with is packed or part of Windows."""
    tool = os.path.join(os.path.dirname(find_clang()), 'llvm-objdump.exe')
    system = os.path.join(os.environ['SystemRoot'], 'System32')
    for name, path in files.items():
        for dll in re.findall(r'DLL Name: (\S+)', subprocess.run([tool, '-p', path], capture_output=True, text=True, check=True).stdout):
            if dll.lower() in (n.lower() for n in files) or dll.lower().startswith('api-ms-win-'):
                continue
            if not os.path.isfile(os.path.join(system, dll)):
                fail('%s needs %s, which is not in the package' % (name, dll))


def check_game(name, data):
    """Looks for every 32-byte piece of the game's program files. A few are in every C library (number tables)."""
    pieces = set()
    for f in glob.glob(os.path.join(ROOT, 'build', 'extracted', '*')):
        if not f.endswith('.json'):
            game = open(f, 'rb').read()
            pieces.update(p for p in (game[i:i + 32] for i in range(0, len(game) - 31, 32)) if len(set(p)) >= 10)
    a = np.frombuffer(data, dtype=np.uint8)
    word = np.zeros(max(0, len(a) - 31), dtype=np.uint64)
    for k in range(8):
        word |= a[k:len(word) + k].astype(np.uint64) << np.uint64(8 * k)
    starts = np.array(sorted({int.from_bytes(p[:8], 'little') for p in pieces}), dtype=np.uint64)
    found = {data[i:i + 32] for i in np.nonzero(np.isin(word, starts))[0].tolist()} & pieces
    print('%s: %d of %d pieces of the game program' % (name, len(found), len(pieces)))
    if len(found) > 32:
        fail('%s contains data of the game program' % name)


def main():
    version = re.search(r'^version = "(.+)"', open(os.path.join(ROOT, 'launcher', 'Cargo.toml')).read(), re.M)[1]
    if not glob.glob(os.path.join(ROOT, 'build', 'extracted', '*.ELF')):
        fail('build/extracted is needed to check that no game data is packed')
    dirty = subprocess.run(['git', 'status', '--porcelain'], cwd=ROOT, capture_output=True, text=True).stdout
    if dirty:
        print('WARNING: files are changed since the last commit')
    files = {'moh_vanguard.exe': os.path.join(ROOT, 'build', 'moh_vanguard.exe'), 'Launcher.exe': os.path.join(TARGET, 'Launcher.exe'),
             'WebView2Loader.dll': os.path.join(TARGET, 'WebView2Loader.dll')}
    content = {}
    for name, path in files.items():
        if not os.path.isfile(path):
            fail(path + ' is missing')
        content[name] = open(path, 'rb').read()
        check_private(name, content[name])
        check_game(name, content[name])
    check_dlls(files)
    content['README.txt'] = README.format(version=version).replace('\n', '\r\n').encode()
    content['LICENSE.txt'] = open(os.path.join(ROOT, 'LICENSE'), 'rb').read()
    content['THIRD-PARTY-NOTICES.txt'] = notices().encode()
    folder = 'VanguardPCPort-' + version
    out = os.path.join(ROOT, 'build', 'release', folder + '-win64.zip')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, data in content.items():
            z.writestr(folder + '/' + name, data)
    data = open(out, 'rb').read()
    print('%s\n%.1f MB, SHA-256 %s' % (out, len(data) / 1e6, hashlib.sha256(data).hexdigest()))


if __name__ == '__main__':
    main()
