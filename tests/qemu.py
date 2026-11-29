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


# ---------- disk with a metadata partition ----------

def disk(files, name='disk', edit=(), parts=('metadata',)):
    """files: content by name below /gsi/dsu; edit: debugfs -w commands"""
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
    size = 64 << 20
    with open(path, 'wb') as f:
        f.truncate(size)
    args = [tool('sgdisk'), '-o']
    for i, p in enumerate(parts, 1):
        args += ['-n', f'{i}:{i * 20}M:+16M', '-c', f'{i}:{p}']
    run(*args, path)
    with open(path, 'r+b') as f:
        for i in range(1, len(parts) + 1):
            f.seek(i * 20 << 20)
            f.write(open(fs, 'rb').read())
    return path


def debugfs(fs, cmds):
    script = f'{WORK}/debugfs'
    open(script, 'w').write('\n'.join(cmds) + '\n')
    run(tool('debugfs'), '-w', '-f', script, fs)


def poke(path, offset, data):
    with open(path, 'r+b') as f:
        f.seek((20 << 20) + offset)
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

    def key(self, code):
        self.cmd('send-key', keys=[{'type': 'qcode', 'data': code}])


class Result:
    pass


def boot(program, image=None, keys=(), cmdline='', gpu=True, keyboard=True, extra=(), shot=None, limit=120):
    """keys: (seconds after the menu is visible, qcode)"""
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
        for after, code in keys:
            time.sleep(max(0, seen + after - time.time()))
            qmp.key(code)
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
        print(r.text[-6000:])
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
check(f'timeout: menu ended {t:.1f} s after /init started: {r.menu[-1][1]}', r.menu[-1][1] == 'menu ended with 64' and 5 <= t < 9, r)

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
        part = f'{WORK}/part'
        with open(img, 'rb') as f, open(part, 'wb') as g:
            f.seek(20 << 20)
            g.write(f.read(16 << 20))
        out = run(tool('debugfs'), '-R', 'stats', part)
        check(f'{name}: file system clean', 'Filesystem state:         clean' in out and 'needs_recovery' not in out, r)
        for f, label in LABELS.items():
            out = run(tool('debugfs'), '-R', f'ea_get {DSU}/{f} security.selinux', part)
            check(f'{name}: label of {f}', f'"{label}\\000"' in out, r)
        check(f'{name}: nothing else on the partition changed', contents(part, ('install_status', 'active', 'one_shot_boot')) == content, r)
        fsck = subprocess.run([tool('e2fsck'), '-fn', part], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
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

print(f'qemu: {tests} checks ok')
