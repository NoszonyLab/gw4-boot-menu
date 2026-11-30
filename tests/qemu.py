#!/usr/bin/env python3
"""End-to-end tests: a 4.19 kernel starts the menu as /init, the previous init
is tests/stub.c. usage: qemu.py <dir with Image, stub, bootmenu*> <workdir>"""
import hashlib
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import time
import zlib

OUT, WORK = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
KERNEL = os.path.join(OUT, 'Image')
DSU = '/gsi/dsu'
GSI_LABEL = 'u:object_r:gsi_metadata_file:s0'
PUBLIC_LABEL = 'u:object_r:gsi_public_metadata_file:s0'


def run(*cmd, **kw):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw).stdout.decode()


def tool(name):
    for p in os.environ['PATH'].split(':') + ['/usr/sbin', '/sbin', '/home/linuxbrew/.linuxbrew/sbin']:
        if os.access(os.path.join(p, name), os.X_OK):
            return os.path.join(p, name)
    sys.exit(f'{name} not found')


# ---------- ramdisk (newc) ----------

def newc(entries):
    out = b''
    for ino, (name, mode, data) in enumerate(entries + [('TRAILER!!!', 0, b'')], 1):
        n = name.encode() + b'\0'
        h = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(n), 0]
        out += b'070701' + b''.join(b'%08x' % x for x in h) + n
        out += b'\0' * (-len(out) % 4) + data
        out += b'\0' * (-len(out) % 4)
    return out


def ramdisk(program, extra=()):
    stub = open(f'{OUT}/stub', 'rb').read()
    e = [(d, 0o40755, b'') for d in ('debug_ramdisk', 'dev', 'metadata', 'proc', 'second_stage_resources', 'sys')]
    e += [('expected-init', 0o100750, stub)] + list(extra)
    if program:
        e += [('.bootmenu', 0o40700, b''), ('.bootmenu/init', 0o100750, stub),
              ('init', 0o100750, open(f'{OUT}/{program}', 'rb').read())]
    else:
        e += [('init', 0o100750, stub)]
    path = f'{WORK}/ramdisk-{program}-{len(extra)}'
    open(path, 'wb').write(newc(e))
    return path


# ---------- disk with a metadata and a cache partition ----------

def line(system, state, since):
    s = f'gw4-boot-menu 1 {system:10} {state:8} {since:020} '.encode()
    return s + b'%08x\n' % zlib.crc32(s)


def cache_fs(setting, edit=(), full=False):
    tree, fs = f'{WORK}/ctree', f'{WORK}/cfs'
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(f'{tree}/wifi-adb')
    open(f'{tree}/wifi-adb/ap-id', 'w').write('1234')
    if setting is not None:
        open(f'{tree}/bootmenu', 'wb').write(setting)
    if os.path.exists(fs):
        os.remove(fs)
    run(tool('mke2fs'), '-q', '-F', '-t', 'ext4', '-m', '0', '-d', tree, '-E', 'root_owner=0:0', fs, '16M')
    if full:
        open(f'{WORK}/big', 'wb').write(b'x' * (20 << 20))
        debugfs(fs, [f'write {WORK}/big big'])
        assert 'Free blocks:              0\n' in run(tool('debugfs'), '-R', 'stats', fs)
    debugfs(fs, edit)
    return fs


