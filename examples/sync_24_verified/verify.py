"""Black-box checks against the installed-package POSIX loopback example."""

import argparse
import contextlib
import os
from pathlib import Path
import re
import resource
import select
import subprocess
import tempfile
import time


def check(value, context):
    if not value:
        raise AssertionError(context)


class Console:
    """One bounded, line-oriented session, even across a forced stop."""

    def __init__(self, process):
        self.process = process
        self.buffer = b''

    def until(self, prefixes):
        deadline = time.monotonic() + 15
        lines = []
        while True:
            while b'\n' not in self.buffer:
                left = deadline - time.monotonic()
                check(left > 0 and select.select([self.process.stdout], [], [], left)[0],
                      ('no progress', self.process.args, lines))
                chunk = os.read(self.process.stdout.fileno(), 65536)
                check(chunk, ('premature exit', self.process.args, lines))
                self.buffer += chunk
            line, self.buffer = self.buffer.split(b'\n', 1)
            lines.append(line.decode())
            if lines[-1].startswith(prefixes):
                return lines

    def send(self, command):
        self.process.stdin.write((command + '\n').encode())
        self.process.stdin.flush()

    def state(self):
        self.send('inspect')
        return self.until('STATE ')[-1]

    def read(self, minimum=0):
        self.send('read ' + str(minimum))
        lines = self.until(('READ ', 'REFUSED '))
        return [line for line in lines if line.startswith(('ROW ', 'EVENT ', 'READ ', 'REFUSED '))]

    def stop(self):
        self.send('stop')
        check(self.process.wait(timeout=10) == 0, 'listener stop')

    def kill_at(self, barrier):
        check(self.until('BARRIER ')[-1] == 'BARRIER ' + barrier, barrier)
        self.process.kill()
        check(self.process.wait(timeout=10) < 0, ('expected force stop', barrier))


class Site:
    def __init__(self, binary, root):
        self.binary = str(binary)
        self.root = root
        self.sequence = 0

    def config(self, node, receiver=None, **options):
        values = dict(node=node, writer=1, db=7, partition=3, incarnation=4, epoch=1,
                      path=self.root / str(node), witness=self.root / 'proof')
        if receiver is not None:
            values['receiver'] = receiver
        values.update(options)
        self.sequence += 1
        config = self.root / ('node-%d.cfg' % self.sequence)
        config.write_text(''.join(f'{key}={value}\n' for key, value in values.items()))
        return config

    def run(self, *args, rc=0, contains=''):
        cmd = [self.binary] + list(map(str, args))
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=30, check=False)
        check(result.returncode == rc and contains in result.stdout, (cmd, result))
        return result.stdout

    @contextlib.contextmanager
    def child(self, *args):
        with subprocess.Popen([self.binary] + list(map(str, args)), stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
            try:
                yield Console(proc)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=10)

    @contextlib.contextmanager
    def serve(self, cfg, create=True):
        with self.child(cfg, 'new-server' if create else 'serve') as server:
            port = int(server.until('PORT ')[-1].split()[1])
            yield server, port
            server.stop()


def smoke(s):
    source, target = s.config(1, 2), s.config(2)
    s.run(source, 'provision')
    s.run(source, 'create')
    s.run(source, 'put', 'k', 'v')
    s.run(source, 'append', 't', 'a')
    s.run(source, 'append', 't', 'a')
    s.run(source, 'append', 't', 'b')
    expected = ['ROW 6b:76', 'EVENT 74:61', 'EVENT 74:61', 'EVENT 74:62', 'READ through=4']
    with s.serve(target) as (server, port):
        check('ready=0' in server.state(), 'fresh receiver published')
        check(server.read()[-1].startswith('REFUSED '), 'fresh read')
        s.run(source, 'dispatch', port, 1, rc=3, contains='status=catch-up')
        check('through=1' in server.state(), 'first page not durable')
        check(server.read()[-1].startswith('REFUSED '), 'partial read')
        print(s.run(source, 'dispatch', port, contains='status=complete').strip())
        check('ready=1' in server.state(), 'not ready')
        rows = server.read(4)
        check(rows == expected, rows)
        check(server.read(5)[-1].startswith('REFUSED '), 'minimum bypass')
    with s.serve(target, create=False) as (server, port):
        check(server.read()[-1].startswith('REFUSED '), 'read before revalidation')
        print(s.run(source, 'dispatch', port, contains='status=complete').strip())
        check(server.read(4) == expected, 'restarted data')
    print('PASS HTTP cold start, limit=1, reopen, duplicate order, fresh read, empty queue restart')


