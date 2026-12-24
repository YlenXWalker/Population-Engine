// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder
//
// Included by population_engine.cpp. Implements 5v5 Population GvG and
// War of Emperium siege squads, local guilds/parties, and siege AI.

namespace {

enum class SiegeRole : uint8 { assault, guard, precast, protector, trapper, support };
enum class SiegeAdvance : uint8 { march, rally, retreat };

struct SiegeCell {
	int16 x;
	int16 y;
};

struct SiegeSlot {
	uint16 job;
	SiegeRole role;
};

constexpr std::array<SiegeSlot, 5> siege_assault{{
	{ JOB_LORD_KNIGHT, SiegeRole::assault },
	{ JOB_ASSASSIN_CROSS, SiegeRole::assault },
	{ JOB_SNIPER, SiegeRole::assault },
	{ JOB_PROFESSOR, SiegeRole::protector },
	{ JOB_HIGH_PRIEST, SiegeRole::support },
}};
constexpr std::array<SiegeSlot, 5> siege_defense{{
	{ JOB_PALADIN, SiegeRole::guard },
	{ JOB_HIGH_WIZARD, SiegeRole::precast },
	{ JOB_PROFESSOR, SiegeRole::protector },
	{ JOB_SNIPER, SiegeRole::trapper },
	{ JOB_HIGH_PRIEST, SiegeRole::support },
}};
constexpr std::array<SiegeSlot, 5> siege_novice_assault{{
	{ JOB_SWORDMAN, SiegeRole::assault }, { JOB_THIEF, SiegeRole::assault },
	{ JOB_ARCHER, SiegeRole::assault }, { JOB_MAGE, SiegeRole::assault }, { JOB_ACOLYTE, SiegeRole::support },
}};
constexpr std::array<SiegeSlot, 5> siege_novice_defense{{
	{ JOB_SWORDMAN, SiegeRole::guard }, { JOB_MAGE, SiegeRole::guard },
	{ JOB_THIEF, SiegeRole::guard }, { JOB_ARCHER, SiegeRole::guard }, { JOB_ACOLYTE, SiegeRole::support },
}};
constexpr std::array<SiegeCell, 4> siege_neighbors{{ { 0, 1 }, { 1, 0 }, { 0, -1 }, { -1, 0 } }};
constexpr int32 siege_barricade = 1905;
constexpr t_tick siege_wave_delay = 20000;
constexpr int32 siege_recall_radius = 12;
constexpr t_tick siege_recall_retry = 1000;
// These map-local IDs do not enter the char-server guild or party database.
constexpr int32 siege_guild_id_base = 0x75000001;
constexpr int32 siege_party_id_base = 0x76000001;

struct SiegeGroup {
	std::shared_ptr<MapGuild> guild;
	party_data* party = nullptr;
};

struct SiegeFighter {
	int32 id;
	SiegeSlot slot;
	bool defender;
	SiegeCell post;
	int32 group_slot;
	t_tick utility_at = 0;
	bool storm_gust = true;
};

struct PopulationSiege {
	int16 map;
	int32 attacker;
	int32 defender;
	SiegeCell entrance;
	SiegeCell room;
	SiegeCell lane;
	SiegeCell trap_line;
	SiegeCell rally;
	std::shared_ptr<guild_castle> castle;
	bool novice = false;
	PopulationSiegePortal script_portal;
	std::unordered_map<int32, int32> portal_exits;
	std::unordered_multimap<int32, int32> portal_entries;
	t_tick expires = 0;
	t_tick route_at = 0;
	t_tick wave_at = 0;
	t_tick recall_at = 0;
	t_tick recall_attempt_at = 0;
	int32 timer = INVALID_TIMER;
	int32 objective = 0;
	SiegeAdvance advance = SiegeAdvance::march;
	bool rallied = false;
	bool ticking = false;
	bool stopping = false;
	std::vector<int32> route;
	std::vector<int32> entrance_route;
	std::vector<int32> rally_route;
	std::vector<int32> objective_route;
	std::vector<SiegeFighter> fighters;
	std::array<SiegeGroup, 2> groups;
};

std::unordered_map<int16, std::unique_ptr<PopulationSiege>> population_sieges;

PopulationSiege* siege_find(int16 map) {
	const auto it = population_sieges.find(map);
	return it != population_sieges.end() ? it->second.get() : nullptr;
}

bool siege_cell_valid(const map_data& mapdata, SiegeCell cell) {
	return cell.x > 0 && cell.y > 0 && cell.x < mapdata.xs - 1 && cell.y < mapdata.ys - 1;
}

SiegeCell siege_neighbor(SiegeCell cell, SiegeCell offset) {
	return { static_cast<int16>(cell.x + offset.x), static_cast<int16>(cell.y + offset.y) };
}

void siege_collect_portals(PopulationSiege& siege, const map_data& mapdata) {
	siege.portal_exits.clear();
	siege.portal_entries.clear();
	const auto add = [&](SiegeCell center, int16 radius_x, int16 radius_y, SiegeCell exit, bool local) {
		const int32 destination = local && siege_cell_valid(mapdata, exit) &&
			!map_getcell(siege.map, exit.x, exit.y, CELL_CHKNOREACH) ? exit.y * mapdata.xs + exit.x : -1;
		for (int16 y = std::max<int16>(1, center.y - radius_y); y <= std::min<int16>(mapdata.ys - 2, center.y + radius_y); ++y) {
			for (int16 x = std::max<int16>(1, center.x - radius_x); x <= std::min<int16>(mapdata.xs - 2, center.x + radius_x); ++x) {
				const int32 source = y * mapdata.xs + x;
				if (!map_getcell(siege.map, x, y, CELL_CHKNOREACH) &&
					siege.portal_exits.emplace(source, destination).second && destination >= 0)
					siege.portal_entries.emplace(destination, source);
			}
		}
	};
	for (int32 i = 0; i < mapdata.npc_num_warp; ++i) {
		const auto* npc = mapdata.npc[i];
		if (!npc || npc->subtype != NPCTYPE_WARP || npc->is_invisible)
			continue;
		const auto& warp = npc->u.warp;
		add({ npc->x, npc->y }, warp.xs, warp.ys, { warp.x, warp.y }, warp.mapindex == mapdata.index);
	}
	const auto& portal = siege.script_portal;
	if (portal.x) {
		for (int32 i = mapdata.npc_num_warp; i < mapdata.npc_num_area; ++i) {
			const auto* npc = mapdata.npc[i];
			if (!npc || npc->subtype != NPCTYPE_SCRIPT || npc->is_invisible || npc->x != portal.x || npc->y != portal.y)
				continue;
			add({ portal.x, portal.y }, npc->u.scr.xs, npc->u.scr.ys, { portal.destination_x, portal.destination_y }, true);
			break;
		}
	}
}

// Reverse routes are shared by the squad. The forward search selects reachable objectives.
void siege_build_route(const PopulationSiege& siege, const map_data& mapdata, SiegeCell target,
	std::vector<int32>& route, bool forward = false) {
	const int32 width = mapdata.xs;
	const int32 goal = target.y * width + target.x;
	route.assign(width * mapdata.ys, -1);
	if (!siege_cell_valid(mapdata, target) || map_getcell(siege.map, target.x, target.y, CELL_CHKNOREACH))
		return;
	route[goal] = 0;
	std::vector<int32> pending{ goal };
	for (std::size_t i = 0; i < pending.size(); ++i) {
		const int32 cell = pending[i];
		const auto enqueue = [&](int32 next) {
			if (next >= 0 && route[next] < 0) {
				route[next] = route[cell] + 1;
				pending.push_back(next);
			}
		};
		if (forward) {
			const auto portal = siege.portal_exits.find(cell);
			if (portal != siege.portal_exits.end()) {
				enqueue(portal->second);
				continue;
			}
		} else {
			const auto entries = siege.portal_entries.equal_range(cell);
			for (auto it = entries.first; it != entries.second; ++it)
				enqueue(it->second);
		}
		const SiegeCell from{ static_cast<int16>(cell % width), static_cast<int16>(cell / width) };
		for (const auto offset : siege_neighbors) {
			const SiegeCell next = siege_neighbor(from, offset);
			if (!siege_cell_valid(mapdata, next))
				continue;
			const int32 index = next.y * width + next.x;
			if (route[index] >= 0 || (!forward && siege.portal_exits.count(index)) ||
				map_getcell(siege.map, next.x, next.y, CELL_CHKNOREACH))
				continue;
			enqueue(index);
		}
	}
}

int32 siege_route_distance(const std::vector<int32>& route, const map_data& mapdata, SiegeCell cell) {
	return !route.empty() && siege_cell_valid(mapdata, cell) ? route[cell.y * mapdata.xs + cell.x] : -1;
}

SiegeCell siege_next_cell(const std::vector<int32>& route, const map_data& mapdata, SiegeCell from,
	int32 direction = -1, const std::vector<int32>* prefer = nullptr) {
	const int32 current = siege_route_distance(route, mapdata, from);
	if (current <= 0)
		return from;
	SiegeCell best = from;
	int32 best_gap = mapdata.xs * mapdata.ys;
	for (const auto offset : siege_neighbors) {
		const SiegeCell next = siege_neighbor(from, offset);
		if (siege_route_distance(route, mapdata, next) != current + direction)
			continue;
		if (!prefer)
			return next;
		const int32 gap = siege_route_distance(*prefer, mapdata, next);
		if (gap >= 0 && gap < best_gap) {
			best = next;
			best_gap = gap;
		}
	}
	return best;
}

void siege_advance(const PopulationSiege& siege, const std::vector<int32>& route, map_session_data& shell) {
	if (unit_is_walking(&shell) || !unit_can_move(&shell))
		return;
	const auto* mapdata = map_getmapdata(shell.m);
	SiegeCell next{ shell.x, shell.y };
	if (siege_route_distance(route, *mapdata, next) <= 0)
		return;
	std::array<SiegeCell, 10> steps{};
	std::size_t count = 0;
	while (count < steps.size()) {
		next = siege_next_cell(route, *mapdata, next);
		steps[count++] = next;
		if (siege.portal_exits.count(next.y * mapdata->xs + next.x))
			break; // Walking onto the portal invokes the native warp.
	}
	// Native walk paths are bounded. Follow the longest reachable segment of the route.
	while (count > 0) {
		const auto endpoint = steps[--count];
		walkpath_data path{};
		if ((endpoint.x == shell.x && endpoint.y == shell.y) ||
			!path_search(&path, shell.m, shell.x, shell.y, endpoint.x, endpoint.y, 0, CELL_CHKNOPASS))
			continue;
		// Native pathfinding can take a diagonal shortcut. Do not accept a
		// shortcut through a different portal, including one that exits the map.
		int32 x = shell.x, y = shell.y;
		bool crosses_portal = false;
		for (int32 i = 0; !siege.portal_exits.empty() && i + 1 < path.path_len; ++i) {
			x += dirx[path.path[i]];
			y += diry[path.path[i]];
			if (siege.portal_exits.count(y * mapdata->xs + x)) {
				crosses_portal = true;
				break;
			}
		}
		if (!crosses_portal && unit_walktoxy(&shell, endpoint.x, endpoint.y, 0))
			return;
	}
}

bool siege_is_active(const PopulationSiege& siege) {
	if (siege.stopping)
		return false;
	if (!siege.castle)
		return map_flag_gvg(siege.map);
	const auto flag = siege.castle->type == WOE_THIRD_EDITION ? MF_GVG_TE : MF_GVG;
	return map_getmapflag(siege.map, flag) && siege.castle->guild_id == siege.defender;
}

bool siege_is_objective(const PopulationSiege& siege, const mob_data& mob) {
	if (!siege.castle || mob.m != siege.map || !mob.guardian_data ||
		mob.guardian_data->guild_id != siege.defender)
		return false;
	const std::string_view event(mob.npc_event);
	const auto separator = event.rfind("::");
	if (separator == std::string_view::npos)
		return false;
	const auto label = event.substr(separator + 2);
	if (siege.castle->type != WOE_SECOND_EDITION)
		return mob.guardian_data->castle == siege.castle && mob.mob_id != MOBID_EMPERIUM && label == "OnGuardianDied";
	switch (mob.mob_id) {
		case siege_barricade: return label == "OnBarrierDestroyed";
		case MOBID_GUARDIAN_STONE1:
		case MOBID_GUARDIAN_STONE2: return label == "OnGuardianStoneDied";
		default: return false;
	}
}

struct SiegeObjective {
	PopulationSiege& siege;
	const map_data& mapdata;
	const std::vector<int32>& from_squad;
	SiegeCell approach{};
	int32 id = 0;
	int32 distance = INT_MAX;
	int32 priority = 2;
};

int32 siege_find_objective(block_list* bl, va_list ap) {
	auto& search = *va_arg(ap, SiegeObjective*);
	const auto* mob = BL_CAST(BL_MOB, bl);
	if (!mob || status_isdead(*mob) || mob->ud.immune_attack || !siege_is_objective(search.siege, *mob))
		return 0;
	const int32 priority = mob->mob_id == siege_barricade ? 1 : 0;
	if (priority > search.priority)
		return 0;
	for (int16 dy = -1; dy <= 1; ++dy) {
		for (int16 dx = -1; dx <= 1; ++dx) {
			const auto cell = siege_neighbor({ mob->x, mob->y }, { dx, dy });
			const auto gap = siege_route_distance(search.from_squad, search.mapdata, cell);
			if (gap < 0 || (priority == search.priority && gap >= search.distance) ||
				!path_search_long(nullptr, mob->m, cell.x, cell.y, mob->x, mob->y, CELL_CHKWALL))
				continue;
			search.distance = gap;
			search.priority = priority;
			search.approach = cell;
			search.id = mob->id;
		}
	}
	return 0;
}

void siege_refresh_routes(PopulationSiege& siege, const map_data& mapdata) {
	if (siege.castle && siege.castle->type != WOE_SECOND_EDITION)
		siege_collect_portals(siege, mapdata);
	siege_build_route(siege, mapdata, siege.room, siege.route);
	siege_build_route(siege, mapdata, siege.entrance, siege.entrance_route);
	siege.objective = 0;
	siege.objective_route.clear();
	if (siege.castle) {
		std::vector<int32> from_squad;
		// Select from the formation's current position as each gate opens.
		for (const auto& fighter : siege.fighters) {
			if (fighter.defender || (!siege.novice && fighter.slot.role != SiegeRole::protector))
				continue;
			const auto* shell = map_id2sd(fighter.id);
			if (shell && shell->prev && shell->m == siege.map && !pc_isdead(shell) &&
				siege_cell_valid(mapdata, { shell->x, shell->y }))
				siege_build_route(siege, mapdata, { shell->x, shell->y }, from_squad, true);
			break;
		}
		if (from_squad.empty())
			siege_build_route(siege, mapdata, siege.entrance, from_squad, true);
		SiegeObjective search{ siege, mapdata, from_squad };
		map_foreachinmap(siege_find_objective, siege.map, BL_MOB, &search);
		if (search.id) {
			siege.objective = search.id;
			siege_build_route(siege, mapdata, search.approach, siege.objective_route);
		}
	}
	siege.rally = siege.lane;
	for (int32 step = 0; step < 9; ++step)
		siege.rally = siege_next_cell(siege.route, mapdata, siege.rally, 1, &siege.entrance_route);
	siege_build_route(siege, mapdata, siege.rally, siege.rally_route);
}

map_session_data* siege_living(const PopulationSiege& siege, const SiegeFighter& fighter) {
	auto* shell = map_id2sd(fighter.id);
	return shell && shell->prev && shell->m == siege.map && !pc_isdead(shell) ? shell : nullptr;
}

const map_session_data* siege_update_advance(PopulationSiege& siege) {
	const map_session_data* professor = nullptr;
	bool priest = false, professor_ready = false, priest_ready = false;
	bool professor_at_entry = false, priest_at_entry = false;
	int32 alive = 0, near_entrance = 0, near_rally = 0;
	for (const auto& fighter : siege.fighters) {
		if (fighter.defender)
			continue;
		const auto* shell = siege_living(siege, fighter);
		if (!shell)
			continue;
		++alive;
		const bool at_entry = check_distance_blxy(shell, siege.entrance.x, siege.entrance.y, 7);
		near_entrance += at_entry;
		const bool at_rally = check_distance_blxy(shell, siege.rally.x, siege.rally.y, 6);
		near_rally += at_rally;
		if (fighter.slot.role == SiegeRole::protector) {
			professor = shell;
			professor_at_entry = at_entry;
			professor_ready = at_rally;
		} else if (fighter.slot.role == SiegeRole::support) {
			priest = true;
			priest_at_entry = at_entry;
			priest_ready = at_rally;
		}
	}

	auto next = siege.advance;
	if ((!professor && !siege.novice) || !priest || alive < 3) {
		next = SiegeAdvance::retreat;
		siege.rallied = false;
	} else if (next == SiegeAdvance::retreat) {
		if (near_entrance >= 3 && (professor_at_entry || siege.novice) && priest_at_entry)
			next = SiegeAdvance::march;
	} else if (!siege.rallied && !siege.objective && near_rally) {
		siege.rallied = (professor_ready || siege.novice) && priest_ready && near_rally >= 3;
		next = siege.rallied ? SiegeAdvance::march : SiegeAdvance::rally;
	}
	if (next != siege.advance) {
		siege.advance = next;
		for (const auto& fighter : siege.fighters) {
			if (!fighter.defender) {
				if (auto* shell = siege_living(siege, fighter)) {
					unit_stop_attack(shell);
					unit_stop_walking(shell, USW_FIXPOS | USW_RELEASE_TARGET);
				}
			}
		}
	}
	return professor;
}

bool siege_cast_field(map_session_data& shell, SiegeCell cell, uint16 skill, uint16 level) {
	return pc_checkskill(&shell, skill) >= level &&
		shell.ud.skilltimer == INVALID_TIMER && shell.ud.canact_tick <= gettick() &&
		check_distance_blxy(&shell, cell.x, cell.y, skill_get_range2(&shell, skill, level, true)) &&
		!map_getcell(shell.m, cell.x, cell.y, CELL_CHKLANDPROTECTOR) &&
		unit_skilluse_pos(&shell, cell.x, cell.y, skill, level);
}

int32 siege_enemy_area(block_list* bl, va_list ap) {
	const int32 enemy_guild = va_arg(ap, int32);
	const auto* unit = BL_CAST(BL_SKILL, bl);
	return unit && unit->alive && unit->group &&
		population_siege_sponsor_guild(unit->m, unit->group->guild_id) == enemy_guild &&
		(unit->group->target_flag & BCT_ENEMY) && (unit->group->bl_flag & BL_PC);
}

bool siege_use_field(const PopulationSiege& siege, SiegeFighter& fighter, map_session_data& shell, t_tick tick) {
	if (tick < fighter.utility_at)
		return false;
	bool cast = false;
	switch (fighter.slot.role) {
		case SiegeRole::precast:
			cast = siege_cast_field(shell, siege.lane, fighter.storm_gust ? WZ_STORMGUST : WZ_VERMILION, 5);
			if (cast)
				fighter.storm_gust = !fighter.storm_gust;
			break;
		case SiegeRole::protector:
			if (fighter.defender || map_foreachinrange(siege_enemy_area, &shell, 5, BL_SKILL, siege.defender))
				cast = siege_cast_field(shell, fighter.defender ? siege.room : SiegeCell{ shell.x, shell.y },
					SA_LANDPROTECTOR, 3);
			break;
		case SiegeRole::trapper: {
			const auto* mapdata = map_getmapdata(siege.map);
			const std::size_t first = rnd() % siege_neighbors.size();
			for (std::size_t i = 0; i < siege_neighbors.size() && !cast; ++i) {
				const auto offset = siege_neighbors[(first + i) % siege_neighbors.size()];
				const auto target = siege_neighbor(siege.trap_line, offset);
				if (siege_cell_valid(*mapdata, target) && !map_getcell(shell.m, target.x, target.y, CELL_CHKNOREACH) &&
					!map_count_oncell(shell.m, target.x, target.y, BL_SKILL, 0) &&
					skill_pos_maxcount_check(&shell, target.x, target.y, HT_ANKLESNARE, 5, BL_PC, false))
					cast = siege_cast_field(shell, target, HT_ANKLESNARE, 5);
			}
			break;
		}
		default:
			break;
	}
	fighter.utility_at = tick + (cast ? 6500 : 600);
	return cast;
}

struct SiegeTarget {
	const map_session_data& source;
	map_session_data* target = nullptr;
	int32 distance = 12;
};

int32 siege_find_target(block_list* bl, va_list ap) {
	auto& search = *va_arg(ap, SiegeTarget*);
	auto* sd = BL_CAST(BL_PC, bl);
	if (!sd || !sd->state.active || sd->state.warping || pc_isdead(sd) ||
		!status_check_visibility(&search.source, sd, true) || battle_check_target(&search.source, sd, BCT_ENEMY) <= 0)
		return 0;
	const auto gap = distance_bl(&search.source, sd);
	if (gap < search.distance) {
		search.target = sd;
		search.distance = gap;
	}
	return 0;
}

int32 siege_standing_structure(block_list* bl, va_list ap) {
	const auto& siege = *va_arg(ap, const PopulationSiege*);
	const auto* mob = BL_CAST(BL_MOB, bl);
	return mob && !status_isdead(*mob) && siege_is_objective(siege, *mob);
}

bool siege_recall_ready(const PopulationSiege& siege, const map_session_data& captain) {
	if (siege.advance == SiegeAdvance::retreat || siege.objective || !captain.pop.siege_fighter ||
		!captain.prev || captain.m != siege.map || pc_isdead(&captain) ||
		!siege_is_active(siege) || siege.groups[0].guild->guild.member[0].sd != &captain ||
		!check_distance_blxy(&captain, siege.room.x, siege.room.y, siege_recall_radius) ||
		map_getcell(siege.map, captain.x, captain.y, CELL_CHKNOREACH))
		return false;

	const auto lagging = std::count_if(siege.fighters.begin(), siege.fighters.end(), [&](const auto& fighter) {
		const auto* member = !fighter.defender ? siege_living(siege, fighter) : nullptr;
		return member && population_siege_recall_target(captain, *member);
	});
	if (lagging < 2 || map_foreachinrange(siege_enemy_area, &captain, 1, BL_SKILL, siege.defender) ||
		(siege.castle && map_foreachinmap(siege_standing_structure, siege.map, BL_MOB, &siege)))
		return false;

	SiegeTarget nearby{ captain, nullptr, 5 };
	map_foreachinrange(siege_find_target, &captain, nearby.distance, BL_PC, &nearby);
	return !nearby.target;
}

void siege_try_recall(PopulationSiege& siege, t_tick tick) {
	if (siege.novice)
		return;
	if (tick < siege.recall_at || tick < siege.recall_attempt_at)
		return;
	auto* captain = siege.groups[0].guild->guild.member[0].sd;
	if (!captain || captain->ud.skilltimer != INVALID_TIMER || tick < captain->ud.canact_tick ||
		!siege_recall_ready(siege, *captain))
		return;
	siege.recall_attempt_at = tick + siege_recall_retry;
	unit_skilluse_id(captain, captain->id, GD_EMERGENCYCALL, 1);
}

bool siege_attack_structure(map_session_data& shell, block_list& structure, t_tick tick) {
	if (battle_check_target(&shell, &structure, BCT_ENEMY) <= 0)
		return false;

	uint16 skill = 0;
	switch (shell.status.class_) {
		case JOB_SWORDMAN:
			skill = SM_BASH;
			break;
		case JOB_LORD_KNIGHT:
			skill = shell.weapontype1 == W_1HSPEAR || shell.weapontype1 == W_2HSPEAR ? KN_PIERCE : SM_BASH;
			break;
		case JOB_ASSASSIN_CROSS:
			if (shell.weapontype1 == W_KATAR)
				skill = AS_SONICBLOW;
			break;
		case JOB_ARCHER:
		case JOB_SNIPER:
			if (shell.weapontype1 == W_BOW)
				skill = AC_DOUBLE;
			break;
	}
	const uint16 level = skill ? pc_checkskill(&shell, skill) : 0;
	if (level && battle_config.population_engine_shell_attackskill && !(shell.pop.flags & PSF::AttackOnly) &&
		tick >= shell.ud.canact_tick && !status_bl_has_mode(&structure, MD_SKILLIMMUNE) &&
		shell.battle_status.sp >= skill_get_sp(skill, level) &&
		battle_check_range(&shell, &structure, skill_get_range2(&shell, skill, level, true)) &&
		unit_skilluse_id(&shell, structure.id, skill, level))
		return true;
	if (!battle_check_range(&shell, &structure, status_get_range(&shell)))
		return false;
	unit_attack(&shell, structure.id, 1);
	return true;
}

void siege_fight(const PopulationSiege& siege, SiegeFighter& fighter, const map_session_data* professor, t_tick tick) {
	auto* shell = siege_living(siege, fighter);
	if (!shell || shell->ud.skilltimer != INVALID_TIMER)
		return;
	if (fighter.defender && distance_blxy(shell, fighter.post.x, fighter.post.y) > 4) {
		if (!unit_is_walking(shell))
			unit_walktoxy(shell, fighter.post.x, fighter.post.y, 0);
		return;
	}
	if (!fighter.defender && siege.advance == SiegeAdvance::retreat) {
		if (!check_distance_blxy(shell, siege.entrance.x, siege.entrance.y, 5))
			siege_advance(siege, siege.entrance_route, *shell);
		return;
	}
	if (!fighter.defender && siege.advance == SiegeAdvance::rally &&
		!check_distance_blxy(shell, siege.rally.x, siege.rally.y, 5)) {
		siege_advance(siege, siege.rally_route, *shell);
		return;
	}
	if (siege_use_field(siege, fighter, *shell, tick))
		return;
	if (fighter.slot.role == SiegeRole::support && population_engine_bg_support_skill(*shell, tick))
		return;

	SiegeTarget search{ *shell };
	map_foreachinrange(siege_find_target, shell, search.distance, BL_PC, &search);
	const int32 magic_range = population_engine_bg_magic_range(*shell);
	if (magic_range ? population_engine_bg_cast_magic(*shell, search.target, tick) :
		population_engine_lms_cast_skill(*shell, search.target))
		return;
	if (search.target && !magic_range && battle_check_range(shell, search.target, status_get_range(shell))) {
		unit_attack(shell, search.target->id, 1);
		return;
	}
	if (fighter.defender || siege.advance != SiegeAdvance::march ||
		(search.target && magic_range && battle_check_range(shell, search.target, magic_range)))
		return;
	const auto* mapdata = map_getmapdata(siege.map);
	const auto& route = siege.objective ? siege.objective_route : siege.route;
	if (professor && professor != shell && !siege.rallied) {
		const auto mage_gap = siege_route_distance(route, *mapdata, { professor->x, professor->y });
		const auto own_gap = siege_route_distance(route, *mapdata, { shell->x, shell->y });
		if (own_gap >= 0 && mage_gap > own_gap + 6) {
			if (unit_is_walking(shell))
				unit_stop_walking(shell, USW_FIXPOS | USW_RELEASE_TARGET);
			return;
		}
	}
	if (auto* gate = map_id2bl(siege.objective); gate && !status_isdead(*gate) && siege_attack_structure(*shell, *gate, tick))
		return;
	siege_advance(siege, route, *shell);
}

void siege_set_supplies(map_session_data& shell, SiegeRole role) {
	if (role != SiegeRole::protector)
		return;
	for (const t_itemid gemstone : { ITEMID_YELLOW_GEMSTONE, ITEMID_BLUE_GEMSTONE }) {
		struct item stock{};
		stock.nameid = gemstone;
		stock.identify = 1;
		pc_additem(&shell, &stock, 40, LOG_TYPE_NONE, false);
	}
}

bool siege_create_groups(PopulationSiege& siege) {
	constexpr std::array<const char*, 2> guild_names{ "Population Vanguard", "Population Keepers" };
	constexpr std::array<const char*, 2> party_names{ "Vanguard Squad", "Keepers Squad" };
	for (std::size_t side = 0; side < siege.groups.size(); ++side) {
		auto& group = siege.groups[side];
		const bool defender = side != 0;
		const auto slots = siege.novice ? (defender ? siege_novice_defense.size() : siege_novice_assault.size()) :
			(defender ? siege_defense.size() : siege_assault.size());
		const int32 offset = static_cast<int32>(siege.map) * 2 + static_cast<int32>(side);
		group.guild = guild_create_local(siege_guild_id_base + offset,
			guild_names[side], static_cast<int16>(slots));
		group.party = party_create_local(siege_party_id_base + offset, party_names[side]);
		if (!group.guild || !group.party)
			return false;
		if (side == 0 && !siege.novice)
			group.guild->guild.skill[GD_EMERGENCYCALL - GD_SKILLBASE] = { GD_EMERGENCYCALL, 1 };
	}
	return true;
}

void siege_set_group_member(const SiegeGroup& group, int32 slot, map_session_data* shell) {
	party_set_local_member(*group.party, slot, shell);
	auto& guild = group.guild->guild;
	auto& member = guild.member[slot];
	member = {};
	if (shell) {
		member.account_id = shell->status.account_id;
		member.char_id = shell->status.char_id;
		member.hair = shell->status.hair;
		member.hair_color = shell->status.hair_color;
		member.gender = shell->status.sex;
		member.class_ = shell->status.class_;
		member.lv = shell->status.base_level;
		member.online = 1;
		member.position = slot == 0 ? 0 : 1;
		member.sd = shell;
		safestrncpy(member.name, shell->status.name, sizeof(member.name));
	}
	if (slot == 0)
		safestrncpy(guild.master, member.name, sizeof(guild.master));
	int32 total_level = 0;
	guild.connect_member = 0;
	for (int32 i = 0; i < guild.max_member; ++i) {
		guild.connect_member += guild.member[i].online;
		total_level += guild.member[i].lv;
	}
	guild.average_lv = guild.connect_member ? total_level / guild.connect_member : 0;
}

void siege_release_fighter(int32 id) {
	auto it = std::find_if(g_population_engine_pcs.begin(), g_population_engine_pcs.end(),
		[id](const auto* shell) { return shell && shell->id == id && shell->pop.siege_fighter; });
	if (it != g_population_engine_pcs.end()) {
		auto* shell = *it;
		shell->pop.siege_retiring = true;
		skill_clear_unitgroup(shell);
		shell->status.guild_id = 0;
		shell->status.party_id = 0;
		shell->state.gmaster_flag = 0;
		shell->guild.reset();
		population_engine_remove_managed_shell(shell);
	}
}

bool siege_spawn_fighter(const PopulationSiege& siege, SiegeFighter& fighter) {
	if (!pc_job_can_entermap(static_cast<e_job>(fighter.slot.job), siege.map, 0))
		return false;
	const auto* mapdata = map_getmapdata(siege.map);
	const auto& group = siege.groups[fighter.defender];
	std::vector<int32> allocated;
	if (population_engine_spawn_pvp_shells(mapdata->name, 1, fighter.post.x, fighter.post.y, fighter.slot.job,
		fighter.defender ? 2 : 1, 0, 0, &allocated, 0, group.guild->guild.guild_id, 0, 0, false,
		siege.novice ? PopulationDbSource::LowerKvm : PopulationDbSource::Battleground) != 1)
		return false;
	const int32 retired = fighter.id;
	fighter.id = allocated.front();
	fighter.utility_at = 0;
	fighter.storm_gust = true;
	auto* shell = map_id2sd(fighter.id);
	shell->guild = group.guild;
	shell->status.party_id = group.party->party.party_id;
	shell->state.gmaster_flag = !fighter.defender && fighter.group_slot == 0;
	siege_set_group_member(group, fighter.group_slot, shell);
	siege_set_supplies(*shell, fighter.slot.role);
	if (retired)
		siege_release_fighter(retired);
	clif_name_area(shell);
	return true;
}

void siege_release(PopulationSiege& siege) {
	for (const auto& fighter : siege.fighters) {
		siege_set_group_member(siege.groups[fighter.defender], fighter.group_slot, nullptr);
		siege_release_fighter(fighter.id);
	}
	for (auto& group : siege.groups) {
		party_remove_local(group.party);
		guild_remove_local(group.guild);
	}
}

void siege_reinforce(PopulationSiege& siege) {
	for (auto& fighter : siege.fighters) {
		if (!siege_living(siege, fighter))
			siege_spawn_fighter(siege, fighter);
	}
}

bool siege_add_side(PopulationSiege& siege, const std::array<SiegeSlot, 5>& slots,
	SiegeCell rally, SiegeCell caster_post, bool defense) {
	const auto* mapdata = map_getmapdata(siege.map);
	for (std::size_t i = 0; i < slots.size(); ++i) {
		const auto& slot = slots[i];
		auto post = rally;
		if (defense && slot.role == SiegeRole::precast)
			post = caster_post;
		else if (defense && slot.role == SiegeRole::trapper)
			post = siege_next_cell(siege.route, *mapdata, siege.trap_line);
		SiegeFighter fighter{ 0, slot, defense, post, static_cast<int32>(i) };
		if (!siege_spawn_fighter(siege, fighter))
			return false;
		siege.fighters.push_back(fighter);
	}
	return true;
}

} // namespace

