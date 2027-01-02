#!/usr/bin/env python3
"""The command line's agent interface, and the options that are not plain controls.

    python3 cli/tests/test_agent_interface.py build/cli/adr

Compares `adr controls` with the plugin's own parameter definitions in ofx/src, so a parameter
added to the plugin fails here until the command line mirrors it or lists it as plugin only.
Then runs the tool on synthetic 10-bit DPX frames on the CPU backend. Standard library only.
"""
import json
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ADR = str(Path(sys.argv.pop(1)).resolve()) if len(sys.argv) > 1 else str(ROOT / 'build/cli/adr')
W, H, FRAMES = 256, 256, range(1, 8)
SITS = (
    'Where this tool sits. Usual signal path for a film scan: 1. signal adjustment (Faded Balancer, `faded-balancer`); '
    '2. stabilisation and position (FilmGate Stabilizer, `fgs_cli`, then Fabiocolor Deflicker, `fabiocolor-deflicker`); '
    '3. damage fixes (Advanced Dirt Removal, `adr`, for single-frame dust and dirt, then scratches and larger damage); '
    '4. long steps such as diffusion healing last, in the background. It is the usual order, not a law: each step should '
    'receive the best signal the steps before it can give, a step whose damage the shot does not have is skipped, and a '
    'step may start from an earlier version when a later one cost it something it needs.')


def call(*args, env=None):
    return subprocess.run([ADR, *map(str, args)], capture_output=True, text=True, encoding='utf-8',
                          env={**os.environ, **(env or {})})


def write_dpx(path, pixels):
    head = bytearray(2048)
    head[0:4] = b'SDPX'
    struct.pack_into('>I', head, 4, 2048)
    head[8:12] = b'V1.0'
    struct.pack_into('>I', head, 16, 2048 + W * H * 4)
    struct.pack_into('>HHII', head, 768, 0, 1, W, H)
    head[800], head[803] = 50, 10
    struct.pack_into('>HHI', head, 804, 1, 0, 2048)
    Path(path).write_bytes(bytes(head) + struct.pack(f'>{W * H}I', *pixels))


def read_dpx(path):
    return struct.unpack(f'>{W * H}I', Path(path).read_bytes()[2048:])


def plugin_parameters():
    """Every parameter the plugin defines: {id: None, or (kind, default, min, max, choices)}."""
    main = (ROOT / 'ofx/src/adr_ofx.cpp').read_text(encoding='utf-8')
    paint = (ROOT / 'ofx/src/paint_ui.h').read_text(encoding='utf-8')
    choices = {name: re.findall(r'"([^"]*)"', body)
               for name, body in re.findall(r'const char\*const (\w+Choices)\[\]=\{([^}]*)\};', main)}
    number = lambda text: float(text) if text else 0.0
    found = {}
    table = re.search(r'\nconst Control controls\[\]=\{(.*?)\};', main, re.S).group(1)
    row = r'\{"(\w+)","[^"]*",(true|false),([\d.]+),([\d.]+),(\d+),(\w+),(true|false),'
    for name, boolean, initial, top, low, options, whole in re.findall(row, table):
        kind = 'bool' if boolean == 'true' else 'choice' if options != 'nullptr' else 'int' if whole == 'true' else 'double'
        found[name] = (kind, number(initial), number(low), number(top), choices.get(options))
    order = list(found)
    table = re.search(r'\nconst Extra extras\[\]=\{(.*?)\n\};', main, re.S).group(1)
    row = r'\{"(\w+)","[^"]*","[^"]*",(?:"\w+"|nullptr),Extra(\w+),([\d.]+),([\d.]+),([\w.-]+)(?:,(\w+),\w+)?\}'
    rows = re.findall(row, table)
    assert len(rows) == len(re.findall(r'^ \{"', table, re.M)), 'an extras[] row was not understood'
    for name, kind, initial, low, top, options in rows:
        if kind in ('String', 'Button'):
            found[name] = None
            continue
        kind = {'Choice': 'choice', 'Bool': 'bool', 'Int': 'int', 'Double': 'double'}[kind]
        top = len(choices[options]) - 1 if options else number(top)
        found[name] = (kind, number(initial), number(low), float(top), choices.get(options))
    found['encoding'] = ('choice', 0.0, 0.0, 1.0, choices['encodingChoices'])
    for name in re.findall(r'make\(kOfxParamType(?!Group)\w+,"(\w+)"', paint) + \
            re.findall(r'\b(?:choice|real|boolean|label)\("(\w+)"', paint):
        found[name] = None
    clips = set(re.findall(r'clipDefine\(e,"([^"]+)"', main)) | {'Source', 'Output'}
    return found, order, clips