def disk(files, name='disk', edit=(), parts=('metadata', 'cache'), cache=None, cache_edit=(), full=False):
    """files: content by name below /gsi/dsu; cache: the setting; edit: debugfs -w commands"""
    tree = f'{WORK}/tree'
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(f'{tree}/vold')
    open(f'{tree}/vold/key', 'w').write('secret')
    for k, v in files.items():
        os.makedirs(os.path.dirname(f'{tree}{DSU}/{k}'), exist_ok=True)
        open(f'{tree}{DSU}/{k}', 'w').write(v)
        os.chmod(f'{tree}{DSU}/{k}', 0o664 if k in ('active', 'lp_names') else 0o644)
    fs, path = f'{WORK}/fs', f'{WORK}/{name}'
    if os.path.exists(fs):
        os.remove(fs)
    run(tool('mke2fs'), '-q', '-F', '-t', 'ext4', '-d', tree, '-E', 'root_owner=0:0', fs, '16M')
    cmds = []
    for k in files:
        cmds += [f'set_inode_field {DSU}/{k} uid 0', f'set_inode_field {DSU}/{k} gid 0']
        label = PUBLIC_LABEL if k in ('active', 'lp_names') else GSI_LABEL
        lf = f'{WORK}/label-{label.split(":")[2]}'
        open(lf, 'wb').write(label.encode() + b'\0')
        cmds.append(f'ea_set -f {lf} {DSU}/{k} security.selinux')
    debugfs(fs, cmds + list(edit))
    cfs = cache_fs(cache, cache_edit, full)
    size = 80 << 20
    with open(path, 'wb') as f:
        f.truncate(size)
    args = [tool('sgdisk'), '-o']
    for i, p in enumerate(parts, 1):
        args += ['-n', f'{i}:{i * 20}M:+16M', '-c', f'{i}:{p}']
    run(*args, path)
    with open(path, 'r+b') as f:
        for i in range(1, len(parts) + 1):
            f.seek(i * 20 << 20)
            f.write(open(cfs if parts[i - 1] == 'cache' else fs, 'rb').read())
    return path


def debugfs(fs, cmds):
    script = f'{WORK}/debugfs'
    open(script, 'w').write('\n'.join(cmds) + '\n')
    run(tool('debugfs'), '-w', '-f', script, fs)


def part(path, n):
    out = f'{WORK}/part'
    with open(path, 'rb') as f, open(out, 'wb') as g:
        f.seek(n * 20 << 20)
        g.write(f.read(16 << 20))
    return out


def consume(path):
    """what first-stage init does to install_status on the way into DSU"""
    fs = part(path, 1)
    open(f'{WORK}/disabled', 'w').write('disabled')
    debugfs(fs, [f'rm {DSU}/install_status', f'write {WORK}/disabled {DSU}/install_status'])
    poke(path, 0, open(fs, 'rb').read())


def setting(path):
    out = f'{WORK}/setting'
    if os.path.exists(out):
        os.remove(out)
    run(tool('debugfs'), '-R', f'dump bootmenu {out}', part(path, 2))
    return open(out, 'rb').read() if os.path.exists(out) else None


def poke(path, offset, data, n=1):
    with open(path, 'r+b') as f:
        f.seek((n * 20 << 20) + offset)
        f.write(data)


def contents(fs, without):
    """every file with its content, except for the DSU state"""
    out = f'{WORK}/dump'
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    run(tool('debugfs'), '-R', f'rdump / {out}', fs)
    return {os.path.relpath(os.path.join(d, f), out): open(os.path.join(d, f), 'rb').read()
            for d, _, fl in os.walk(out) for f in fl if f not in without} | \
           {os.path.relpath(d, out) + '/': b'' for d, _, _ in os.walk(out)}


def digest(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()


# ---------- qemu ----------

class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.05)
        self.f = self.s.makefile('r')
        self.f.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, name, **args):
        try:
            self.s.sendall(json.dumps({'execute': name, 'arguments': args}).encode() + b'\n')
            while True:
                r = json.loads(self.f.readline())
                if 'return' in r or 'error' in r:
                    return r
        except (OSError, ValueError):
            return None  # the machine is off

    def key(self, code, hold=100):
        self.cmd('send-key', **{'keys': [{'type': 'qcode', 'data': code}], 'hold-time': hold})


class Result:
    pass