bool population_siege_start(int16 map, int32 attacker, int32 defender, int16 entrance_x, int16 entrance_y,
	int16 room_x, int16 room_y, int16 lane_x, int16 lane_y, int32 duration_seconds, PopulationSiegePortal script_portal) {
	if (duration_seconds <= 0 || !g_population_engine_running || map < 0 || siege_find(map) || attacker <= 0 || defender <= 0 ||
		attacker == defender || !guild_search(attacker) || !guild_search(defender) || guild_check_alliance(attacker, defender, 0))
		return false;
	const auto* mapdata = map_getmapdata(map);
	if (!mapdata || !mapdata->cell || mapdata->instance_id)
		return false;
	auto siege = std::make_unique<PopulationSiege>();
	siege->map = map;
	siege->attacker = attacker;
	siege->defender = defender;
	siege->entrance = { entrance_x, entrance_y };
	siege->room = { room_x, room_y };
	siege->lane = { lane_x, lane_y };
	siege->script_portal = script_portal;
	if (mapdata->getMapFlag(MF_GVG_CASTLE) || mapdata->getMapFlag(MF_GVG_TE_CASTLE)) {
		siege->castle = castle_db.mapname2gc(mapdata->name);
		if (!siege->castle)
			return false;
		siege->novice = std::string_view(mapdata->name).substr(0, 7) == "nguild_";
	}
	if (!siege_is_active(*siege))
		return false;
	for (const auto cell : { siege->entrance, siege->room, siege->lane }) {
		if (!siege_cell_valid(*mapdata, cell) || map_getcell(map, cell.x, cell.y, CELL_CHKNOREACH))
			return false;
	}
	// Keep the defensive Land Protector off the precast and trap lane.
	if (check_distance_xy(room_x, room_y, lane_x, lane_y, 10))
		return false;
	siege_refresh_routes(*siege, *mapdata);
	// Native fortress gates may cut off the entrance when a siege starts.
	if (((!siege->castle || siege->castle->type != WOE_SECOND_EDITION) &&
		siege_route_distance(siege->route, *mapdata, siege->entrance) <= 0) ||
		siege->route[lane_y * mapdata->xs + lane_x] <= 0)
		return false;
	auto post = siege->lane;
	for (int32 step = 0; step < 4; ++step)
		post = siege_next_cell(siege->route, *mapdata, post);
	siege->trap_line = siege->lane;
	for (int32 step = 0; step < 5; ++step)
		siege->trap_line = siege_next_cell(siege->route, *mapdata, siege->trap_line, 1);
	const auto& assault = siege->novice ? siege_novice_assault : siege_assault;
	const auto& defense = siege->novice ? siege_novice_defense : siege_defense;
	if (!siege_create_groups(*siege) || !siege_add_side(*siege, assault, siege->entrance, siege->entrance, false) ||
		!siege_add_side(*siege, defense, siege->room, post, true)) {
		siege_release(*siege);
		return false;
	}
	const t_tick now = gettick();
	siege->expires = now + static_cast<t_tick>(duration_seconds) * 1000;
	siege->route_at = now + 5000;
	siege->wave_at = now + siege_wave_delay;
	siege->timer = add_timer(now + 250, population_siege_tick, map, 0);
	population_sieges.emplace(map, std::move(siege));
	return true;
}

