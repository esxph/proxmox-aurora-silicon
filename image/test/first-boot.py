#!/usr/bin/env python3
"""Answer the first-boot questions of a VM started by boot-vm, sign in, run commands.

usage: first-boot.py WORK_DIRECTORY setup|login|run [COMMAND...]
"""
import re, sys, time
from pathlib import Path

work = Path(sys.argv[1])
log = work / 'console.log'
position = 0


def text():
    return re.sub(rb'\x1b\[[0-9;?=]*[a-zA-Z]|\r', b'', log.read_bytes()).decode(errors='replace')


def expect(pattern, timeout=40, start=0):
    end = time.time() + timeout
    while time.time() < end:
        found = re.search(pattern, text()[start:])
        if found:
            return start + found.end()
        time.sleep(0.2)
    print(text()[-3000:])
    sys.exit(f'timed out waiting for {pattern}')


def send(line):
    with open(work / 'in', 'w') as stream:
        stream.write(line + '\n')


def run(command, timeout=30):
    start = len(text())
    mark = f'END{time.time_ns()}'
    send(f'{command}; echo "{mark[:3]}""{mark[3:]}=$?"')
    expect(mark + r'=\d+', timeout, start)
    output = text()[start:]
    print(f'$ {command}\n' + output.split('\n', 1)[-1].split(mark)[0].rstrip(), flush=True)


action = sys.argv[2]
if action == 'setup':
    at = 0
    for prompt, answer in (('Linux username: ', 'tester'), ('Computer name .*: ', 'pve'),
                           ('Linux password.*: ', 'Test-pass-1'), ('Retype password: ', 'Test-pass-1')):
        at = expect(prompt, 40, at)
        time.sleep(0.3)
        send(answer)
    print('questions answered')
if action in ('setup', 'login'):
    at = expect(r'pve login: ', 60)
    print(text()[max(0, at - 700):])
    send('root'); expect('Password: ', 20, at); time.sleep(0.5); send('Test-pass-1')
    expect(r'root@pve:~#', 20, at)
    run('stty cols 200; export TERM=dumb PAGER=cat SYSTEMD_COLORS=0; systemctl is-system-running --wait', 60)
for command in sys.argv[3:]:
    run(command)
