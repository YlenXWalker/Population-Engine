// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder

// Private movement, cast reactions and target selection for Population fighters in Battlegrounds.
struct BgPopulationCastArea {
	int16 x = 0, y = 0;
	int32 radius = 0;

	bool covers( int cell_x, int cell_y ) const {
		return radius > 0 && std::max( std::abs( cell_x - x ), std::abs( cell_y - y ) ) <= radius;
	}
};

struct BgPopulationHazards {
	int width;
	int height;
	std::array<int32, 2> teams;
	std::array<std::vector<uint8>, 2> danger;
	BgPopulationCastArea incoming{};

	bool covers( int side, int x, int y ) const {
		return incoming.covers( x, y ) || ( !danger[side].empty() && x >= 0 && x < width && y >= 0 &&
			y < height && danger[side][y * width + x] != 0 );
	}
};

bool bg_population_harmful_field( uint16 skill ){
	switch( skill ){
		case MG_FIREWALL:
		case WZ_METEOR:
		case WZ_VERMILION:
		case WZ_STORMGUST:
		case WZ_QUAGMIRE:
		case AM_DEMONSTRATION:
		case NJ_KAENSIN:
			return true;
		default:
			return false;
	}
}

int32 bg_population_collect_hazard( block_list* bl, va_list ap ){
	auto& hazards = *va_arg( ap, BgPopulationHazards* );
	const auto* unit = BL_CAST( BL_SKILL, bl );
	if( !unit || !unit->alive || unit->hidden || unit->range < 0 || !unit->group )
		return 0;
	const auto& group = *unit->group;
	if( !( group.bl_flag & BL_PC ) || !( group.target_flag & BCT_ENEMY ) ||
		!bg_population_harmful_field( group.skill_id ) )
		return 0;

	const int side = group.bg_id == hazards.teams[0] ? 1 : 0;
	if( group.bg_id != hazards.teams[1 - side] )
		return 0;
	auto& cells = hazards.danger[side];
	if( cells.empty() )
		cells.resize( hazards.width * hazards.height );
	for( int y = std::max( 0, unit->y - unit->range ); y <= std::min( hazards.height - 1, unit->y + unit->range ); ++y ){
		for( int x = std::max( 0, unit->x - unit->range ); x <= std::min( hazards.width - 1, unit->x + unit->range ); ++x ){
			if( check_distance_xy( unit->x, unit->y, x, y, unit->range ) )
				cells[y * hazards.width + x] = 1;
		}
	}
	return 1;
}

bool bg_population_safe_path( const map_session_data& sd, const BgPopulationHazards& hazards, int side,
	const walkpath_data& path ){
	int x = sd.x, y = sd.y;
	bool leaving = hazards.covers( side, x, y );
	for( std::size_t step = path.path_pos; step < path.path_len; ++step ){
		const auto dir = path.path[step];
		x += dirx[dir];
		y += diry[dir];
		if( !hazards.covers( side, x, y ) )
			leaving = false;
		else if( !leaving )
			return false;
	}
	return !leaving;
}

bool bg_population_safe_walk( map_session_data& sd, const BgPopulationHazards& hazards, int side, int16 x, int16 y ){
	if( hazards.danger[side].empty() && !hazards.incoming.radius )
		return unit_walktoxy( &sd, x, y, 0 );
	walkpath_data path{};
	return !hazards.covers( side, x, y ) &&
		path_search( &path, sd.m, sd.x, sd.y, x, y, 0, CELL_CHKNOPASS ) &&
		bg_population_safe_path( sd, hazards, side, path ) && unit_walktoxy( &sd, x, y, 0 );
}