bool population_siege_stop(int16 map) {
	const auto it = population_sieges.find(map);
	if (it == population_sieges.end())
		return false;
	if (it->second->ticking) {
		it->second->stopping = true;
		return true;
	}
	auto siege = std::move(it->second);
	population_sieges.erase(it);
	if (siege->timer != INVALID_TIMER)
		delete_timer(siege->timer, population_siege_tick);
	siege_release(*siege);
	return true;
}

static void population_siege_shutdown() {
	std::vector<int16> maps;
	for (const auto& entry : population_sieges)
		maps.push_back(entry.first);
	for (const int16 map : maps)
		population_siege_stop(map);
}

static TIMER_FUNC(population_siege_tick) {
	auto* current = siege_find(static_cast<int16>(id));
	if (!current || current->timer != tid)
		return 0;
	auto& siege = *current;
	siege.timer = INVALID_TIMER;
	if (tick >= siege.expires || !g_population_engine_running || !siege_is_active(siege)) {
		population_siege_stop(siege.map);
		return 0;
	}
	if (tick >= siege.route_at) {
		siege_refresh_routes(siege, *map_getmapdata(siege.map));
		siege.route_at = tick + 5000;
	}
	siege.ticking = true;
	if (tick >= siege.wave_at) {
		siege_reinforce(siege);
		siege.wave_at = tick + siege_wave_delay;
	}
	const auto* professor = siege_update_advance(siege);
	siege_try_recall(siege, tick);
	for (auto& fighter : siege.fighters) {
		siege_fight(siege, fighter, professor, tick);
		if (siege.stopping)
			break;
	}
	siege.ticking = false;
	if (siege.stopping) {
		population_siege_stop(siege.map);
		return 0;
	}
	siege.timer = add_timer(tick + 250, population_siege_tick, siege.map, 0);
	return 0;
}

