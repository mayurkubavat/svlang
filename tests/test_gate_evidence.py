"""Fail-closed controls for optional external compiler and solver evidence."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock


def load_module(rel):
    path = Path(__file__).resolve().parents[1] / rel
    spec = importlib.util.spec_from_file_location(path.stem, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


gate = load_module('tools/gates/ieee_gate.py')
tv = load_module('crates/svlang/tests/tv_solver.py')


class CompilerEvidence(unittest.TestCase):
    def test_exit_and_summary_must_agree(self):
        for rc, text, expected in [
            (0, 'errors 0\n', False), (1, 'errors 2\n', True), (0, '', None),
            (1, '', None), (0, 'errors 1', None), (1, 'errors 0', None),
            (2, 'errors 1', None), (-11, 'errors 3', None), (1, 'errors 1\nerrors 2', None),
        ]:
            proc = subprocess.CompletedProcess([], rc, text, '')
            with self.subTest(rc=rc, text=text), mock.patch.object(subprocess, 'run', return_value=proc):
                if expected is None:
                    with self.assertRaises(ValueError):
                        gate.rejected(['compiler', 'test.sv'])
                else:
                    self.assertIs(gate.rejected(['compiler', 'test.sv']), expected)

    def check_case(self, header, evidence, *args):
        with tempfile.TemporaryDirectory() as root:
            if header is not None:
                path = Path(root) / 'tests/chapter-18/probe.sv'
                path.parent.mkdir(parents=True)
                path.write_text(f'/*\n{header}\n*/\nmodule top; endmodule\n')
            with (mock.patch.dict(os.environ, {'GATE_JOBS': '1', 'IEEE_MAX_GAPS': '0'}),
                  mock.patch.object(gate, 'rejected', side_effect=evidence),
                  contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO())):
                return gate.main([root, *args])

    def test_preprocessing_only_does_not_elaborate(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / 'tests/chapter-22/macro.sv'
            path.parent.mkdir(parents=True)
            for phase in ['preprocessing', 'preprocessing parsing']:
                path.write_text(f'/*\n:type: {phase}\n*/\n')
                pp = phase == 'preprocessing'
                with (mock.patch.object(gate, 'preprocess_rejected', return_value=False) as native,
                      mock.patch.object(gate, 'rejected', return_value=False) as compiler):
                    gate.run(root, str(path))
                    self.assertEqual(native.call_count, int(pp))
                    self.assertEqual(compiler.call_count, 1 if pp else 2)
                    self.assertEqual('--preprocess-only' in compiler.call_args.args[0], pp)

    def test_preprocessor_requires_fresh_output_and_consistent_diagnostics(self):
        for code, diagnostics, output, expected in [
            (0, '', True, False), (1, 'p.sv:2:1: error: invalid macro\n', True, True),
            (0, '', False, None), (1, '', True, None), (2, '', True, None),
            (0, 'p.sv:2:1: error: invalid macro\n', True, None),
            (1, 'p.sv:2:1: error: invalid macro\n', False, None),
        ]:
            def complete(cmd, **kwargs):
                if output:
                    Path(cmd[cmd.index('-o') + 1]).write_text('\n')
                return subprocess.CompletedProcess(cmd, code, '', diagnostics)
            with self.subTest(code=code, output=output), mock.patch.object(subprocess, 'run', complete):
                if expected is None:
                    with self.assertRaises(ValueError):
                        gate.preprocess_rejected(['p.sv'])
                else:
                    self.assertIs(gate.preprocess_rejected(['p.sv']), expected)

    def test_explicit_should_fail_flags(self):
        self.assertEqual(self.check_case(':should_fail: 0', [False, False]), 0)
        self.assertEqual(self.check_case(':should_fail: 1', [False, False]), 1)
        self.assertEqual(self.check_case(':should_fail: bad', [True, True]), 2)

    def test_empty_or_invalid_run(self):
        self.assertEqual(self.check_case(None, []), 2)
        self.assertEqual(self.check_case('', [], '--gaps', 'chapter-8'), 2)
        for failure in [FileNotFoundError(), ValueError(), subprocess.TimeoutExpired('check', 1)]:
            self.assertEqual(self.check_case('', [failure]), 2)

    def test_legal_or_runtime_case_requires_both_to_compile(self):
        for header in ['', ':type: simulation\n:should_fail_because: runtime assertion']:
            for native in [True, False]:
                for oracle in [True, False]:
                    with self.subTest(header=header, native=native, oracle=oracle):
                        result = self.check_case(header, [native, oracle], '--max-gaps', '5')
                        self.assertEqual(result, int(native or oracle))

    def test_compile_time_false_accepts_consume_budget_even_if_both_agree(self):
        header = ':should_fail_because: invalid declaration'
        for oracle in [True, False]:
            self.assertEqual(self.check_case(header, [True, oracle]), 0)
            self.assertEqual(self.check_case(header, [False, oracle]), 1)
            self.assertEqual(self.check_case(header, [False, oracle], '--max-gaps', '1'), 0)


class SolverEvidence(unittest.TestCase):
    def test_pono_exit_and_property_binding(self):
        self.assertEqual(tv.solver_result('pono', 'm', 1, 'unsat\nb0\n'), 'safe')
        self.assertEqual(tv.solver_result('pono', 'm', 0, 'sat\nb0\n'), 'unsafe')
        for rc, stdout in [(0, ''), (1, 'sat\nb0'), (0, 'unsat\nb0'), (255, 'unknown\nb0'),
                           (-11, 'sat\nb0'), (1, 'unsat\nb1'), (1, 'unsat\nb0\nsat\nb0')]:
            with self.subTest(rc=rc, stdout=stdout), self.assertRaises(ValueError):
                tv.solver_result('pono', 'm', rc, stdout)

    def test_bounded_cannot_prove(self):
        self.assertEqual(tv.solver_result('btormc', 'm', 0, 'sat\nb0\n@0\n.\n'), 'unsafe')
        for stdout in ['', 'unknown', 'unsat\nb0', 'sat\nb0', 'sat\nb0\nunsat\n.',
                       'sat\nb0\n.', 'sat\nb0\n@0\nb1\n.', 'sat\nb0\n@0\n@2\n.']:
            with self.subTest(stdout=stdout), self.assertRaises(ValueError):
                tv.solver_result('btormc', 'm', 0, stdout)

    def test_informal_structured_verdict(self):
        for rc, verdict in [(20, 'safe'), (10, 'unsafe')]:
            row = dict(schema='informal.check/1', model='m', verdict=verdict, winner='p',
                       runs=[dict(engine='p', verdict=verdict)])
            self.assertEqual(tv.solver_result('informal', 'm', rc, json.dumps(row)), verdict)
            for change in [dict(model='stale'), dict(schema='other'), dict(verdict='unknown'),
                           dict(winner='q'), dict(runs=[]), dict(runs=[dict(engine='p', verdict='unknown')]),
                           dict(runs=row['runs'] + [dict(engine='q', verdict='unsafe' if rc == 20 else 'safe')])]:
                with self.subTest(change=change), self.assertRaises(ValueError):
                    tv.solver_result('informal', 'm', rc, json.dumps(dict(row, **change)))
            for code, output in [(0, json.dumps(row)), (30 - rc, json.dumps(row)), (rc, ''),
                                 (rc, json.dumps({'nested': row})), (rc, '{"model":"m",' + json.dumps(row)[1:])]:
                with self.subTest(code=code, output=output), self.assertRaises(ValueError):
                    tv.solver_result('informal', 'm', code, output)


if __name__ == '__main__':
    unittest.main()
