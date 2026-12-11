#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Settings shortcuts, provider authorities and task identities follow the APK package."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
ANDROID = '{http://schemas.android.com/apk/res/android}'
manifest_source = (ROOT / 'app/AndroidManifest.xml').read_bytes()
shortcut_source = (ROOT / 'app/res/xml/shortcuts.xml').read_bytes()
with tempfile.TemporaryDirectory(prefix='idroid-identity-') as scratch:
    work = Path(scratch)
    for package in ['dev.idroid.panel', 'dev.idroid.panel.local']:
        resources = work / package
        shutil.copytree(ROOT / 'app/res', resources)
        manifest = work / (package + '.xml')
        environment = dict(os.environ, IDROID_PACKAGE=package, IDROID_APP_LABEL='Identity Test')
        subprocess.run(['python3', 'scripts/prepare-apk-manifest.py', str(manifest), str(resources)],
                       cwd=ROOT, env=environment, check=True)
        tree = ET.parse(manifest)
        assert tree.getroot().get('package') == package
        application = tree.find('application')
        assert application.get(ANDROID + 'label') == 'Identity Test'
        assert application.find('provider').get(ANDROID + 'authorities') == package + '.logs'
        activities = {node.get(ANDROID + 'name'): node for node in application.findall('activity')}
        settings = activities['dev.idroid.panel.SettingsActivity']
        assert settings.get(ANDROID + 'taskAffinity') == package + '.settings'
        assert 'dev.idroid.panel.CameraCaptureActivity' in activities
        intent = ET.parse(resources / 'xml/shortcuts.xml').find('shortcut/intent')
        assert intent.get(ANDROID + 'targetPackage') == package
        assert intent.get(ANDROID + 'targetClass') == 'dev.idroid.panel.SettingsActivity'
    result = subprocess.run(['python3', 'scripts/prepare-apk-manifest.py', str(work / 'invalid.xml')],
                            cwd=ROOT, env=dict(os.environ, IDROID_PACKAGE='invalid-package'),
                            capture_output=True)
    assert result.returncode != 0
assert (ROOT / 'app/AndroidManifest.xml').read_bytes() == manifest_source
assert (ROOT / 'app/res/xml/shortcuts.xml').read_bytes() == shortcut_source
print('APK identity: original/dev package, settings shortcut, log provider, task affinity and source preservation passed')