int32 population_siege_sponsor_guild(int16 map, int32 guild) {
	const auto* siege = siege_find(map);
	if (!siege)
		return guild;
	if (guild == siege->groups[0].guild->guild.guild_id)
		return siege->attacker;
	if (guild == siege->groups[1].guild->guild.guild_id)
		return siege->defender;
	return guild;
}

bool population_siege_can_target(const block_list& source, const block_list& target) {
	const auto* a = BL_CAST(BL_PC, &source);
	const auto* b = BL_CAST(BL_PC, &target);
	if ((!a || !a->pop.siege_fighter) && (!b || !b->pop.siege_fighter))
		return true;
	const auto* siege = siege_find(source.m);
	if (!siege || target.m != source.m || !siege_is_active(*siege))
		return false;
	const int32 source_guild = a ? population_siege_sponsor_guild(source.m, a->status.guild_id) : 0;
	if (a && a->pop.siege_fighter && source_guild == siege->attacker) {
		const auto* mob = BL_CAST(BL_MOB, &target);
		if (mob)
			return siege_is_objective(*siege, *mob);
	}
	if (!a || !b)
		return false;
	// Let native WoE guild and alliance rules handle all players in a castle.
	if (siege->castle)
		return true;
	const auto member = [siege](int32 guild) { return guild == siege->attacker || guild == siege->defender; };
	return member(source_guild) && member(population_siege_sponsor_guild(target.m, b->status.guild_id));
}

