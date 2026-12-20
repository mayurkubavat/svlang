#!/usr/bin/env python3
"""IEEE 1800 conformance gate for the native compiler (`svlang check`) against Slang.

Use both preprocessors on preprocessing-only tests. Run other tests through
`svlang check` and through `svlang_compile_check` (Slang oracle) and
report, per LRM clause (the sv-tests chapter):
  legal        tests that must compile: how many each front end accepts;
  should_fail  tests that must be rejected: how many each front end rejects.
Both engines must accept legal inputs. Every native false acceptance of a
compile-time negative counts against the explicit --max-gaps budget (default
zero), including negatives that both compilers accept. Runtime-only negative
tests must still compile but need separate simulation evidence.

    cmake --preset oracles && cmake --build build --target svlang_compile_check
    cargo build --release -p svlang-cli
    UVM_SRC=uvm-core/src tools/gates/ieee_gate.py ~/sv-tests [--gaps] [chapter-8]
"""
import argparse
import collections
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
SLANG_CHECK = os.environ.get('SLANG_COMPILE_CHECK', os.path.join(REPO, 'build', 'svlang_compile_check'))
SVLANG = os.environ.get('SVLANG', os.path.join(REPO, 'target', 'release', 'svlang'))

CLAUSES = {
    '5': 'Lexical conventions', '6': 'Data types', '7': 'Aggregate data types', '8': 'Classes',
    '9': 'Processes', '10': 'Assignment statements', '11': 'Operators and expressions',
    '12': 'Procedural programming statements', '13': 'Tasks and functions', '14': 'Clocking blocks',
    '15': 'Interprocess synchronization', '16': 'Assertions', '18': 'Constrained random value generation',
    '20': 'Utility system tasks and functions', '21': 'Input/output system tasks', '22': 'Compiler directives',
    '23': 'Modules and hierarchy', '24': 'Programs', '25': 'Interfaces', '26': 'Packages',
}


def header(f):
    with open(f, errors='replace') as source:
        h = source.read()
    tag = lambda k: (re.search(rf'^:{k}:(.*)$', h, re.M) or [None, ''])[1].strip()
    return h, tag


def args_for(root, f, h):
    a = []
    m = re.search(r'^:defines:(.*)$', h, re.M)
    if m:
        a += ['+define+' + d for d in m.group(1).split()]
    m = re.search(r'^:incdirs:(.*)$', h, re.M)
    if m:
        a += ['+incdir+' + os.path.join(root, d) for d in m.group(1).split()]
    a += ['+incdir+' + os.path.dirname(f)]
    if os.environ.get('UVM_SRC'):
        a += ['+incdir+' + os.environ['UVM_SRC']]
        # As the sv-tests runner does: UVM tests compile uvm_pkg first.
        if re.search(r'^:tags:.*\buvm\b', h, re.M) or 'uvm_pkg' in h:
            a += [os.path.join(os.environ['UVM_SRC'], 'uvm_pkg.sv')]
    return a + [f]


def rejected(cmd):
    """A front-end result requires the exit status and its unique completion record."""
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace', timeout=120)
    match = re.fullmatch(r'errors ([0-9]+)', r.stdout.strip())
    if (not match or r.returncode not in (0, 1)
            or (int(match[1]) != 0) != (r.returncode == 1)):
        raise ValueError(f'{cmd[0]} on {cmd[-1]} returned exit {r.returncode} without a '
                         f'consistent compiler result: {r.stdout[:160]} {r.stderr[:160]}')
    return r.returncode == 1


def preprocess_rejected(args):
    """Require the native preprocessor to finish, even on expected diagnostics."""
    with tempfile.TemporaryDirectory() as directory:
        output = os.path.join(directory, 'preprocessed.sv')
        r = subprocess.run([SVLANG, 'preprocess', '-o', output, *args],
                           capture_output=True, text=True, errors='replace', timeout=120)
        error = bool(re.search(r'^.+:\d+:\d+: error: .+', r.stderr, re.M))
        if (r.returncode not in (0, 1) or error != (r.returncode == 1)
                or not os.path.isfile(output) or os.path.getsize(output) == 0 or r.stdout):
            raise ValueError(f'inconsistent preprocessing result on {args[-1]}: '
                             f'exit {r.returncode}, {r.stderr[:160]}')
        return error


