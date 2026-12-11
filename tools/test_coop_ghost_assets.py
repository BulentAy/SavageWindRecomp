#!/usr/bin/env python3
"""Self-contained tests for coop_ghost_assets.py. No game files needed: a tiny RomFS is built by hand.

    python tools/test_coop_ghost_assets.py
"""
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import coop_ghost_assets as g  # noqa: E402
from botw_save_convert import yaz0_decompress  # noqa: E402


def param(name, t, v):
    return [g.crc(name), t, v]


def as_list(*names):
    a = g.Aamp.__new__(g.Aamp)
    a.flags, a.pio_version, a.doc_type = 3, 0, b'xml'
    defines = [[g.crc('ASDefine_%d' % i), [param('Name', 8, n), param('Filename', 8, 'File' + n)]]
               for i, n in enumerate(names)]
    a.root = [g.crc('param_root'), [[g.crc('AddReses'), [], []], [g.crc('ASDefines'), [], defines]], []]
    return a.write()


def actor_link(scale=1.0, **users):
    obj = [g.crc('LinkTarget'), [param(k, 20, v) for k, v in users.items()] + [param('ActorScale', 2, struct.pack('<f', scale))]]
    tags = [g.crc('Tags'), [param('Tag0', 20, 'Npc')]]
    scale = [g.crc('Scale'), [param('Value', 1, struct.pack('<f', 1.0)), param('Raw', 19, b'\1\2\3')]]
    a = g.Aamp.__new__(g.Aamp)
    a.flags, a.pio_version, a.doc_type = 3, 0, b'xml'
    a.root = [g.crc('param_root'), [[g.crc('child'), [], [scale]]], [obj, tags]]
    return a.write()


def npc_params():
    a = g.Aamp.__new__(g.Aamp)
    a.flags, a.pio_version, a.doc_type = 3, 0, b'xml'
    a.root = [g.crc('param_root'), [], [[g.crc('Npc'), [param('UseAutoLabel', 0, struct.pack('<I', 1))]]]]
    return a.write()


USERS = ('ModelUser', 'ASUser', 'AIProgramUser', 'GParamUser') + g.DUMMY


def make_romfs(root):
    def put(rel, data):
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)

    donor = g.sarc_write([
        ('Actor/ActorLink/%s.bxml' % g.DONOR, actor_link(1.5, **{u: 'Monk' + u for u in USERS}), 4),
        ('Actor/AIProgram/Wait.baiprog', b'AI' * 10, 8),
        ('Actor/GeneralParamList/MonkGParamUser.bgparamlist', npc_params(), 4),
        ('Actor/Shared.bin', b'monk', 4)])
    look = g.sarc_write([
        ('Actor/ActorLink/%s.bxml' % g.LOOK, actor_link(**{u: 'Menu' + u for u in USERS}), 8),
        ('Actor/ModelList/Menu.bmodellist', b'ML' * 7, 0x80),
        ('Actor/ASList/MenuASUser.baslist', as_list('Alpha', 'Zulu'), 4),
        ('Actor/AS/%s.bas' % g.IDLE_AS, b'AS', 4),
        ('Actor/Shared.bin', b'menu', 4)])
    player = g.sarc_write([('Actor/ASList/Player.baslist', as_list(), 4)])
    put('Pack/TitleBG.pack', g.sarc_write([('Actor/Pack/GameROMPlayer.sbactorpack', g.yaz0_literal(player), 4)]))
    put('Actor/Pack/%s.sbactorpack' % g.DONOR, g.yaz0_literal(donor))
    put('Actor/Pack/%s.sbactorpack' % g.LOOK, g.yaz0_literal(look))
    for piece in g.PIECES.values():
        put('Actor/Pack/%s.sbactorpack' % piece, g.yaz0_literal(g.sarc_write([
            ('Actor/ActorLink/%s.bxml' % piece, actor_link(**{u: piece + u for u in USERS}), 4),
            ('Actor/ModelList/%s.bmodellist' % piece, b'ML', 4)])))
    weapons = {'Weapon_Sword_001': 'Dummy', 'Weapon_Sword_019': 'Weapon_Sword_019', 'Weapon_Bow_027': 'Weapon_Bow_027'}
    for w, as_user in {**weapons, 'Weapon_Sword_072': 'Dummy'}.items():
        users = {u: w + u for u in USERS}
        users.update(ASUser=as_user, ModelUser='Dummy' if w.endswith('072') else w + 'ModelUser')
        files = [('Actor/ActorLink/%s.bxml' % w, actor_link(**users), 4), ('Actor/ModelList/%s.bmodellist' % w, b'ML', 4)]
        if as_user != 'Dummy':  # a weapon with a skeleton: its held pose
            files += [('Actor/ASList/%s.baslist' % w, as_list('Break', 'Equiped'), 4), ('Actor/AS/FileEquiped.bas', b'E', 4)]
        put('Actor/Pack/%s.sbactorpack' % w, g.yaz0_literal(g.sarc_write(files)))
    names = sorted([g.DONOR, g.LOOK, 'Zz', *g.PIECES.values(), *weapons, 'Weapon_Sword_072'], key=g.crc)
    actors = [{'name': n, 'bfres': n, 'instSize': 10, 'profile': 'NPC', 'aabbMin': {'X': -1.0}} for n in names]
    actors[names.index(g.LOOK)].update(mainModel='Link', bfres='Link', aabbMin={'X': -2.5})
    actors[names.index(g.DONOR)]['actorScale'] = 1.5  # (the monk is drawn bigger than Link)
    hashes = [g.crc(n) if g.crc(n) < 1 << 31 else g.U32(g.crc(n)) for n in names]
    put('Actor/ActorInfo.product.sbyml', g.yaz0_literal(g.byml_write({'Actors': actors, 'Hashes': hashes}, 2)))
    t = g.Rstb(b'RSTB' + bytes(8))
    t.set('Actor/Pack/%s.bactorpack' % g.DONOR, 5000)
    t.set('Actor/ActorLink/%s.bxml' % g.DONOR, 1000)
    t.set('Actor/ASList/MenuASUser.baslist', 2000)
    t.set('Actor/GeneralParamList/MonkGParamUser.bgparamlist', 1000)
    t.set('Actor/AS/%s.bas' % g.IDLE_AS, 256)
    for w in ('Weapon_Sword_019', 'Weapon_Bow_027'):
        t.set('Actor/ASList/%s.baslist' % w, 900)
    t.names['Some/Collided.name'] = 7
    put('System/Resource/ResourceSizeTable.product.srsizetable', g.yaz0_literal(t.write()))


