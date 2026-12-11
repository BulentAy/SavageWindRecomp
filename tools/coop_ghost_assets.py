#!/usr/bin/env python3
"""Build the co-op ghost Link actor from YOUR game's own RomFS, into a RomFS overlay folder.

    python tools/coop_ghost_assets.py [--romfs extracted/romfs] [--out build/coop-overlay] [--name CoopPlayer]

then run the game with SAVAGEWIND_ROMFS_OVERLAY=<out> SAVAGEWIND_COOP_TEST=local SAVAGEWIND_COOP_ACTOR=<name>.

The actor is the Sheikah monk's actor pack (Npc_DungeonPriest001: an NPC that just stands and waits) whose ActorLink
takes the pause-menu Link's model and size (PauseMenuPlayer), an animation list of its own (the menu Link's, plus the
"Wait" sequence the monk's AI plays, as Link's own standing clip) plus locomotion clips and no physics, attention,
chemistry or effects (users set to Dummy): a Link that is drawn and nothing touches. Like the player's own hair and
clothes, the ghost's are separate actors built the same way from the worn pieces' packs (model only, the ghost's
sequences), which the game places and animates together with it. Files written:

    Actor/Pack/<name>.sbactorpack                      the new pack (the monk's and the menu Link's resources)
    Actor/Pack/<name><piece>.sbactorpack               one per worn piece (PIECES)
    Actor/Pack/CoopW_<kind>_<n>.sbactorpack             one per Weapon_<kind>_<n> pack with a model: what a
                                                       remote player's ghost carries (sword, sheath, shield, bow...)
    Actor/ActorInfo.product.sbyml                      the game's actor table plus an entry for <name>
    System/Resource/ResourceSizeTable.product.srsizetable  the size table plus entries for the new files

Nothing from the game is embedded in this script: it only reads the given RomFS and writes into --out, never into the
RomFS. The output is the player's own game data: keep it out of git (build/ is ignored) and never share it.
"""
import argparse
import bisect
import os
import struct
import sys
import zlib

from botw_save_convert import Byml, yaz0_decompress

DONOR = 'Npc_DungeonPriest001'  # behaviour: the monk's idle AI
LOOK = 'PauseMenuPlayer'        # model and animations: the menu's Link
# ActorLink users taken from LOOK (the animation list is LOOK's plus IDLE), and the ones that would give the ghost
# a body or reactions
FROM_LOOK = ('ModelUser', 'ASUser', 'ActorScale')  # (the monk is drawn 1.5x bigger)
IDLE_AS = 'Player_PauseMenuWait'  # the menu Link's idle: its size entry sizes the generated clips
# sequence: Link's clip. 'Wait' is what the monk's AI plays (the menu's idle stoops: Link's standing clip instead).
LOCOMOTION = {
    'Wait': 'Nml_Wait', 'CoopWalk': 'Nml_Move_Walk', 'CoopRun': 'Nml_Move_Run', 'CoopSprint': 'Nml_Move_Dash',
    'CoopJump': 'Nml_Move_Run_Jump_FootL', 'CoopFall': 'Fall', 'CoopClimb': 'Climb_Wall_Move_U',
    'CoopClimbWait': 'Climb_Wall_Wait_FootL', 'CoopSwim': 'Swim_Move_Slow_F',
    'CoopSwimWait': 'Swim_Wait', 'CoopGlide': 'Float_Float_F',
}
DUMMY = ('PhysicsUser', 'AttentionUser', 'ChemicalUser', 'ElinkUser', 'SlinkUser', 'XlinkUser')
# ActorInfo keys describing the model (the rest stays the monk's)
MODEL_KEYS = ('bfres', 'mainModel', 'boundingForTraverse', 'aabbMin', 'aabbMax', 'actorScale')
# worn pieces, actor <name><key>: a bare head's hair (Link's own), Champion's Tunic, Hylian Trousers
PIECES = {'Hair': 'Armor_Default_Head', 'Upper': 'Armor_148_Upper', 'Lower': 'Armor_001_Lower'}
# Weapon_Sword_001 -> CoopW_Sword_001 (runtime/hle/coop.c gear_actor): the weapon's model, the ghost's sequences
# (a rigid model ignores Link's clips), or for a weapon with a skeleton of its own (a Bokoblin arm) its own list
# with the monk AI's "Wait" playing its held pose, "Equiped". (Bows with a skeleton share the bows' animation.)
GEAR_PREFIX = 'CoopW'
HELD_POSE = 'Equiped'
INST_SIZE = 700000      # actor heap; the monk's is sized for its own model, Link's needs more
TRAVERSE_DIST = 99999   # never unloaded for distance while it stands next to the player


def crc(name):
    return zlib.crc32(name.encode())


# ---------------------------------------------------------------------------------------------------------
# Yaz0
# ---------------------------------------------------------------------------------------------------------

def yaz0_literal(d, align=0):
    """Yaz0 with literal bytes only (a 0xFF flag before every 8), what the game's decoder reads.
    shortcut: ~12% bigger than the game's own packing, write a matcher if a loader turns out to size by it."""
    out = bytearray(b'Yaz0' + struct.pack('>II', len(d), align) + bytes(4))
    for i in range(0, len(d), 8):
        out.append(0xFF)
        out += d[i:i + 8]
    return bytes(out)


def yaz0_align(d):
    return struct.unpack_from('>I', d, 8)[0] if d[:4] == b'Yaz0' else 0


# ---------------------------------------------------------------------------------------------------------
# SARC (little endian): [(name, data, alignment)]
# ---------------------------------------------------------------------------------------------------------

def sarc_name_hash(name, key=0x65):
    h = 0
    for b in name.encode():
        h = (h * key + b) & 0xFFFFFFFF
    return h


