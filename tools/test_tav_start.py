#!/usr/bin/env python3
"""test_tav_start.py: Tav's texture baker is there when benilla first has the plan, and no list of an earlier session
is taken for the new one.

benilla has the plan a few seconds after its start and draws the meshes untextured once 12 s pass without their maps
("52 meshes had no maps after 12 s: drawn untextured"). The coordinator started the baker only once the world bridge
ran, behind lc create's wait for benilla, so it served 7 s too late at every start. And tavtex.txt outlived its
session: TavPlan.lua counts plans from 1 in every Lua state, so the new session's plan 2 took the old plan 2's list
("maps for plan 2 on 0 meshes"). Release's methods and tavtex.py's reset_list are lifted out of their files, so neither
file's imports are needed.

  python3 tools/test_tav_start.py
"""
import ast, os, sys, tempfile, time, unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent


def lift(path, names, ns):
    tree = ast.parse(path.read_text())
    keep = [n for n in tree.body if isinstance(n, (ast.FunctionDef, ast.ClassDef)) and n.name in names]
    exec(compile(ast.Module(body=keep, type_ignores=[]), str(path), 'exec'), ns)
    return ns


class Procs:
    """The coordinator's child table, recording starts."""
    def __init__(self):
        self.started, self.running = [], set()

    def start(self, name, argv, env=None, cwd=None):
        self.started.append(name)
        self.running.add(name)
        return True

    def alive(self, name):
        return name in self.running

    def stop(self, name, grace=0.0, hard=False):
        self.running.discard(name)


class BakerStart(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = Path(self.tmp.name)
        self.procs = Procs()
        self.ns = {'os': os, 'sys': sys, 'time': time, 'Path': Path, 'PROCS': self.procs, 'SHM': t / 'shm',
                   'DATA': t / 'data', 'HOME': t / 'home', 'LINK': t / 'link', 'TOOLS': t / 'tools', 'S': {}, 'EXE': '',
                   'tav_ok': lambda: True, 'game_data': lambda: t / 'Data', 'window': lambda: (1280, 720),
                   'client_running': lambda: False, 'crashreport': type('C', (), {'prune_crashes': staticmethod(lambda d: None)})}
        lift(HERE / 'wowbg3-coord.py', {'Release'}, self.ns)
        self.ns['Release'].benilla_env = lambda self, *a, **k: {}
        self.rel = self.ns['Release']()

    def tearDown(self):
        self.tmp.cleanup()

    def index(self):
        self.rel.tav_index.parent.mkdir(parents=True, exist_ok=True)
        self.rel.tav_index.write_text('{}')

    def test_the_baker_starts_with_benilla_when_the_index_is_there(self):
        self.index()
        self.rel.benilla_start(char='Gale')
        self.assertEqual(self.procs.started, ['tavtex', 'benilla'])
        self.assertFalse(self.rel.tav_pending)

    def test_without_the_index_the_baker_starts_once_it_is_there_without_the_world_bridge(self):
        self.procs.running.add('tavindex')
        self.rel.benilla_start(char='Gale')
        self.assertEqual(self.procs.started, ['benilla'])
        self.assertTrue(self.rel.tav_pending)
        self.rel.tick()
        self.assertEqual(self.procs.started, ['benilla'], 'not while the index is being made')
        self.procs.running.discard('tavindex')
        self.index()
        self.rel.tick()   # no world bridge running
        self.assertEqual(self.procs.started, ['benilla', 'tavtex'])
        self.assertFalse(self.rel.tav_pending)

    def test_a_running_baker_is_not_started_again(self):
        self.index()
        self.rel.benilla_start(char='Gale')
        self.rel.benilla_start(char='Gale')   # lc benilla: benilla again, the baker still runs
        self.assertEqual(self.procs.started.count('tavtex'), 1)


class ListReset(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.join(self.tmp.name, 'tav')
        self.reset = lift(HERE / 'tavtex.py', {'reset_list'}, {'os': os})['reset_list']

    def tearDown(self):
        self.tmp.cleanup()

    def test_an_earlier_sessions_list_names_no_plan(self):
        os.makedirs(self.dir)
        with open(os.path.join(self.dir, 'tavtex.txt'), 'w') as f:
            f.write('TAVTEX 1 2\nkey 0 0 0 /x.tvt\n')
        self.assertEqual(self.reset(self.dir), '2')
        with open(os.path.join(self.dir, 'tavtex.txt')) as f:
            self.assertEqual(f.read(), 'TAVTEX 1 0\n')   # benilla compares the plan number: 0 is no plan of its
        self.assertEqual(sorted(os.listdir(self.dir)), ['tavtex.txt'])

    def test_no_list_no_file(self):
        self.assertIsNone(self.reset(self.dir))
        self.assertFalse(os.path.exists(os.path.join(self.dir, 'tavtex.txt')))

    def test_the_baker_resets_before_it_loads_the_index(self):
        src = (HERE / 'tavtex.py').read_text()
        main = src[src.index('\ndef main():'):]
        self.assertLess(main.index('reset_list(tav_dir)'), main.index('Ctx(data, index)'))


if __name__ == '__main__':
    unittest.main()