def snapshot(root):
    out = {}
    for d, _, files in os.walk(root):
        for f in files:
            p = os.path.join(d, f)
            with open(p, 'rb') as fh:
                out[p] = fh.read()
    return out


class Formats(unittest.TestCase):
    def test_action_targets_replace_menu_and_piece_masks(self):
        mask = g.Aamp(as_list('Body'))
        mask.root[1].append([g.crc('AnmTarget'), [[0, [], []], [1, [], []], [2, [], []], [3, [], []]], []])
        targets = mask.root[1][-1]
        model = g.Aamp(as_list('ModelUnchanged'))
        model.root[1].append([g.crc('AnmTarget'), [[99, [], []]], []])
        g.apply_combat_targets(model, targets)
        assert model.root[1][-1][1] == targets[1][:3]
        assert model.root[1][1][2][0][1][0][2] == 'ModelUnchanged'

    def test_yaz0_literal(self):
        for data in (b'', b'a', bytes(range(256)) * 3):
            z = g.yaz0_literal(data, 0x80)
            self.assertEqual(yaz0_decompress(z), data)
            self.assertEqual(g.yaz0_align(z), 0x80)

    def test_sarc_roundtrip_and_alignment(self):
        files = [('a/b.bin', b'x' * 5, 4), ('big.bfres', b'y' * 3, 0x2000), ('c', b'', 4)]
        d = g.sarc_write(files)
        back = {n: (b, a) for n, b, a in g.sarc_read(d)}
        self.assertEqual({n: b for n, (b, _) in back.items()}, {n: b for n, b, _ in files})
        self.assertGreaterEqual(back['big.bfres'][1], 0x2000)
        self.assertEqual(g.sarc_write(g.sarc_read(d)), d)

    def test_aamp_roundtrip(self):
        d = actor_link(ModelUser='A', ASUser='A')
        a = g.Aamp(d)
        self.assertEqual(g.Aamp(a.write()).root, a.root)
        self.assertEqual(a.write(), d)
        self.assertEqual(g.link_target(a)['ModelUser'][2], 'A')

    def test_byml_types_and_sharing(self):
        doc = {'a': [1, g.U32(0xFFFFFFF0), 1.5, True, 'str', None, {'k': 'v'}], 'b': {'k': 'v'},
               'c': g.I64(-5), 'd': g.F64(0.25), 'e': g.U64(1 << 40), 'f': []}
        d = g.byml_write(doc, 3)
        back = g.TypedByml(d).parse()
        self.assertEqual(back, doc)
        self.assertIsInstance(back['a'][1], g.U32)
        self.assertIs(back['a'][3], True)
        self.assertIsInstance(back['c'], g.I64)
        twice = g.byml_write({'a': {'k': 'v'}, 'b': {'k': 'v'}, 'c': {'k': 'w'}}, 2)
        root, = struct.unpack_from('<I', twice, 12)
        a, b, c = struct.unpack_from('<IxxxxIxxxxI', twice, root + 8)  # values of the three entries
        self.assertEqual(a, b)  # equal containers written once
        self.assertNotEqual(a, c)

    def test_rstb_names(self):
        t = g.Rstb(b'RSTB' + bytes(8))
        t.set('x', 3)
        t.names['named'] = 9
        t.set('named', 10)
        back = g.Rstb(t.write())
        self.assertEqual((back.get('x'), back.get('named'), back.get('missing')), (3, 10, None))