def boot(program, image=None, keys=(), cmdline='', gpu=True, keyboard=True, extra=(), shot=None, limit=120,
         rtc=0):
    """keys: (seconds after the menu is visible, qcode, milliseconds if it is held)"""
    sock = f'{WORK}/qmp'
    if os.path.exists(sock):
        os.remove(sock)
    if os.path.exists(f'{WORK}/shot.ppm'):
        os.remove(f'{WORK}/shot.ppm')
    log = open(f'{WORK}/log', 'wb')
    cmd = ['qemu-system-aarch64', '-M', 'virt', '-cpu', 'cortex-a57', '-smp', '2', '-m', '512', '-nodefaults',
           '-display', 'none', '-no-reboot', '-serial', 'stdio', '-kernel', KERNEL, '-initrd',
           ramdisk(program, extra), '-qmp', f'unix:{sock},server,nowait', '-append',
           f'console=ttyAMA0 root=/dev/ram0 ignore_loglevel panic=1 {cmdline} tail=1 -- extra']
    if rtc:
        cmd += ['-rtc', 'base=' + time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(rtc))]
    if image:
        cmd += ['-drive', f'if=none,id=d,format=raw,file={image}', '-device', 'virtio-blk-pci,drive=d']
    if gpu:
        cmd += ['-device', 'bochs-display']
    if keyboard:
        cmd += ['-device', 'virtio-keyboard-pci', '-device', 'virtio-tablet-pci', '-device', 'virtio-mouse-pci']
    start = time.time()
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    qmp = Qmp(sock)
    if keys or shot:
        while time.time() - start < limit and p.poll() is None:
            if qmp.cmd('human-monitor-command', **{'command-line': f'screendump {WORK}/shot.ppm'}) and lit():
                break
            time.sleep(0.3)
        seen = time.time()
        for after, *key in keys:
            time.sleep(max(0, seen + after - time.time()))
            qmp.key(*key)
        if shot:
            time.sleep(0.4)
            qmp.cmd('human-monitor-command', **{'command-line': f'screendump {WORK}/shot.ppm'})
            shutil.copy(f'{WORK}/shot.ppm', shot)
    try:
        p.wait(max(1, start + limit - time.time()))
    except subprocess.TimeoutExpired:
        p.kill()
    log.close()
    r = Result()
    r.text = open(f'{WORK}/log', 'rb').read().decode('latin1').replace('\r', '')
    r.stub = [l[6:] for l in r.text.split('\n') if l.startswith('stub: ')]
    r.state = [l for l in r.stub if not l.startswith(('meta', 'process'))]
    r.process = [l[8:] for l in r.stub if l.startswith('process ')]
    r.meta = {l.split()[1]: l.split(None, 2)[2] for l in r.stub if l.startswith('meta ') and len(l.split()) > 2}
    r.menu = re.findall(r'\[ *([\d.]+)\] bootmenu: (.*)', r.text)
    r.run = float(re.search(r'\[ *([\d.]+)\] Run /init', r.text).group(1)) if 'Run /init' in r.text else None
    return r


