"""Run this checkout's golden tests without relying on a compiler checkout's packages/."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / 'tests'
BUILD = ROOT / 'build' / 'cases'
EXT = '.exe' if os.name == 'nt' else ''


def execute(cmd, cwd, env, timeout=600):
    result = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, timeout=timeout)
    if result.returncode:
        sys.stderr.buffer.write(result.stdout + result.stderr)
        raise SystemExit(f'Command failed ({result.returncode}): {cmd[0]}')
    return result.stdout


def run(name, spec, args):
    zanc = args.zanc.resolve()
    sdk = (args.sdk or zanc.parent.parent).resolve()
    stdlib = args.stdlib or sdk / 'stdlib'
    if not stdlib.is_dir():
        raise SystemExit('Specify --stdlib pointing to the Zan standard library')
    def expand(text):
        return text.replace('@sdk/', sdk.as_posix() + '/').replace('@root/', ROOT.as_posix() + '/')
    source = ROOT / spec['src']
    target = BUILD / (name + EXT)
    work = ROOT / spec.get('work', '.')
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, ZAN_LEAK_LOG=str(BUILD / (name + '.leaks.log')), **spec.get('env', {}))
    cmd = [zanc]
    if 'mvc' in spec:
        cmd = [zanc.with_name('zan-mvc' + EXT), zanc, spec['mvc']]
    cmd += [source, '--no-stdlib', '-I', stdlib.resolve(), '--pkg-dir', ROOT]
    if args.deps:
        cmd += ['--pkg-dir', args.deps.resolve()]
    cmd += ['--package-project', ROOT]
    flags = [expand(v) for v in spec.get('flags', [])]
    if '--publish' in flags or '--release' in flags:
        for gate in ('null', 'sendable', 'throws'):
            if '--strict-' + gate not in flags:
                flags.append('--no-strict-' + gate)
    elif not any(s.startswith('-O') or s == '-g' for s in flags):
        flags.append('-O0')
    if args.det:
        ir_cmd = cmd + flags + ['--emit-ir']
        if 'mvc' in spec:
            ir_cmd += ['-o', str(target) + '.ir']
        first = execute(ir_cmd, ROOT, env)
        if not first or first != execute(ir_cmd, ROOT, env):
            raise SystemExit(f'{name}: missing or non-deterministic LLVM IR')
        return 'IR OK'
    if 'error' in spec:
        result = subprocess.run(cmd + flags + ['-o', target], cwd=ROOT, env=env, capture_output=True, timeout=600)
        if not result.returncode or not re.search(spec['error'], (result.stdout + result.stderr).decode(errors='replace')):
            sys.stderr.buffer.write(result.stdout + result.stderr)
            raise SystemExit(f'{name}: expected compile failure did not match')
        return 'OK'
    checks = ['--check-leaks', '--arc-guard'] if spec.get('arc') else ['--check-leaks']
    if '--publish' in flags and not spec.get('arc'):
        checks = []
    for instruments in ([checks, []] if spec.get('plain') else [checks]):
        execute(cmd + instruments + flags + ['-o', target, '--emit-deps', str(target) + '.deps'], ROOT, env)
        result = subprocess.run(spec.get('prefix', []) + [target] + [expand(v) for v in spec.get('args', [])],
                                cwd=work, env=env, capture_output=True, timeout=600)
        output = result.stdout + result.stderr
        if result.returncode != spec.get('rc', 0) or b'ARC integrity failure' in output or b'memory leak detected' in output:
            sys.stderr.buffer.write(output)
            raise SystemExit(f'{name}: runtime failure ({result.returncode})')
    actual = result.stdout.replace(b'\r\n', b'\n').rstrip()
    if actual.startswith(b'SKIP: '):
        return actual.decode(errors='replace')
    expected = (ROOT / spec['out']).read_bytes().replace(b'\r\n', b'\n').rstrip()
    if expected != actual:
        raise SystemExit(f'{name}: expected {expected[:500]!r}, got {actual[:500]!r}')
    return 'OK'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('names', nargs='*', help='exact test names, default: all supported cases')
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--det', action='store_true', help='compare two LLVM IR builds')
    parser.add_argument('--zanc', type=Path, default=shutil.which('zanc'))
    parser.add_argument('--stdlib', type=Path)
    parser.add_argument('--deps', type=Path, help='directory of trusted dependency checkouts')
    parser.add_argument('--sdk', type=Path, help='Zan source tree for template and tool fixtures')
    args = parser.parse_args()
    cases = json.loads((TESTS / 'cases.json').read_text(encoding='utf-8'))
    platform = 'WIN32' if os.name == 'nt' else 'APPLE' if sys.platform == 'darwin' else 'UNIX'
    selected = 0
    for name in args.names or sorted(cases):
        if name not in cases:
            parser.error(f'unknown case {name}')
        spec = cases[name]
        if platform not in spec.get('platforms', [platform]):
            if args.names:
                parser.error(f'{name} requires {spec["platforms"]}')
            continue
        for key in ('src', 'out'):
            if key in spec and not (ROOT / spec[key]).is_file():
                parser.error(f'missing {spec[key]}')
        selected += 1
        if args.list:
            print(name)
            continue
        if not args.zanc or not args.zanc.is_file():
            parser.error('set --zanc to a Zan compiler executable')
        BUILD.mkdir(parents=True, exist_ok=True)
        (ROOT / '_scratch').mkdir(exist_ok=True)
        print(name, run(name, spec, args), flush=True)
    if not selected:
        parser.error('no matching tests')


if __name__ == '__main__':
    main()