bool bg_population_reposition( map_session_data& sd, const BgPopulationHazards& hazards, int side,
	const map_session_data* threat = nullptr, const map_session_data* ally = nullptr ){
	if( !unit_can_move( &sd ) )
		return false;
	const int gap = threat ? distance_bl( &sd, threat ) : 0;
	int best = INT_MIN;
	int16 best_x = sd.x, best_y = sd.y;
	const int limit = threat ? 4 : 6;
	// Search nearby cells for a short escape or a safer position beside a teammate.
	for( int dy = -limit; dy <= limit; ++dy ){
		for( int dx = -limit; dx <= limit; ++dx ){
			const int16 x = sd.x + dx, y = sd.y + dy;
			if( ( !dx && !dy ) || hazards.covers( side, x, y ) || map_getcell( sd.m, x, y, CELL_CHKNOPASS ) )
				continue;
			const int new_gap = threat ? distance_blxy( threat, x, y ) : 0;
			if( threat && new_gap <= gap )
				continue;
			const int steps = std::abs( dx ) + std::abs( dy );
			const int ally_distance = ally ? distance_blxy( ally, x, y ) : 0;
			const int score = 4 * new_gap - 2 * ally_distance - steps;
			if( score <= best )
				continue;
			walkpath_data path{};
			if( path_search( &path, sd.m, sd.x, sd.y, x, y, 0, CELL_CHKNOPASS ) &&
				bg_population_safe_path( sd, hazards, side, path ) ){
				best = score;
				best_x = x;
				best_y = y;
			}
		}
	}
	if( best == INT_MIN )
		return false;
	unit_stop_attack( &sd );
	return unit_walktoxy( &sd, best_x, best_y, 0 );
}

struct BgPopulationEngagement {
	map_session_data* target = nullptr;
	map_session_data* closest_enemy = nullptr;
	const map_session_data* support = nullptr;
	const map_session_data* frontline = nullptr;
	int distance_to_enemy = INT_MAX;
	int allies = 0;
	int enemies = 0;
};

bool bg_population_combat_ready( const map_session_data* sd, int16 map ){
	return sd && sd->m == map && sd->prev && !sd->state.warping && !pc_isdead( sd );
}

BgPopulationEngagement bg_population_engagement( map_session_data& shell, int32 enemy_team, int32 range, bool respect_visibility,
	const block_list* defended_objective, int32 home_guard, const block_list* assault_objective ){
	BgPopulationEngagement result;
	const auto role = static_cast<PopulationRoleType>( shell.pop.role );
	int target_score = INT_MAX;
	int support_distance = AREA_SIZE + 1;
	int frontline_distance = AREA_SIZE + 1;
	const int32 objective_distance = assault_objective ? distance_bl( &shell, assault_objective ) : 0;
	const map_session_data* protected_ally = nullptr;
	int protection_priority = 60;
	for( const auto& member : bg_team_db.at( shell.bg_id )->members ){
		const auto* ally = member.sd;
		if( ally == &shell || !bg_population_combat_ready( ally, shell.m ) )
			continue;
		const int gap = distance_bl( &shell, ally );
		if( gap <= 8 )
			++result.allies;
		if( gap < support_distance ){
			result.support = ally;
			support_distance = gap;
		}
		const auto ally_role = static_cast<PopulationRoleType>( ally->pop.role );
		if( ally_role != PopulationRoleType::Support && ally->id != home_guard && gap < frontline_distance &&
			( !assault_objective || distance_bl( ally, assault_objective ) < objective_distance ) ){
			result.frontline = ally;
			frontline_distance = gap;
		}
		if( role == PopulationRoleType::Tank && gap <= 8 ){
			const auto& status = ally->battle_status;
			const int hp = static_cast<int>( static_cast<uint64>( status.hp ) * 100 /
				std::max<uint32>( status.max_hp, 1 ) );
			const int priority = hp - ( ally_role == PopulationRoleType::Support ? 45 : 0 );
			if( priority < protection_priority ){
				protected_ally = ally;
				protection_priority = priority;
			}
		}
	}
	for( const auto& member : bg_team_db.at( enemy_team )->members ){
		auto* enemy = member.sd;
		if( !bg_population_combat_ready( enemy, shell.m ) ||
			( defended_objective && !check_distance_bl( defended_objective, enemy, 10 ) ) )
			continue;
		const int gap = distance_bl( &shell, enemy );
		// Keep distant opponents for navigation and exclude concealed opponents from combat.
		if( respect_visibility && check_distance_bl( &shell, enemy, AREA_SIZE ) && !status_check_visibility( &shell, enemy, true ) )
			continue;
		if( gap <= 8 )
			++result.enemies;
		if( gap < result.distance_to_enemy ){
			result.closest_enemy = enemy;
			result.distance_to_enemy = gap;
		}
		// Prefer a weakened foe at similar distance, provided terrain permits the attack.
		const auto& status = enemy->battle_status;
		const int hp_weight = static_cast<int>( static_cast<uint64>( status.hp ) * 8 /
			std::max<uint32>( status.max_hp, 1 ) );
		const bool threatening_ally = protected_ally && gap <= 9 && distance_bl( protected_ally, enemy ) <= 4;
		const int score = gap * 4 + hp_weight - ( threatening_ally ? 24 : 0 );
		if( score < target_score && gap <= MAX_WALKPATH &&
			( battle_check_range( &shell, enemy, range ) ||
				unit_can_reach_bl( &shell, enemy, gap + 1, 0, nullptr, nullptr ) ) ){
			result.target = enemy;
			target_score = score;
		}
	}
	if( !result.target )
		result.target = result.closest_enemy;
	return result;
}

