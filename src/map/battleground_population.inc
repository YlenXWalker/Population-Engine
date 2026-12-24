// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder
//
// Included by battleground.cpp. Implements Population queue filling,
// objective tracking, respawn handling, and teardown for Battlegrounds.

namespace {
constexpr std::array<int16, 2> flag_home_x{ 328, 62 };
constexpr int16 flag_home_y = 150;

struct BgPopulationRoute {
	int16 x = -1, y = -1;
	int goal_range = 0;
	bool use_warps = false;
	std::vector<int32> distance;
	std::unordered_set<int> warp_entries;
};

struct BgPopulationCastReaction {
	int32 caster = 0;
	int32 timer = INVALID_TIMER;
	t_tick seen = 0;
	bool evading = false;
	bool acted = false;
};

struct BgPopulationFlag {
	int16 x = 0, y = flag_home_y;
	int32 carrier = 0;
	bool dropped = false;
};

constexpr std::size_t bg_population_stone_count = 6;

struct BgPopulationStone {
	int32 owner = 0;
	int32 carrier = 0;
	int16 x = -1, y = -1;
	BgPopulationRoute route;
};

struct BgPopulationStonePoint {
	int16 x = -1, y = -1;
	BgPopulationRoute route;
};

constexpr std::array<const char*, 3> bg_population_domination_base_names{ "Dom_N_Base", "Dom_C_Base", "Dom_S_Base" };

struct BgPopulationDominationBase {
	int16 x = 0, y = 0;
	int32 owner = 0;
	std::array<int32, 2> occupants{};
	BgPopulationRoute route;
};

constexpr std::array<const char*, 4> bg_population_inferno_totem_names{
	"BlueTotem", "Sacrifice Totem#1", "RedTotem", "Sacrifice Totem#2",
};

struct BgPopulationMatch {
	int16 map = -1;
	BgPopulationMode mode = BgPopulationMode::none;
	std::array<int32, 2> teams{};
	std::array<BgPopulationFlag, 2> flags{};
	std::array<int32, 2> objectives{};
	BgPopulationGuardians guardians{};
	int32 bossnia_flag = 0;
	int32 castle_defender = 0;
	int32 castle_stage = 0;
	std::map<int32, BgPopulationRoute> castle_routes;
	std::array<BgPopulationStone, bg_population_stone_count> stones;
	std::array<std::array<BgPopulationStonePoint, bg_population_stone_count>, 2> stone_points;
	std::array<BgPopulationDominationBase, bg_population_domination_base_names.size()> domination_bases;
	std::array<int32, bg_population_inferno_totem_names.size()> inferno_totems{};
	std::map<int32, BgPopulationRoute> inferno_routes;
	std::array<BgPopulationRoute, 4> routes;
	std::array<bool, 2> barricades{};
	std::vector<int32> shells;
	std::map<int32, BgPopulationCastReaction> cast_reactions;
	bool fighting = false;
	bool finishing = false;
};

std::map<int16, BgPopulationMatch> bg_population_matches;

BgPopulationMatch* bg_population_match_for_team( int32 team ){
	if( !team )
		return nullptr;
	for( auto& entry : bg_population_matches ){
		auto& match = entry.second;
		if( match.teams[0] == team || match.teams[1] == team )
			return &match;
	}
	return nullptr;
}

struct BgPopulationKvmArena {
	const char* map_name;
	const char* npc_name;
	std::string_view start_event;
	const char* empty_event;
};

constexpr BgPopulationKvmArena bg_population_kvm_arenas[] = {
	{ "bat_c01", "KvM01_BG", "KvM01_BG::OnStart", "KvM01_BG::OnPopulationEmpty" },
	{ "bat_c02", "KvM02_BG", "KvM02_BG::OnStart", "KvM02_BG::OnPopulationEmpty" },
	{ "bat_c03", "KvM03_BG", "KvM03_BG::OnStart", "KvM03_BG::OnPopulationEmpty" },
};

const BgPopulationKvmArena* bg_population_kvm_arena( int16 map ){
	const std::string_view map_name( map_mapid2mapname( map ) );
	for( const auto& arena : bg_population_kvm_arenas ){
		if( map_name == arena.map_name )
			return &arena;
	}
	return nullptr;
}

struct BgPopulationObjectiveArena {
	const char* map_name;
	const char* npc_name;
	std::string_view start_event;
	const char* empty_event;
	BgPopulationMode mode;
	std::array<const char*, 2> barricades{};
};

constexpr BgPopulationObjectiveArena bg_population_objective_arenas[] = {
	{ "bat_a01", "start#bat_a01", "start#bat_a01::OnReadyCheck", "start#bat_a01::OnCleanup", BgPopulationMode::tierra, { "bat_a01_c1", "bat_a01_g1" } },
	{ "bat_a02", "start#bat_a02", "start#bat_a02::OnReadyCheck", "start#bat_a02::OnCleanup", BgPopulationMode::tierra, { "bat_a02_c1", "bat_a02_g1" } },
	{ "bat_b01", "start#bat_b01", "start#bat_b01::OnReadyCheck", "start#bat_b01::OnCleanup", BgPopulationMode::flavius },
	{ "bat_b02", "start#bat_b02", "start#bat_b02::OnReadyCheck", "start#bat_b02::OnCleanup", BgPopulationMode::flavius },
};

const BgPopulationObjectiveArena* bg_population_objective_arena( int16 map ){
	const std::string_view map_name( map_mapid2mapname( map ) );
	for( const auto& arena : bg_population_objective_arenas ){
		if( map_name == arena.map_name )
			return &arena;
	}
	return nullptr;
}

const char* bg_population_empty_event( const BgPopulationMatch& match ){
	switch( match.mode ){
		case BgPopulationMode::kvm: {
			const auto* arena = bg_population_kvm_arena( match.map );
			return arena ? arena->empty_event : nullptr;
		}
		case BgPopulationMode::flavius:
		case BgPopulationMode::tierra: {
			const auto* arena = bg_population_objective_arena( match.map );
			return arena ? arena->empty_event : nullptr;
		}
		case BgPopulationMode::ctf: return "Flavius_CTF::OnMatchEnd";
		case BgPopulationMode::stone_control: return "Flavius_SC::OnPopulationEmpty";
		case BgPopulationMode::domination: return "Tierra_DOM::OnPopulationEmpty";
		case BgPopulationMode::double_inferno: return "Tierra_TI::OnPopulationEmpty";
		case BgPopulationMode::bossnia: return "Tierra_Boss::OnPopulationEmpty";
		case BgPopulationMode::conquest: return "Conquest::OnPopulationEmpty";
		case BgPopulationMode::rush: return "Rush::OnPopulationEmpty";
		case BgPopulationMode::deathmatch: return "Flavius_TD::OnMatchEnd";
		case BgPopulationMode::custom_pvp: return "bg_pvp#control::OnPopulationEmpty";
		case BgPopulationMode::custom_emperium: return "bg_emp#control::OnPopulationEmpty";
		default: return nullptr;
	}
}

#include "battleground_population_ai.inc"

void bg_population_walk( map_session_data& shell, const BgPopulationHazards& hazards, int side, int16 x, int16 y ){
	const int dx = x - shell.x, dy = y - shell.y;
	for( const int step : { 12, 6, 3 } ){
		const int16 tx = shell.x + std::clamp( dx, -step, step );
		const int16 ty = shell.y + std::clamp( dy, -step, step );
		if( bg_population_safe_walk( shell, hazards, side, tx, ty ) )
			return;
	}
}

int bg_population_route_distance( const map_session_data& sd, BgPopulationRoute& route, int16 x, int16 y,
	int goal_range, bool use_warps = false ){
	const auto* mapdata = map_getmapdata( sd.m );
	const int width = mapdata->xs;
	const int height = mapdata->ys;
	if( x < 0 || x >= width || y < 0 || y >= height )
		return -1;
	if( route.x != x || route.y != y || route.goal_range != goal_range || route.use_warps != use_warps ){
		route.x = x;
		route.y = y;
		route.goal_range = goal_range;
		route.use_warps = use_warps;
		route.distance.assign( width * height, -1 );
		route.warp_entries.clear();
		std::map<int, std::vector<int>> warp_sources;
		if( use_warps ){
			for( int index = 0; index < mapdata->npc_num_warp; ++index ){
				const auto* npc = mapdata->npc[index];
				if( !npc || npc->subtype != NPCTYPE_WARP || npc->is_invisible || npc->u.warp.mapindex != mapdata->index )
					continue;
				const auto& warp = npc->u.warp;
				if( warp.x < 0 || warp.x >= width || warp.y < 0 || warp.y >= height )
					continue;
				for( int sy = std::max( 0, npc->y - warp.ys ); sy <= std::min( height - 1, npc->y + warp.ys ); ++sy ){
					for( int sx = std::max( 0, npc->x - warp.xs ); sx <= std::min( width - 1, npc->x + warp.xs ); ++sx ){
						const int source = sy * width + sx;
						if( !map_getcell( sd.m, sx, sy, CELL_CHKNOREACH ) &&
							route.warp_entries.insert( source ).second )
							warp_sources[warp.y * width + warp.x].push_back( source );
					}
				}
			}
		}
		std::vector<int> pending;
		for( int gy = std::max( 0, y - goal_range ); gy <= std::min( height - 1, y + goal_range ); ++gy ){
			for( int gx = std::max( 0, x - goal_range ); gx <= std::min( width - 1, x + goal_range ); ++gx ){
				if( map_getcell( sd.m, gx, gy, CELL_CHKNOREACH ) )
					continue;
				const int goal = gy * width + gx;
				if( route.warp_entries.count( goal ) )
					continue;
				route.distance[goal] = 0;
				pending.push_back( goal );
			}
		}
		for( std::size_t index = 0; index < pending.size(); ++index ){
			const auto cell = pending[index];
			const int cx = cell % width, cy = cell / width;
			const auto entrances = warp_sources.find( cell );
			if( entrances != warp_sources.end() ){
				for( const int entry : entrances->second ){
					if( route.distance[entry] < 0 ){
						route.distance[entry] = route.distance[cell] + 1;
						pending.push_back( entry );
					}
				}
			}
			for( const auto& offset : { std::pair{ -1, 0 }, std::pair{ 1, 0 }, std::pair{ 0, -1 }, std::pair{ 0, 1 } } ){
				const int nx = cx + offset.first, ny = cy + offset.second;
				if( nx < 0 || nx >= width || ny < 0 || ny >= height || map_getcell( sd.m, nx, ny, CELL_CHKNOREACH ) )
					continue;
				const int next_cell = ny * width + nx;
				if( route.distance[next_cell] != -1 || route.warp_entries.count( next_cell ) )
					continue;
				route.distance[next_cell] = route.distance[cell] + 1;
				pending.push_back( next_cell );
			}
		}
	}
	return route.distance[sd.y * width + sd.x];
}

// Native walk paths take short segments of a cached route toward the objective.
void bg_population_walk_route( map_session_data& sd, const BgPopulationHazards& hazards, int side,
	BgPopulationRoute& route, int16 x, int16 y, int goal_range = 0, bool use_warps = false ){
	if( bg_population_route_distance( sd, route, x, y, goal_range, use_warps ) <= 0 )
		return;
	const auto* mapdata = map_getmapdata( sd.m );
	const int width = mapdata->xs;
	const int height = mapdata->ys;
	int cell = sd.y * width + sd.x;
	std::array<int, 12> steps{};
	std::size_t length = 0;
	while( length < steps.size() && route.distance[cell] > 0 ){
		const int cx = cell % width, cy = cell / width;
		int next_cell = cell;
		for( const auto& offset : { std::pair{ -1, 0 }, std::pair{ 1, 0 }, std::pair{ 0, -1 }, std::pair{ 0, 1 } } ){
			const int nx = cx + offset.first, ny = cy + offset.second;
			if( nx < 0 || nx >= width || ny < 0 || ny >= height )
				continue;
			const int neighbor = ny * width + nx;
			if( route.distance[neighbor] == route.distance[cell] - 1 ){
				next_cell = neighbor;
				break;
			}
		}
		if( next_cell == cell )
			break;
		steps[length++] = cell = next_cell;
		// The native warp fires on entry. Resume pathfinding from its destination.
		if( route.warp_entries.count( cell ) )
			break;
	}
	while( length ){
		const int endpoint = steps[--length];
		if( bg_population_safe_walk( sd, hazards, side, endpoint % width, endpoint / width ) )
			return;
	}
}

struct BgPopulationStoneCarriers {
	bool carrying = false;
	map_session_data* ally = nullptr;
	map_session_data* enemy = nullptr;
};

BgPopulationStoneCarriers bg_population_stone_carriers( const BgPopulationMatch& match, const map_session_data& shell ){
	BgPopulationStoneCarriers carriers;
	for( const auto& stone : match.stones ){
		auto* carrier = stone.carrier ? map_id2sd( stone.carrier ) : nullptr;
		if( !bg_population_combat_ready( carrier, match.map ) ||
			( carrier->bg_id != match.teams[0] && carrier->bg_id != match.teams[1] ) )
			continue;
		if( carrier == &shell ){
			carriers.carrying = true;
			continue;
		}
		auto*& nearest = carrier->bg_id == shell.bg_id ? carriers.ally : carriers.enemy;
		if( !nearest || distance_bl( &shell, carrier ) < distance_bl( &shell, nearest ) )
			nearest = carrier;
	}
	return carriers;
}

void bg_population_walk_stones( BgPopulationMatch& match, map_session_data& shell, const BgPopulationHazards& hazards,
	int side, bool carrying ){
	if( carrying ){
		BgPopulationStonePoint* best = nullptr;
		int best_distance = INT_MAX;
		for( auto& point : match.stone_points[side] ){
			if( point.x < 0 || std::any_of( match.stones.begin(), match.stones.end(), [&]( const auto& stone ){
				return stone.owner == shell.bg_id && stone.x == point.x && stone.y == point.y;
			} ) )
				continue;
			const int gap = distance_blxy( &shell, point.x, point.y );
			if( gap < best_distance ){
				best = &point;
				best_distance = gap;
			}
		}
		if( best )
			bg_population_walk_route( shell, hazards, side, best->route, best->x, best->y );
		return;
	}

	BgPopulationStone* best = nullptr;
	int best_score = INT_MAX;
	for( auto& stone : match.stones ){
		if( stone.carrier || stone.x < 0 )
			continue;
		// Defend a friendly deposit when there is no stone available to collect.
		const int score = distance_blxy( &shell, stone.x, stone.y ) + ( stone.owner == shell.bg_id ? 1000 : 0 );
		if( score < best_score ){
			best = &stone;
			best_score = score;
		}
	}
	if( best && ( best->owner != shell.bg_id || !check_distance_blxy( &shell, best->x, best->y, 5 ) ) )
		bg_population_walk_route( shell, hazards, side, best->route, best->x, best->y );
}

bool bg_population_castle_mode( BgPopulationMode mode ){
	return mode == BgPopulationMode::conquest || mode == BgPopulationMode::rush;
}

int bg_population_conquest_stage( const mob_data& mob ){
	const std::string_view event( mob.npc_event );
	if( (mob.mob_id == 20400 && event == "Conquest::OnGuardianStone1") ||
		(mob.mob_id == 20401 && event == "Conquest::OnGuardianStone2") )
		return 0;
	if( mob.mob_id == 1906 ){
		if( event == "Conquest::OnBarricade1" ) return 1;
		if( event == "Conquest::OnBarricade2" ) return 2;
		if( event == "Conquest::OnBarricade3" ) return 3;
	}
	return mob.mob_id == 20402 && event == "Conquest::OnEmperium" ? 4 : -1;
}

bool bg_population_castle_target( const BgPopulationMatch& match, const mob_data& mob ){
	if( mob.m != match.map || mob.bg_id != match.castle_defender || mob.ud.immune_attack )
		return false;
	if( match.mode == BgPopulationMode::rush )
		return mob.mob_id == 20402 && std::string_view( mob.npc_event ) == "Rush::OnEmperium";
	return match.mode == BgPopulationMode::conquest && match.castle_defender &&
		bg_population_conquest_stage( mob ) == match.castle_stage;
}

struct BgPopulationCastleObjectives {
	const BgPopulationMatch& match;
	std::vector<int32> active;
	int32 emperium = 0;
};

int32 bg_population_collect_castle_objective( block_list* bl, va_list args ){
	auto& objectives = *va_arg( args, BgPopulationCastleObjectives* );
	const auto& mob = *static_cast<mob_data*>( bl );
	if( status_isdead( mob ) )
		return 0;
	if( bg_population_castle_target( objectives.match, mob ) )
		objectives.active.push_back( mob.id );
	if( objectives.match.mode == BgPopulationMode::conquest && mob.bg_id == objectives.match.castle_defender &&
		bg_population_conquest_stage( mob ) == 4 )
		objectives.emperium = mob.id;
	return 0;
}

const mob_data* bg_population_find_castle_objective( BgPopulationMatch& match, const map_session_data& sd,
	const BgPopulationCastleObjectives& objectives, bool defending ){
	const mob_data* best = nullptr;
	int best_distance = INT_MAX;
	for( const int32 id : objectives.active ){
		const auto* mob = map_id2md( id );
		if( !mob || status_isdead( *mob ) )
			continue;
		const int gap = bg_population_route_distance( sd, match.castle_routes[id], mob->x, mob->y, 1,
			match.mode == BgPopulationMode::rush );
		if( gap >= 0 && gap < best_distance ){
			best = mob;
			best_distance = gap;
		}
	}
	// Hold the inner room when the active structure is beyond a closed gate.
	return !best && defending ? map_id2md( objectives.emperium ) : best;
}

int32 bg_population_collect_skull( block_list* bl, va_list args ){
	const auto& floor = *static_cast<flooritem_data*>( bl );
	if( floor.item.nameid == BLUE_SKULL || floor.item.nameid == RED_SKULL )
		va_arg( args, std::vector<int32>* )->push_back( floor.id );
	return 0;
}

flooritem_data* bg_population_find_skull( const map_session_data& shell, const std::vector<int32>& skulls, t_itemid item ){
	flooritem_data* nearest = nullptr;
	int nearest_gap = INT_MAX;
	for( const auto id : skulls ){
		auto* bl = map_id2bl( id );
		if( !bl || bl->type != BL_ITEM || !bl->prev || bl->m != shell.m )
			continue;
		auto* floor = static_cast<flooritem_data*>( bl );
		if( floor->item.nameid != item )
			continue;
		const int gap = distance_bl( &shell, floor );
		if( gap < nearest_gap ){
			nearest = floor;
			nearest_gap = gap;
		}
	}
	return nearest;
}

void bg_population_inferno_return( BgPopulationMatch& match, map_session_data& shell, const BgPopulationHazards& hazards, int side ){
	const npc_data* nearest = nullptr;
	std::size_t totem_index = 0;
	for( std::size_t index = side * 2; index < static_cast<std::size_t>( side * 2 + 2 ); ++index ){
		const auto* npc = map_id2nd( match.inferno_totems[index] );
		if( !npc || npc->m != shell.m )
			continue;
		if( !nearest || distance_bl( &shell, npc ) < distance_bl( &shell, nearest ) ){
			nearest = npc;
			totem_index = index;
		}
	}
	if( !nearest )
		return;
	// A pickup inside a totem's area may occur after the ordinary entry event.
	if( std::abs( shell.x - nearest->x ) <= nearest->u.scr.xs &&
		std::abs( shell.y - nearest->y ) <= nearest->u.scr.ys ){
		const auto event = std::string( nearest->exname ) + "::OnTouch";
		npc_event( &shell, event.c_str(), 2 );
	}else if( !unit_is_walking( &shell ) && unit_can_move( &shell ) ){
		bg_population_walk_route( shell, hazards, side, match.routes[totem_index], nearest->x, nearest->y, 2 );
	}
}

// Attackers recover the home flag. If none can leave, send one other bot.
int32 bg_population_flag_recovery_fallback( const BgPopulationMatch& match, std::size_t side ){
	int32 fallback = 0;
	for( const auto& member : bg_team_db.at( match.teams[side] )->members ){
		const auto* sd = member.sd;
		if( !bg_population_combat_ready( sd, match.map ) || !sd->state.population_combat || sd->id == match.flags[1 - side].carrier )
			continue;
		if( static_cast<PopulationRoleType>( sd->pop.role ) == PopulationRoleType::Attacker )
			return 0;
		if( !fallback )
			fallback = sd->id;
	}
	return fallback;
}

int32 bg_population_objective_guard( const BgPopulationMatch& match, int side ){
	int32 guard = 0;
	int32 fighters = 0;
	bool tank_assigned = false;
	for( const auto& member : bg_team_db.at( match.teams[side] )->members ){
		const auto* sd = member.sd;
		if( !bg_population_combat_ready( sd, match.map ) || !sd->pop.bg_fighter )
			continue;
		const auto role = static_cast<PopulationRoleType>( sd->pop.role );
		if( role == PopulationRoleType::Support )
			continue;
		++fighters;
		if( !guard || ( role == PopulationRoleType::Tank && !tank_assigned ) ){
			guard = sd->id;
			tank_assigned = role == PopulationRoleType::Tank;
		}
	}
	// Keep a striker available when the team has only one Population combatant.
	return fighters > 1 ? guard : 0;
}

std::vector<int> bg_population_domination_assignments( const BgPopulationMatch& match ){
	std::vector<int> assignments( match.shells.size(), -1 );
	std::array<std::vector<std::size_t>, 2> teams;
	for( std::size_t index = 0; index < match.shells.size(); ++index ){
		const auto* sd = map_id2sd( match.shells[index] );
		if( !bg_population_combat_ready( sd, match.map ) || !sd->pop.bg_fighter ||
			( sd->bg_id != match.teams[0] && sd->bg_id != match.teams[1] ) )
			continue;
		teams[sd->bg_id == match.teams[0] ? 0 : 1].push_back( index );
	}
	for( std::size_t side = 0; side < teams.size(); ++side ){
		auto& fighters = teams[side];
		if( fighters.empty() )
			continue;
		constexpr int center = 1;
		const int home = side == 0 ? 0 : 2;
		const auto& home_base = match.domination_bases[home];
		const auto& center_base = match.domination_bases[center];
		const auto faction = static_cast<int32>( side + 1 );
		const std::size_t enemy = 1 - side;
		const auto post = [&]( int base, bool prefer_tank ){
			const auto& point = match.domination_bases[base];
			const auto priority = [&]( std::size_t index ){
				const auto* sd = map_id2sd( match.shells[index] );
				const auto role = static_cast<PopulationRoleType>( sd->pop.role );
				return std::make_pair( prefer_tank && role != PopulationRoleType::Tank,
					distance_blxy( sd, point.x, point.y ) );
			};
			const auto closest = std::min_element( fighters.begin(), fighters.end(), [&]( std::size_t a, std::size_t b ){
				return priority( a ) < priority( b );
			} );
			assignments[*closest] = base;
			fighters.erase( closest );
		};

		// Leave one fighter at home and one at center. Reinforce home against a group.
		if( fighters.size() > 1 || ( home_base.owner != faction && center_base.owner == faction ) )
			post( home, true );
		if( fighters.size() > 1 && home_base.occupants[enemy] > 1 && home_base.occupants[enemy] > home_base.occupants[side] )
			post( home, false );
		if( !fighters.empty() )
			post( center, false );

		const bool advance = home_base.owner == faction && center_base.owner == faction &&
			home_base.occupants[side] >= home_base.occupants[enemy] &&
			center_base.occupants[side] >= center_base.occupants[enemy];
		for( const auto index : fighters )
			assignments[index] = advance ? 2 - home : center;
	}
	return assignments;
}

mob_data* bg_population_living_guardian( const BgPopulationMatch& match, int side ){
	for( const auto id : match.guardians[side] ){
		auto* guardian = map_id2md( id );
		if( guardian && guardian->prev && !status_isdead( *guardian ) )
			return guardian;
	}
	return nullptr;
}

void bg_population_fight( BgPopulationMatch& match, t_tick tick ){
	const auto* mapdata = map_getmapdata( match.map );
	BgPopulationHazards hazards{ mapdata->xs, mapdata->ys, match.teams, {} };
	map_foreachinmap( bg_population_collect_hazard, match.map, BL_SKILL, &hazards );
	const bool ctf = match.mode == BgPopulationMode::ctf;
	const bool stone_control = match.mode == BgPopulationMode::stone_control;
	const bool inferno = match.mode == BgPopulationMode::double_inferno;
	std::vector<int32> skulls;
	if( inferno )
		map_foreachinmap( bg_population_collect_skull, match.map, BL_ITEM, &skulls );
	const bool tierra = match.mode == BgPopulationMode::tierra;
	const bool flavius = match.mode == BgPopulationMode::flavius;
	const bool bossnia = match.mode == BgPopulationMode::bossnia;
	const bool castle = bg_population_castle_mode( match.mode );
	BgPopulationCastleObjectives castle_objectives{ match, {}, 0 };
	if( castle )
		map_foreachinmap( bg_population_collect_castle_objective, match.map, BL_MOB, &castle_objectives );
	const bool objective_match = tierra || flavius || bossnia || match.mode == BgPopulationMode::custom_emperium;
	const std::array<int32, 2> guards = objective_match ? std::array<int32, 2>{
		bg_population_objective_guard( match, 0 ), bg_population_objective_guard( match, 1 ) } : std::array<int32, 2>{};
	if( tierra ){
		const auto* arena = bg_population_objective_arena( match.map );
		// Players can break and rebuild native walls during the round.
		const std::array barricades{ map_iwall_exist( arena->barricades[0] ), map_iwall_exist( arena->barricades[1] ) };
		if( barricades != match.barricades ){
			match.routes = {};
			match.barricades = barricades;
		}
	}
	const bool flag_standoff = ctf && match.flags[0].carrier && match.flags[1].carrier;
	std::array<int32, 2> recovery_fallback{};
	if( flag_standoff ){
		for( std::size_t side = 0; side < match.teams.size(); ++side )
			recovery_fallback[side] = bg_population_flag_recovery_fallback( match, side );
	}
	const auto domination_posts = match.mode == BgPopulationMode::domination
		? bg_population_domination_assignments( match ) : std::vector<int>{};
	for( std::size_t index = 0; index < match.shells.size(); ++index ){
		if( !match.fighting || !bg_team_db.count( match.teams[0] ) || !bg_team_db.count( match.teams[1] ) )
			break;
		hazards.incoming = {};
		auto* shell = map_id2sd( match.shells[index] );
		if( !shell || shell->m != match.map || !shell->pop.bg_fighter ||
			( shell->bg_id != match.teams[0] && shell->bg_id != match.teams[1] ) )
			continue;
		if( !shell->prev || pc_isdead( shell ) )
			continue;
		const int side = shell->bg_id == match.teams[0] ? 0 : 1, enemy_side = 1 - side;
		const int post = domination_posts.empty() ? -1 : domination_posts[index];
		auto* base = post >= 0 ? &match.domination_bases[post] : nullptr;
		const bool in_hazard = hazards.covers( side, shell->x, shell->y );
		if( !hazards.danger[side].empty() && unit_is_walking( shell ) ){
			if( !bg_population_safe_path( *shell, hazards, side, shell->ud.walkpath ) )
				unit_stop_walking( shell, USW_FIXPOS | USW_RELEASE_TARGET );
			else if( in_hazard )
				continue;
		}
		if( in_hazard && bg_population_reposition( *shell, hazards, side ) )
			continue;
		const auto stone_carriers = stone_control ? bg_population_stone_carriers( match, *shell ) : BgPopulationStoneCarriers{};
		const t_itemid enemy_skull = side == 0 ? RED_SKULL : BLUE_SKULL;
		const bool inferno_carrier = inferno && pc_search_inventory( shell, enemy_skull ) >= 0;
		const bool carrier = inferno_carrier || stone_carriers.carrying || ( ctf && match.flags[enemy_side].carrier == shell->id );
		const int32 magic_range = population_engine_bg_magic_range( *shell );
		const bool skill_only = magic_range || ( ( shell->pop.flags & PSF::SkillOnly ) && !( shell->pop.flags & PSF::AttackOnly ) );
		if( bg_population_react_to_cast( *shell, match, hazards, side, carrier, skill_only, tick ) )
			continue;
		if( inferno_carrier ){
			bg_population_inferno_return( match, *shell, hazards, side );
			continue;
		}
		if( carrier ){
			if( !unit_is_walking( shell ) && unit_can_move( shell ) ){
				if( stone_control )
					bg_population_walk_stones( match, *shell, hazards, side, true );
				else
					bg_population_walk_route( *shell, hazards, side, match.routes[side], flag_home_x[side], flag_home_y );
			}
			continue;
		}
		auto* skull = inferno && !shell->sc.cant.pickup ? bg_population_find_skull( *shell, skulls, enemy_skull ) : nullptr;
		if( skull && battle_check_range( shell, skull, 2 ) && pc_takeitem( shell, skull ) )
			continue;
		const auto role = static_cast<PopulationRoleType>( shell->pop.role );
		const bool support = role == PopulationRoleType::Support;
		auto* flag_thief = flag_standoff && ( role == PopulationRoleType::Attacker || recovery_fallback[side] == shell->id )
			? map_id2sd( match.flags[side].carrier ) : nullptr;
		if( !bg_population_combat_ready( flag_thief, match.map ) || flag_thief->bg_id != match.teams[enemy_side] )
			flag_thief = nullptr;

		const auto* bossnia_flag = bossnia ? map_id2md( match.bossnia_flag ) : nullptr;
		const bool defending = castle ? shell->bg_id == match.castle_defender :
			objective_match && guards[side] == shell->id && ( !bossnia || ( bossnia_flag && bossnia_flag->bg_id ) );
		const bool flag_post = bossnia_flag && ( bossnia_flag->bg_id == shell->bg_id ) == defending;
		const int goal_side = defending ? side : enemy_side;
		auto* guardian = flavius ? bg_population_living_guardian( match, goal_side ) : nullptr;
		if( bossnia && !flag_post )
			guardian = map_id2md( match.objectives[goal_side] );
		const auto* objective = flag_post ? bossnia_flag : guardian;
		if( !objective && objective_match )
			objective = map_id2md( match.objectives[goal_side] );
		if( castle )
			objective = bg_population_find_castle_objective( match, *shell, castle_objectives, defending );
		const int32 weapon_range = status_get_range( shell );
		const int32 range = magic_range ? magic_range : weapon_range;
		if( match.mode == BgPopulationMode::rush && !match.castle_defender && objective ){
			if( !support && battle_check_range( shell, objective, weapon_range ) &&
				battle_check_target( shell, objective, BCT_ENEMY ) > 0 ){
				if( unit_is_walking( shell ) )
					unit_stop_walking( shell, USW_FIXPOS | USW_RELEASE_TARGET );
				unit_attack( shell, objective->id, 1 );
			}else if( !unit_is_walking( shell ) && unit_can_move( shell ) ){
				bg_population_walk_route( *shell, hazards, side, match.castle_routes[objective->id], objective->x, objective->y, 1, true );
			}
			continue;
		}
		const auto engagement = bg_population_engagement( *shell, match.teams[enemy_side], range, magic_range > 0,
			defending ? objective : nullptr, guards[side], support ? objective : nullptr );
		auto* target = engagement.target;
		const auto* threat = engagement.closest_enemy;
		if( flag_thief && ( !magic_range || status_check_visibility( shell, flag_thief, true ) ) &&
			battle_check_range( shell, flag_thief, range ) )
			target = flag_thief;
		if( stone_carriers.enemy && ( !magic_range || status_check_visibility( shell, stone_carriers.enemy, true ) ) &&
			battle_check_range( shell, stone_carriers.enemy, range ) )
			target = stone_carriers.enemy;
		// Fall back to the guardian when a player is outside the fighter's attack range.
		block_list* skill_target = target;
		if( guardian && !guardian->ud.immune_attack && !defending && !support && battle_check_range( shell, guardian, range ) &&
			( !target || !battle_check_range( shell, target, range ) ) )
			skill_target = guardian;
		if( magic_range && population_engine_bg_cast_magic( *shell, skill_target, tick ) )
			continue;
		if( support && !magic_range && population_engine_bg_support_skill( *shell, tick ) )
			continue;
		const auto& status = shell->battle_status;
		const bool injured = static_cast<uint64>( status.hp ) * 100 <= static_cast<uint64>( status.max_hp ) * 35;
		const bool pressured = engagement.enemies > engagement.allies + ( role == PopulationRoleType::Tank ? 2 : 1 );
		const bool kite = threat && ( support || range >= 4 ) && status_get_range( threat ) <= 2 &&
			engagement.distance_to_enemy <= ( support ? 4 : 2 );
		const bool in_spell_range = magic_range && target && battle_check_range( shell, target, magic_range );
		const bool on_wall = in_spell_range && shell->sc.getSCE( SC_SAFETYWALL );
		if( !on_wall && threat && engagement.enemies && ( ( injured && engagement.support ) || pressured || kite ) ){
			if( unit_is_walking( shell ) &&
				distance_blxy( threat, shell->ud.to_x, shell->ud.to_y ) > engagement.distance_to_enemy )
				continue;
			if( bg_population_reposition( *shell, hazards, side, threat, engagement.support ) )
				continue;
		}
		if( !magic_range && population_engine_lms_cast_skill( *shell, skill_target ) )
			continue;
		const auto* escort = ctf && !flag_thief && role != PopulationRoleType::Attacker
			? map_id2sd( match.flags[enemy_side].carrier )
			: ( role != PopulationRoleType::Attacker ? stone_carriers.ally : nullptr );
		if( bg_population_combat_ready( escort, match.map ) && escort->bg_id == shell->bg_id &&
			distance_bl( shell, escort ) > 5 && !unit_is_walking( shell ) ){
			bg_population_walk( *shell, hazards, side, escort->x, escort->y );
			if( unit_is_walking( shell ) )
				continue;
		}
		if( in_spell_range )
			continue;
		if( target && !skill_only && battle_check_range( shell, target, range ) ){
			if( unit_is_walking( shell ) )
				unit_stop_walking( shell, USW_FIXPOS | USW_RELEASE_TARGET );
			unit_attack( shell, target->id, 1 );
			continue;
		}
		// Use weapon hits on structures while keeping combat and support priorities against players.
		if( objective && !objective->ud.immune_attack && !defending && !support && battle_check_range( shell, objective, weapon_range ) &&
			battle_check_target( shell, objective, BCT_ENEMY ) > 0 ){
			if( unit_is_walking( shell ) )
				unit_stop_walking( shell, USW_FIXPOS | USW_RELEASE_TARGET );
			unit_attack( shell, objective->id, 1 );
			continue;
		}
		if( defending && !target )
			unit_stop_attack( shell );
		if( unit_is_walking( shell ) || !unit_can_move( shell ) )
			continue;
		if( flag_thief ){
			bg_population_walk_route( *shell, hazards, side, match.routes[2 + side], flag_thief->x, flag_thief->y );
			continue;
		}
		if( skull ){
			bg_population_walk_route( *shell, hazards, side, match.inferno_routes[shell->id], skull->x, skull->y, 1 );
			continue;
		}
		if( !base && !castle && support && engagement.frontline && distance_bl( shell, engagement.frontline ) > 6 ){
			bg_population_walk( *shell, hazards, side, engagement.frontline->x, engagement.frontline->y );
			if( unit_is_walking( shell ) )
				continue;
		}
		if( target && distance_bl( shell, target ) <= MAX_WALKPATH &&
			( !base || check_distance_blxy( target, base->x, base->y, 16 ) ) &&
			( !castle || ( objective && check_distance_bl( target, objective, 12 ) ) ) ){
			if( hazards.danger[side].empty() && !hazards.incoming.radius ){
				if( unit_walktobl( shell, target, range, 0 ) )
					continue;
			}else{
				int16 x = 0, y = 0;
				if( unit_can_reach_bl( shell, target, MAX_WALKPATH + 1, 0, &x, &y ) &&
					bg_population_safe_walk( *shell, hazards, side, x, y ) )
					continue;
			}
		}
		if( base ){
			if( !check_distance_blxy( shell, base->x, base->y, 4 ) )
				bg_population_walk_route( *shell, hazards, side, base->route, base->x, base->y, 2 );
			continue;
		}
		if( castle ){
			if( objective && ( !defending || !check_distance_bl( shell, objective, 5 ) ) )
				bg_population_walk_route( *shell, hazards, side, match.castle_routes[objective->id], objective->x, objective->y, 1,
					match.mode == BgPopulationMode::rush );
			continue;
		}
		if( objective_match ){
			if( objective && ( !defending || !check_distance_bl( shell, objective, 5 ) ) ){
				const int route = flag_post ? 2 : goal_side;
				bg_population_walk_route( *shell, hazards, side, match.routes[route], objective->x, objective->y, tierra || bossnia ? 1 : 0 );
			}
			continue;
		}
		if( ctf ){
			const int goal_side = match.flags[side].dropped ? side : enemy_side;
			const auto& flag = match.flags[goal_side];
			if( flag.carrier )
				bg_population_walk_route( *shell, hazards, side, match.routes[side], flag_home_x[side], flag_home_y );
			else
				bg_population_walk_route( *shell, hazards, side, match.routes[2 + goal_side], flag.x, flag.y );
			continue;
		}
		if( stone_control ){
			if( !escort )
				bg_population_walk_stones( match, *shell, hazards, side, false );
			continue;
		}
		if( inferno ){
			if( target )
				bg_population_walk_route( *shell, hazards, side, match.inferno_routes[shell->id], target->x, target->y, 1 );
			continue;
		}
		if( match.mode == BgPopulationMode::custom_pvp ){
			if( target )
				bg_population_walk( *shell, hazards, side, target->x, target->y );
			continue;
		}
		// Flank the two central obstacles on the route from the Flavius spawn points.
		if( shell->x < 80 && shell->y > 98 )
			bg_population_walk( *shell, hazards, side, 66, 94 );
		else if( shell->x > 110 && shell->y < 83 )
			bg_population_walk( *shell, hazards, side, 106, 65 );
		else if( target && distance_bl( shell, target ) > MAX_WALKPATH && ( shell->x < 87 || shell->x > 111 ) )
			bg_population_walk( *shell, hazards, side, 99, 90 );
		else if( target )
			bg_population_walk( *shell, hazards, side, target->x, target->y );
	}
}

TIMER_FUNC( bg_population_tick ){
	for( auto it = bg_population_matches.begin(); it != bg_population_matches.end(); ){
		auto current = it++;
		auto& match = current->second;
		const auto a = util::umap_find( bg_team_db, match.teams[0] );
		const auto b = util::umap_find( bg_team_db, match.teams[1] );
		const auto has_humans = []( const s_battleground_data& team ){
			return std::any_of( team.members.begin(), team.members.end(), []( const auto& member ){
				return member.sd && member.sd->fd > 0 && session_isActive( member.sd->fd );
			} );
		};
		if( a && b && ( has_humans( *a ) || has_humans( *b ) ) ){
			if( match.fighting )
				bg_population_fight( match, tick );
			continue;
		}

		// Death callbacks can finish a match inside combat. Release its shells from the timer.
		const char* end_event = a && b && !match.finishing ? bg_population_empty_event( match ) : nullptr;
		const uint16 reserved_map = match.mode == BgPopulationMode::custom_emperium ? map_id2index( match.map ) : 0;
		population_engine_bg_stop( match.map, match.shells );
		bg_population_matches.erase( current );
		if( end_event )
			npc_event_do( end_event );
		if( reserved_map )
			bg_reserved_maps.erase( reserved_map );
	}
	return 0;
}
} // namespace

