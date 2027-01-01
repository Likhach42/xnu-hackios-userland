#!/usr/bin/env python3
"""Unpack the IPAs and sign every app bundle as ipainstall does, for the system image's /Applications."""
import os, plistlib, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CLI = os.environ.get('ADHOC_CLI', '/tmp/opencode/adhoc_cli')
TEAM = 'DARWINSIDE'

def made_ents(bid, main):
    return f'''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>application-identifier</key><string>{TEAM}.{bid}</string>
	<key>com.apple.developer.team-identifier</key><string>{TEAM}</string>
	<key>com.apple.security.application-groups</key><array><string>group.{main}</string></array>
	<key>keychain-access-groups</key><array><string>{TEAM}.{main}</string></array>
	<key>com.apple.developer.icloud-container-identifiers</key><array><string>iCloud.{main}</string></array>
	<key>com.apple.developer.icloud-services</key><array><string>CloudKit</string><string>CloudDocuments</string></array>
	<key>com.apple.developer.icloud-container-environment</key><string>Production</string>
	<key>com.apple.developer.ubiquity-kvstore-identifier</key><string>{TEAM}.{main}</string>
	<key>aps-environment</key><string>production</string>
</dict>
</plist>
'''

def macho(path):
    try:
        with open(path, 'rb') as f:
            h = f.read(4)
        return len(h) == 4 and int.from_bytes(h, 'little') in (0xfeedfacf, 0xfeedface, 0xcafebabe, 0xcafebabf)
    except OSError:
        return False

def sign_file(path, ident, ents):
    cmd = [CLI, 'sign', path, ident]
    tmp = None
    if ents is not None:
        fd, tmp = tempfile.mkstemp(suffix='.plist')
        os.write(fd, ents.encode()); os.close(fd)
        cmd.append(tmp)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if tmp: os.unlink(tmp)
    if r.returncode != 0:
        raise SystemExit(f'presign: {path}: {r.stderr.strip()}')
    print('presign: signed', os.path.relpath(path))

def sign_bundle(app, main_id):
    info = plistlib.load(open(os.path.join(app, 'Info.plist'), 'rb'))
    bid = info['CFBundleIdentifier']; exe = os.path.join(app, info['CFBundleExecutable'])
    own = subprocess.run([CLI, 'ents', exe], capture_output=True, text=True)
    ents = own.stdout if own.returncode == 0 and own.stdout.strip() else made_ents(bid, main_id)
    sign_file(exe, bid, ents)
    done = {os.path.realpath(exe)}
    plug = os.path.join(app, 'PlugIns')
    if os.path.isdir(plug):
        for n in sorted(os.listdir(plug)):
            if n.endswith('.appex'):
                b = os.path.join(plug, n)
                i = plistlib.load(open(os.path.join(b, 'Info.plist'), 'rb'))
                e = os.path.join(b, i['CFBundleExecutable'])
                o = subprocess.run([CLI, 'ents', e], capture_output=True, text=True)
                en = o.stdout if o.returncode == 0 and o.stdout.strip() else made_ents(i['CFBundleIdentifier'], main_id)
                sign_file(e, i['CFBundleIdentifier'], en)
                done.add(os.path.realpath(e))
    for dp, _, names in os.walk(app):
        for n in names:
            p = os.path.join(dp, n)
            if os.path.islink(p) or os.path.realpath(p) in done or not macho(p) or os.path.getsize(p) < 4096:
                continue
            sign_file(p, os.path.splitext(n)[0], None)

def main():
    ipas = sys.argv[1:-1]; out = sys.argv[-1]
    shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    subprocess.run([sys.executable, os.path.join(HERE, 'unpack-ipa.py'), out] + ipas, check=True)
    for n in sorted(os.listdir(out)):
        if n.endswith('.app'):
            app = os.path.join(out, n)
            main_id = plistlib.load(open(os.path.join(app, 'Info.plist'), 'rb'))['CFBundleIdentifier']
            sign_bundle(app, main_id)

if __name__ == '__main__':
    main()
