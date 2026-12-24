// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder

/**
 * Custom Script Commands
 * Place the body of custom script commands in this file.
 * Format:
 *	BUILDIN_FUNC(command_name)
 *	{
 *		<code>;
 *	}
 **/

//BUILDIN_FUNC(example)
//{
//	ShowInfo("buildin_example: It works!\n");
//	script_pushint(st,1);
//	return 0;
//}

/*==========================================
 * Population / default ammo equip (skill require.ammo support)
 *------------------------------------------*/

/// Right-hand weapon subtype (mmo_charstatus.weapon may still be a stale item id on some spawn paths).
static enum weapon_type script_handr_weapon_subtype(map_session_data *sd)
{
	nullpo_retr(W_FIST, sd);
	pc_setinventorydata(*sd);
	pc_calcweapontype(sd);
	const int16 idx = sd->equip_index[EQI_HAND_R];
	if (idx >= 0 && sd->inventory_data[idx] && sd->inventory_data[idx]->type == IT_WEAPON)
		return (enum weapon_type)sd->inventory_data[idx]->subtype;
	if (sd->weapontype1 != W_FIST)
		return (enum weapon_type)sd->weapontype1;
	return W_FIST;
}
static t_itemid script_find_first_ammo_item(map_session_data* sd, enum e_ammo_type ammo_subtype)
{
	t_itemid selected = 0;
	int selected_weight = INT_MAX;
	for (const auto& it : item_db) {
		std::shared_ptr<item_data> id = it.second;
		if (!id || id->nameid == UNKNOWN_ITEM_ID)
			continue;
		if (id->type == IT_AMMO && id->subtype == ammo_subtype && (id->equip & EQP_AMMO) &&
			pc_isequip_item(sd, id.get()) == ITEM_EQUIP_ACK_OK &&
			(id->weight < selected_weight || (id->weight == selected_weight && (!selected || id->nameid < selected)))) {
			selected = id->nameid;
			selected_weight = id->weight;
		}
	}
	return selected;
}

static bool script_give_equip_ammo(map_session_data *sd, const char *cmd, t_itemid ammo_id)
{
	nullpo_retr(false, sd);
	nullpo_retr(false, cmd);
	std::shared_ptr<item_data> aid = item_db.find(ammo_id);
	if (!aid || aid->type != IT_AMMO || !(aid->equip & EQP_AMMO)) {
		ShowWarning("%s: ammo item %u missing or has no equip flags (%s id=%d)\n",
			cmd, (unsigned)ammo_id, sd->status.name, sd->id);
		return false;
	}
	// Recalculation and repeated script calls must not add or re-equip an
	// already equipped stack: pc_equipitem deliberately rejects that request.
	for (int16 i = 0; i < MAX_INVENTORY; ++i) {
		const auto& slot = sd->inventory.u.items_inventory[i];
		if (slot.nameid != ammo_id || slot.amount <= 0)
			continue;
		if ((slot.equip & EQP_AMMO) && sd->equip_index[EQI_AMMO] == i)
			return true;
		if (slot.equip == 0)
			return pc_equipitem(sd, i, EQP_AMMO, false);
	}
	int amount = 500;
	if (aid->weight > 0) {
		const int available = sd->max_weight > sd->weight ? sd->max_weight - sd->weight : 0;
		amount = std::min(amount, available / static_cast<int>(aid->weight));
	}
	if (amount <= 0)
		return false;
	struct item tmp_item = {};
	tmp_item.nameid = ammo_id;
	tmp_item.amount = amount;
	tmp_item.identify = 1;
	tmp_item.equip = 0;
	enum e_additem_result ares = pc_additem(sd, &tmp_item, amount, LOG_TYPE_NONE, false);
	if (ares != ADDITEM_SUCCESS) {
		ShowWarning("%s: pc_additem ammo %u failed result=%d (%s id=%d max_w=%d cur_w=%d slots=%d)\n",
			cmd, (unsigned)ammo_id, (int)ares, sd->status.name, sd->id,
			sd->max_weight, sd->weight, sd->status.inventory_slots);
		return false;
	}
	for (int16 i = 0; i < MAX_INVENTORY; i++) {
		if (sd->inventory.u.items_inventory[i].nameid == ammo_id && sd->inventory.u.items_inventory[i].amount > 0) {
			if ((sd->inventory.u.items_inventory[i].equip & EQP_AMMO) && sd->equip_index[EQI_AMMO] == i)
				return true;
			if (!pc_equipitem(sd, i, aid->equip, false)) {
				ShowWarning("%s: pc_equipitem failed inv=%d ammo=%u (%s id=%d)\n",
					cmd, (int)i, (unsigned)ammo_id, sd->status.name, sd->id);
				return false;
			}
			return true;
		}
	}
	ShowWarning("%s: stack missing after additem ammo=%u (%s id=%d)\n", cmd, (unsigned)ammo_id, sd->status.name, sd->id);
	return false;
}