bool bg_population_fill( BgPopulationMode mode, int16 map, int32 team_a, int32 team_b, int32 size_a, int32 size_b,
	int32 min_base_level, int32 max_base_level ){
	if( mode == BgPopulationMode::none || team_a == team_b || map < 0 || bg_population_matches.count( map ) )
		return false;
	const auto a = util::umap_find( bg_team_db, team_a );
	const auto b = util::umap_find( bg_team_db, team_b );
	const bool emperium = mode == BgPopulationMode::custom_emperium;
	if( !a || !b || ( ( emperium || mode == BgPopulationMode::custom_pvp ) && ( a->members.empty() || b->members.empty() ) ) )
		return false;
	const int32 count_a = static_cast<int32>( a->members.size() );
	const int32 count_b = static_cast<int32>( b->members.size() );
	if( count_a > size_a || count_b > size_b )
		return false;
	// Custom Emperium can still run its normal human match with Population switched off.
	const bool fill = !emperium || population_engine_is_running();
	const int32 slots_a = fill ? size_a - count_a : 0;
	const int32 slots_b = fill ? size_b - count_b : 0;
	const uint16 reserved_map = emperium ? map_getmapdata( map )->index : 0;
	if( reserved_map && !bg_reserved_maps.insert( reserved_map ).second )
		return false;

	BgPopulationMatch match;
	match.map = map;
	match.mode = mode;
	match.teams = { team_a, team_b };
	match.flags[0].x = flag_home_x[0];
	match.flags[1].x = flag_home_x[1];
	if( mode == BgPopulationMode::double_inferno ){
		for( std::size_t index = 0; index < match.inferno_totems.size(); ++index ){
			const auto* npc = npc_name2id( bg_population_inferno_totem_names[index] );
			if( !npc || npc->m != map || npc->subtype != NPCTYPE_SCRIPT )
				return false;
			match.inferno_totems[index] = npc->id;
		}
	}
	if( mode == BgPopulationMode::domination ){
		for( std::size_t index = 0; index < match.domination_bases.size(); ++index ){
			const auto* npc = npc_name2id( bg_population_domination_base_names[index] );
			if( !npc || npc->m != map )
				return false;
			match.domination_bases[index].x = npc->x;
			match.domination_bases[index].y = npc->y;
		}
	}
	if( mode == BgPopulationMode::stone_control ){
		for( std::size_t side = 0; side < match.stone_points.size(); ++side ){
			for( std::size_t slot = 0; slot < bg_population_stone_count; ++slot ){
				const auto name = ( side == 0 ? "gsp" : "csp" ) + std::to_string( slot + 1 );
				const auto* npc = npc_name2id( name.c_str() );
				if( !npc || npc->m != map )
					return false;
				auto& point = match.stone_points[side][slot];
				point.x = npc->x;
				point.y = npc->y;
			}
		}
	}
	// Thanatos requires elemental attacks. Use a configured caster when filling Bossnia.
	const bool prefer_caster = mode == BgPopulationMode::bossnia;
	if( !population_engine_bg_spawn( map, team_a, a->cemetery.x, a->cemetery.y, slots_a, match.shells, min_base_level, max_base_level, prefer_caster ) ||
		!population_engine_bg_spawn( map, team_b, b->cemetery.x, b->cemetery.y, slots_b, match.shells, min_base_level, max_base_level, prefer_caster ) ){
		population_engine_bg_stop( map, match.shells );
		if( reserved_map )
			bg_reserved_maps.erase( reserved_map );
		return false;
	}
	if( !match.shells.empty() || mode == BgPopulationMode::custom_pvp || emperium )
		bg_population_matches.emplace( map, std::move( match ) );
	return true;
}