class Build(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.romfs = os.path.join(self.tmp.name, 'romfs')
        self.out = os.path.join(self.tmp.name, 'overlay')
        make_romfs(self.romfs)

    def tearDown(self):
        self.tmp.cleanup()

    def read(self, rel):
        with open(os.path.join(self.out, rel), 'rb') as f:
            return yaz0_decompress(f.read())

    def test_builds_overlay_without_touching_romfs(self):
        before = snapshot(self.romfs)
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out, '--name', 'Ghost']), 0)
        self.assertEqual(snapshot(self.romfs), before)

        pack = {n: b for n, b, _ in g.sarc_read(self.read('Actor/Pack/Ghost.sbactorpack'))}
        self.assertNotIn('Actor/ActorLink/%s.bxml' % g.DONOR, pack)
        self.assertNotIn('Actor/ActorLink/%s.bxml' % g.LOOK, pack)
        self.assertEqual(pack['Actor/Shared.bin'], b'monk')
        self.assertIn('Actor/ModelList/Menu.bmodellist', pack)
        users = {k: v[2] for k, v in g.link_target(g.Aamp(pack['Actor/ActorLink/Ghost.bxml'])).items()}
        self.assertEqual(users['ModelUser'], 'MenuModelUser')
        self.assertEqual(users['ASUser'], 'Ghost')
        params = g.Aamp(pack['Actor/GeneralParamList/%s.bgparamlist' % users['GParamUser']])
        self.assertEqual(next(p[2] for o in params.objects() if o[0] == g.crc('Npc')
                              for p in o[1] if p[0] == g.crc('UseAutoLabel')), bytes(4))
        seqs = [[p[2] for p in o[1]] for o in g.Aamp(pack['Actor/ASList/Ghost.baslist']).objects()]
        self.assertEqual([s for s in seqs if not s[0].startswith('Coop')],
                         [['Alpha', 'FileAlpha'], ['Wait', 'Ghost_Wait'], ['Zulu', 'FileZulu']])
        self.assertIn('Actor/ASList/MenuASUser.baslist', pack)
        self.assertEqual(users['AIProgramUser'], 'MonkAIProgramUser')
        self.assertEqual(users['ActorScale'], struct.pack('<f', 1.0))  # Link's size, not the monk's
        for k in g.DUMMY:
            self.assertEqual(users[k], 'Dummy')

        info = g.TypedByml(self.read('Actor/ActorInfo.product.sbyml')).parse()
        names = [a['name'] for a in info['Actors']]
        self.assertEqual([h & 0xFFFFFFFF for h in info['Hashes']], [g.crc(n) for n in names])
        self.assertEqual(info['Hashes'], sorted(info['Hashes']))
        ghost = info['Actors'][names.index('Ghost')]
        self.assertEqual((ghost['bfres'], ghost['mainModel'], ghost['aabbMin'], ghost['profile']),
                         ('Link', 'Link', {'X': -2.5}, 'NPC'))
        self.assertEqual((ghost['instSize'], ghost['traverseDist']), (g.INST_SIZE, g.TRAVERSE_DIST))
        self.assertNotIn('actorScale', ghost)

        t = g.Rstb(self.read('System/Resource/ResourceSizeTable.product.srsizetable'))
        self.assertEqual(t.get('Some/Collided.name'), 7)
        self.assertGreaterEqual(t.get('Actor/ActorLink/Ghost.bxml'), 1000)
        self.assertGreater(t.get('Actor/ASList/Ghost.baslist'), 2000)
        self.assertGreaterEqual(t.get('Actor/Pack/Ghost.bactorpack'), 64 << 10)
        self.assertEqual(t.get('Actor/Pack/%s.bactorpack' % g.DONOR), 5000)

        for key, piece in g.PIECES.items():  # worn pieces: their model, the ghost's sequences
            files = {n: b for n, b, _ in g.sarc_read(self.read('Actor/Pack/Ghost%s.sbactorpack' % key))}
            users = {k: v[2] for k, v in g.link_target(g.Aamp(files['Actor/ActorLink/Ghost%s.bxml' % key])).items()}
            self.assertEqual((users['ModelUser'], users['ASUser'], users['AIProgramUser']),
                             (piece + 'ModelUser', 'Ghost', 'MonkAIProgramUser'))
            self.assertIn('Actor/ModelList/%s.bmodellist' % piece, files)
            self.assertEqual(files['Actor/ASList/Ghost.baslist'], pack['Actor/ASList/Ghost.baslist'])
            self.assertIn('Actor/AS/Ghost_Wait.bas', files)
            entry = info['Actors'][names.index('Ghost' + key)]
            self.assertEqual((entry['bfres'], entry['instSize']), (piece, g.INST_SIZE))
            self.assertGreaterEqual(t.get('Actor/Pack/Ghost%s.bactorpack' % key), 64 << 10)
            self.assertGreaterEqual(t.get('Actor/ActorLink/Ghost%s.bxml' % key), 1000)

    def test_ghost_keeps_ids_of_actual_transition_clips(self):
        # Element index, not rank among the skeletal elements, is the engine's key.
        a = g.Aamp(as_list('Move', 'Wait'))
        start = g.Aamp(g.single_clip(a, 'WalkStart'))
        start.root[1][0][1][0][0] = g.crc('Element1')
        start.root[1][0][1].insert(0, [g.crc('Element0'), [], [
            [g.crc('Parameters'), [param('TypeIndex', 2, struct.pack('<i', 41))]]]])
        stop = g.single_clip(a, 'WalkStop')
        files = {'Actor/ASList/Player.baslist': a.write(), 'Actor/AS/FileMove.bas': start.write(),
                 'Actor/AS/FileWait.bas': stop}
        self.assertEqual(g.player_clips(files), {'CoopClip_Move_1': 'WalkStart', 'CoopClip_Wait_0': 'WalkStop'})

    def test_combat_and_upper_sequences_keep_skeletal_leaves(self):
        names = ('CutS1', 'CutJumpSt', 'CutChargeLswordSpin', 'GuardJust', 'BowCharge', 'BowShoot',
                 'ItemEquipLeftOff', 'WeaponEquipOn', 'WeaponEquipOff', 'MoveUpper', 'WaitAttentionUpper', 'FaceShieldGuard')
        a = g.Aamp(as_list(*names))
        files = {'Actor/ASList/Player.baslist': a.write()}
        files.update({'Actor/AS/File%s.bas' % n: g.single_clip(a, n + 'Clip') for n in names})
        self.assertEqual(g.player_clips(files), {'CoopClip_%s_0' % n: n + 'Clip' for n in names[:-1]})

    def test_weapon_copies(self):
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out, '--name', 'Ghost']), 0)
        self.assertFalse(os.path.exists(os.path.join(self.out, 'Actor/Pack/CoopW_Sword_072.sbactorpack')))  # no model
        info = g.TypedByml(self.read('Actor/ActorInfo.product.sbyml')).parse()
        by_name = {a['name']: a for a in info['Actors']}
        self.assertEqual([h & 0xFFFFFFFF for h in info['Hashes']], [g.crc(a['name']) for a in info['Actors']])
        t = g.Rstb(self.read('System/Resource/ResourceSizeTable.product.srsizetable'))
        for copy, weapon, as_user in (('CoopW_Sword_001', 'Weapon_Sword_001', 'CoopWStill'),
                                      ('CoopW_Bow_027', 'Weapon_Bow_027', 'CoopWStill'),
                                      ('CoopW_Sword_019', 'Weapon_Sword_019', 'CoopW_Sword_019')):
            files = {n: b for n, b, _ in g.sarc_read(self.read('Actor/Pack/%s.sbactorpack' % copy))}
            users = {k: v[2] for k, v in g.link_target(g.Aamp(files['Actor/ActorLink/%s.bxml' % copy])).items()}
            self.assertEqual((users['ModelUser'], users['ASUser'], users['AIProgramUser'], users['PhysicsUser']),
                             (weapon + 'ModelUser', as_user, 'MonkAIProgramUser', 'Dummy'))
            self.assertEqual((by_name[copy]['bfres'], by_name[copy]['instSize']), (weapon, g.INST_SIZE))
            self.assertGreaterEqual(t.get('Actor/Pack/%s.bactorpack' % copy), 64 << 10)
            self.assertIn('Actor/ASList/%s.baslist' % as_user, files)
            if as_user == 'CoopWStill':  # a weapon without its own AS stands still, never plays Link's body clips
                seq = {p[0][2]: p[1][2] for _, p in g.Aamp(files['Actor/ASList/CoopWStill.baslist']).objects()}
                self.assertEqual(seq, {'Wait': 'CoopWStill_Wait'})
                self.assertIn('Actor/AS/CoopWStill_Wait.bas', files)
        seq = {p[0][2]: p[1][2] for _, p in g.Aamp(files['Actor/ASList/CoopW_Sword_019.baslist']).objects()}
        self.assertEqual(seq, {'Break': 'FileBreak', 'Equiped': 'FileEquiped', 'Wait': 'FileEquiped'})
        self.assertIn('Actor/AS/FileEquiped.bas', files)
        self.assertGreater(t.get('Actor/ASList/CoopW_Sword_019.baslist'), 900)

    def test_ghost_aslist_contains_playable_locomotion(self):
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out]), 0)
        pack = {n: b for n, b, _ in g.sarc_read(self.read('Actor/Pack/CoopPlayer.sbactorpack'))}
        seq = {p[0][2]: p[1][2] for _, p in g.Aamp(pack['Actor/ASList/CoopPlayer.baslist']).objects()}
        rstb = g.Rstb(self.read('System/Resource/ResourceSizeTable.product.srsizetable'))
        for name, clip in {'Wait': 'Nml_Wait', 'CoopWalk': 'Nml_Move_Walk', 'CoopRun': 'Nml_Move_Run',
                           'CoopSprint': 'Nml_Move_Dash', 'CoopJump': 'Nml_Move_Run_Jump_FootL',
                           'CoopFall': 'Fall', 'CoopClimb': 'Climb_Wall_Move_U',
                           'CoopClimbWait': 'Climb_Wall_Wait_FootL', 'CoopSwim': 'Swim_Move_Slow_F',
                           'CoopSwimWait': 'Swim_Wait', 'CoopGlide': 'Float_Float_F'}.items():
            path = 'Actor/AS/' + seq[name] + '.bas'
            self.assertEqual([x[2] for _, p in g.Aamp(pack[path]).objects() for x in p],
                             [struct.pack('<i', 67), clip])
            self.assertGreaterEqual(rstb.get(path), 4096)  # The AS parser needs a fixed allocation budget.

    def test_refuses_out_inside_romfs(self):
        with self.assertRaises(SystemExit):
            g.main(['--romfs', self.romfs, '--out', os.path.join(self.romfs, 'x')])
        self.assertFalse(os.path.exists(os.path.join(self.romfs, 'x')))

    def test_missing_input_fails_cleanly(self):
        os.remove(os.path.join(self.romfs, 'Actor/Pack/%s.sbactorpack' % g.LOOK))
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out]), 1)
        self.assertFalse(os.path.exists(self.out))

    def test_refuses_taken_size_entry(self):
        rel = 'System/Resource/ResourceSizeTable.product.srsizetable'
        with open(os.path.join(self.romfs, rel), 'rb') as f:
            t = g.Rstb(yaz0_decompress(f.read()))
        t.crcs[g.crc('Actor/Pack/Ghost.bactorpack')] = 1  # as if a game path had the same crc32
        with open(os.path.join(self.romfs, rel), 'wb') as f:
            f.write(g.yaz0_literal(t.write()))
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out, '--name', 'Ghost']), 1)

    def test_refuses_existing_name_and_bad_name(self):
        self.assertEqual(g.main(['--romfs', self.romfs, '--out', self.out, '--name', 'Zz']), 1)
        with self.assertRaises(SystemExit):
            g.main(['--romfs', self.romfs, '--out', self.out, '--name', '../x'])


if __name__ == '__main__':
    unittest.main()