def baseline(s):
    source, target = s.config(1, 2), s.config(2)
    original = s.root / 'before-capture'
    occupied = s.root / 'reserved'
    occupied.touch()
    s.run(source, 'fixture', occupied, rc=2, contains='publish new fixture')
    check(occupied.read_bytes() == b'', 'fixture replaced an empty file')
    s.run(source, 'fixture', original)
    before = original.read_bytes()
    s.run(source, 'fixture', original, 'empty-events', rc=2, contains='publish new fixture')
    check(before and original.read_bytes() == before, 'fixture replaced an existing image')
    check(not list(s.root.glob('*.mxvo-fixture')), 'fixture staging directory left behind')
    stale = s.root / 'stale.mxvo-fixture'
    stale.mkdir()
    (stale / 'image').write_bytes(b'keep')
    s.run(source, 'fixture', s.root / 'stale', rc=2, contains='reserve fixture directory')
    check((stale / 'image').read_bytes() == b'keep' and not (s.root / 'stale').exists(),
          'fixture reused an interrupted staging directory')
    s.run(source, 'provision')
    s.run(s.config(1, 2, incarnation=8), 'import', original, rc=2, contains='foreign source format')
    check(not (s.root / '1').exists(), 'foreign import initialized a writer')
    s.run(source, 'import', original, contains='through=1')
    s.run(source, 'append', 't', 'b')
    s.run(source, 'put', 'k', 'v')
    with s.serve(target) as (server, port):
        s.run(source, 'dispatch', port, 1, rc=3, contains='through=1')
        check(server.read()[-1].startswith('REFUSED '), 'partial genesis published')
    with s.serve(target, create=False) as (server, port):
        s.run(source, 'dispatch', port, contains='status=complete')
        actual = server.read(3)
        expected = ['ROW 6b:76', 'ROW 70:0041', 'EVENT 74:7a', 'EVENT 74:61',
                    'EVENT 74:7a', 'EVENT 74:62', 'READ through=3']
        check(actual == expected, actual)
    check(original.read_bytes() == before, 'source changed')
    print('PASS pre-capture binary rows, ordered duplicates, tail, page restart; source unchanged')


def baseline_and_empty(s):
    source, target = s.config(1, 2), s.config(2)
    original = s.root / 'before-capture'
    s.run(source, 'fixture', original, 'empty-events')
    s.run(source, 'provision')
    s.run(source, 'import', original)
    with s.serve(target) as (server, port):
        s.run(source, 'dispatch', port, contains='status=complete')
        check(server.read(1) == ['ROW 70:0041', 'READ through=1'], 'empty map not restored')
        s.run(source, 'append', 'k', 'x')
        s.run(source, 'dispatch', port, contains='status=complete')
        check(server.read(2) == ['ROW 70:0041', 'EVENT 6b:78', 'READ through=2'], 'new event')
    print('PASS pre-capture empty events map and subsequent append')


def interrupted_import(s):
    source = s.config(1, 2)
    original = s.root / 'before-capture'
    s.run(source, 'fixture', original)
    before = original.read_bytes()
    s.run(source, 'provision')
    with s.child(s.config(1, 2, barrier='before-local'), 'import', original) as sender:
        sender.kill_at('before-local')
    s.run(source, 'inspect', rc=2, contains='status=new-target')
    s.run(s.config(1, 2, path=s.root / 'replacement'), 'import', original, contains='through=1')
    check(original.read_bytes() == before, 'interrupted import changed source')
    print('PASS interrupted genesis not readable; explicit restart on a different file')


