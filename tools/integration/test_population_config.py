#!/usr/bin/env python3
"""Validate shipped Population data and NPC locations without a game database."""
from collections import deque
from pathlib import Path
import re
import struct
import unittest
import zlib

import yaml

ROOT = Path(__file__).resolve().parents[2]


def body(name):
    return yaml.safe_load((ROOT / 'db' / (name + '.yml')).read_text(encoding='utf-8-sig')).get('Body') or []


def maps(mode='re', include_imports=False):
    result = {}
    files = ['db/map_cache.dat', f'db/{mode}/map_cache.dat']
    if include_imports and (ROOT / 'db/import/map_cache.dat').is_file():
        files.append('db/import/map_cache.dat')
    for name in files:
        data = (ROOT / name).read_bytes()
        count = struct.unpack_from('<H', data, 4)[0]
        cursor = 8
        for _ in range(count):
            name, width, height, length = struct.unpack_from('<12shhi', data, cursor)
            cursor += 20
            cells = zlib.decompress(data[cursor:cursor + length])
            cursor += length
            result[name.split(b'\0')[0].decode()] = width, height, cells
    return result


def reachable(start, walkable, warps):
    visited = {start}
    pending = deque([start])
    while pending:
        x, y = pending.popleft()
        next_steps = [warps[x, y]] if (x, y) in warps else [(x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)]
        for point in next_steps:
            if point is not None and point not in visited and walkable(*point):
                visited.add(point)
                pending.append(point)
    return visited


def castle_portals(name, source, walkable, custom):
    portals = {}
    for x, y, rx, ry, target, tx, ty in re.findall(
        rf'(?m)^{name},(\d+),(\d+),\d+\s+warp\s+\S+\s+(\d+),(\d+),(\w+),(\d+),(\d+)', source
    ):
        x, y, rx, ry, tx, ty = map(int, (x, y, rx, ry, tx, ty))
        for sx in range(x - rx, x + rx + 1):
            for sy in range(y - ry, y + ry + 1):
                if walkable(sx, sy):
                    portals.setdefault((sx, sy), (tx, ty) if target == name else None)
    if custom:
        for x in range(custom['X'] - 1, custom['X'] + 2):
            for y in range(custom['Y'] - 1, custom['Y'] + 2):
                if walkable(x, y):
                    portals.setdefault((x, y), (custom['DestinationX'], custom['DestinationY']))
    return portals


