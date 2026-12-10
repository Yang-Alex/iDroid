#!/usr/bin/env python3
"""Copy a stopped debuggable app into a fresh, independently signed iDroid app.

The source is never cleared. Sparse tar streams travel on the phone by default;
separate streams preserve guest symbolic links and user.* xattrs.
"""
import argparse
import datetime
import json
import os
import pathlib
import re
import shlex
import shutil
import struct
import subprocess
import time

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--serial', default=os.environ.get('ANDROID_SERIAL'), required=not os.environ.get('ANDROID_SERIAL'))
parser.add_argument('--source', default='dev.idroid.panel')
parser.add_argument('--destination', default='dev.idroid.panel.local')
parser.add_argument('--transport', choices=['device', 'usb'], default='device',
                    help='device: authenticated phone-local copy; usb: relay the archive through this Mac')
args = parser.parse_args()
for package in [args.source, args.destination]:
    if not re.fullmatch(r'[A-Za-z_]\w*(?:\.[A-Za-z_]\w*)+', package):
        parser.error('Invalid package name')
if args.source == args.destination:
    parser.error('Source and destination must be different applications')
root = pathlib.Path(__file__).resolve().parent.parent
os.chdir(root)
os.umask(0o077)
adb = shutil.which('adb') or str(pathlib.Path.home()/'Library/Android/sdk/platform-tools/adb')
base = [adb, '-s', args.serial]
stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
out = root/'build/migration'/stamp
out.mkdir(parents=True)

def run(command, *, check=True, **kwargs):
    return subprocess.run(base+command, check=check, capture_output=True, timeout=kwargs.pop('timeout', 180), **kwargs)

def as_app(package, *command, **kwargs):
    return run(['shell', '-T', 'run-as', package, *command], **kwargs)

for package in [args.source, args.destination]:
    as_app(package, 'id')
    run(['shell', 'am', 'force-stop', package])
    # run-as development kernels are not necessarily children tracked by Android's
    # package manager. Stop those too, within this package's Linux UID only.
    stop_script = b'''i=0
while [ "$i" -lt 10 ]; do
    found=0
    for p in $(ps -o pid= -u $(id -u)); do
        for t in /proc/$p/task/*; do
            case "$(readlink "$t/exe" 2>/dev/null)" in
                */libikernel.so|*/libgpuhost.so|*/libreims_vgpu_compile.so|*/files/dev/ikernel*|*/files/dev/*/bin/gpu-host|*/files/dev/*/bin/reims-vgpu-compile)
                    kill -9 "$p" 2>/dev/null; found=1; break ;;
            esac
        done
    done
    [ "$found" = 0 ] && exit 0
    i=$((i+1))
done
echo "Runtime processes did not stop; refusing a live data copy" >&2
exit 1
'''
    run(['shell', '-T', 'run-as', package, 'sh'], input=stop_script)

# Do not overwrite an app's established iOS data, including an earlier completed migration.
present = as_app(args.destination, 'test', '-e', 'files/root', check=False).returncode == 0
incomplete = as_app(args.destination, 'test', '-e', 'files/migration-in-progress', check=False).returncode == 0
if present and not incomplete:
    raise SystemExit('Destination already has a firmware root; refusing to overwrite its data.')
as_app(args.destination, 'mkdir', '-p', 'files/dev/migration')
as_app(args.destination, 'touch', 'files/migration-in-progress')

names = as_app(args.source, 'ls', '-1A', 'files').stdout.decode().splitlines()
paths = []
for name in names:
    if name in ['dev', '.ikernel-shm', 'migration-in-progress', 'migration-complete.json'] or name.endswith('.log'):
        continue
    if not re.fullmatch(r'[A-Za-z0-9_.-]+', name):
        raise SystemExit(f'Unexpected top-level files entry: {name!r}; inspect before migrating.')
    paths.append('files/'+name)
for name in ['shared_prefs', 'databases', 'no_backup']:
    if as_app(args.source, 'test', '-d', name, check=False).returncode == 0:
        paths.append(name)
if 'files/root' not in paths:
    raise SystemExit('Source firmware root is missing')
(out/'paths.json').write_text(json.dumps(paths, indent=2))

helper = root/'build/android/app-metadata'
if not helper.exists() or helper.stat().st_mtime < (root/'tools/app-metadata.c').stat().st_mtime:
    ndk = pathlib.Path(os.environ['ANDROID_NDK'])
    compiler = next(ndk.glob('toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang'))
    subprocess.run([str(compiler), '-O2', '-Wall', '-Wextra', '-Werror', 'tools/app-metadata.c', '-o', str(helper)], check=True)