def run(root, f):
    h, tag = header(f)
    rel = os.path.relpath(f, os.path.join(root, 'tests'))
    top = rel.split('/')[0]
    clause = top.split('-')[1] if top.startswith('chapter-') else top
    flag = tag('should_fail')
    if flag not in ('', '0', '1'):
        raise ValueError(f'invalid should_fail flag for {rel}: {flag!r}')
    bad = flag == '1' or bool(tag('should_fail_because'))
    kind = 'should_fail' if bad else 'legal'
    if bad and tag('type') == 'simulation':
        kind = 'runtime'
    a = args_for(root, f, h)
    if tag('type') == 'preprocessing':
        native = preprocess_rejected(a)
        oracle = rejected([SLANG_CHECK, '--preprocess-only', *a])
    else:
        native = rejected([SVLANG, 'check', '--quiet', *a])
        # Slang defaults to a warning for implicit static initializers.
        oracle = rejected([SLANG_CHECK, '-Werror=explicit-static', *a])
    return rel, clause, kind, native, oracle, tag('should_fail_because')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root')
    parser.add_argument('selection', nargs='?', default='')
    parser.add_argument('--gaps', action='store_true')
    parser.add_argument('--max-gaps', type=int, default=os.environ.get('IEEE_MAX_GAPS', '0'))
    opts = parser.parse_intermixed_args(argv)
    if opts.max_gaps < 0:
        parser.error('--max-gaps must be nonnegative')
    base = os.path.join(opts.root, 'tests')
    files = [f for f in sorted(glob.glob(os.path.join(base, '**', '*.sv'), recursive=True))
             if opts.selection in os.path.relpath(f, base)]
    if not files:
        print(f'FAIL: no matching sv-tests inputs under {base}', file=sys.stderr)
        return 2
    try:
        workers = int(os.environ.get('GATE_JOBS', min(4, os.cpu_count() or 4)))
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            rows = list(pool.map(lambda f: run(opts.root, f), files))
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f'FAIL: invalid compiler evidence: {exc}', file=sys.stderr)
        return 2
    t = collections.defaultdict(collections.Counter)
    for rel, clause, kind, nat, sl, why in rows:
        c = t[clause]
        c[kind] += 1
        c[kind + '_native'] += (not nat) if kind == 'legal' else nat
        c[kind + '_slang'] += (not sl) if kind == 'legal' else sl
    key = lambda c: (0, int(c)) if c.isdigit() else (1, c)
    print(f'{"clause":<8} {"title":<36} {"legal ok (native/slang/all)":>28} {"rejected (native/slang/all)":>28}')
    tot = collections.Counter()
    for clause in sorted(t, key=key):
        c = t[clause]
        tot.update(c)
        print(f'{clause:<8} {CLAUSES.get(clause, ""):<36} '
              f'{c["legal_native"]:>9}/{c["legal_slang"]}/{c["legal"]:<12} '
              f'{c["should_fail_native"]:>9}/{c["should_fail_slang"]}/{c["should_fail"]:<12}')
    print(f'{"total":<45} {tot["legal_native"]:>9}/{tot["legal_slang"]}/{tot["legal"]:<12} '
          f'{tot["should_fail_native"]:>9}/{tot["should_fail_slang"]}/{tot["should_fail"]:<12}')
    print(f'runtime-only should_fail tests (no front end can reject): {tot["runtime"]}')
    false_errors = [r for r in rows if r[2] != 'should_fail' and (r[3] or r[4])]
    for rel, _, _, native, oracle, _ in false_errors:
        print('UNEXPECTED REJECTION', rel, f'native={native} slang={oracle}')
    gap_rows = [r for r in rows if r[2] == 'should_fail' and not r[3]]
    print(f'compile-time negatives accepted by native: {len(gap_rows)}')
    if opts.gaps:
        for rel, _, _, _, oracle, why in gap_rows:
            print('GAP', rel, f'slang_rejected={oracle}', '|', why[:100])
    if len(gap_rows) > opts.max_gaps:
        print(f'FAIL: should_fail gaps {len(gap_rows)} exceed budget {opts.max_gaps}')
        return 1
    return 1 if false_errors else 0


if __name__ == '__main__':
    sys.exit(main())