def fanout(s, count):
    source = s.config(1)
    s.run(source, 'provision')
    s.run(source, 'create')
    for i in range(1, 9):
        s.run(source, 'append', 'k', str(i))
    with contextlib.ExitStack() as stack:
        targets = []
        routes = []
        start = time.monotonic()
        for node in range(2, 2 + count):
            server, port = stack.enter_context(s.serve(s.config(node)))
            routes.append(f'{node}:{port}')
            targets.append(server)
        rounds = s.run(source, 'fanout', *routes)
        check(rounds.count('status=complete') == count and
              rounds.count('status=reopen') == count, rounds)
        expected = [f'EVENT 6b:3{i}' for i in range(1, 9)] + ['READ through=8']
        for server in targets:
            data = server.read(8)
            check(data == expected, data)
        elapsed = time.monotonic() - start
        applied = sum(int(n) for n in re.findall(r' sent=(\d+)', rounds))
        check(applied == 8 * count, ('unexpected rematerialization', rounds))
        disk = sum(item.stat().st_blocks * 512 for item in s.root.rglob('*') if item.is_file())
        peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
        print(f'PASS HTTP receivers={count} slots=4 queued={max(0, count - 4)} default_ttl_ms=300000 '
              f'ready_ms={1000 * elapsed:.2f} last_lag=0 applied={applied} repeated=0 '
              f'site_allocated_bytes={disk} child_maxrss_so_far={peak}')
        s.run(source, 'put', 'k', 'z')
        for server in targets:
            check(server.read(9)[-1].startswith('REFUSED '), 'stale reader')
        rounds = s.run(source, 'fanout', *routes)
        check(rounds.count('status=complete') == count, rounds)
        for server in targets:
            data = server.read(9)
            check(data == ['ROW 6b:7a'] + expected[:-1] + ['READ through=9'], data)


def routes_and_losses(s):
    source = s.config(1, 2)
    s.run(source, 'provision')
    s.run(source, 'create')
    for value in ('a', 'b', 'c'):
        s.run(source, 'append', 'x', value)
    with s.serve(s.config(10)) as (server, port):
        for receiver in (1, 2):
            output = s.run(s.config(1, receiver), 'dispatch', port, rc=2,
                           contains='status=configuration')
            check('ack=0 projected=0' in output, output)
            check('through=0' in server.state(), 'misrouted delivery')
    expected = ['EVENT 78:61', 'EVENT 78:62', 'EVENT 78:63', 'READ through=3']
    for loss in (1, 2, 3):
        with s.serve(s.config(loss + 1)) as (server, port):
            sender = s.config(1, loss + 1, lose=loss)
            output = s.run(sender, 'dispatch', port, contains='status=complete')
            check(output.count('status=transport') == 1 and
                  f'ack={loss - 1} projected=3' in output and
                  f'proved={loss}' in output, output)
            data = server.read(3)
            check(data == expected, data)
            print(f'PASS HTTP lost answer after durable apply {loss}; no duplicate events')
    print('PASS HTTP self and wrong-address routes leave no queue')


def backups(s):
    source, target = s.config(1, 2), s.config(2)
    s.run(source, 'provision')
    s.run(source, 'create')
    s.run(source, 'put', 'k', 'a')
    with s.serve(target) as (server, port):
        s.run(source, 'dispatch', port, contains='status=complete')
        check(server.read(1) == ['ROW 6b:61', 'READ through=1'], 'old state')
    fixtures = []
    for role, cfg in ((1, source), (2, target)):
        for mode in ('normal', 'compact'):
            path = s.root / f'backup-{role}-{mode}'
            s.run(cfg, 'backup', path, *(['compact'] if mode == 'compact' else []))
            fixtures.append((role, mode, path))
    for value in ('b', 'c'):
        s.run(source, 'put', 'k', value)
    with s.serve(target, create=False) as (server, port):
        s.run(source, 'dispatch', port, contains='status=complete')
        check(server.read(3) == ['ROW 6b:63', 'READ through=3'], 'new state')
        for role, mode, path in fixtures:
            copy = s.config(role, 2 if role == 1 else None, path=path)
            expected = 'unverified' if role == 1 else 'new-target'
            s.run(copy, 'read', rc=2, contains='status=' + expected)
            s.run(copy, 'create', rc=2, contains='status=new-target')
            check(path.is_file() and server.read(3)[0] == 'ROW 6b:63',
                  ('old target touched', role, mode))
            print(f'PASS HTTP rollback blocked at open: role={role} mode={mode} through=1 floor=3')
        s.run(source, 'dispatch', port, contains='ack=3 projected=3')