stage = '/data/local/tmp/idroid-app-metadata-'+stamp
run(['push', str(helper), stage])
try:
    for package in [args.source, args.destination]:
        as_app(package, 'mkdir', '-p', 'files/dev/migration')
        as_app(package, 'cp', stage, 'files/dev/migration/app-metadata')
        as_app(package, 'chmod', '755', 'files/dev/migration/app-metadata')
finally:
    run(['shell', 'rm', '-f', stage])

print('Exporting file metadata and user xattrs...', flush=True)
links = out/'links.bin'
with links.open('wb') as stream, (out/'links-export.log').open('wb') as log:
    subprocess.run(base+['shell', '-T', 'run-as', args.source, 'files/dev/migration/app-metadata', 'dump-links', *paths],
                   stdout=stream, stderr=log, check=True)
# Android tar refuses some valid guest links that leave its extraction root.
# Copy all links separately without ever dereferencing their iOS targets.
link_paths = []
with links.open('rb') as stream:
    if stream.read(8) != b'IDRLINK1':
        raise SystemExit('Invalid symbolic-link export')
    while True:
        header = stream.read(8)
        if len(header) != 8:
            raise SystemExit('Truncated symbolic-link export')
        path_len, target_len = struct.unpack('<II', header)
        if not path_len and not target_len:
            if stream.read(1):
                raise SystemExit('Trailing symbolic-link export bytes')
            break
        if not 0 < path_len < 4096 or not 0 < target_len < 4096:
            raise SystemExit('Invalid symbolic-link export lengths')
        path = stream.read(path_len)
        target = stream.read(target_len)
        if len(path) != path_len or len(target) != target_len or b'\n' in path or b'\0' in path:
            raise SystemExit('Invalid symbolic-link export path')
        link_paths.append(path)
as_app(args.source, 'dd', 'of=files/dev/migration/symlink-excludes',
       input=b''.join(path+b'\n' for path in link_paths))
tar_create = ['tar', '--sparse', '--no-wildcards', '-X', 'files/dev/migration/symlink-excludes', '-cf', '-', *paths]
metadata = out/'metadata.bin'
with metadata.open('wb') as stream, (out/'metadata-export.log').open('wb') as log:
    subprocess.run(base+['shell', '-T', 'run-as', args.source, 'files/dev/migration/app-metadata', 'dump', *paths],
                   stdout=stream, stderr=log, check=True)
with metadata.open('rb') as stream:
    if stream.read(8) != b'IDRMETA1':
        raise SystemExit('Invalid metadata export; source has not been changed.')

print('Streaming sparse firmware/data copy; no firmware archive is stored on this Mac.', flush=True)
start = time.monotonic()
total = 0
last = start
if args.transport == 'device':
    transport = root/'build/android/app-stream'
    if not transport.exists() or transport.stat().st_mtime < (root/'tools/app-stream.c').stat().st_mtime:
        ndk = pathlib.Path(os.environ['ANDROID_NDK'])
        compiler = next(ndk.glob('toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang'))
        subprocess.run([str(compiler), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        'tools/app-stream.c', '-o', str(transport)], check=True)
    stage = '/data/local/tmp/idroid-app-stream-'+stamp
    run(['push', str(transport), stage])
    token = os.urandom(32)
    try:
        for package in [args.source, args.destination]:
            as_app(package, 'cp', stage, 'files/dev/migration/app-stream')
            as_app(package, 'chmod', '700', 'files/dev/migration/app-stream')
            as_app(package, 'dd', 'of=files/dev/migration/transport-token', input=token)
            as_app(package, 'chmod', '600', 'files/dev/migration/transport-token')
    finally:
        run(['shell', 'rm', '-f', stage])
    receiver_script = b'''#!/system/bin/sh
set -o pipefail
files/dev/migration/app-stream receive files/dev/migration/transport-token 2>files/dev/migration/stream-receive.log | tar -xof -
'''
    as_app(args.destination, 'dd', 'of=files/dev/migration/receive.sh', input=receiver_script)
    with (out/'tar-destination.log').open('wb') as dest_log, (out/'tar-source.log').open('wb') as source_log:
        destination = subprocess.Popen(base+['shell', '-T', 'run-as', args.destination, 'sh',
                                              'files/dev/migration/receive.sh'], stdout=dest_log, stderr=dest_log)
        source = None
        try:
            port = None
            for _ in range(50):
                if destination.poll() is not None:
                    raise RuntimeError('Phone-local receiver failed; see destination log')
                state = as_app(args.destination, 'cat', 'files/dev/migration/stream-receive.log', check=False)
                match = re.search(rb'^port=(\d+)$', state.stdout, re.M)
                if match:
                    port = match.group(1).decode()
                    break
                time.sleep(0.2)
            if port is None:
                raise RuntimeError('Phone-local receiver did not publish its port')
            sender_script = ('#!/system/bin/sh\nset -o pipefail\n'
                             + shlex.join(tar_create)
                             + ' | files/dev/migration/app-stream send '+port
                             + ' files/dev/migration/transport-token 2>files/dev/migration/stream-send.log\n')
            as_app(args.source, 'dd', 'of=files/dev/migration/send.sh', input=sender_script.encode())
            source = subprocess.Popen(base+['shell', '-T', 'run-as', args.source, 'sh', 'files/dev/migration/send.sh'],
                                      stdout=source_log, stderr=source_log)
            while source.poll() is None or destination.poll() is None:
                if source.poll() not in [None, 0] or destination.poll() not in [None, 0]:
                    raise RuntimeError('Phone-local tar transfer failed; see source/destination logs')
                if time.monotonic()-start > 1800:
                    raise TimeoutError('Phone-local data copy exceeded 30 minutes')
                time.sleep(10)
                progress = as_app(args.source, 'tail', '-n', '1', 'files/dev/migration/stream-send.log', check=False)
                line = progress.stdout.decode(errors='replace').strip()
                if line:
                    print(line, flush=True)
            if source.returncode or destination.returncode:
                raise RuntimeError('Phone-local tar transfer failed')
            for label, package in [('send', args.source), ('receive', args.destination)]:
                result = as_app(package, 'cat', 'files/dev/migration/stream-'+label+'.log')
                (out/('stream-'+label+'.log')).write_bytes(result.stdout)
                counts = re.findall(rb'bytes=(\d+)', result.stdout)
                if not counts:
                    raise RuntimeError('Missing transfer byte count')
                n = int(counts[-1])
                if label == 'send':
                    total = n
                elif n != total:
                    raise RuntimeError('Source and destination transfer byte counts differ')
        except BaseException:
            for process in [source, destination]:
                if process is not None and process.poll() is None:
                    process.terminate()
            raise
        finally:
            for package in [args.source, args.destination]:
                as_app(package, 'rm', '-f', 'files/dev/migration/transport-token', check=False)