def lit():
    """is the first entry on the screen?"""
    try:
        d = open(f'{WORK}/shot.ppm', 'rb').read()
        w, h = map(int, d.split(b'\n', 2)[1].split())
    except (OSError, ValueError, IndexError):
        return False
    body = d[-w * h * 3:]
    o = ((h // 2 - 50) * w + w // 2) * 3
    return any(body[o - 300:o + 300])


BASE = {'install_status': 'disabled', 'active': 'dsu', 'one_shot_boot': '1', 'lp_names': 'system_gsi',
        'dsu/lp_metadata': 'lp', 'dsu/complete': 'OK', 'asteroid/lp_metadata': 'lp'}
tests = 0


def check(name, cond, r):
    global tests
    tests += 1
    if not cond:
        print(r.text[-6000:] if r else "")
        sys.exit(f'FAILED: {name}')
    print(f'ok: {name}')


# the process that keeps the framebuffer open after a menu
HOLDER = ['bootmenu-hold ppid 1 state S', 'cmdline bootmenu-hold', 'oom_score_adj -1000',
          'SigBlk:\t0000000000000000', 'cwd /', 'fd /.bootmenu/fb (deleted)', 'framebuffer mappings 0',
          'ended by signal 15']


def handed_over(name, r):
    """the stub saw exactly what it sees without the menu, and the holder of
    the framebuffer if there was a menu"""
    ended = [m[1] for m in r.menu if m[1].startswith('menu ended with ')]
    shown = bool(ended) and int(ended[0].split()[-1]) >= 64
    if r.process != (HOLDER if shown else []):
        print('\n'.join(r.process))
    check(f'{name}: {"one process left, holding the framebuffer" if shown else "no process left"}',
          r.process == (HOLDER if shown else []), r)
    if r.state != baseline.state:
        import difflib
        print('\n'.join(difflib.unified_diff(baseline.state, r.state, lineterm='')))
    check(f'{name}: handover identical to a boot without the menu', r.state == baseline.state and r.stub[-1:] == ['end'], r)


def one_ui(name, r, image=None, before=None):
    handed_over(name, r)
    if image:
        check(f'{name}: metadata partition byte for byte as before', digest(image) == before, r)


img = disk(BASE)
baseline = boot(None, img)
check('baseline', 'compare /init /expected-init: identical' in baseline.state and baseline.stub[-1] == 'end', baseline)
print('   ' + '\n   '.join(baseline.stub))

d = digest(img)
r = boot('bootmenu', img, shot=f'{OUT}/qemu-menu.ppm')
one_ui('timeout', r, img, d)
t = float(r.menu[-1][0]) - r.run
check(f'timeout: menu ended {t:.1f} s after /init started: {r.menu[-1][1]}', r.menu[-1][1] == 'menu ended with 80' and 5 <= t < 9, r)

r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'f1'), (1.2, 'f1'), (1.8, 'power')])
one_ui('One UI chosen', r, img, d)
check('One UI chosen: menu took the key', r.menu[-1][1] == 'menu ended with 64' and float(r.menu[-1][0]) - r.run < 6, r)

