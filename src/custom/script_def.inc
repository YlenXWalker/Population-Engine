// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder

/**
 * Custom Script Commands
 * Place the definition of custom script commands in this file.
 * Format:
 *	BUILDIN_DEF(command_name,"parameters"),
 **/

//BUILDIN_DEF(example,""),

// Population / default ammo (skill require.ammo); see custom script.inc
BUILDIN_DEF(setarrow, "?"),
BUILDIN_DEF(setbullet, "?"),
BUILDIN_DEF(setkunai, "?"),

// Population engine arena
BUILDIN_DEF(population_arena_check, "i"),
BUILDIN_DEF(population_arena_register, "ir"),
BUILDIN_DEF(population_arena_cancel, ""),
BUILDIN_DEF(population_arena_start, "si?????"),
BUILDIN_DEF(population_arena_stop,  "s"),
BUILDIN_DEF(population_arena_jobs,  ""),
BUILDIN_DEF(population_arena_position, "sii"),
BUILDIN_DEF(population_arena_result, "si"),

// Population companions & hangout placement
BUILDIN_DEF(population_companion_recruit, "i"),
BUILDIN_DEF(population_companion_dismiss, ""),
BUILDIN_DEF(population_companion_count, ""),
BUILDIN_DEF(population_hangout_spawn, "i"),

// Event Manager & Population event rounds
BUILDIN_DEF(worldevent_enabled, ""),
BUILDIN_DEF(worldevent_type, ""),
BUILDIN_DEF(worldevent_phase, ""),
BUILDIN_DEF(worldevent_admin, "ii"),
BUILDIN_DEF(worldevent_lms_start, ""),
BUILDIN_DEF(worldevent_population_dice, "i"),
BUILDIN_DEF(worldevent_population_score, ""),
BUILDIN_DEF(worldevent_population_alive, ""),
BUILDIN_DEF(worldevent_join, "i"),
BUILDIN_DEF(worldevent_arrived, ""),
BUILDIN_DEF(worldevent_reward, ""),
BUILDIN_DEF(worldevent_complete, ""),
BUILDIN_DEF(worldevent_delay, "i"),

// Population Battlegrounds
BUILDIN_DEF(bg_population_fill_pvp, "iii"),
BUILDIN_DEF(bg_population_fill_emperium, "iii"),
BUILDIN_DEF(bg_population_objectives, "iii????"),
BUILDIN_DEF2(bg_population_objectives, "bg_population_emperium", "iii"),
BUILDIN_DEF(bg_population_phase, "ii"),
BUILDIN_DEF(bg_population_flag, "iiiii"),
BUILDIN_DEF(bg_population_stone, "iiiiii"),
BUILDIN_DEF(bg_population_domination, "iiiii"),
BUILDIN_DEF(bg_population_bossnia, "iiii"),
BUILDIN_DEF(bg_population_castle, "iii"),
BUILDIN_DEF(bg_team_map, "i"),
BUILDIN_DEF(bg_population_fighter, ""),

// Population WoE & GvG Siege
BUILDIN_DEF(woe_se_castle_active, "s"),
BUILDIN_DEF(woe_se_population_attacker, "s"),
BUILDIN_DEF(woe_se_population_start, "si"),
BUILDIN_DEF(woe_population_start, "s"),
BUILDIN_DEF(woe_population_stop, "s"),
BUILDIN_DEF(population_siege_start, "siiiiiiii?"),
BUILDIN_DEF(population_siege_stop, "s"),
BUILDIN_DEF(population_siege_sponsor, ""),
BUILDIN_DEF(population_siege_fighter, ""),