/// Equips default ammunition for ranged / huuma jobs so combat skills can pass ammo checks.
///
/// Many weapon skills use skill_db `Ammo` + `AmmoAmount` (validated in
/// skill_check_condition_castend: require.ammo vs EQI_AMMO item subtype and count).
///
/// setarrow {<char_id>};
BUILDIN_FUNC(setarrow)
{
	TBL_PC* sd;

	if (!script_charid2sd(2, sd))
		return SCRIPT_CMD_FAILURE;

	const enum weapon_type wt = script_handr_weapon_subtype(sd);

	if (wt != W_BOW && wt != W_MUSICAL && wt != W_WHIP)
		return SCRIPT_CMD_SUCCESS;

	t_itemid arrow_id = script_find_first_ammo_item(sd, AMMO_ARROW);
	if (arrow_id == 0)
		return SCRIPT_CMD_SUCCESS; // No legal arrow for this job/level/map.

	script_give_equip_ammo(sd, "setarrow", arrow_id);

	return SCRIPT_CMD_SUCCESS;
}

/// setbullet {<char_id>};
BUILDIN_FUNC(setbullet)
{
	TBL_PC* sd;

	if (!script_charid2sd(2, sd))
		return SCRIPT_CMD_FAILURE;

	const enum weapon_type wt = script_handr_weapon_subtype(sd);

	t_itemid ammo_id = 0;
	switch (wt) {
	case W_REVOLVER:
	case W_RIFLE:
	case W_GATLING:
		ammo_id = script_find_first_ammo_item(sd, AMMO_BULLET);
		break;
	case W_SHOTGUN:
		ammo_id = script_find_first_ammo_item(sd, AMMO_SHELL);
		break;
#ifndef RENEWAL
	case W_GRENADE:
		ammo_id = script_find_first_ammo_item(sd, AMMO_GRENADE);
		break;
#endif
	default:
		return SCRIPT_CMD_SUCCESS;
	}

	if (ammo_id == 0) {
		ShowWarning("setbullet: no ammo in item_db for weapon subtype %u (%s id=%d)\n", (unsigned)wt, sd->status.name, sd->id);
		return SCRIPT_CMD_SUCCESS;
	}

	script_give_equip_ammo(sd, "setbullet", ammo_id);

	return SCRIPT_CMD_SUCCESS;
}

/// setkunai {<char_id>};
BUILDIN_FUNC(setkunai)
{
	TBL_PC* sd;

	if (!script_charid2sd(2, sd))
		return SCRIPT_CMD_FAILURE;

	const enum weapon_type wt = script_handr_weapon_subtype(sd);

	if (wt != W_HUUMA)
		return SCRIPT_CMD_SUCCESS;

	t_itemid kunai_id = script_find_first_ammo_item(sd, AMMO_KUNAI);
	if (kunai_id == 0) {
		ShowWarning("setkunai: no AMMO_KUNAI with EQP_AMMO in item_db (%s id=%d)\n", sd->status.name, sd->id);
		return SCRIPT_CMD_SUCCESS;
	}

	script_give_equip_ammo(sd, "setkunai", kunai_id);

	return SCRIPT_CMD_SUCCESS;
}