ARMED = {'install_status': "'0' 100644 0:0", 'one_shot_boot': "'1' 100644 0:0", 'lp_names': "'system_gsi' 100664 0:0"}
LABELS = {'install_status': GSI_LABEL, 'one_shot_boot': GSI_LABEL, 'active': PUBLIC_LABEL, 'lp_names': PUBLIC_LABEL}
for slot, presses in (('dsu', 1), ('asteroid', 2)):
    for fresh in (False, True):
        files = dict(BASE)
        if fresh:
            del files['one_shot_boot']
        img = disk(files)
        content = contents(f'{WORK}/fs', ('install_status', 'active', 'one_shot_boot'))
        r = boot('bootmenu', img, keys=[(0.3 + 0.5 * i, 'f1') for i in range(presses)] + [(0.5 + 0.5 * presses, 'power')])
        name = f'{slot}{" (no one_shot_boot before)" if fresh else ""}'
        handed_over(name, r)
        want = dict(ARMED, active=f"'{slot}' 100664 0:0")
        check(f'{name}: armed', r.menu[-1][1] == f'slot {slot} armed' and r.meta == want, r)
        fs = part(img, 1)
        out = run(tool('debugfs'), '-R', 'stats', fs)
        check(f'{name}: file system clean', 'Filesystem state:         clean' in out and 'needs_recovery' not in out, r)
        for f, label in LABELS.items():
            out = run(tool('debugfs'), '-R', f'ea_get {DSU}/{f} security.selinux', fs)
            check(f'{name}: label of {f}', f'"{label}\\000"' in out, r)
        check(f'{name}: nothing else on the partition changed', contents(fs, ('install_status', 'active', 'one_shot_boot')) == content, r)
        fsck = subprocess.run([tool('e2fsck'), '-fn', fs], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        check(f'{name}: e2fsck -fn finds nothing', fsck.returncode == 0, r)
        d = digest(img)
        r = boot('bootmenu', img)
        one_ui(f'{name}, next boot: no menu', r, img, d)
        check(f'{name}, next boot: {r.menu[-1][1]}', r.menu[-1][1] == 'DSU is armed already' and float(r.menu[-1][0]) - r.run < 2, r)

for name, kw in (('charger', {'cmdline': 'androidboot.mode=charger'}), ('recovery', {'cmdline': 'bootmode=2'}),
                 ('recovery binary', {'extra': [('sbin', 0o40755, b''), ('sbin/recovery', 0o100755, b'x')]})):
    img = disk(BASE)
    d = digest(img)
    r = boot('bootmenu', img, **kw)
    if 'extra' in kw:
        b2 = boot(None, img, **kw)
        check(f'{name}: handover, no process left', not r.process and r.state == b2.state, r)
    else:
        b2 = boot(None, img, **kw)
        check(f'{name}: handover, no process left', not r.process and r.state == b2.state and r.stub[-1] == 'end', r)
    check(f'{name}: no menu, nothing written', r.menu[-1][1] == 'not a normal boot' and digest(img) == d, r)

img = disk(BASE)
d = digest(img)
r = boot('bootmenu', img, gpu=False)
one_ui('no display', r, img, d)
r = boot('bootmenu', img, keyboard=False)
one_ui('no keys', r, img, d)
check('no keys: no menu', 'no framebuffer or no keys' in [m[1] for m in r.menu], r)
r = boot('bootmenu')
check('no eMMC: handover', r.stub[-1] == 'end' and [l for l in r.state if 'meta' not in l] == [l for l in baseline.state if 'meta' not in l], r)
check('no eMMC: ' + r.menu[-1][1], r.menu[-1][1] == 'no metadata partition', r)
for prog, what in (('bootmenu-hang', 'child hangs'), ('bootmenu-segv', 'child crashes'), ('bootmenu-pid1', 'PID 1 crashes')):
    r = boot(prog, img)
    one_ui(what, r, img, d)
    if r.menu:
        print(f'   {what}: {r.menu[-1][1]}, {float(r.menu[-1][0]) - r.run:.1f} s after /init started')

img = disk(BASE, parts=('metadata', 'metadata'))
d = digest(img)
one_ui('two metadata partitions', boot('bootmenu', img), img, d)
for status in ('wipe', 'ok'):
    img = disk(dict(BASE, install_status=status))
    d = digest(img)
    one_ui(f'install_status {status}', boot('bootmenu', img), img, d)
img = disk({k: v for k, v in BASE.items() if '/' not in k})
d = digest(img)
r = boot('bootmenu', img)
one_ui('no slots', r, img, d)
check('no slots: ' + r.menu[-1][1], r.menu[-1][1] == 'no DSU slots', r)
img = disk({k: v for k, v in BASE.items() if not k.startswith('dsu/')})
r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'power')])
check('only asteroid installed: second entry', r.menu[-1][1] == 'slot asteroid armed', r)

block = f'{WORK}/block'
open(block, 'wb').write(b'0isabled'.ljust(1024, b'\0'))  # an interrupted arming, still in the journal
img = disk(BASE)
where = run(tool('debugfs'), '-R', f'blocks {DSU}/install_status', f'{WORK}/fs').split()[-1]
img = disk(BASE, edit=['jo', f'jw -b {where} {block}', 'jc', 'feature needs_recovery'])
r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'power')])
handed_over('unclean unmount', r)
check('unclean unmount: the journal is replayed, the menu works',
      'recovery complete' in r.text and r.menu[-1][1] == 'slot dsu armed' and r.meta['install_status'] == "'0' 100644 0:0", r)

img = disk(BASE)
poke(img, 1024 + 58, b'\x03\x00')  # s_state: errors recorded
d = digest(img)
r = boot('bootmenu', img)
one_ui('file system with errors', r, img, d)
img = disk(BASE)
poke(img, 1024 + 56, b'\0\0')      # s_magic
d = digest(img)
one_ui_r = boot('bootmenu', img)
check('not ext4: handover', [l for l in one_ui_r.state if not l.startswith('meta')] == baseline.state and digest(img) == d, one_ui_r)

# ---------- the default ----------

T = 1796047359
REASON = 'sec_debug_reset_reason.reset_reason='
HOUR = 3600


def started(r, slot):
    return r.menu[-1][1] == f'slot {slot} armed' and r.meta['active'].startswith(f"'{slot}'") and r.meta['install_status'].startswith("'0'")