def limits(s):
    maximum = 4096
    small = s.config(1, 2, message_bytes=maximum)
    s.run(small, 'provision')
    s.run(small, 'create')
    s.run(small, 'fill', 'v', 128)
    entries = s.root / 'proof'
    framing = 176  # MXVO/1, excluding the existing logical envelope
    payload = maximum - framing - (entries / 'entry.1').stat().st_size + 128
    for offset in (-1, 0):
        s.run(small, 'fill', 'v', payload + offset)
        actual = (entries / ('entry.%d' % (offset + 3))).stat().st_size + framing
        check(actual == maximum + offset, (actual, maximum + offset))
    failed = s.run(small, 'fill', 'v', payload + 1, rc=2, contains='status=limit')
    check('bytes=4097 limit=4096' in failed, failed)
    s.run(s.config(1, 2), 'fill', 'v', 6 * 1024 * 1024, rc=2, contains='status=limit')
    check(not (entries / 'entry.4').exists(), 'oversize commit reached witness')
    s.run(small, 'inspect', contains='through=3')
    with s.serve(s.config(2, message_bytes=maximum)) as (server, port):
        s.run(small, 'dispatch', port, contains='status=complete')
        check(server.read(3) == ['ROW 76:' + '78' * payload, 'READ through=3'], 'limit data')
    print('PASS HTTP encoded 4095 and 4096 bytes; refused 4097/4096 and 6 MiB/4 MiB')


def handover(s):
    """External, quiescent handover of a known ASCII application, not an election."""
    source = s.config(1, 2)
    s.run(source, 'provision')
    s.run(source, 'create')
    for args in (('put', 'k', 'a'), ('append', 't', 'x'), ('append', 't', 'x'),
                 ('put', 'gone', 'v'), ('remove', 'gone')):
        s.run(source, *args)
    expected = ['ROW 6b:61', 'EVENT 74:78', 'EVENT 74:78', 'READ through=5']
    with s.serve(s.config(2, fresh_ms=60000)) as (server, port):
        sender = s.config(1, 2, barrier='published')
        with s.child(sender, 'dispatch', port) as publisher:
            publisher.kill_at('published')
        check(server.read(5) == expected, 'confirmed view lost after source exit')
        check(server.read(6)[-1].startswith('REFUSED '), 'invented a later cut')

        # Another session commits locally but dies before any transfer. The
        # retained data is not a fresh read, and a tail entry is not an ACK.
        with s.child(s.config(1, 2, barrier='local'), 'put', 'k', 'b') as proc:
            proc.kill_at('local')
        check('through=5' in server.state(), 'unexpected receiver advance')
        check(server.read(5)[-1].startswith('REFUSED '), 'stale cut not retired')
        s.run(source, 'inspect', contains='through=6 ack=5')
        print('PASS HTTP source exit: confirmed cut=5, then local=6 ack=5; '
              'one commit at risk, refusing stale read and handover')

        # Here the old source is recoverable. Otherwise stop and reconcile
        # externally: never invent the missing suffix or reset progress.
        s.run(source, 'dispatch', port, contains='status=complete')
        expected[0], expected[-1] = 'ROW 6b:62', 'READ through=6'
        cut = server.read(6)
        check(cut == expected, cut)
    s.run(source, 'inspect', contains='through=6 ack=6')
    # A single external supervisor stops all participants and durably
    # fences the first authority BEFORE appointing the new one.
    s.run(source, 'revoke')
    s.run(source, 'put', 'k', 'old', rc=2, contains='status=fenced')
    s.run(s.config(2), 'read', rc=2, contains='status=fenced')
    term = dict(writer=2, epoch=2, incarnation=5, witness=s.root / 'proof-2')
    new = s.config(2, 1, path=s.root / 'new-2', **term)
    s.run(new, 'provision')
    # Rebuild in isolation from the application view, not from either
    # node's internal DBIs. No routes or clients until complete readback.
    s.run(new, 'create')
    for item in cut[:-1]:
        kind, payload = item.split()
        key, value = (bytes.fromhex(part).decode('ascii') for part in payload.split(':'))
        s.run(new, {'ROW': 'put', 'EVENT': 'append'}[kind], key, value)
    rebuilt = cut[:-1] + ['READ through=3']
    output = s.run(new, 'read', 3).splitlines()
    records = [line for line in output if line.startswith(('ROW ', 'EVENT ', 'READ ', 'REFUSED '))]
    check(records == rebuilt, ('new writer baseline', output))
    s.run(new, 'append', 't', 'y')
    # The former owner returns on a fresh path, as a follower only.
    with s.serve(s.config(1, path=s.root / 'new-1', **term)) as (server, port):
        s.run(new, 'dispatch', port, contains='status=complete')
        check(server.read(4) == cut[:-1] + ['EVENT 74:79', 'READ through=4'], 'new replica')
        s.run(source, 'put', 'k', 'old', rc=2, contains='status=fenced')
    print('PASS HTTP revoked writer fenced; new term rebuilt, former writer returns as follower')


