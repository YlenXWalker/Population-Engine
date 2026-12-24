// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder
//
// Population engine: main public API (implementation in population_engine.cpp).

#ifndef POPULATION_ENGINE_HPP
#define POPULATION_ENGINE_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

#include <common/cbasetypes.hpp>
#include <common/timer.hpp>

class map_session_data;

struct block_list;
struct mob_data;
struct PopulationEngine;

/// Equipment YAML row for `sd->status.class_`, else same row for engine base-job fallback.
const PopulationEngine *population_engine_resolve_equipment(uint16_t job_id);
/// Swordman/Mage/… first class for `job_id` (same mapping as population spawn fallback).
uint16_t population_engine_job_base_class(uint16_t job_id);

struct PopulationEngineConfig {
	uint32_t num_units = 0;
	int16_t map_id = 0;
	int spawn_x = 0;
	int spawn_y = 0;
	bool spread_units = true;
};

struct PopulationEngineStats {
	uint32_t total_created = 0;
	uint32_t active_units = 0;
	uint32_t errors = 0;
	std::vector<int32_t> unit_ids;
	// Runtime metrics (accumulated since last engine start / reset).
	uint32_t chat_lines_emitted = 0;  ///< Ambient + reply chat lines sent.
	uint32_t name_retries = 0;        ///< Blocklist retries across all spawns.
	uint32_t walk_failures = 0;       ///< unit_walktoxy failures in wander timer.
};

void do_init_population_engine();
/// Load population_names.yml and population_engine.yml. Call after do_init_itemdb and do_init_pc (job_db + item_db).
/// Starts autosummon / chat / wander timers per `conf/battle/population_engine.conf`.
void do_init_population_engine_load_databases();
void do_final_population_engine();
/// Reload db/population_engine.yml and db/population_chat.yml. Returns false if equipment YAML could not be read/parsed.
/// If out_entry_count is non-null, set to the number of job profiles after reload (0 if strict mode discarded all).
bool population_engine_reload_equipment(uint32_t *out_entry_count = nullptr);
bool population_engine_start(const PopulationEngineConfig &config, PopulationEngineStats &stats);
void population_engine_stop();
#ifdef INTEGRATION_TEST
/// Bounded fixture-only shells via the production spawn path; never built into releases.
size_t population_engine_test_spawn( int16 map_id, size_t count, int x, int y );
#endif
PopulationEngineStats population_engine_get_stats();
bool population_engine_is_running();
bool population_engine_is_population_pc(int32_t id);
/// Transient shells have no durable character, including before initial map registration.
bool population_engine_is_transient( const map_session_data& sd );
/// Complete a registered shell's local pc_setpos warp without a client LoadEndAck.
/// Initial unregistered spawns are left to population_engine_place_shell.
bool population_engine_complete_shell_warp(map_session_data* sd);
/// Returns true if the shell has PSF::Mortal set (will take damage; default is immortal).
bool population_engine_shell_is_mortal(const map_session_data *sd);
/// Called from pc_dead: ambient/companion shells respawn; arena shells are eliminated.
void population_engine_on_shell_death(map_session_data *sd);
/// Called from pc_damage whenever a population shell receives damage. Records gettick() and the
/// attacker id on sd->pop so reactive conditions (SelfTargeted, etc.) can detect non-mob attackers
/// (real PvP players, traps, etc.).
void population_engine_on_shell_damaged(map_session_data *sd, struct block_list *src);
/// Called after a population shell kills a real (non-shell) player. Shell may trash-talk.
void population_engine_on_shell_kills_player(map_session_data *killer_sd, map_session_data *victim_sd);
size_t population_engine_get_count();
/// Stop combat mode for a population shell (teardown hat effect, cleanup, set state=false).
/// Safe to call even if not in combat. Used by clif quit/restart paths.
void population_engine_combat_shell_stop(map_session_data *sd);
/// Whisper to a population PC: send one random chat line back to the sender (no fake-client packet).
void population_engine_on_whisper_to_population_pc(map_session_data *from_sd, map_session_data *bot_sd, const char *message);
/// Map chat: any population PC on the same map whose name appears in `message` (case-insensitive) may reply overhead.
void population_engine_on_global_chat_mention(map_session_data *from_sd, const char *message);

/// Arena PvP: spawn `shell_count` shells on `map_name` (must be a PvP map).
/// Shells target real (non-shell) players on the map so a player can observe AI behaviour.
/// Optional spawn_x/spawn_y set the team rally; 0 = deterministic starting lane.
/// map_search_freecell validates walkability so shells never appear on blocked cells.
/// Optional job_override forces every shell to use that JOB_ id (0 = use ArenaJobPool / built-in mix).
/// team_id: 1 = enemies, 2 = player allies. Owner binds both teams to one participant.
/// Returns total shells spawned (0 on error).
int  population_engine_arena_start(const char* map_name, int shell_count,
								   int spawn_x = 0, int spawn_y = 0,
								   uint16_t job_override = 0, int team_id = 1, uint32_t owner_char_id = 0);