def no_start(r):
    return r.menu[-1][1].startswith('menu ended with ') and r.meta['install_status'].startswith("'disabled'")


def why(r):
    return [m[1].split(', ', 1)[1] for m in r.menu if m[1].startswith('default ')][0]


def after(name, rtc, reason, start, note='ok', cache=None, img=None, program='bootmenu', **kw):
    """a boot without keys; start: does the default start?"""
    img = img or disk(BASE, cache=line('asteroid', 'trying', T) if cache is None else cache)
    cmdline = reason if isinstance(reason, str) else f'{REASON}{reason} sec_reset.reset_reason={reason}'
    r = boot(program, img, rtc=rtc, cmdline=cmdline, **kw)
    handed_over(name, r)
    check(f'{name}: {"AsteroidOS" if start else "One UI"} ({why(r)})',
          (started(r, 'asteroid') if start else no_start(r)) and why(r) == note, r)
    s = setting(img)
    if start:
        since = int(s.split()[4])
        check(f'{name}: the start is noted', s == line('asteroid', 'trying', since) and 0 <= since - rtc < 60, r)
    fsck = subprocess.run([tool('e2fsck'), '-fn', part(img, 2)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(f'{name}: e2fsck -fn finds nothing on cache', fsck.returncode == 0, r)
    check(f'{name}: the rest of cache is as before', contents(part(img, 2), ('bootmenu', 'big')) ==
          {'wifi-adb/ap-id': b'1234', './': b'', 'wifi-adb/': b'', 'lost+found/': b''}, r)
    return img


def failed(img, name):
    check(f'{name}: the default is still set', setting(img) == line('asteroid', 'set', T), None)


# chosen on the watch
NEXT2 = [(0.3, 'f1'), (0.8, 'f1')]
img = disk(BASE)
r = boot('bootmenu', img, keys=NEXT2 + [(1.2, 'power', 1500)], rtc=T)
handed_over('default set', r)
s = setting(img)
check('default set: and started after the timeout', started(r, 'asteroid') and s.split()[2:4] == [b'asteroid', b'trying'], r)
img = disk(BASE)
r = boot('bootmenu', img, keys=NEXT2 + [(1.2, 'power', 1500), (3.2, 'f1'), (3.7, 'power')], rtc=T)
one_ui('default set, One UI chosen', r)
check('default set, One UI chosen: saved', no_start(r) and setting(img) == line('asteroid', 'set', 0), r)
r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'power', 1500), (2.8, 'f1'), (3.3, 'power')], rtc=T)
handed_over('default changed to One UI, Pixel chosen', r)
check('default changed to One UI, Pixel chosen: both', started(r, 'dsu') and setting(img) == line('oneui', 'set', 0), r)
d = line('asteroid', 'set', T)
img = disk(BASE, cache=d)
before = digest(img)
r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'power')], rtc=T)
one_ui('default AsteroidOS, One UI chosen', r, img, before)
r = boot('bootmenu', img, keys=[(0.3, 'f1'), (0.8, 'f1'), (1.3, 'power')], rtc=T)
handed_over('default AsteroidOS, Pixel chosen', r)
check('default AsteroidOS, Pixel chosen: setting untouched', started(r, 'dsu') and setting(img) == d, r)
img = disk(BASE, cache=d)
r = boot('bootmenu', img, keys=[(0.3, 'power')], rtc=T)
handed_over('default AsteroidOS, confirmed', r)
check('default AsteroidOS, confirmed: setting untouched', started(r, 'asteroid') and setting(img) == d, r)

# what the next boot makes of a start
after('default, no start before', T, 9, True, cache=d)
for name, rtc, reason in (('restart after 10 min', T + 600, 7), ('keys held after 10 min', T + 600, 13),
                          ('panic after 5 h', T + 5 * HOUR, 4), ('battery died, off for 8 h', T + 8 * HOUR, 9),
                          ('look-alike tokens around it', T + 600, f'sec_reset.reset_reason=4 x{REASON}4 {REASON}7 {REASON[:-1]}_x=4')):
    after(name, rtc, reason, True)
