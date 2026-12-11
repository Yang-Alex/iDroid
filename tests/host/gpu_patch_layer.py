#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Exercise layered GPU patch export/application, including authored binary data."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / 'scripts/gpu-patch-layer.sh'

with tempfile.TemporaryDirectory(prefix='idroid-gpu-layer-test-') as scratch:
    directory = Path(scratch)
    repo = directory / 'source with spaces'
    repo.mkdir()

    def git(*args, **kwargs):
        return subprocess.check_output(['git', '-C', str(repo), *args], **kwargs)

    git('init', '-q')
    git('config', 'user.name', 'Patch Layer Test')
    git('config', 'user.email', 'test@example.invalid')
    git('config', 'commit.gpgsign', 'false')
    source = repo / 'runtime.rs'
    source.write_text('base\nstable\nold dev\n')
    git('add', 'runtime.rs')
    git('commit', '-q', '-s', '-m', 'Fixture baseline')
    rev = git('rev-parse', 'HEAD').decode().strip()
    source.write_text('main\nstable\nold dev\n')
    main = directory / 'main.patch'
    main.write_bytes(git('diff', '--binary', '--full-index'))
    original_main = main.read_bytes()
    source.write_text('main\nstable\nnew dev\n')
    (repo / 'authored.bin').write_bytes(bytes(range(256)))
    overlay = directory / 'dev.patch'
    overlay.touch()
    index = (repo / '.git/index').read_bytes()

    def layer(action, check=True):
        return subprocess.run([str(HELPER), action, str(repo), rev, str(main), str(overlay)],
                              check=check, capture_output=True)

    layer('save')
    assert main.read_bytes() == original_main
    assert (repo / '.git/index').read_bytes() == index
    assert b'GIT binary patch' in overlay.read_bytes()
    layer('check')
    saved_overlay = overlay.read_bytes()
    layer('save')
    assert overlay.read_bytes() == saved_overlay
    source.write_text('main\nstable\nunexported edit\n')
    assert layer('check', check=False).returncode != 0
    source.write_text('base\nstable\nold dev\n')
    (repo / 'authored.bin').unlink()
    git('apply', str(main))
    git('apply', str(overlay))
    assert source.read_text() == 'main\nstable\nnew dev\n'
    assert (repo / 'authored.bin').read_bytes() == bytes(range(256))
    layer('check')
    # No dev difference exports as an empty, valid optional layer.
    source.write_text('main\nstable\nold dev\n')
    (repo / 'authored.bin').unlink()
    layer('save')
    assert overlay.read_bytes() == b''
    layer('check')
print('GPU patch layers: export, binary roundtrip, mismatch detection, empty layer and index preservation passed')