/// Deterministic walkable, mutually visible starting positions for both teams.
bool population_engine_arena_rally(const char* map_name, int team_id, int16_t& x, int16_t& y);
/// Regroup/advance an arena shell. True means hold offensive movement this tick.
bool population_engine_arena_group_step(map_session_data* sd);
/// True for the real participant of an owned arena on their current map.
bool population_engine_arena_is_participant(const map_session_data* sd);
/// Arena fighters and Event Manager participants subject to single-life rules.
bool population_engine_is_single_life_fighter(const map_session_data* sd);
bool population_engine_arena_player_on_team(const map_session_data& sd, uint32_t owner_char_id);
const char* population_engine_arena_check(const map_session_data& leader, int size);
const char* population_engine_arena_register(map_session_data& leader, const std::vector<uint16_t>& jobs);
bool population_engine_arena_cancel(const map_session_data& leader);
bool population_engine_arena_is_private(int32 instance_id);
bool population_engine_arena_can_enter(const map_session_data& sd, int32 instance_id);
bool population_engine_arena_is_closing(int32 instance_id);
bool population_engine_arena_restore_instance_flags(int32 instance_id);
void population_engine_arena_on_instance_destroy(int32 instance_id);
/// Owned match state: 0=running, 1=victory, -1=defeat/left room, -2=invalid/no match.
int population_engine_arena_result(const char* map_name, uint32_t owner_char_id);
/// Arena PvP: release all arena shells on `map_name`.
void population_engine_arena_stop(const char* map_name);

/// Allocate transient shells for the event controller. The caller releases any partial roster.
bool population_engine_lms_spawn(int16 map_id, uint64 run, int count, std::vector<int32>& shells);
bool population_engine_event_spawn(int16 map_id, uint64 run, int count, int16 x, int16 y, std::vector<int32>& shells);
void population_engine_event_stop(uint64 run, const std::vector<int32>& shells);

/// Run the LMS fighter's skill rotation before choosing to walk or attack.
bool population_engine_lms_cast_skill(map_session_data& shell, block_list* target);
int32 population_engine_bg_magic_range(const map_session_data& shell);
bool population_engine_bg_cast_magic(map_session_data& shell, block_list* target, t_tick tick);
bool population_engine_bg_support_skill(map_session_data& shell, t_tick tick);
void population_engine_match_death_chat(map_session_data& shell, const map_session_data& opponent, bool won);
bool population_engine_bg_spawn(int16 map_id, int32 team_id, int16 x, int16 y, int count,
	std::vector<int32>& shells, int32 min_base_level, int32 max_base_level, bool prefer_caster = false);
void population_engine_bg_stop(int16 map_id, const std::vector<int32>& shells);

/// Explicit, bounded GvG and WoE pilot controlled by a local script.
constexpr int32 population_siege_default_duration_seconds = 300;
struct PopulationSiegePortal {
	int16 x = 0;
	int16 y = 0;
	int16 destination_x = 0;
	int16 destination_y = 0;
};
bool population_siege_start(int16 map, int32 attacker, int32 defender, int16 entrance_x, int16 entrance_y,
	int16 room_x, int16 room_y, int16 lane_x, int16 lane_y, int32 duration_seconds, PopulationSiegePortal script_portal = {});
bool population_siege_stop(int16 map);
int32 population_siege_sponsor_guild(int16 map, int32 guild);
bool population_siege_can_target(const block_list& source, const block_list& target);
bool population_siege_recall_target(const map_session_data& captain, const map_session_data& member);
bool population_siege_finish_recall(map_session_data& captain, uint16 skill_level);
bool population_siege_objective_event(const map_session_data* player, const mob_data& mob);
void population_siege_on_death(map_session_data& victim, block_list* killer);

/// Arena PvP: returns the job-id pool used by population_engine_arena_start when
/// no explicit job_override is supplied. The pool is auto-derived from
/// db/population_pvp.yml entries (one entry per Profile.Jobs row).
std::vector<uint16_t> population_engine_arena_job_pool();

struct party;
int population_engine_companion_recruit(map_session_data* owner, uint16_t job_id);
int population_engine_companion_dismiss(map_session_data* owner);
int population_engine_companion_count(const map_session_data* owner);
void population_engine_companion_on_load(const map_session_data& owner);
void population_engine_companion_on_party_leave(map_session_data& owner, int32 party_id);
void population_engine_restore_party(struct party* incoming);
int population_engine_hangout_spawn(map_session_data* owner, uint16_t job_id);
/// Arena PvP: classify the relation between two block_list entities so that
/// `battle_check_target` can treat ally shells (team 2) as friendly to the
/// real player on the same map and to each other, and enemy shells (team 1)
/// as hostile to both. Returns:
///    +1 = allies (force BCT_PARTY, strip BCT_ENEMY)
///    -1 = enemies (force BCT_ENEMY)
///     0 = no opinion (caller falls through to normal party/guild logic)
/// Implementation lives in population_engine.cpp.
int population_engine_arena_relation(const block_list *s_bl, const block_list *t_bl);

/// Arena PvP: PC-only friendly check used by the population shell's own ally
/// target finder. Returns true when both PCs share the same effective arena
/// team on the same map (real player implicitly team 2). This is the standalone
/// hook used by the population engine's support behaviour — it does NOT touch
/// the autosupport subsystem.
bool population_engine_arena_is_ally(const map_session_data *a, const map_session_data *b);

// Main-thread cleanup shared by the combat and wander timer callbacks.
void population_engine_cleanup_stale_shells( t_tick tick );

#endif /* POPULATION_ENGINE_HPP */