class Description(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.doc = json.loads(call('controls').stdout)
        cls.controls = {c['name']: c for c in cls.doc['controls']}
        cls.plugin, cls.order, cls.clips = plugin_parameters()

    def test_controls_equal_the_plugin(self):
        for name, c in self.controls.items():
            self.assertEqual(c['ofx_id'], name)
            kind, initial, low, top, choices = self.plugin[name]
            self.assertEqual(c['type'], kind, name)
            if kind == 'choice':
                self.assertEqual(c['choices'], choices, name)
                self.assertEqual(c['default'], choices[int(initial)], name)
            else:
                self.assertEqual(float(c['default']), initial, name)
            if kind in ('int', 'double'):
                self.assertEqual((c['min'], c['max']), (low, top), name)
            self.assertIn(c['stage'], self.doc['stage_order'])
            self.assertTrue(c['description'])

    def test_every_plugin_parameter_is_accounted_for(self):
        mirrored = set(self.controls)
        for o in self.doc['options']:
            mirrored |= set(o['ofx_id'])
            self.assertIn(o['stage'], self.doc['stage_order'])
        only = {p['ofx_id'] for p in self.doc['plugin_only']}
        everything = set(self.plugin) | {'paint_data'} | {'clip:' + c for c in self.clips}
        self.assertEqual(everything - mirrored - only, set())
        self.assertEqual((mirrored | only) - everything - {'paint_stroke'}, set())
        self.assertEqual(mirrored & only, set())

    def test_saved_defaults_use_the_plugin_order(self):
        ours = [c['name'] for c in self.doc['controls'] if c['name'] in self.order]
        self.assertEqual(ours, self.order)

    def test_guide(self):
        text = call('guide').stdout
        self.assertEqual(text.splitlines(), self.doc['guide'])
        self.assertIn(SITS, self.doc['guide'])
        for name in set(re.findall(r'(?<![\w-])--[a-z][a-z-]+', text)):
            known = {o['option'] for o in self.doc['options']} | {c['option'] for c in self.doc['controls']}
            self.assertIn(name, known)

    def test_help_has_every_option(self):
        text = call('help').stdout
        for o in self.doc['options']:
            self.assertIn(o['option'], text)

    def test_params_is_unchanged_in_shape(self):
        params = json.loads(call('params').stdout)
        self.assertEqual(list(params), ['tool', 'controls'])
        self.assertEqual([c['name'] for c in params['controls']], list(self.controls))
        self.assertIn('hint', params['controls'][0])


class Runs(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmp.name)
        cls.scan, cls.other = cls.root / 'scan', cls.root / 'other'
        cls.scan.mkdir()
        cls.other.mkdir()
        rng = random.Random(7)
        still = [400 + 60 * ((x // 16 + y // 16) % 2) + rng.randrange(-20, 20) for y in range(H) for x in range(W)]
        for f in FRAMES:
            grey = [v + rng.randrange(-3, 4) for v in still]
            for _ in range(12):  # one-frame specks over the whole frame
                cx, cy = rng.randrange(6, W - 6), rng.randrange(6, H - 6)
                for y in range(cy - 2, cy + 3):
                    for x in range(cx - 2, cx + 3):
                        grey[y * W + x] = 90
            write_dpx(cls.scan / f's.{f:04d}.dpx', [v << 22 | v << 12 | v << 2 for v in grey])
        cls.base = cls.clean('base')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def clean(cls, name, *args, source=None, code=0, env=None):
        out = cls.root / name
        r = call('clean', '-i', source or cls.scan, '-o', out, '--frames', '3-5', '--backend', 'cpu', '--quiet', '--overwrite', *args, env=env)
        if r.returncode != code:
            raise AssertionError(f'{name}: exit {r.returncode}, expected {code}\n{r.stdout[-1500:]}\n{r.stderr}')
        return json.loads(r.stdout)

    def hashes(self, summary):
        return [f['output_sha256'] for f in summary['frames']]

    def message(self, *args, code=2, **kw):
        return self.clean('refused' if code == 2 else 'stopped', *args, code=code, **kw)['error']['message']

    def test_refusals(self):
        for args in (['--sensitivity', '1.01'], ['--largest-spot', '0'], ['--largest-spot', '2.5'], ['--recovery-confidence', '0.1'],
                     ['--view', 'nothing'], ['--warmup', '-1'], ['--mask-offset', '2'], ['--paint-offset', '2'],
                     ['--recovery-maps', self.root / 'm'], ['--reuse-recovery-maps', self.root / 'm'],
                     ['--view', 'auto_recovery_matte'], ['--dirt-check', 'on'], ['--spanish-route', 'window'],
                     ['--reciprocal-table', 'other', '--dry-run'], ['--save-defaults', '--dry-run'],
                     ['--factory-settings', '--load-defaults'], ['--additional-source-offset', '1'],
                     ['--mask-mode', 'spanish', '--auto-recovery', 'on'],
                     ['--picture-area', '0,0,257,256'], ['--picture-area', '1,2,3'], ['--picture-area', '1,2,3,4,5'],
                     ['--picture-area', '10,10,0,20'], ['--picture-area', '10,10,20,20', '--mask-mode', 'spanish'],
                     ['--picture-area', '10,10,20,20', '--mask', self.scan],
                     ['--additional-source', self.scan, '--encoding', 'cineon_log'],
                     ['--additional-source', self.scan, '--auto-recovery', 'on'],
                     ['--additional-source', self.scan, '--repeat-mode', 'detect'],
                     ['--additional-source', self.scan, '--mask-mode', 'spanish']):
            with self.subTest(args=args):
                self.assertTrue(self.message(*args))
        self.assertFalse((self.root / 'refused').exists())

    def test_box_mistakes_are_refused(self):
        for box in ({'erase': 1}, {'points': [[1, 1]], 'shape': 'star'}):
            path = self.root / 'bad.json'
            path.write_text(json.dumps([{'frame': 4, 'x': 1, 'y': 1, 'w': 5, 'h': 5, **box}]))
            self.message('--boxes', path, code=3)

    def test_summary_echoes_every_setting(self):
        doc = json.loads(call('controls').stdout)
        self.assertEqual({c['name'] for c in self.base['controls']}, {c['name'] for c in doc['controls']})
        self.assertTrue(all('value' in c for c in self.base['controls']))
        options = {o['option'][2:].replace('-', '_') for o in doc['options']} - {'set', 'params'}
        self.assertEqual(set(self.base['options']), options)
        self.assertTrue(self.base['delivery'])
        self.assertEqual(self.base['warnings'], [])

    def test_warnings(self):
        for args in (['--largest-spot', '9'], ['--shot-changes', 'off', '--shot-guard', '.2'], ['--hf-sigma', '2'],
                     ['--remove-dark', 'off', '--remove-light', 'off'], ['--recovery-confidence', '.9']):
            self.assertEqual(len(self.clean('warned', *args, '--dry-run')['warnings']), 1, args)
        view = self.clean('view', '--view', 'red_difference', '--dry-run')
        self.assertFalse(view['delivery'])
        self.assertIn('never a delivery', view['warnings'][0])

    def test_params_repeats_an_earlier_run(self):
        first = self.clean('first', '--sensitivity', '.3', '--analyse', 'rgb', '--blend-repairs', 'off')
        self.assertNotEqual(self.hashes(first), self.hashes(self.base))
        path = self.root / 'first.json'
        path.write_text(json.dumps(first))
        again = self.clean('again', '--params', path)
        self.assertEqual(self.hashes(again), self.hashes(first))
        self.assertEqual(again['controls'], first['controls'])

    def test_picture_area(self):
        x, y, w, h = 21, 33, 150, 141
        area = self.clean('area', '--picture-area', f'{x},{y},{w},{h}')
        self.assertEqual(area['masks']['picture_area'], [x, y, w, h])
        outside = 0
        for f in (3, 4, 5):
            name = f's.{f:04d}.dpx'
            source, plain, got = (read_dpx(self.root / d / name) for d in ('scan', 'base', 'area'))
            for k in range(W * H):
                inside = x <= k % W < x + w and y <= k // W < y + h
                self.assertEqual(got[k], plain[k] if inside else source[k], (f, k % W, k // W))
                outside += not inside and plain[k] != source[k]
        self.assertGreater(outside, 0)
        self.assertEqual(self.hashes(self.clean('full', '--picture-area', f'0,0,{W},{H}')), self.hashes(self.base))

    def test_additional_source(self):
        boxes = self.root / 'back.json'
        boxes.write_text(json.dumps([{'first': 3, 'last': 5, 'x': 40, 'y': 20, 'w': 100, 'h': 90}]))
        done = self.clean('back', '--additional-source', self.scan, '--boxes', boxes, source=self.root / 'base')
        self.assertEqual(done['backend']['backend'], 'none')
        for f in (3, 4, 5):
            name = f's.{f:04d}.dpx'
            source, processed, got = (read_dpx(self.root / d / name) for d in ('scan', 'base', 'back'))
            for k in range(W * H):
                inside = 40 <= k % W < 140 and 20 <= k // W < 110
                self.assertEqual(got[k], source[k] if inside else processed[k])
        self.assertTrue(self.clean('nothing', '--additional-source', self.scan, source=self.root / 'base')['warnings'])
        self.clean('missing', '--additional-source', self.scan, '--additional-source-offset', '90', source=self.root / 'base', code=3)
        self.clean('scan', '--additional-source', self.scan, source=self.root / 'base', code=4)  # never into the original

    def test_cleaning_defaults(self):
        env = {'ADR_USER_DEFAULTS_DIR': str(self.root / 'defaults')}
        self.message('--load-defaults', code=3, env=env)
        saved = self.clean('saved', '--save-defaults', '--sensitivity', '.4', '--largest-spot', '9', '--limit-spot-size', 'on', env=env)
        text = (self.root / 'defaults/automatic.adrcfg').read_text()
        self.assertTrue(text.startswith('ADRCP1 0 17 '))  # the plugin's format: two methods of 17 values
        self.assertEqual(len(text.split()), 3 + 2 * 17)
        loaded = self.clean('loaded', '--load-defaults', env=env)
        self.assertEqual(self.hashes(loaded), self.hashes(saved))
        over = self.clean('over', '--load-defaults', '--sensitivity', '.75', '--dry-run', env=env)
        values = {c['name']: c['value'] for c in over['controls']}
        self.assertEqual((values['sensitivity'], values['largest_spot']), (.75, 9))
        self.message('--load-defaults', '--mask-mode', 'spanish', code=3, env=env)
        spanish = self.clean('spanish', '--mask-mode', 'spanish', '--factory-settings', '--motion-guard', '.1', '--dry-run')
        values = {c['name']: c['value'] for c in spanish['controls']}
        self.assertEqual([values[n] for n in ('sensitivity', 'extra_sensitivity', 'analysis_detail', 'repair_amount', 'motion_guard')],
                         [1, True, 1, 1.5, .1])

    def test_recovery_maps_are_reused(self):
        maps = self.root / 'maps'
        scored = self.clean('scored', '--auto-recovery', 'on', '--recovery-confidence', '.2', '--recovery-maps', maps)
        again = self.clean('unscored', '--auto-recovery', 'on', '--recovery-confidence', '.2', '--reuse-recovery-maps', maps)
        self.assertEqual(self.hashes(again), self.hashes(scored))
        self.assertEqual([f['spots_scored'] for f in again['frames']], [f['spots_scored'] for f in scored['frames']])
        fresh = self.clean('fresh', '--auto-recovery', 'on', '--recovery-confidence', '.9')
        again = self.clean('unscored', '--auto-recovery', 'on', '--recovery-confidence', '.9', '--reuse-recovery-maps', maps)
        self.assertEqual(self.hashes(again), self.hashes(fresh))
        self.assertIn('another cleaned picture',
                      self.message('--auto-recovery', 'on', '--reuse-recovery-maps', maps, '--sensitivity', '.2', code=3))

    def test_strokes_on_other_frames_are_reported(self):
        boxes = self.root / 'late.json'
        boxes.write_text(json.dumps([{'frame': 90, 'x': 1, 'y': 1, 'w': 5, 'h': 5}]))
        self.assertIn('none of the strokes', self.clean('late', '--boxes', boxes, '--dry-run')['warnings'][0])


if __name__ == '__main__':
    unittest.main()
