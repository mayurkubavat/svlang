"""Strict external solver adapter for single-property BTOR2 test miters.

The SDK has no third-party crate dependencies. Use Python's JSON decoder
only in this optional integration test, never in the compiled SDK.
"""
import json
import re
import subprocess
import sys


def unique_keys(items):
    fields = dict(items)
    if len(fields) != len(items):
        raise ValueError('duplicate JSON key in solver output')
    return fields


def informal_result(model, rc, stdout):
    result = json.loads(stdout, object_pairs_hook=unique_keys)
    if (not isinstance(result, dict) or result.get('schema') != 'informal.check/1'
            or result.get('model') != model):
        raise ValueError('wrong model or InFormal schema')
    verdict = result.get('verdict')
    if (rc, verdict) not in ((20, 'safe'), (10, 'unsafe')):
        raise ValueError(f'inconclusive or inconsistent InFormal result {rc}, {verdict!r}')
    winner = result.get('winner')
    runs = result.get('runs')
    if not isinstance(winner, str) or not winner.strip() or not isinstance(runs, list):
        raise ValueError('missing InFormal engine evidence')
    matched = False
    for run in runs:
        if (not isinstance(run, dict) or not isinstance(run.get('engine'), str)
                or not run['engine'].strip() or run.get('verdict') not in ('unknown', verdict)):
            raise ValueError('malformed or conflicting portfolio evidence')
        if run.get('engine') == winner and run.get('verdict') == verdict:
            matched = True
    if not matched:
        raise ValueError('winner did not return the claimed verdict')
    return verdict


def solver_result(solver, model, rc, stdout):
    if solver == 'informal':
        return informal_result(model, rc, stdout)
    lines = stdout.strip().splitlines()
    if solver == 'pono':
        # -e ind proves UNSAT by induction. Pono exits 1 for UNSAT, 0 for SAT.
        if rc == 1 and lines == ['unsat', 'b0']:
            return 'safe'
        if rc == 0 and lines == ['sat', 'b0']:
            return 'unsafe'
    if solver == 'btormc':
        # A bounded search can refute safety but can never prove it.
        if rc == 0 and lines[:2] == ['sat', 'b0'] and lines[-1] == '.':
            frames = 0
            for i, line in enumerate(lines[2:-1]):
                if line == f'@{frames}':
                    frames += 1
                elif i == 0 and line == '#0':
                    continue
                elif i == 0 or not re.fullmatch(r'\d+ (?:\[[01x]+\] )?[01x]+(?: .+)?', line):
                    raise ValueError('invalid BTORMC witness')
            if frames > 0:
                return 'unsafe'
    raise ValueError(f'{solver} supplied no definitive single-property verdict (exit {rc})')


def main(solver, binary, model, bound):
    options = {
        'informal': ['check', '--json', '--timeout', '20'],
        'pono': ['-e', 'ind', '-k', bound],
        'btormc': ['-kmax', bound],
    }
    proc = subprocess.run([binary, *options[solver], model], capture_output=True, text=True, timeout=30)
    try:
        print(solver_result(solver, model, proc.returncode, proc.stdout))
    except ValueError:
        print(proc.stdout[-2000:], proc.stderr[-2000:], file=sys.stderr)
        raise


if __name__ == '__main__':
    main(*sys.argv[1:])