for name, rtc, reason in (('restart after 1 min', T + 60, 7), ('panic after 5 min', T + 300, 4),
                          ('watchdog after 100 s', T + 100, 3), ('panic after 29 min', T + 1740, 4),
                          ('RTC lost', 946684800, 9), ('RTC back', T - 100, 7),
                          ('only look-alike tokens', T + 600, 'sec_reset.reset_reason=7'),
                          ('duplicate token', T + 600, f'{REASON}7 {REASON}7'),
                          ('two different tokens', T + 600, f'{REASON}4 {REASON}7')):
    img = after(name, rtc, reason, False, 'start failed')
    failed(img, name)

img = disk(BASE, cache=line('asteroid', 'trying', T))
before = digest(img)
r = boot('bootmenu', img, rtc=T + HOUR, cmdline=f'androidboot.mode=charger {REASON}9')
check('battery died, charging boot: no menu, nothing written', r.menu[-1][1] == 'not a normal boot' and digest(img) == before, r)
after('battery died, charging boot, power on', T + 2 * HOUR, 7, True, img=img)

# a default that never comes up: One UI after every try
img = disk(BASE, cache=d)
now = T
for i in range(2):
    after(f'never comes up, try {i + 1}', now, 7, True, img=img)
    consume(img)
    now += 30
    after(f'never comes up, after try {i + 1}', now, 7 if i else 3, False, 'start failed', img=img)
    now += HOUR

# the clock is set during a start that fails: believed once, the next one is judged by the new clock
img = disk(BASE, cache=line('asteroid', 'trying', T))
after('clock set forward, failed start', T + 400 * 24 * HOUR, 7, True, img=img)
consume(img)
after('clock set forward, next failed start', T + 400 * 24 * HOUR + 60, 7, False, 'start failed', img=img)

# power loss between the note and the arming
img = disk(BASE, cache=d)
r = boot('bootmenu-power', img, rtc=T)
check('power loss before arming: One UI next', setting(img).split()[3] == b'trying' and not r.stub and
      b'disabled' in contents(part(img, 1), ())['gsi/dsu/install_status'], r)
copy = open(img, 'rb').read()
after('power loss before arming, on at once', T + 20, 9, False, 'start failed', img=img)
open(img, 'wb').write(copy)
after('power loss before arming, on later', T + HOUR, 9, True, img=img)

# not usable
for name, c in (('empty', b''), ('damaged', d[:20] + b'#' + d[21:]), ('cut', d[:30]), ('zeros', bytes(len(d))),
                ('torn', line('oneui', 'set', 0)[:33] + line('asteroid', 'trying', T)[33:]),
                ('torn the other way', line('asteroid', 'trying', T)[:33] + line('oneui', 'set', 0)[33:]),
                ('with the checksum of another', line('asteroid', 'set', T)[:-9] + line('oneui', 'set', 0)[-9:])):
    img = after(f'setting {name}', T, 7, False, 'setting lost' if c else 'ok', cache=c)
    check(f'setting {name}: left alone', setting(img) == c, None)
img = disk({k: v for k, v in BASE.items() if not k.startswith('asteroid/')}, cache=d)
before = digest(img)
r = boot('bootmenu', img, rtc=T)
one_ui('default slot removed', r, img, before)
check('default slot removed: ' + why(r), why(r) == 'not installed' and no_start(r), r)
img = disk({k: v for k, v in BASE.items() if not k.startswith('asteroid/')}, cache=line('asteroid', 'trying', T))
r = boot('bootmenu', img, rtc=T + HOUR, cmdline=f'{REASON}7')
one_ui('default slot removed after a start', r)
check('default slot removed after a start: ' + why(r), why(r) == 'not installed' and no_start(r) and setting(img) == d, r)
for name, parts, hurt in (('no cache', ('metadata',), None), ('two caches', ('metadata', 'cache', 'cache'), None),
                          ('cache with errors', ('metadata', 'cache'), (58, b'\x03\x00')),
                          ('cache not ext4', ('metadata', 'cache'), (56, b'\0\0'))):
    img = disk(BASE, cache=d, parts=parts)
    if hurt:
        poke(img, 1024 + hurt[0], hurt[1], 2)
    before = digest(img)
    r = boot('bootmenu', img, rtc=T)
    one_ui(name, r, img, before)
    check(f'{name}: {why(r)}', why(r) == 'cannot read' and no_start(r), r)