def crashes(s):
    source, target = s.config(1, 2), s.config(2)
    s.run(source, 'provision')
    s.run(source, 'create')
    for point, position in (('before-local', 0), ('local', 1)):
        with s.child(s.config(1, 2, barrier=point), 'append', 't', 'a') as sender:
            sender.kill_at(point)
        s.run(source, 'inspect', contains=f'through={position} ack=0')
        print(f'PASS forced stop {point} source={position} receiver=absent')
    for point, position in (('before-apply', 0), ('applied', 1)):
        action = 'new-server' if position == 0 else 'serve'
        with s.child(s.config(2, barrier=point), action) as server:
            port = int(server.until('PORT ')[-1].split()[1])
            with s.child(source, 'dispatch', port):
                server.kill_at(point)
        s.run(target, 'inspect', contains=f'through={position}')
        s.run(source, 'inspect', contains='through=1 ack=0 projected=1')
        print(f'PASS forced stop {point} source=1 ack=0 receiver={position}')
    with s.serve(target, create=False) as (server, port):
        s.run(source, 'dispatch', port, contains='sent=0 proved=1')
        for seq, point in enumerate(('ack', 'cleaned'), 2):
            s.run(source, 'append', 't', 'a')
            with s.child(s.config(1, 2, barrier=point), 'dispatch', port) as sender:
                sender.kill_at(point)
            ack = seq if point == 'cleaned' else seq - 1
            s.run(source, 'inspect', contains=f'through={seq} ack={ack} projected={seq}')
            check('ready=0' in server.state(), 'published interrupted attempt')
            s.run(source, 'dispatch', port, contains=f'sent=0 proved={seq}')
            data = server.read(seq)
            check(data == ['EVENT 74:61'] * seq + [f'READ through={seq}'], data)
            print(f'PASS forced stop {point} source={seq} ack={ack} receiver={seq}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    args = parser.parse_args()
    for count in (1, 2, 4, 10):
        with tempfile.TemporaryDirectory(prefix='mxvo-', dir=Path.cwd()) as temp:
            fanout(Site(args.binary.resolve(strict=True), Path(temp)), count)
    for test in (smoke, baseline, baseline_and_empty, interrupted_import, routes_and_losses,
                 backups, limits, crashes, handover):
        with tempfile.TemporaryDirectory(prefix='mxvo-', dir=Path.cwd()) as temp:
            test(Site(args.binary.resolve(strict=True), Path(temp)))