void bg_population_phase( int32 team, bool active, bool finishing ){
	auto* match = bg_population_match_for_team( team );
	if( !match )
		return;
	match->fighting = active;
	match->finishing = finishing;
	if( !active ){
		for( const int32 id : match->shells ){
			auto* sd = map_id2sd( id );
			if( !sd || !sd->pop.bg_fighter || sd->m != match->map )
				continue;
			unit_stop_attack( sd );
			unit_stop_walking( sd, USW_FIXPOS | USW_RELEASE_TARGET );
			unit_skillcastcancel( sd, 0 );
		}
	}
}

void bg_population_flag( int32 team, int32 status, int32 carrier, int16 x, int16 y ){
	auto* match = bg_population_match_for_team( team );
	if( !match || match->mode != BgPopulationMode::ctf )
		return;
	const int side = team == match->teams[0] ? 0 : 1;
	match->flags[side] = { x, y, status == 2 ? carrier : 0, status == 1 };
}

void bg_population_stone( int32 team, int32 stone, int32 owner, int32 carrier, int16 x, int16 y ){
	auto* match = bg_population_match_for_team( team );
	if( !match || match->mode != BgPopulationMode::stone_control ||
		stone < 1 || stone > static_cast<int32>( match->stones.size() ) )
		return;
	if( owner && owner != match->teams[0] && owner != match->teams[1] )
		return;
	auto& state = match->stones[stone - 1];
	state.owner = owner;
	state.carrier = carrier;
	state.x = x;
	state.y = y;
}