bool bg_population_react_to_cast( map_session_data& shell, BgPopulationMatch& match, BgPopulationHazards& hazards,
	int side, bool carrier, bool skill_only, t_tick tick ){
	const map_session_data* caster = nullptr;
	BgPopulationCastArea incoming;
	for( const auto& member : bg_team_db.at( match.teams[1 - side] )->members ){
		const auto* enemy = member.sd;
		if( !bg_population_combat_ready( enemy, shell.m ) || enemy->ud.skilltimer == INVALID_TIMER ||
			!enemy->ud.skill_id || !status_check_visibility( &shell, enemy, true ) ||
			!battle_check_range( &shell, enemy, AREA_SIZE ) )
			continue;
		const auto& cast = enemy->ud;
		const int inf = skill_get_inf( cast.skill_id );
		if( inf & INF_GROUND_SKILL ){
			if( !bg_population_harmful_field( cast.skill_id ) )
				continue;
			const auto skill = skill_db.find( cast.skill_id );
			const auto level_index = std::clamp<int>( cast.skill_lv, 1, MAX_SKILL_LEVEL ) - 1;
			const int layout = skill ? std::max( 0, skill->unit_layout_type[level_index] ) : 0;
			const int radius = std::clamp( std::max( skill_get_splash( cast.skill_id, cast.skill_lv ),
				skill_get_unit_range( cast.skill_id, cast.skill_lv ) + layout ), 1, 5 );
			const BgPopulationCastArea area{ cast.skillx, cast.skilly, radius };
			if( std::max( std::abs( shell.x - area.x ), std::abs( shell.y - area.y ) ) > radius + 4 )
				continue;
			caster = enemy;
			incoming = area;
			if( area.covers( shell.x, shell.y ) )
				break;
		}
		if( !carrier && !caster && ( inf & INF_ATTACK_SKILL ) ){
			const auto* victim = map_id2sd( cast.skilltarget );
			if( victim && victim->m == shell.m && victim->bg_id == shell.bg_id )
				caster = enemy;
		}
	}

	auto& reaction = match.cast_reactions[shell.id];
	if( !caster ){
		reaction = {};
		return false;
	}
	const auto& cast = caster->ud;
	if( reaction.caster != caster->id || reaction.timer != cast.skilltimer )
		reaction = { caster->id, cast.skilltimer, tick };
	if( tick - reaction.seen < 250 )
		return false;

	if( incoming.radius ){
		hazards.incoming = incoming;
		const bool walking = unit_is_walking( &shell );
		const bool safe_path = walking && bg_population_safe_path( shell, hazards, side, shell.ud.walkpath );
		if( incoming.covers( shell.x, shell.y ) ){
			if( ( reaction.evading && safe_path ) || bg_population_reposition( shell, hazards, side, caster ) ||
				bg_population_reposition( shell, hazards, side ) ){
				reaction.evading = true;
				return true;
			}
		}else if( walking && !safe_path ){
			unit_stop_walking( &shell, USW_FIXPOS | USW_RELEASE_TARGET );
		}
	}

	if( carrier || reaction.acted || shell.ud.skilltimer != INVALID_TIMER ||
		( shell.ud.stepaction && shell.ud.stepskill_id != 0 ) )
		return false;

	// Spell Breaker and damage can interrupt casts through their ordinary rules.
	const auto level = pc_checkskill( &shell, SA_SPELLBREAKER );
	if( level && battle_config.population_engine_shell_attackskill && !( shell.pop.flags & PSF::AttackOnly ) &&
		battle_check_range( &shell, caster, skill_get_range2( &shell, SA_SPELLBREAKER, level, true ) ) &&
		unit_skilluse_id( &shell, caster->id, SA_SPELLBREAKER, level ) ){
		reaction.acted = true;
		return true;
	}
	if( !skill_only && cast.state.skillcastcancel && battle_check_range( &shell, caster, status_get_range( &shell ) ) ){
		unit_attack( &shell, caster->id, 1 );
		reaction.acted = true;
		return true;
	}
	return false;
}