img = disk(BASE, cache=d)
before = digest(img)
r = boot('bootmenu-cache', img, rtc=T)
one_ui('cache hangs', r, img, before)
check('cache hangs: ' + why(r), why(r) == 'cannot read' and no_start(r), r)
noted = line('asteroid', 'trying', T)
for prog, what, c, rtc, note, left in (
        ('bootmenu-cache-write', 'cache hangs at the write, start', d, T, 'ok', d),
        ('bootmenu-cache-write', 'cache hangs at the write, verdict', noted, T + HOUR, 'cannot read', noted),
        ('bootmenu-save', 'write fails, start', d, T, 'ok', d),
        ('bootmenu-save', 'write fails, good verdict', noted, T + HOUR, 'cannot save', noted),
        ('bootmenu-save', 'write fails, bad verdict', noted, T + 60, 'cannot save', noted),
        ('bootmenu-rtc', 'no RTC, start', d, T, 'ok', d),
        ('bootmenu-rtc', 'no RTC, verdict', noted, T + HOUR, 'start failed', d)):
    img = disk(BASE, cache=c)
    r = boot(prog, img, rtc=rtc, cmdline=f'{REASON}7')
    handed_over(what, r)
    check(f'{what}: One UI ({why(r)})', why(r) == note and r.meta['install_status'].startswith("'disabled'") and setting(img) == left, r)
img = disk(BASE, cache=d)
before = digest(img)
for prog, what in (('bootmenu-hang', 'child hangs'), ('bootmenu-segv', 'child crashes'), ('bootmenu-pid1', 'PID 1 crashes')):
    one_ui(f'default AsteroidOS, {what}', boot(prog, img, rtc=T), img, before)
one_ui('default AsteroidOS, no keys', boot('bootmenu', img, rtc=T, keyboard=False), img, before)
one_ui('default AsteroidOS, no display', boot('bootmenu', img, rtc=T, gpu=False), img, before)
img = disk(dict(BASE, install_status='ok'), cache=line('asteroid', 'trying', T))
before = digest(img)
one_ui('DSU armed already, start noted', boot('bootmenu', img, rtc=T), img, before)

# dirty journal: the setting is in there
open(block, 'wb').write(line('asteroid', 'trying', T).ljust(1024, b'\0'))
where = run(tool('debugfs'), '-R', 'blocks bootmenu', cache_fs(line('oneui', 'set', 0))).split()[-1]
for name, rtc, start in (('good start', T + HOUR, True), ('failed start', T + 60, False)):
    img = disk(BASE, cache=line('oneui', 'set', 0), cache_edit=['jo', f'jw -b {where} {block}', 'jc', 'feature needs_recovery'])
    after(f'dirty journal on cache, {name}', rtc, 7, start, 'ok' if start else 'start failed', img=img)

# full: an existing setting is rewritten in place, a new one is not possible
for name, rtc, start in (('good start', T + HOUR, True), ('failed start', T + 60, False)):
    img = disk(BASE, cache=line('asteroid', 'trying', T), full=True)
    after(f'cache full, {name}', rtc, 7, start, 'ok' if start else 'start failed', img=img)
img = disk(BASE, full=True)
r = boot('bootmenu', img, keys=NEXT2 + [(1.2, 'power', 1500)], rtc=T)
one_ui('cache full, default set', r)
check('cache full, default set: One UI', r.menu[-1][1] == 'the setting is not saved' and not setting(img), r)
after('cache full, next boot', T + HOUR, 7, False, 'ok', img=img)

print(f'qemu: {tests} checks ok')