void bg_population_domination( int32 team, int32 base, int32 owner, int32 count_a, int32 count_b ){
	auto* match = bg_population_match_for_team( team );
	if( !match || match->mode != BgPopulationMode::domination || base < 0 ||
		base >= static_cast<int32>( match->domination_bases.size() ) || owner < 0 || owner > 2 )
		return;
	auto& point = match->domination_bases[base];
	point.owner = owner;
	point.occupants = { count_a, count_b };
}

bool bg_population_objectives( int32 team, int32 objective_a, int32 objective_b, const BgPopulationGuardians& guardians ){
	auto* match = bg_population_match_for_team( team );
	if( !match || ( match->mode != BgPopulationMode::custom_emperium && match->mode != BgPopulationMode::tierra &&
		match->mode != BgPopulationMode::flavius ) )
		return false;
	const std::array<int32, 2> objectives{ objective_a, objective_b };
	for( std::size_t side = 0; side < objectives.size(); ++side ){
		const auto* md = map_id2md( objectives[side] );
		if( !md || md->m != match->map || md->bg_id != match->teams[side] )
			return false;
		if( match->mode == BgPopulationMode::flavius ){
			for( const auto id : guardians[side] ){
				const auto* guardian = map_id2md( id );
				if( !guardian || guardian->mob_id != 1949 || guardian->m != match->map || guardian->bg_id != match->teams[side] )
					return false;
			}
		}
	}
	match->objectives = objectives;
	if( match->mode == BgPopulationMode::flavius )
		match->guardians = guardians;
	match->routes = {};
	return true;
}

