#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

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
for node in application.iter():
    for field in ['authorities', 'taskAffinity']:
        key = f'{{{ANDROID}}}{field}'
        value = node.get(key)
        if value and value.startswith(original + '.'):
            node.set(key, package + value[len(original):])
for name in ['activity', 'service', 'receiver', 'provider', 'activity-alias']:
    for node in application.findall(name):
        for field in ['name', 'targetActivity']:
            key = f'{{{ANDROID}}}{field}'
            value = node.get(key)
            if value and value.startswith('.'):
                node.set(key, original + value)
tree.write(sys.argv[1], encoding='utf-8', xml_declaration=True)

if len(sys.argv) > 2:
    shortcuts = os.path.join(sys.argv[2], 'xml', 'shortcuts.xml')
    if os.path.isfile(shortcuts):
        doc = ET.parse(shortcuts)
        for node in doc.iter('intent'):
            node.set(f'{{{ANDROID}}}targetPackage', package)
        doc.write(shortcuts, encoding='utf-8', xml_declaration=True)