def sarc_read(d):
    if d[:4] != b'SARC' or d[6:8] != b'\xff\xfe':
        raise ValueError('not a little-endian SARC archive')
    data_off, = struct.unpack_from('<I', d, 0x0C)
    if d[0x14:0x18] != b'SFAT':
        raise ValueError('SARC: SFAT missing')
    nodes, = struct.unpack_from('<H', d, 0x1A)
    names = 0x20 + nodes * 16 + 8
    out = []
    for i in range(nodes):
        _, attr, start, end = struct.unpack_from('<IIII', d, 0x20 + i * 16)
        if not attr >> 24:
            raise ValueError('SARC: nameless file')
        o = names + (attr & 0xFFFFFF) * 4
        a = data_off + start
        # the archive keeps each file at the alignment its loader needs; the lowest set bit of where it is covers it
        out.append((d[o:d.index(b'\0', o)].decode(), d[a:data_off + end], min(a & -a, 0x2000)))
    return out


def sarc_write(files):
    files = sorted(files, key=lambda f: sarc_name_hash(f[0]))
    hashes = [sarc_name_hash(f[0]) for f in files]
    if len(set(hashes)) != len(hashes):
        raise ValueError('SARC: two names with the same hash')
    sfnt = bytearray()
    name_offs = []
    for name, _, _ in files:
        name_offs.append(len(sfnt) // 4)
        sfnt += name.encode() + b'\0'
        sfnt += bytes(-len(sfnt) % 4)
    head = 0x14 + 0x0C + 16 * len(files) + 8 + len(sfnt)
    data_off = head + (-head % max([f[2] for f in files] + [4]))
    data = bytearray()
    nodes = bytearray()
    for (name, blob, align), h, no in zip(files, hashes, name_offs):
        data += bytes(-(data_off + len(data)) % align)
        nodes += struct.pack('<IIII', h, 0x01000000 | no, len(data), len(data) + len(blob))
        data += blob
    total = data_off + len(data)
    out = bytearray(b'SARC' + struct.pack('<HHIIHH', 0x14, 0xFEFF, total, data_off, 0x100, 0))
    out += b'SFAT' + struct.pack('<HHI', 0x0C, len(files), 0x65) + nodes
    out += b'SFNT' + struct.pack('<HH', 8, 0) + sfnt
    out += bytes(data_off - len(out)) + data
    return bytes(out)


# ---------------------------------------------------------------------------------------------------------
# AAMP v2 (parameter archives: ActorLink and the other resource lists of an actor)
#   list:  [crc, [child lists], [objects]]     object: [crc, [params]]     param: [crc, type, value]
# String params' values are str; every other value stays its raw bytes.
# ---------------------------------------------------------------------------------------------------------

AAMP_STRINGS = {7, 8, 15, 20}           # string32, string64, string256, stringRef
AAMP_BUFFERS = {13: 4, 14: 4, 18: 4, 19: 1}  # buffer int, f32, u32, binary: element size
AAMP_SIZES = {0: 4, 1: 4, 2: 4, 3: 8, 4: 12, 5: 16, 6: 16, 9: 0x80, 10: 0x100, 11: 0x180, 12: 0x200, 16: 16, 17: 4}


class Aamp:
    def __init__(self, d):
        if d[:4] != b'AAMP' or struct.unpack_from('<I', d, 4)[0] != 2:
            raise ValueError('not an AAMP v2 file')
        self.flags, = struct.unpack_from('<I', d, 8)
        if self.flags & 1 == 0:
            raise ValueError('AAMP: big endian')
        self.pio_version, pio_off = struct.unpack_from('<II', d, 0x10)
        self.doc_type = d[0x30:d.index(b'\0', 0x30)]
        self.root = self._list(d, 0x30 + pio_off)

    @staticmethod
    def _list(d, o):
        h, lo, nl, oo, no = struct.unpack_from('<IHHHH', d, o)
        return [h, [Aamp._list(d, o + lo * 4 + i * 12) for i in range(nl)],
                [Aamp._obj(d, o + oo * 4 + i * 8) for i in range(no)]]

    @staticmethod
    def _obj(d, o):
        h, po, n = struct.unpack_from('<IHH', d, o)
        return [h, [Aamp._param(d, o + po * 4 + i * 8) for i in range(n)]]

    @staticmethod
    def _param(d, o):
        h, w = struct.unpack_from('<II', d, o)
        t, a = w >> 24, o + (w & 0xFFFFFF) * 4
        if t in AAMP_STRINGS:
            return [h, t, d[a:d.index(b'\0', a)].decode()]
        if t in AAMP_BUFFERS:
            n, = struct.unpack_from('<I', d, a - 4)
            return [h, t, d[a:a + n * AAMP_BUFFERS[t]]]
        if t not in AAMP_SIZES:
            raise ValueError('AAMP: unknown parameter type %d' % t)
        return [h, t, d[a:a + AAMP_SIZES[t]]]

    def objects(self, lst=None):
        """Every object, depth first."""
        lst = lst or self.root
        yield from lst[2]
        for child in lst[1]:
            yield from self.objects(child)

    def write(self):
        lists, objs, params = [], [], []
        queue = [self.root]  # breadth first: each list's children end up next to each other
        while queue:
            lst = queue.pop(0)
            lists.append(lst)
            queue += lst[1]
        for lst in lists:
            objs += lst[2]
        for obj in objs:
            params += obj[1]
        doc = self.doc_type + b'\0'
        doc += bytes(-len(doc) % 4)
        lists_at = 0x30 + len(doc)
        objs_at = lists_at + 12 * len(lists)
        params_at = objs_at + 8 * len(objs)
        data_at = params_at + 8 * len(params)
        data, strings, seen = bytearray(), bytearray(), {}
        where = []
        for _, t, v in params:  # data section first: the string section's start depends on its size
            if t in AAMP_STRINGS:
                where.append(None)
                continue
            if t in AAMP_BUFFERS:
                data += struct.pack('<I', len(v) // AAMP_BUFFERS[t])
            where.append(data_at + len(data))
            data += v + bytes(-len(v) % 4)
        strings_at = data_at + len(data)
        for i, (_, t, v) in enumerate(params):
            if t in AAMP_STRINGS:
                if v not in seen:
                    seen[v] = strings_at + len(strings)
                    strings += v.encode() + b'\0'
                    strings += bytes(-len(strings) % 4)
                where[i] = seen[v]
        out = bytearray()
        child = {id(lst): i for i, lst in enumerate(lists)}
        first_obj, n = {}, 0
        for lst in lists:
            first_obj[id(lst)] = n
            n += len(lst[2])
        for i, lst in enumerate(lists):
            at = lists_at + 12 * i
            lo = lists_at + 12 * child[id(lst[1][0])] if lst[1] else at
            oo = objs_at + 8 * first_obj[id(lst)] if lst[2] else at
            out += struct.pack('<IHHHH', lst[0], (lo - at) // 4, len(lst[1]), (oo - at) // 4, len(lst[2]))
        n = 0
        for i, obj in enumerate(objs):
            at = objs_at + 8 * i
            po = params_at + 8 * n if obj[1] else at
            out += struct.pack('<IHH', obj[0], (po - at) // 4, len(obj[1]))
            n += len(obj[1])
        for i, (h, t, _) in enumerate(params):
            at = params_at + 8 * i
            rel = (where[i] - at) // 4
            if rel >= 1 << 24:
                raise ValueError('AAMP: file too big')
            out += struct.pack('<II', h, rel | t << 24)
        size = strings_at + len(strings)
        head = b'AAMP' + struct.pack('<IIIIIIIIIII', 2, self.flags, size, self.pio_version, len(doc), len(lists),
                                     len(objs), len(params), len(data), len(strings), 0)
        return head + doc + bytes(out) + bytes(data) + bytes(strings)


# ---------------------------------------------------------------------------------------------------------
# BYML v2/v3, little endian, with its integer types kept so that the table writes back as it was
# ---------------------------------------------------------------------------------------------------------

class U32(int): pass
class I64(int): pass
class U64(int): pass
class F64(float): pass


class TypedByml(Byml):
    def _value(self, t, v):
        if t == 0xD3:
            return U32(v)
        if t in (0xD4, 0xD5, 0xD6):
            return {0xD4: I64, 0xD5: U64, 0xD6: F64}[t](super()._value(t, v))
        return super()._value(t, v)


def byml_write(root, version):
    key_set, str_set = set(), set()

    def collect(n):
        """n's identity for sharing equal containers, as the game's own tables do"""
        if isinstance(n, dict):
            key_set.update(n)
            ident[id(n)] = k = ('d',) + tuple((k, collect(v)) for k, v in sorted(n.items()))
            return k
        if isinstance(n, list):
            ident[id(n)] = k = ('l',) + tuple(collect(v) for v in n)
            return k
        if isinstance(n, str):
            str_set.add(n)
        return type(n).__name__, n
    ident = {}
    collect(root)
    keys = sorted(key_set, key=str.encode)
    strs = sorted(str_set, key=str.encode)
    key_ix = {k: i for i, k in enumerate(keys)}
    str_ix = {s: i for i, s in enumerate(strs)}
    out = bytearray(16)

    def align():
        out.extend(bytes(-len(out) % 4))

    def table(items):
        if not items:
            return 0
        align()
        at = len(out)
        blobs = [s.encode() + b'\0' for s in items]
        offs, o = [], 4 + 4 * (len(items) + 1)
        for b in blobs:
            offs.append(o)
            o += len(b)
        out.extend(struct.pack('<I', 0xC2 | len(items) << 8) + struct.pack('<%dI' % (len(offs) + 1), *offs, o))
        for b in blobs:
            out.extend(b)
        return at

    def scalar(v):
        """(type, u32 value or None for containers)"""
        if isinstance(v, dict):
            return 0xC1, None
        if isinstance(v, list):
            return 0xC0, None
        if isinstance(v, str):
            return 0xA0, str_ix[v]
        if isinstance(v, bool):
            return 0xD0, int(v)
        if v is None:
            return 0xFF, 0
        for cls, t, fmt in ((I64, 0xD4, '<q'), (U64, 0xD5, '<Q'), (F64, 0xD6, '<d')):
            if isinstance(v, cls):  # 8-byte values live outside the node
                align()
                out.extend(b'\0\0\0\0')  # (v3 keeps them 8-aligned after the node data; any aligned place reads)
                at = len(out)
                out.extend(struct.pack(fmt, v))
                return t, at
        if isinstance(v, U32):
            return 0xD3, v
        if isinstance(v, int):
            return 0xD1, v & 0xFFFFFFFF
        if isinstance(v, float):
            return 0xD2, struct.unpack('<I', struct.pack('<f', v))[0]
        raise ValueError('BYML: cannot write %r' % type(v))

    shared = {}

    def node(n):
        if ident[id(n)] in shared:
            return shared[ident[id(n)]]
        align()
        at = shared[ident[id(n)]] = len(out)
        if isinstance(n, dict):
            items = sorted(n.items(), key=lambda kv: key_ix[kv[0]])
            out.extend(struct.pack('<I', 0xC1 | len(items) << 8) + bytes(8 * len(items)))
            for i, (k, v) in enumerate(items):
                t, val = scalar(v)
                if val is None:
                    val = node(v)
                struct.pack_into('<II', out, at + 4 + 8 * i, key_ix[k] | t << 24, val)
        else:
            types = [scalar(v) if not isinstance(v, (dict, list)) else (0xC1 if isinstance(v, dict) else 0xC0, None)
                     for v in n]
            base = at + 4 + ((len(n) + 3) & ~3)
            out.extend(struct.pack('<I', 0xC0 | len(n) << 8) + bytes(t for t, _ in types))
            out.extend(bytes(base - len(out)) + bytes(4 * len(n)))
            for i, (v, (t, val)) in enumerate(zip(n, types)):
                if val is None:
                    val = node(v)
                struct.pack_into('<I', out, base + 4 * i, val)
        return at

    key_at, str_at = table(keys), table(strs)
    root_at = node(root)
    struct.pack_into('<2sHIII', out, 0, b'YB', version, key_at, str_at, root_at)
    return bytes(out)


# ---------------------------------------------------------------------------------------------------------
# ResourceSizeTable: "RSTB", u32 crc count, u32 name count, {crc32(path), size} sorted, {char[128], size}
# ---------------------------------------------------------------------------------------------------------

class Rstb:
    def __init__(self, d):
        if d[:4] != b'RSTB':
            raise ValueError('not a ResourceSizeTable')
        nc, nn = struct.unpack_from('<II', d, 4)
        self.crcs = dict(struct.iter_unpack('<II', d[12:12 + 8 * nc]))
        self.names = {}
        for i in range(nn):
            o = 12 + 8 * nc + 132 * i
            self.names[d[o:o + 128].split(b'\0')[0].decode()] = struct.unpack_from('<I', d, o + 128)[0]

    def get(self, path):
        return self.names.get(path, self.crcs.get(crc(path)))

    def set(self, path, size):
        if path in self.names:
            self.names[path] = size
        else:
            self.crcs[crc(path)] = size

    def write(self):
        out = bytearray(b'RSTB' + struct.pack('<II', len(self.crcs), len(self.names)))
        for c in sorted(self.crcs):
            out += struct.pack('<II', c, self.crcs[c])
        for n, s in self.names.items():
            out += n.encode().ljust(128, b'\0') + struct.pack('<I', s)
        return bytes(out)


# ---------------------------------------------------------------------------------------------------------
# The ghost actor
# ---------------------------------------------------------------------------------------------------------

def link_target(link):
    """The ActorLink's user parameters: {name: param}"""
    names = {crc(n): n for n in ('ActorNameJpn', 'Priority', 'AIProgramUser', 'GParamUser') + FROM_LOOK + DUMMY}
    for obj in link.objects():
        if obj[0] == crc('LinkTarget'):
            return {names.get(p[0], p[0]): p for p in obj[1]}
    raise ValueError('ActorLink: no LinkTarget')


def add_sequence(aslist, seq, filename):
    """aslist (an ASList) with one more sequence, kept sorted by name like the game's own lists"""
    defines = next((l for l in aslist.root[1] if l[0] == crc('ASDefines')), None)
    if defines is None:
        raise ValueError('ASList: no ASDefines')
    entries = [{p[0]: p for p in o[1]} for o in defines[2]]
    if any(crc('Name') not in e or crc('Filename') not in e for e in entries):
        raise ValueError('ASList: a sequence without Name/Filename')
    if any(e[crc('Name')][2] == seq for e in entries):
        return
    entries.append({crc('Name'): [crc('Name'), 8, seq], crc('Filename'): [crc('Filename'), 8, filename]})
    entries.sort(key=lambda e: e[crc('Name')][2].encode())
    defines[2] = [[crc('ASDefine_%d' % i), [e[crc('Name')], e[crc('Filename')]]] for i, e in enumerate(entries)]


def single_clip(aslist, clip):
    # A skeletal animation element searches the ASList's existing Player_Animation resource.
    node = [crc('Parameters'), [[crc('TypeIndex'), 2, struct.pack('<i', 67)], [crc('FileName'), 8, clip]]]
    anim = Aamp.__new__(Aamp)
    anim.flags, anim.pio_version, anim.doc_type = aslist.flags, aslist.pio_version, aslist.doc_type
    anim.root = [aslist.root[0], [[crc('Elements'), [[crc('Element0'), [], [node]]], []]], []]
    return anim.write()


# The player sequences the ghost mirrors; runtime/hle/coop.c mirrored_sequence() keeps the same lists.
MIRRORED_PREFIXES = ('Cut', 'Guard', 'Bow', 'WeaponEquip', 'ItemEquip', 'WeaponThrow', 'Squat', 'Damage',
                     'LandDamage', 'Surfing', 'ParaEquip', 'ParashawlGlide', 'Climb', 'Swim', 'Slide', 'SlippingDown',
                     'Wall', 'Ladder', 'StaminaOut', 'Step', 'BackJump')
MIRRORED_NAMES = ('Wait', 'Move', 'Turn', 'Jump', 'Fall', 'Land', 'MoveAttention', 'WaitAttention', 'TurnAttention',
                  'MoveUpper', 'WaitUpper', 'MoveAttentionUpper', 'WaitAttentionUpper', 'MoveUnsteadyUpper',
                  'FrontRoll', 'Brake', 'WaitUnsteady', 'WaitDamage', 'JumpStagger')


def mirrored(seq):
    return seq in MIRRORED_NAMES or seq.startswith(MIRRORED_PREFIXES)


def player_clips(files):
    clips = {}
    player = Aamp(files['Actor/ASList/Player.baslist'])
    defines = next(l for l in player.root[1] if l[0] == crc('ASDefines'))
    for _, params in defines[2]:
        entry = {p[0]: p[2] for p in params}
        seq = entry[crc('Name')]
        if not mirrored(seq):
            continue
        resource = Aamp(files['Actor/AS/%s.bas' % entry[crc('Filename')]])
        elements = next(l for l in resource.root[1] if l[0] == crc('Elements'))
        for i, node in enumerate(elements[1]):
            p = {p[0]: p[2] for o in node[2] if o[0] == crc('Parameters') for p in o[1]}
            if p.get(crc('TypeIndex')) == struct.pack('<i', 67) and p.get(crc('FileName')):
                clips['CoopClip_%s_%d' % (seq, i)] = p[crc('FileName')]
    return clips


def apply_combat_targets(model, targets):
    # The pause actor's extra banks are face/color, not Link's upper/equip masks.
    model.root[1] = [l for l in model.root[1] if l[0] != crc('AnmTarget')]
    model.root[1].append([targets[0], targets[1][:3], targets[2]])


def build_pack(donor, look, name, look_name=LOOK, anim=None, clips=None, targets=None, keep=(), set_users=None):
    """The new pack's files and, for each file new to the game, (path, the game file whose size entry it starts
    from, that file's length, the new length). With anim = (ASList name, its files) the actor plays those
    sequences instead of a list derived from look's (a worn piece). keep: DUMMY users taken from look instead
    (a champion's spirit keeps its effects and sounds)."""
    files = {n: (n, d, a) for n, d, a in sarc_read(look)}
    files.update({n: (n, d, a) for n, d, a in sarc_read(donor)})  # the monk's resources win on a shared path
    links = [n for n in files if n.startswith('Actor/ActorLink/')]
    donor_link = 'Actor/ActorLink/%s.bxml' % DONOR
    look_link = 'Actor/ActorLink/%s.bxml' % look_name
    if donor_link not in links or look_link not in links:
        raise ValueError('expected %s and %s in the packs' % (donor_link, look_link))
    link = Aamp(files[donor_link][1])
    users, theirs = link_target(link), link_target(Aamp(files[look_link][1]))
    for key in FROM_LOOK + DUMMY:
        if key not in users or (users[key][1] in AAMP_STRINGS) == (key == 'ActorScale'):
            raise ValueError('ActorLink: %s missing' % key)
    for key in FROM_LOOK:
        if key not in theirs or theirs[key][1] != users[key][1]:
            raise ValueError('ActorLink: %s missing from %s' % (key, look_name))
        users[key][2] = theirs[key][2]
    for key in DUMMY:
        if key in keep and (key not in theirs or theirs[key][1] != users[key][1]):
            raise ValueError('ActorLink: %s missing from %s' % (key, look_name))
        users[key][2] = theirs[key][2] if key in keep else 'Dummy'
    for key, value in (set_users or {}).items():
        users[key][2] = value
    model_size = []
    if targets is not None:
        src = 'Actor/ModelList/%s.bmodellist' % users['ModelUser'][2]
        _, raw, align = files.pop(src)
        model = Aamp(raw)
        apply_combat_targets(model, targets)
        dst = 'Actor/ModelList/%s.bmodellist' % name
        modified = model.write()
        files[dst] = (dst, modified, align)
        users['ModelUser'][2] = name
        model_size.append((dst, src, len(raw), len(modified)))
    # Keep the monk's behaviour without making its NPC auto-label visible on the ghost.
    gp_path = 'Actor/GeneralParamList/%s.bgparamlist' % users['GParamUser'][2]
    gp = Aamp(files[gp_path][1])
    label = next((p for o in gp.objects() if o[0] == crc('Npc') for p in o[1] if p[0] == crc('UseAutoLabel')), None)
    if label is None or label[1] != 0:
        raise ValueError('donor GParamList has no NPC UseAutoLabel flag')
    label[2] = bytes(4)
    users['GParamUser'][2] = name
    gp_out = ('Actor/GeneralParamList/%s.bgparamlist' % name, gp.write(), files[gp_path][2])
    gp_size = (gp_out[0], gp_path, len(files[gp_path][1]), len(gp_out[1]))
    if anim:
        users['ASUser'][2] = anim[0]
        new = ('Actor/ActorLink/%s.bxml' % name, link.write(), files[donor_link][2])
        return [f for n, f in files.items() if n not in links] + anim[1] + [new, gp_out], \
            [(new[0], donor_link, len(files[donor_link][1]), len(new[1])), gp_size] + model_size
    # the menu Link has no sequence the monk's AI asks for: its own list under the ghost's name gets one
    look_as = 'Actor/ASList/%s.baslist' % theirs['ASUser'][2]
    idle_as = 'Actor/AS/%s.bas' % IDLE_AS
    if look_as not in files or idle_as not in files:
        raise ValueError('expected %s and %s in the %s pack' % (look_as, idle_as, LOOK))
    aslist = Aamp(files[look_as][1])
    users['ASUser'][2] = name
    out = [f for n, f in files.items() if n not in links]
    out.append(('Actor/ActorLink/%s.bxml' % name, link.write(), files[donor_link][2]))
    recordings = []
    for seq, clip in (LOCOMOTION | (clips or {})).items():
        filename = name + '_' + seq
        add_sequence(aslist, seq, filename)
        recordings.append(('Actor/AS/%s.bas' % filename, single_clip(aslist, clip), files[idle_as][2]))
    out.append(('Actor/ASList/%s.baslist' % name, aslist.write(), files[look_as][2]))
    derived = [(n, src, len(files[src][1]), len(d)) for (n, d, _), src in zip(out[-2:], (donor_link, look_as))]
    # The single-clip resource needs its own size entry; use the game's animation parser overhead.
    derived += [(n, idle_as, len(files[idle_as][1]), len(d)) for n, d, _ in recordings]
    return out + recordings + [gp_out], derived + [gp_size] + model_size


def build_actor_info(info, name, look_name=LOOK, links_from=None):
    actors, hashes = info['Actors'], info['Hashes']
    by_name = {a['name']: a for a in actors}
    if name in by_name:
        raise ValueError('ActorInfo already has %s' % name)
    entry = dict(by_name[DONOR])
    look = by_name[look_name]
    for k in MODEL_KEYS:
        entry.pop(k, None)
        if k in look:
            entry[k] = look[k]
    entry['name'] = name
    for k in ACTOR_LINKS:  # (the game takes an actor's effect/sound users from here, not from its ActorLink)
        if links_from and k in by_name.get(links_from, {}):
            entry[k] = by_name[links_from][k]
    # (an actor that keeps another's effect and sound users needs that actor's heap for them)
    entry['instSize'] = max(INST_SIZE, by_name.get(links_from, {}).get('instSize', 0) if links_from else 0)
    entry['traverseDist'] = TRAVERSE_DIST
    if [h & 0xFFFFFFFF for h in hashes] != sorted(h & 0xFFFFFFFF for h in hashes) or len(hashes) != len(actors):
        raise ValueError('ActorInfo: Hashes not sorted alongside Actors')
    h = crc(name)
    i = bisect.bisect_left([x & 0xFFFFFFFF for x in hashes], h)
    actors.insert(i, entry)
    hashes.insert(i, h if h < 1 << 31 else U32(h))  # the table's own convention: int when it fits, else uint
    return info


def weapon_anim(files, weapon, name, ghost_anim):
    """The sequences a weapon copy plays, and the size entries of a list made for it; None: no model to draw"""
    users = link_target(Aamp(files['Actor/ActorLink/%s.bxml' % weapon][1]))
    if 'ModelUser' not in users or users['ModelUser'][2] == 'Dummy':
        return None
    as_user = users['ASUser'][2] if 'ASUser' in users else 'Dummy'
    src = 'Actor/ASList/%s.baslist' % as_user
    if as_user == 'Dummy' or src not in files or weapon.startswith('Weapon_Bow_'):
        return ghost_anim, []
    aslist = Aamp(files[src][1])
    held = [q[crc('Filename')][2] for q in ({x[0]: x for x in p} for _, p in aslist.objects())
            if crc('Name') in q and crc('Filename') in q and q[crc('Name')][2] == HELD_POSE]
    if not held:
        return ghost_anim, []
    add_sequence(aslist, 'Wait', held[0])
    new = ('Actor/ASList/%s.baslist' % name, aslist.write(), files[src][2])
    return (name, [new]), [(new[0], src, len(files[src][1]), len(new[1]))]


STILL = GEAR_PREFIX + 'Still'  # the sequences of a weapon copy without a list of its own
STILL_CLIP = 'Face_Default'     # a clip of Link's face bones only


def still_list(anim, name, derived):
    """(STILL, its files) and their size entries: the ghost's list with one sequence, the monk AI's "Wait", playing a
    clip that moves no bone a weapon has. A weapon copy playing Link's body clips moves any bone named like Link's:
    the tree branch's Skl_Root took Link's root motion and stood in the ground beside the ghost."""
    src = next(f for f in anim[1] if f[0] == 'Actor/ASList/%s.baslist' % name)
    clip = next(f for f in anim[1] if f[0].startswith('Actor/AS/%s_' % name))
    aslist = Aamp(src[1])
    defines = next(l for l in aslist.root[1] if l[0] == crc('ASDefines'))
    defines[2] = []
    add_sequence(aslist, 'Wait', STILL + '_Wait')
    files = [('Actor/ASList/%s.baslist' % STILL, aslist.write(), src[2]),
             ('Actor/AS/%s_Wait.bas' % STILL, single_clip(aslist, STILL_CLIP), clip[2])]
    game = {rel: (game_src, was) for rel, game_src, was, _ in derived}  # (sized from the game file they came from)
    sizes = [(f[0], game[g[0]][0], game[g[0]][1], len(f[1])) for f, g in zip(files, (src, clip))]
    return (STILL, files), sizes


# Champions' abilities (Daruk's Protection, Urbosa's Fury...): each is a spirit actor that the game keeps parked
# far away and brings to Link while the ability shows; its effects (ELink) and sounds (SLink) are its own.
CHAMPIONS = ('Goron', 'Gerudo', 'Rito', 'Zora')
SPIRIT_KEEP = ('ElinkUser', 'SlinkUser')
# The ghost's own effects and sounds are Link's (runtime/hle/coop.c emits Daruk's barrier, "Kago_Shield", on it)
GHOST_XLINK = ('ElinkUser', 'SlinkUser', 'XlinkUser')
ACTOR_LINKS = ('elink', 'slink', 'xlink')  # their ActorInfo counterparts


def spirit_anim(files, spirit, name, play=None):
    """(name, [its list]) and the list's size entry: the spirit's own sequences plus the monk AI's "Wait" playing
    its first one (or the one named play)"""
    as_user = link_target(Aamp(files['Actor/ActorLink/%s.bxml' % spirit][1]))['ASUser'][2]
    src = 'Actor/ASList/%s.baslist' % as_user
    aslist = Aamp(files[src][1])
    defines = next(l for l in aslist.root[1] if l[0] == crc('ASDefines'))
    entries = [{p[0]: p[2] for p in params} for _, params in defines[2]]
    pick = [e for e in entries if e[crc('Name')] == play] if play else entries[:1]
    add_sequence(aslist, 'Wait', pick[0][crc('Filename')])
    new = ('Actor/ASList/%s.baslist' % name, aslist.write(), files[src][2])
    return (name, [new]), [(new[0], src, len(files[src][1]), len(new[1]))]


BLADE_PREFIX = 'CoopB'
BLADE_WEAPONS = ('Weapon_Sword_', 'Weapon_Lsword_', 'Weapon_Spear_')  # (runtime/hle/coop.c blade_name)
BLADE_OFF = ('PhysicsUser', 'AttentionUser', 'ChemicalUser')
LINK_FALLBACK = {}  # weapon link: (monk link, its size)


def blade_pack(donor, pack, weapon, name, special=False):
    """The weapon's own pack as the actor name: its class, AI, model and effects, but no physics and no attention
    (held by the ghost, it must not fall or be picked up). Its files and the ActorLink's size entry."""
    files = {n: (n, d, a) for n, d, a in sarc_read(pack)}
    src = 'Actor/ActorLink/%s.bxml' % weapon
    link_raw = files.pop(src)[1]
    link = Aamp(link_raw)
    users = link_target(link)
    for user in BLADE_OFF:  # (no physics: it does not fall; no attention: no "Take"; no chemistry: it does not burn)
        if user in users:
            users[user][2] = 'Dummy'
    # A special blade's trail callback (1.9.0 0x7001510a90) reads the AnimationInfo of the actor it plays on, which a
    # weapon lacks (its holder, the Player, has it): the copy takes the Player's (resident in TitleBG.pack).
    if special and crc('AnimationInfo') in users and users[crc('AnimationInfo')][2] == 'Dummy':
        users[crc('AnimationInfo')][2] = 'GameROMPlayer'
    elif special:  # (the runtime then plays no trail on it: coop.c trail_safe)
        print('coop_ghost_assets: %s has no AnimationInfo user; its trail stays off' % name, file=sys.stderr)
    new = ('Actor/ActorLink/%s.bxml' % name, link.write(), files_align(pack, src))
    out = list(files.values()) + [new]
    # (sized from the weapon's own link; LINK_FALLBACK: from the monk's, where the table lacks the weapon's)
    donor_link = 'Actor/ActorLink/%s.bxml' % DONOR
    LINK_FALLBACK[src] = (donor_link, len(next(d for n, d, _ in sarc_read(donor) if n == donor_link)))
    return out, [(new[0], src, len(link_raw), len(new[1]))]


def special_blade(romfs, weapon, pack):
    """A blade with an effect set of its own or of its effect user: one whose trail reads its actor's AnimationInfo"""
    users = link_target(Aamp(next(d for n, d, _ in sarc_read(pack) if n == 'Actor/ActorLink/%s.bxml' % weapon)))
    elink = users['ElinkUser'][2] if 'ElinkUser' in users else weapon
    return any(os.path.exists(os.path.join(romfs, 'Effect', '%s.sesetlist' % n)) for n in (weapon, elink))


def files_align(pack, rel):
    return next(a for n, _, a in sarc_read(pack) if n == rel)


def blade_actor_info(info, name, weapon):
    actors, hashes = info['Actors'], info['Hashes']
    by_name = {a['name']: a for a in actors}
    if name in by_name:
        raise ValueError('ActorInfo already has %s' % name)
    entry = dict(by_name[weapon])
    entry['name'] = name
    entry['traverseDist'] = TRAVERSE_DIST  # (kept as far away as the ghost)
    if [h & 0xFFFFFFFF for h in hashes] != sorted(h & 0xFFFFFFFF for h in hashes) or len(hashes) != len(actors):
        raise ValueError('ActorInfo: Hashes not sorted alongside Actors')
    h = crc(name)
    i = bisect.bisect_left([x & 0xFFFFFFFF for x in hashes], h)
    actors.insert(i, entry)
    hashes.insert(i, h if h < 1 << 31 else U32(h))


def rsize(n):
    return (n + 31) & ~31


def build(romfs, out_dir, name):
    def read(rel):
        with open(os.path.join(romfs, rel), 'rb') as f:
            return f.read()

    pack_rel = 'Actor/Pack/%s.sbactorpack'
    info_rel = 'Actor/ActorInfo.product.sbyml'
    rstb_rel = 'System/Resource/ResourceSizeTable.product.srsizetable'
    donor_z = read(pack_rel % DONOR)
    donor, look = yaz0_decompress(donor_z), yaz0_decompress(read(pack_rel % LOOK))
    title = dict((n, b) for n, b, _ in sarc_read(read('Pack/TitleBG.pack')))
    player = {n: b for n, b, _ in sarc_read(yaz0_decompress(title[pack_rel % 'GameROMPlayer']))}
    player_model = next((b for n, b in player.items() if n.startswith('Actor/ModelList/')), None)
    targets = next((l for l in Aamp(player_model).root[1] if l[0] == crc('AnmTarget')), None) if player_model else None
    link_raw = player.get('Actor/ActorLink/GameROMPlayer.bxml')  # (without it the ghost stays silent and plain)
    player_link = link_target(Aamp(link_raw)) if link_raw else {}
    files, derived = build_pack(donor, look, name, clips=player_clips(player), targets=targets,
                                set_users={k: player_link[k][2] for k in GHOST_XLINK if k in player_link})
    packs = {name: sarc_write(files)}
    anim = (name, [f for f in files if f[0].startswith(('Actor/ASList/%s.' % name, 'Actor/AS/%s_' % name))])
    for key, piece in PIECES.items():
        piece_files, piece_derived = build_pack(donor, yaz0_decompress(read(pack_rel % piece)), name + key,
                                               piece, anim, targets=targets)
        packs[name + key] = sarc_write(piece_files)
        derived += piece_derived
    still, still_derived = still_list(anim, name, derived)
    derived += still_derived
    weapons = {}  # copy name: weapon
    for f in sorted(os.listdir(os.path.join(romfs, 'Actor', 'Pack'))):
        weapon = f[:-len('.sbactorpack')]
        if not (f.startswith('Weapon_') and f.endswith('.sbactorpack')):
            continue
        copy = GEAR_PREFIX + weapon[len('Weapon'):]
        pack = yaz0_decompress(read(pack_rel % weapon))
        try:
            plays = weapon_anim({n: (n, d, a) for n, d, a in sarc_read(pack)}, weapon, copy, still)
            if plays is None:
                continue
            weapon_files, weapon_derived = build_pack(donor, pack, copy, weapon, plays[0])
        except (KeyError, ValueError) as e:  # (a pack unlike the others: no copy, the ghost just lacks it)
            print('coop_ghost_assets: skipped %s: %s' % (weapon, e), file=sys.stderr)
            continue
        packs[copy] = sarc_write(weapon_files)
        derived += weapon_derived + plays[1]
        weapons[copy] = weapon
    for champion in CHAMPIONS:  # a champion's ability: its spirit, without its AI, carried like a weapon
        spirit = 'Dm_Npc_%s_HeroSoul_Kago' % champion
        if pack_rel % spirit not in title:
            continue
        copy = '%s_Kago_%s' % (GEAR_PREFIX, champion)
        pack = yaz0_decompress(title[pack_rel % spirit])
        spirit_files = {n: (n, d, a) for n, d, a in sarc_read(pack)}
        try:
            plays = spirit_anim(spirit_files, spirit, copy)
            spirit_out, spirit_derived = build_pack(donor, pack, copy, spirit, plays[0], keep=SPIRIT_KEEP)
        except (KeyError, ValueError, StopIteration) as e:
            print('coop_ghost_assets: skipped %s: %s' % (spirit, e), file=sys.stderr)
            continue
        packs[copy] = sarc_write(spirit_out)
        derived += spirit_derived + plays[1]
        weapons[copy] = spirit
    blades = {}  # copy name: weapon (BLADE_PREFIX: the weapon's own actor without its physics, for its trail)
    for weapon in sorted(weapons.values()):
        if not weapon.startswith(BLADE_WEAPONS):
            continue
        copy = BLADE_PREFIX + weapon[len('Weapon'):]
        pack = yaz0_decompress(read(pack_rel % weapon))
        try:
            blade_files, blade_derived = blade_pack(donor, pack, weapon, copy, special=special_blade(romfs, weapon, pack))
        except (KeyError, ValueError, StopIteration) as e:
            print('coop_ghost_assets: skipped %s: %s' % (copy, e), file=sys.stderr)
            continue
        packs[copy] = sarc_write(blade_files)
        derived += blade_derived
        blades[copy] = weapon
    glider = 'PlayerStole2'  # the open paraglider, carried like a weapon (runtime/hle/coop.c: Weapon_PlayerStole2)
    if pack_rel % glider in title:
        copy = '%s_%s' % (GEAR_PREFIX, glider)
        pack = yaz0_decompress(title[pack_rel % glider])
        glider_files = {n: (n, d, a) for n, d, a in sarc_read(pack)}
        try:
            plays = spirit_anim(glider_files, glider, copy, play='Open')
            glider_out, glider_derived = build_pack(donor, pack, copy, glider, plays[0], keep=('ElinkUser',))
        except (KeyError, ValueError, StopIteration, IndexError) as e:
            print('coop_ghost_assets: skipped %s: %s' % (glider, e), file=sys.stderr)
        else:
            packs[copy] = sarc_write(glider_out)
            derived += glider_derived + plays[1]
            weapons[copy] = glider

    info_z = read(info_rel)
    info_raw = yaz0_decompress(info_z)
    info_doc = TypedByml(info_raw)
    version = info_doc._u(2, 2)
    info = build_actor_info(info_doc.parse(), name, links_from='GameROMPlayer')
    for key, piece in PIECES.items():
        build_actor_info(info, name + key, piece)
    for copy, weapon in weapons.items():
        # (a weapon copy keeps the monk's effect users: it is no weapon actor, and a weapon's effects may expect one)
        build_actor_info(info, copy, weapon, links_from=weapon if not copy.startswith(GEAR_PREFIX + '_Weapon') and
                         ('_Kago_' in copy or copy.endswith('_PlayerStole2')) else None)
    for copy, weapon in blades.items():
        blade_actor_info(info, copy, weapon)
    info_new = byml_write(info, version)

    table = Rstb(yaz0_decompress(read(rstb_rel)))
    sizes = {}
    pack_size = 'Actor/Pack/%s.bactorpack'  # (the table names a Yaz0 file without the 's')
    for rel, src, was, now in derived + [(pack_size % n, pack_size % DONOR, len(donor), len(p)) for n, p in packs.items()]:
        base = table.get(src)
        if base is None and src in LINK_FALLBACK:
            src, was = LINK_FALLBACK[src]
            base = table.get(src)
        if base is None:
            raise ValueError('RSTB: no entry for %s' % src)
        if table.get(rel) is not None:  # (a game path with the same crc32 would need the name table)
            raise ValueError('RSTB: %s already has an entry' % rel)
        # the game file's room in proportion plus 1 KB: a bigger list sized like the original failed to create
        # (the reference's finding); a pack also gets the reference's 2x / 64 KB floor
        size = base * rsize(now) // rsize(was) + 1024
        if rel.startswith('Actor/Pack/'):
            size = max(size, 2 * rsize(now), 64 << 10)
        elif rel.startswith('Actor/AS/'):
            size = max(size, 4096)  # Tiny BAS files still allocate an animation parser and nodes.
        table.set(rel, size)
        sizes[rel] = size
    info_path = 'Actor/ActorInfo.product.byml'
    old = table.get(info_path)
    if old is not None:
        table.set(info_path, old + max(0, rsize(len(info_new)) - rsize(len(info_raw))))

    written = {pack_rel % n: yaz0_literal(p, yaz0_align(donor_z)) for n, p in packs.items()}
    written.update({
        info_rel: yaz0_literal(info_new, yaz0_align(info_z)),
        rstb_rel: yaz0_literal(table.write()),
    })
    for rel, blob in written.items():
        path = os.path.join(out_dir, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(blob)
    return written, sizes, len(files), len(weapons)


def inside(path, parent):
    path, parent = os.path.realpath(path), os.path.realpath(parent)
    return os.path.normcase(os.path.commonpath([path, parent])) == os.path.normcase(parent)


def main(argv=None):
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--romfs', default=os.path.join(repo, 'extracted', 'romfs'), help='your game\'s RomFS (read only)')
    ap.add_argument('--out', default=os.path.join(repo, 'build', 'coop-overlay'), help='overlay folder to write')
    longest = 31 - max(map(len, PIECES))  # (actor names have 31 characters, the pieces' included)
    ap.add_argument('--name', default='CoopPlayer', help='actor name (ASCII, up to %d characters)' % longest)
    a = ap.parse_args(argv)
    if not a.name.isascii() or not a.name.isidentifier() or len(a.name) > longest:
        ap.error('--name: ASCII letters, digits and _ only, up to %d characters' % longest)
    if not os.path.isdir(os.path.join(a.romfs, 'Actor', 'Pack')):
        ap.error('--romfs: %s has no Actor/Pack folder' % a.romfs)
    if inside(a.out, a.romfs) or inside(a.romfs, a.out):
        ap.error('--out must be outside the RomFS')
    try:
        written, sizes, n, weapons = build(a.romfs, a.out, a.name)
    except (OSError, ValueError, KeyError) as e:
        print('coop_ghost_assets: %s' % e, file=sys.stderr)
        return 1
    print('%s: %d files in the pack, %d weapon copies (%s*)' % (a.name, n, weapons, GEAR_PREFIX))
    for rel, blob in written.items():
        if not rel.startswith('Actor/Pack/' + GEAR_PREFIX + '_'):
            print('  %-56s %9d bytes' % (rel, len(blob)))
    for rel, size in sizes.items():
        if GEAR_PREFIX + '_' not in rel:
            print('  RSTB %-51s %9d' % (rel, size))
    print('overlay: %s' % os.path.abspath(a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