bool bg_population_bossnia( int32 team, int32 flag, int32 guardian_a, int32 guardian_b ){
	auto* match = bg_population_match_for_team( team );
	if( !match || match->mode != BgPopulationMode::bossnia )
		return false;
	const auto* banner = map_id2md( flag );
	if( !banner || banner->m != match->map || banner->mob_id < 20403 || banner->mob_id > 20405 ||
		( banner->bg_id && banner->bg_id != match->teams[0] && banner->bg_id != match->teams[1] ) )
		return false;
	const std::array<int32, 2> guardians{ guardian_a, guardian_b };
	for( std::size_t side = 0; side < guardians.size(); ++side ){
		const auto* guardian = map_id2md( guardians[side] );
		if( !guardian || guardian->m != match->map || guardian->bg_id != match->teams[side] ||
			guardian->mob_id < 21406 || guardian->mob_id > 21408 )
			return false;
	}
	match->bossnia_flag = flag;
	match->objectives = guardians;
	match->routes = {};
	return true;
}

void bg_population_castle( int32 team, int32 defender, int32 stage ){
	auto* match = bg_population_match_for_team( team );
	if( !match || !bg_population_castle_mode( match->mode ) || stage < 0 || stage > 4 ||
		( defender && defender != match->teams[0] && defender != match->teams[1] ) )
		return;
	match->castle_defender = defender;
	match->castle_stage = stage;
	match->castle_routes.clear();
}