class PopulationConfigTest(unittest.TestCase):
    def test_spawn_profiles_and_gear_references(self):
        gear = {row['GearSetName'] for row in body('population_gear_sets') if 'GearSetName' in row}
        profiles = {row['Profile'] for row in body('population_engine') if 'Profile' in row}
        for row in body('population_spawn'):
            self.assertIn(row['Profile'], profiles)
        renewal_profiles = profiles | {row['Profile'] for row in body('re/population_engine')}
        for row in body('re/population_spawn'):
            self.assertIn(row['Profile'], renewal_profiles)
        for source in ('population_engine', 'population_pvp', 'population_battleground',
                       'population_kvm', 'population_vendor_pop',
                       're/population_engine', 're/population_pvp'):
            local_gear = set(gear)
            for row in body(source):
                if 'GearSetName' in row:
                    local_gear.add(row['GearSetName'])
                for name in row.get('Jobs', {}).values():
                    if isinstance(name, str):
                        self.assertIn(name, local_gear)

    def test_vendor_shell_keys_and_placement_maps(self):
        vendors = {row['VendorKey']: row for row in body('population_vendors')}
        known_maps = maps()
        for row in body('population_vendor_pop'):
            self.assertIn(row['VendorKey'], vendors)
        for row in vendors.values():
            placements = row.get('VendorPlacement', [])
            if isinstance(placements, dict):
                placements = [placements]
            for placement in placements:
                self.assertIn(placement['Map'], known_maps)

    def test_third_job_catalog_has_all_thirteen_branches(self):
        jobs = set()
        for row in body('re/population_engine'):
            if row.get('Profile') == 'third_jobs':
                jobs.update(row['Jobs'])
        self.assertEqual(len(jobs), 26)
        self.assertTrue({'RuneKnight', 'ArchBishop', 'Warlock', 'ShadowChaserT'} <= jobs)
        self.assertNotIn('DragonKnight', jobs)

    def test_renewal_rows_are_mode_scoped_before_local_overrides(self):
        for name in ('population_engine', 'population_pvp', 'population_spawn'):
            data = yaml.safe_load((ROOT / 'db' / (name + '.yml')).read_text())
            self.assertFalse(any(row.get('Profile') == 'third_jobs' for row in data.get('Body', [])))
            self.assertEqual(data['Footer']['Imports'], [
                {'Path': 'db/re/' + name + '.yml', 'Mode': 'Renewal'},
                {'Path': 'db/import/' + name + '.yml'},
            ])
            self.assertEqual([row['Profile'] for row in body('re/' + name)], ['third_jobs'])
        self.assertEqual({job for row in body('re/population_engine') for job in row['Jobs']},
                         {job for row in body('re/population_pvp') for job in row['Jobs']})

    def test_engine_keeps_standalone_navigation_types(self):
        text = (ROOT / 'src/map/population_engine/population_shell.hpp').read_text()
        self.assertNotIn('#include "map/autocombat_core.hpp"', text)
        for name in ('MovementOwner', 'MovementOwnerReason', 'LocalNavState'):
            self.assertIn('enum class ' + name, text)

    def test_all_town_npcs_and_fixed_posts_are_walkable(self):
        known_maps = maps()
        text = (ROOT / 'npc/custom/population/arena.txt').read_text()
        locations = re.findall(r'^(\w+),(\d+),(\d+),4\tduplicate', text, re.M)
        self.assertEqual(len(locations), 42)
        recruiter = (ROOT / 'npc/custom/population/companions.txt').read_text()
        locations += re.findall(r'^(\w+),(\d+),(\d+),4\tscript', recruiter, re.M)
        self.assertEqual(len(locations), 43)
        event_mgr = (ROOT / 'npc/custom/population/event_manager.txt').read_text()
        locations += re.findall(r'^(morocc),(\d+),(\d+),\d+\tscript', event_mgr, re.M)
        for row in body('population_spawn'):
            locations += [(post['Map'], post['X'], post['Y']) for post in row.get('Posts', [])]
        for name, x, y in locations:
            self.assertIn(name, known_maps)
            width, height, cells = known_maps[name]
            x, y = int(x), int(y)
            self.assertTrue(0 <= x < width and 0 <= y < height, (name, x, y))
            self.assertIn(cells[y * width + x], (0, 3, 6), (name, x, y))

    def test_companion_npc_commands_are_registered_in_the_script_engine(self):
        commands = set()
        for script_name in ('companions.txt', 'arena.txt', 'event_manager.txt', 'horn_woe.txt'):
            npc = (ROOT / 'npc/custom/population' / script_name).read_text()
            npc = re.sub(r'//[^\n]*|"(?:\\.|[^"\\])*"', ' ', npc)
            commands.update(re.findall(r'(?<![.\w@$#])((?:population|worldevent|bg_population|woe)_\w+)\b', npc))
        definitions = (ROOT / 'src/custom/script_def.inc').read_text()
        implementations = (ROOT / 'src/custom/script.inc').read_text()
        commands.update(('population_companion_recruit', 'population_companion_dismiss',
                         'population_hangout_spawn', 'population_companion_count',
                         'population_arena_position', 'population_arena_result',
                         'bg_team_map'))
        for command in commands:
            self.assertRegex(definitions, r'BUILDIN_DEF\(\s*' + re.escape(command) + r'\s*,')
            self.assertRegex(implementations, r'BUILDIN_FUNC\(\s*' + re.escape(command) + r'\s*\)')

    def test_pc_setpos_completes_population_warps_without_a_client_ack(self):
        pc = (ROOT / 'src/map/pc.cpp').read_text(encoding='utf-8-sig')
        start = pc.index('enum e_setpos pc_setpos(')
        body_text = pc[start:pc.index('enum e_setpos pc_setpos_savepoint', start)]
        self.assertLess(body_text.index('m < 0 && transient'),
                        body_text.index('sd->state.changemap ='))
        complete = body_text.index('population_engine_complete_shell_warp(sd)')
        self.assertGreater(complete, body_text.index('sd->m = m;'))
        self.assertLess(complete, body_text.rindex('return SETPOS_OK;'))
        self.assertRegex(body_text, r'transient\s*&&\s*'
                         r'!population_engine_complete_shell_warp\(sd\)')

    def test_arena_menu_offers_exact_sizes_and_guards_array_indexes(self):
        text = (ROOT / 'npc/custom/population/arena.txt').read_text()
        choice = text.split('// BEGIN arena job choice', 1)[1].split('// END arena job choice', 1)[0]
        self.assertNotIn('?', choice)
        self.assertIn('if (.@pick == 1)', choice)
        self.assertIn('.@pick >= 2 && .@pick <= .@nj + 1', choice)
        self.assertIn(':'.join(f'{n}v{n}' for n in range(1, 11)) + ':Cancel', text)
        self.assertLess(text.index('population_arena_check(.@size)'),
                        text.index('population_arena_register(.@size, .@jobs[0])'))

    def test_arena_wander_and_combat_use_formation(self):
        runtime = (ROOT / 'src/map/population_engine/population_runtime.cpp').read_text(encoding='utf-8-sig')
        self.assertIn('sd->pop.arena_team || sd->pop.companion_owner', runtime)
        combat = (ROOT / 'src/map/population_engine/population_combat.cpp').read_text(encoding='utf-8-sig')
        self.assertIn('population_engine_arena_group_step(sd)', combat)
        self.assertIn('pe.target_id && !hold_formation', combat)
        arena = combat.split('if (sd->pop.arena_team > 0) {', 1)[1].split('// Do not drop a chase target', 1)[0]
        self.assertNotIn('population_shell_status_check_reset(sd, current_tick)', arena)

    def test_arena_elimination_disables_pvp_respawn_and_resurrection(self):
        pc = (ROOT / 'src/map/pc.cpp').read_text(encoding='utf-8-sig')
        death = pc.split('int32 pc_dead(', 1)[1].split('void pc_revive(', 1)[0]
        shell_death = re.search(r'\bpopulation_engine_on_shell_death\(\s*sd\s*\)', death)
        self.assertIsNotNone(shell_death)
        self.assertLess(shell_death.start(), death.index('// pvp'))
        self.assertIn('!population_arena && !battle_config.pk_mode', death)
        status = (ROOT / 'src/map/status.cpp').read_text(encoding='utf-8-sig')
        revive = status.split('int32 status_revive(', 1)[1].split('/**', 1)[0]
        self.assertIn('arena_sd->pop.arena_eliminated', revive)
        self.assertLess(revive.index('arena_sd->pop.arena_eliminated'), revive.index('status->hp += hp'))

    def test_population_woe_routes_match_native_portals(self):
        portals = (ROOT / 'npc/warps/guildcastles.txt').read_text()
        te_portals = (ROOT / 'npc/re/warps/guildcastles.txt').read_text()
        for mode in ('pre-re', 're'):
            known_maps = maps(mode)
            castles = {entry['Map']: entry for entry in body(f'{mode}/castle_db')}
            rows = body('population_woe_se') + body('population_woe_classic')
            if mode == 're':
                rows += body('re/population_woe_te')
            profiles = {entry['Map']: entry for entry in rows}
            self.assertEqual(len(profiles), len(rows))
            self.assertEqual(profiles.keys(), castles.keys())
            for name, profile in profiles.items():
                with self.subTest(mode=mode, castle=name):
                    castle = castles[name]
                    training = castle.get('Type') == 'Third_Edition'
                    entrance, defense, lane = (tuple(profile[key][axis] for axis in ('X', 'Y'))
                                               for key in ('Entrance', 'Defense', 'Lane'))
                    destination = f'{name},{entrance[0]},{entrance[1]}'
                    if training:
                        self.assertIn(f'S_Warp, "{name}",{entrance[0]},{entrance[1]}', te_portals)
                    else:
                        self.assertRegex(portals, rf'(?m)^(?:\w+_gld|gef_fild\d+|n_castle),[^\n]*\twarp\t[^\n]+,{destination}$')
                    width, height, cells = known_maps[name]

                    def walkable(x, y):
                        return 0 < x < width - 1 and 0 < y < height - 1 and cells[y * width + x] in (0, 3, 6)

                    self.assertTrue(all(walkable(*p) for p in (entrance, defense, lane)), (entrance, defense, lane))
                    self.assertGreater(max(abs(a - b) for a, b in zip(defense, lane)), 10)
                    internal = {} if castle.get('Type') == 'Second_Edition' else castle_portals(
                        name, te_portals if training else portals, walkable, profile.get('ScriptPortal'))
                    self.assertIn(defense, reachable(entrance, walkable, internal))
                    self.assertIn(defense, reachable(lane, walkable, internal))

    def test_population_woe_expansion_is_opt_in(self):
        profiles = body('population_woe_se') + body('population_woe_classic') + body('re/population_woe_te')
        self.assertTrue(all(profile.get('AttackerGuildId', 0) == 0 for profile in profiles))
        self.assertEqual(body('import-tmpl/population_woe_se'), [])
        guild_conf = (ROOT / 'npc/scripts_guild.conf').read_text()
        self.assertIn('import: npc/custom/population/woe_se.conf', guild_conf)


if __name__ == '__main__':
    unittest.main()