bool population_siege_recall_target(const map_session_data& captain, const map_session_data& member) {
	return &captain != &member && member.pop.siege_fighter && member.prev && !member.state.warping &&
		member.m == captain.m && member.status.guild_id == captain.status.guild_id &&
		!member.status.disable_call && !pc_isdead(&member) && !check_distance_bl(&captain, &member, siege_recall_radius);
}

bool population_siege_finish_recall(map_session_data& captain, uint16 skill_level) {
	auto* siege = siege_find(captain.m);
	const t_tick tick = gettick();
	if (!siege || siege->novice || tick < siege->recall_at || !siege_recall_ready(*siege, captain))
		return false;
	// Keep the native guild cooldown when the captain is replaced by a wave.
#ifdef RENEWAL
	siege->recall_at = tick + skill_get_cooldown(GD_EMERGENCYCALL, skill_level);
#else
	siege->recall_at = tick + skill_get_time2(GD_EMERGENCYCALL, skill_level);
#endif
	return true;
}

bool population_siege_objective_event(const map_session_data* player, const mob_data& mob) {
	if (!player || !player->pop.siege_fighter || !population_siege_can_target(*player, mob))
		return false;
	// These stock WoE handlers update gates and do not need a player RID.
	siege_find(player->m)->route_at = 0;
	npc_event_do(mob.npc_event);
	return true;
}

void population_siege_on_death(map_session_data& victim, block_list* killer) {
	auto* source = killer ? BL_CAST(BL_PC, battle_get_master(killer)) : nullptr;
	if (!source || (!source->pop.siege_fighter && !victim.pop.siege_fighter) ||
		population_siege_sponsor_guild(source->m, source->status.guild_id) ==
		population_siege_sponsor_guild(victim.m, victim.status.guild_id) || !population_siege_can_target(*source, victim))
		return;
	population_engine_match_death_chat(*source, victim, true);
	population_engine_match_death_chat(victim, *source, false);
}