bool bg_population_guardian_target( const map_session_data& fighter, const mob_data& guardian ){
	if( !fighter.pop.bg_fighter || fighter.m != guardian.m || !guardian.prev || status_isdead( guardian ) )
		return false;
	const auto* match = bg_population_match_for_team( fighter.bg_id );
	if( !match || !match->fighting || fighter.m != match->map )
		return false;
	const int side = fighter.bg_id == match->teams[0] ? 1 : 0;
	if( match->mode == BgPopulationMode::bossnia )
		return guardian.bg_id == match->teams[side] && match->objectives[side] == guardian.id && !guardian.ud.immune_attack;
	if( match->mode != BgPopulationMode::flavius )
		return false;
	const auto& guardians = match->guardians[side];
	return guardian.bg_id == match->teams[side] && std::find( guardians.begin(), guardians.end(), guardian.id ) != guardians.end();
}

bool bg_population_objective_event( map_session_data* player, const mob_data& objective ){
	if( !player || !player->pop.bg_fighter || player->m != objective.m )
		return false;
	const auto* match = bg_population_match_for_team( player->bg_id );
	if( !match || !match->fighting || match->map != objective.m )
		return false;
	const int enemy_side = player->bg_id == match->teams[0] ? 1 : 0;
	if( bg_population_castle_mode( match->mode ) && player->bg_id != match->castle_defender &&
		bg_population_castle_target( *match, objective ) ){
		if( match->mode == BgPopulationMode::rush )
			npc_event( player, objective.npc_event, 0 );
		else
			npc_event_do( objective.npc_event );
		return true;
	}
	if( match->mode == BgPopulationMode::bossnia && match->bossnia_flag == objective.id &&
		( !objective.bg_id || objective.bg_id == match->teams[enemy_side] ) ){
		// The flag controller needs the capturing member's team.
		npc_event( player, objective.npc_event, 0 );
		return true;
	}
	const auto& guardians = match->guardians[enemy_side];
	if( objective.bg_id != match->teams[enemy_side] || ( match->objectives[enemy_side] != objective.id &&
		std::find( guardians.begin(), guardians.end(), objective.id ) == guardians.end() ) )
		return false;

	npc_event_do( objective.npc_event );
	return true;
}