else:
    # Universal fallback when the device's policy refuses phone-local sockets.
    pass
if args.transport == 'usb':
    with (out/'tar-source.log').open('wb') as source_log, (out/'tar-destination.log').open('wb') as dest_log:
        source = subprocess.Popen(base+['shell', '-T', 'run-as', args.source, *tar_create],
                                  stdout=subprocess.PIPE, stderr=source_log)
        destination = subprocess.Popen(base+['shell', '-T', 'run-as', args.destination, 'tar', '-xof', '-'],
                                       stdin=subprocess.PIPE, stdout=dest_log, stderr=dest_log)
        try:
            while True:
                chunk = source.stdout.read(1024*1024)
                if not chunk:
                    break
                destination.stdin.write(chunk)
                total += len(chunk)
                now = time.monotonic()
                if now-last >= 10:
                    print(f'{total/2**30:.2f} GiB transferred, {total/(now-start)/2**20:.1f} MiB/s', flush=True)
                    last = now
            destination.stdin.close()
            source.stdout.close()
            source_status = source.wait()
            destination_status = destination.wait()
            if source_status or destination_status:
                raise RuntimeError(f'tar failed: source={source_status}, destination={destination_status}; see {out}')
        except BaseException:
            for process in [source, destination]:
                if process.poll() is None:
                    process.terminate()
            raise

print('Restoring symbolic links without following their guest targets...', flush=True)
with links.open('rb') as stream:
    result = run(['shell', '-T', 'run-as', args.destination, 'files/dev/migration/app-metadata', 'apply-links'], stdin=stream)
(out/'links-apply.log').write_bytes(result.stdout+result.stderr)
print('Verifying every copied node and restoring iOS user xattrs...', flush=True)
with metadata.open('rb') as stream:
    result = run(['shell', '-T', 'run-as', args.destination, 'files/dev/migration/app-metadata', 'apply'], stdin=stream, timeout=1800)
(out/'metadata-apply.log').write_bytes(result.stdout+result.stderr)
print((result.stdout+result.stderr).decode(errors='replace'), flush=True)
manifest = dict(source=args.source, destination=args.destination, serial=args.serial, paths=paths,
                completed=datetime.datetime.now().isoformat(), streamed_bytes=total, metadata_verified=True)
(out/'migration-complete.json').write_text(json.dumps(manifest, indent=2))
stage = '/data/local/tmp/idroid-migration-complete-'+stamp
run(['push', str(out/'migration-complete.json'), stage])
try:
    as_app(args.destination, 'cp', stage, 'files/migration-complete.json')
finally:
    run(['shell', 'rm', '-f', stage])
as_app(args.destination, 'rm', 'files/migration-in-progress')
print(f'Migration complete. Original app and data retained. Evidence: {out}', flush=True)
