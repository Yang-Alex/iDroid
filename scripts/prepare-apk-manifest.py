#!/usr/bin/env python3
"""Keep Java/JNI namespaces stable while giving a development APK its own identity."""
import os
import re
import sys
import xml.etree.ElementTree as ET

ANDROID = 'http://schemas.android.com/apk/res/android'
ET.register_namespace('android', ANDROID)
tree = ET.parse('app/AndroidManifest.xml')
root = tree.getroot()
original = root.attrib['package']
package = os.environ.get('IDROID_PACKAGE', original)
if not re.fullmatch(r'[A-Za-z_]\w*(?:\.[A-Za-z_]\w*)+', package):
    raise SystemExit('IDROID_PACKAGE must be a valid Android package name')
root.set('package', package)
application = root.find('application')
if 'IDROID_APP_LABEL' in os.environ:
    application.set(f'{{{ANDROID}}}label', os.environ['IDROID_APP_LABEL'])
for name in ['activity', 'service', 'receiver', 'provider', 'activity-alias']:
    for node in application.findall(name):
        for field in ['name', 'targetActivity']:
            key = f'{{{ANDROID}}}{field}'
            value = node.get(key)
            if value and value.startswith('.'):
                node.set(key, original + value)
for env, attr in [('IDROID_VERSION_CODE', 'versionCode'), ('IDROID_VERSION_NAME', 'versionName')]:
    if env in os.environ:
        value = os.environ[env]
        if attr == 'versionCode' and (not value.isdigit() or not 0 < int(value) <= 2100000000):
            raise SystemExit('IDROID_VERSION_CODE must be between 1 and 2100000000')
        root.set(f'{{{ANDROID}}}{attr}', value)
tree.write(sys.argv[1], encoding='utf-8', xml_declaration=True)