/*==========================================
 * Population Engine Arena Commands
 * population_arena_start("<map>", <shell_count>{, <spawn_x>, <spawn_y>, <job>, <team>, <owner_char_id>})
 *   Spawns shell_count shells on <map> (must have PvP mode enabled).
 *   Shells target real (non-shell) players so a player can fight/observe AI behaviour.
 *   spawn_x/spawn_y = optional team rally (0 = deterministic opposing lane).
 *   Returns shells spawned or 0 on error.
 * population_arena_stop("<map>")
 *   Releases all arena shells on <map>.
 *------------------------------------------*/

BUILDIN_FUNC(population_arena_check)
{
	map_session_data* sd;
	if (!script_rid2sd(sd))
		return SCRIPT_CMD_FAILURE;
	script_pushstrcopy(st, population_engine_arena_check(*sd, script_getnum(st, 2)));
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_register)
{
	map_session_data* sd;
	if (!script_rid2sd(sd))
		return SCRIPT_CMD_FAILURE;
	const int size = script_getnum(st, 2);
	auto* data = script_getdata(st, 3);
	if (size < 1 || size > 10 || !data_isreference(data) || is_string_variable(reference_getname(data))) {
		script_pushstrcopy(st, "Invalid arena team or opponent selection.");
		return SCRIPT_CMD_SUCCESS;
	}
	const auto var = reference_getid(data);
	const auto first = reference_getindex(data);
	auto* ref = reference_getref(data);
	std::vector<uint16_t> jobs;
	jobs.reserve(size);
	for (int i = 0; i < size; ++i) {
		const auto job = get_val2_num(st, reference_uid(var, first + i), ref);
		if (job < 0 || job > UINT16_MAX) {
			script_pushstrcopy(st, "Invalid arena opponent job.");
			return SCRIPT_CMD_SUCCESS;
		}
		jobs.push_back(static_cast<uint16_t>(job));
	}
	script_pushstrcopy(st, population_engine_arena_register(*sd, jobs));
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_cancel)
{
	map_session_data* sd;
	if (!script_rid2sd(sd))
		return SCRIPT_CMD_FAILURE;
	script_pushint(st, population_engine_arena_cancel(*sd));
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_start)
{
	const char* map_name = script_getstr(st, 2);
	const int shell_count = script_getnum(st, 3);

	if (shell_count < 1 || shell_count > 25) {
		ShowError("buildin_population_arena_start: shell_count %d out of range [1,25].\n", shell_count);
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}

	const int sx = script_hasdata(st, 4) ? script_getnum(st, 4) : 0;
	const int sy = script_hasdata(st, 5) ? script_getnum(st, 5) : 0;
	const int job_arg = script_hasdata(st, 6) ? script_getnum(st, 6) : 0;
	if (job_arg < 0 || job_arg > 0xFFFF) {
		ShowError("buildin_population_arena_start: job_id %d out of range [0,65535].\n", job_arg);
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}
	// team_id: 1 = enemy shells (target real players), 2 = allied shells (target team-1 shells).
	const int team_arg = script_hasdata(st, 7) ? script_getnum(st, 7) : 1;
	const int owner_arg = script_hasdata(st, 8) ? script_getnum(st, 8) : 0;
	if ((team_arg != 1 && team_arg != 2) || owner_arg < 0) {
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}

	const int spawned = population_engine_arena_start(map_name, shell_count, sx, sy,
		static_cast<uint16_t>(job_arg), team_arg, static_cast<uint32_t>(owner_arg));
	script_pushint(st, spawned);
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_stop)
{
	const char* map_name = script_getstr(st, 2);
	population_engine_arena_stop(map_name);
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_result)
{
	const int owner = script_getnum(st, 3);
	script_pushint(st, owner > 0 ? population_engine_arena_result(script_getstr(st, 2), static_cast<uint32_t>(owner)) : -2);
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_arena_position)
{
	const int team = script_getnum(st, 3), axis = script_getnum(st, 4);
	int16 x = 0, y = 0;
	const bool ok = (axis == 0 || axis == 1) &&
		population_engine_arena_rally(script_getstr(st, 2), team, x, y);
	script_pushint(st, ok ? (axis == 0 ? x : y) : -1);
	return SCRIPT_CMD_SUCCESS;
}

/*==========================================
 * population_arena_jobs()
 *   Returns a CSV string of job IDs in the PvP arena pool
 *   (auto-derived from db/population_pvp.yml). Empty string if no
 *   pool is loaded. Use explode() + jobname() in script to render.
 *------------------------------------------*/