bool bg_population_single_life( const map_session_data& sd ){
	const auto* match = bg_population_match_for_team( sd.bg_id );
	return match && ( match->mode == BgPopulationMode::custom_pvp || ( sd.pop.bg_fighter && match->mode == BgPopulationMode::kvm ) );
}

static bool bg_population_has_match( int16 map ){
	return bg_population_matches.count( map ) != 0;
}

bool bg_population_can_fight( const block_list& source, const block_list& target ){
	const auto* attacker = BL_CAST( BL_PC, &source );
	const auto* victim = BL_CAST( BL_PC, &target );
	const int32 team = attacker && attacker->pop.bg_fighter ? attacker->bg_id :
		victim && victim->pop.bg_fighter ? victim->bg_id : 0;
	if( !team || &source == &target || ( attacker && victim && attacker->bg_id == victim->bg_id ) )
		return true;
	const auto* match = bg_population_match_for_team( team );
	return match && match->fighting;
}

void bg_population_on_death( map_session_data& victim, block_list* killer ){
	auto* source = killer ? battle_get_master( killer ) : nullptr;
	auto* attacker = BL_CAST( BL_PC, source );
	if( !attacker || !victim.bg_id || !attacker->bg_id || attacker->bg_id == victim.bg_id ||
		attacker->m != victim.m || ( !attacker->pop.bg_fighter && !victim.pop.bg_fighter ) )
		return;
	population_engine_match_death_chat( *attacker, victim, true );
	population_engine_match_death_chat( victim, *attacker, false );
}