BUILDIN_FUNC(population_arena_jobs)
{
	const std::vector<uint16_t> pool = population_engine_arena_job_pool();
	std::string csv;
	csv.reserve(pool.size() * 6);
	for (size_t i = 0; i < pool.size(); ++i) {
		if (i != 0) csv.push_back(',');
		csv.append(std::to_string(static_cast<unsigned>(pool[i])));
	}
	script_pushstrcopy(st, csv.c_str());
	return SCRIPT_CMD_SUCCESS;
}

/*==========================================
 * Population companions and administrator hangout placement.
 *------------------------------------------*/
BUILDIN_FUNC(population_companion_recruit)
{
	map_session_data* sd;
	if (!script_rid2sd(sd)) {
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}
	const int job = script_getnum(st, 2);
	script_pushint(st, job > 0 && job <= UINT16_MAX ? population_engine_companion_recruit(sd, static_cast<uint16_t>(job)) : 0);
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_companion_dismiss)
{
	map_session_data* sd;
	if (!script_rid2sd(sd)) {
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}
	script_pushint(st, population_engine_companion_dismiss(sd));
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_companion_count)
{
	map_session_data* sd;
	if (!script_rid2sd(sd)) {
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}
	script_pushint(st, population_engine_companion_count(sd));
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC(population_hangout_spawn)
{
	map_session_data* sd;
	if (!script_rid2sd(sd)) {
		script_pushint(st, 0);
		return SCRIPT_CMD_FAILURE;
	}
	const int job = script_getnum(st, 2);
	// Placement is an administrator tool; ordinary players cannot populate maps.
	script_pushint(st, pc_get_group_level(sd) >= 99 && job > 0 && job <= UINT16_MAX ? population_engine_hangout_spawn(sd, static_cast<uint16_t>(job)) : 0);
	return SCRIPT_CMD_SUCCESS;
}

/*==========================================
 * Event Manager & Population Event Rounds
 *------------------------------------------*/
BUILDIN_FUNC( worldevent_enabled ) {
	script_pushint( st, chrif_event_enabled() );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_type ) {
	script_pushint( st, chrif_event_type() );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_phase ) {
	script_pushint( st, chrif_event_phase() );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_admin ) {
	map_session_data* sd = nullptr;
	script_rid2sd( sd );
	script_pushint(
		st, chrif_event_admin( sd, static_cast<uint16>( script_getnum( st, 2 ) ), script_getnum( st, 3 ) != 0 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_lms_start ) {
	chrif_event_lms_start( st->world_event_run );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_population_dice ) {
	chrif_event_population_dice( st->world_event_run, script_getnum( st, 2 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_population_score ) {
	script_pushint( st, chrif_event_population_score( st->world_event_run ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_population_alive ) {
	script_pushint( st, chrif_event_population_alive( st->world_event_run ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_join ) {
	map_session_data* sd = nullptr;
	script_rid2sd( sd );
	script_pushint( st, chrif_event_join( sd, static_cast<uint16>( script_getnum( st, 2 ) ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_arrived ) {
	map_session_data* sd = nullptr;
	script_rid2sd( sd );
	chrif_event_arrived( sd );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_reward ) {
	map_session_data* sd = nullptr;
	script_rid2sd( sd );
	script_pushint( st, chrif_event_reward( sd, st->world_event_run ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_complete ) {
	chrif_event_complete( st->world_event_run );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( worldevent_delay ) {
	int64 delay = script_getnum64( st, 2 );
#ifdef INTEGRATION_TEST
	if( chrif_event_enabled() && std::getenv( "RATHENA_INTEGRATION_TEST" ) )
		delay = std::max<int64>( 1, delay / 100 );
#endif
	script_pushint( st, delay );
	return SCRIPT_CMD_SUCCESS;
}

/*==========================================
 * Population Battlegrounds & WoE Siege
 *------------------------------------------*/
BUILDIN_FUNC( bg_population_fill_pvp ) {
	const int16 map = map_mapname2mapid( "guild_vs3" );
	const int32 size = script_getnum( st, 4 );
	script_pushint( st, size > 0 && size <= MAX_BG_MEMBERS &&
		bg_population_fill( BgPopulationMode::custom_pvp, map, script_getnum( st, 2 ), script_getnum( st, 3 ), size, size ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_fill_emperium ) {
	const int16 map = map_mapname2mapid( "bat_a01" );
	const int32 size = script_getnum( st, 4 );
	script_pushint( st, size > 0 && size <= MAX_BG_MEMBERS &&
		bg_population_fill( BgPopulationMode::custom_emperium, map, script_getnum( st, 2 ), script_getnum( st, 3 ), size, size ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_objectives ) {
	BgPopulationGuardians guardians{};
	if( script_hasdata( st, 5 ) ){
		if( !script_hasdata( st, 8 ) ){
			script_pushint( st, 0 );
			return SCRIPT_CMD_SUCCESS;
		}
		for( std::size_t side = 0; side < guardians.size(); ++side ){
			for( std::size_t i = 0; i < guardians[side].size(); ++i )
				guardians[side][i] = script_getnum( st, 5 + side * 2 + i );
		}
	}
	script_pushint( st, bg_population_objectives( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ), guardians ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_phase ) {
	const int32 phase = script_getnum( st, 3 );
	bg_population_phase( script_getnum( st, 2 ), phase == 1, phase == 2 );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_flag ) {
	bg_population_flag( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ),
		script_getnum( st, 5 ), script_getnum( st, 6 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_stone ) {
	bg_population_stone( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ),
		script_getnum( st, 5 ), script_getnum( st, 6 ), script_getnum( st, 7 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_domination ) {
	bg_population_domination( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ),
		script_getnum( st, 5 ), script_getnum( st, 6 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_bossnia ) {
	script_pushint( st, bg_population_bossnia( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ),
		script_getnum( st, 5 ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_castle ) {
	bg_population_castle( script_getnum( st, 2 ), script_getnum( st, 3 ), script_getnum( st, 4 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_team_map ) {
	const auto team = util::umap_find( bg_team_db, script_getnum( st, 2 ) );
	script_pushconststr( st, team && team->cemetery.map ? mapindex_id2name( team->cemetery.map ) : "" );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( bg_population_fighter ) {
	map_session_data* sd = nullptr;
	script_pushint( st, script_rid2sd( sd ) && sd->pop.bg_fighter );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( woe_se_castle_active ) {
	script_pushint( st, guild_woe_se_castle_active( script_getstr( st, 2 ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( woe_se_population_attacker ) {
	script_pushint( st, guild_woe_se_population_attacker( script_getstr( st, 2 ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( woe_se_population_start ) {
	script_pushint( st, guild_woe_se_population_start( script_getstr( st, 2 ), script_getnum( st, 3 ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( woe_population_start ) {
	guild_woe_population_start( script_getstr( st, 2 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( woe_population_stop ) {
	guild_woe_population_stop( script_getstr( st, 2 ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( population_siege_start ) {
	const int16 map = map_mapname2mapid( script_getstr( st, 2 ) );
	const int64 duration = script_hasdata( st, 11 ) ? script_getnum( st, 11 ) : population_siege_default_duration_seconds;
	script_pushint( st, duration > 0 && duration <= INT32_MAX &&
		population_siege_start( map, script_getnum( st, 3 ), script_getnum( st, 4 ),
		script_getnum( st, 5 ), script_getnum( st, 6 ), script_getnum( st, 7 ), script_getnum( st, 8 ),
		script_getnum( st, 9 ), script_getnum( st, 10 ), static_cast<int32>( duration ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( population_siege_stop ) {
	script_pushint( st, population_siege_stop( map_mapname2mapid( script_getstr( st, 2 ) ) ) );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( population_siege_sponsor ) {
	map_session_data* sd = nullptr;
	script_pushint( st, script_rid2sd( sd ) ? population_siege_sponsor_guild( sd->m, sd->status.guild_id ) : 0 );
	return SCRIPT_CMD_SUCCESS;
}

BUILDIN_FUNC( population_siege_fighter ) {
	map_session_data* sd = nullptr;
	script_pushint( st, script_rid2sd( sd ) && sd->pop.siege_fighter );
	return SCRIPT_CMD_SUCCESS;
}
