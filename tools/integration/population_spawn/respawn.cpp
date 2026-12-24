#include "test_common.hpp"

#define PE_PERF_SCOPE(name) ((void)0)
template<class... Args> void ShowDebug(const char*, Args...) {}
constexpr int INVALID_TIMER = -1, MF_TOWN = 1, CELL_CHKPASS = 1;
constexpr int CLR_RESPAWN = 1, CLR_OUTSIGHT = 2, SETPOS_OK = 0, SCO_FORCE = 1;
namespace PSF { constexpr int CombatActive = 1; }
enum class PopulationBehavior { Wander, Guard, Support, Social, Combat, Hangout, Vendor };
enum class PopulationCombatStartMode { AutoCombat };
struct PopulationEngine {};

struct map_session_data {
	int id = 100, m = 1, x = 41, y = 42;
	void* prev = this;
	bool dead = true;
	struct { int hp = 0, sp = 0, ap = 0, class_ = 0; char name[16] = "PvE Shell"; } status;
	struct { int hp = 0, sp = 0, ap = 0, max_hp = 100, max_sp = 30, max_ap = 5; } battle_status;
	struct { bool vending = false; } state;
	struct { int canmove_tick = 10, canact_tick = 10; } ud;
	struct {
		int respawn_timer = 7, arena_team = 0, spawn_map_id = 1, spawn_x = 40, spawn_y = 40;
		int flags = 0, behavior = static_cast<int>(PopulationBehavior::Combat);
		int target_id = 50, sticky_target_id = 60, last_cast_skill_id = 1;
		int last_damage_received = 5, last_attacked_tick = 12, last_skill_used_on_me = 2;
		int path_index = 1, path_last_calc_tick = 2, path_exec_fail_count = 1;
		bool arena_eliminated = false;
		uint64_t event_run = 0;
		std::vector<int> path, recently_cleared_targets, skill_next_use_tick, active_buffs;
		struct { std::vector<int> tracked_mobs; int last_scan = 10; } mob_tracker;
		struct { std::vector<int> cached_monsters, cached_items; int last_update = 10; } detection_cache;
		std::shared_ptr<PopulationEngine> profile_config;
	} pop;
} shell;
struct map_data {
	bool town = false, versus = false;
	void* cell = this;
	int index = 101;
	bool getMapFlag(int flag) const { return flag == MF_TOWN && town; }
} assigned_map;
struct {
	std::shared_ptr<PopulationEngine> find(int) { return nullptr; }
} database;

bool g_population_engine_running = true, has_cells = true, warp_allowed = true;
int attempts = 0, warps = 0, rescheduled = 0, combats = 0;
t_tick retry_tick = 0;
map_session_data* map_id2sd(int32 id) { return id == shell.id ? &shell : nullptr; }
bool population_engine_is_population_pc(int32 id) { return id == shell.id; }
bool pc_isdead(const map_session_data* sd) { return sd->dead; }
map_data* map_getmapdata(int mid) { return mid == 1 ? &assigned_map : nullptr; }
bool mapdata_flag_vs2(const map_data* md) { return md->versus; }
bool map_getcell(int, int, int, int) { return true; }
bool npc_check_areanpc(int, int, int16 x, int16, int) { return x == 43; }
bool map_search_freecell(void*, int, int16* x, int16* y, int, int, int) {
	++attempts;
	if (!has_cells)
		return false;
	*x = attempts == 1 ? 41 : (attempts == 2 ? 43 : 45);
	*y = 42;
	return true;
}
void unit_remove_map(map_session_data* sd, int) { sd->prev = nullptr; }
int pc_setpos(map_session_data* sd, int index, int16 x, int16 y, int) {
	++warps;
	if (!warp_allowed || index != assigned_map.index)
		return 1;
	sd->m = 1;
	sd->x = x;
	sd->y = y;
	sd->prev = sd;
	return SETPOS_OK;
}
void population_engine_shell_index_mark_dirty() {}
void status_calc_pc(map_session_data* sd, int) {
	sd->battle_status.hp = sd->status.hp;
	sd->battle_status.max_hp = 462;
}
void status_revive(map_session_data* sd, int hp, int, int) {
	if (sd->battle_status.hp == 0) {
		sd->battle_status.hp = sd->battle_status.max_hp * hp / 100;
		sd->dead = false;
	}
}
int add_timer(t_tick tick, int (*)(int32, t_tick, int32, intptr_t), int32, intptr_t) {
	++rescheduled;
	retry_tick = tick;
	return 17;
}
auto& population_engine_db_for_shell(map_session_data*) { return database; }
void population_engine_register_shell_chat_state(map_session_data*, PopulationEngine*) {}
void population_engine_register_shell_wander_state(map_session_data*) {}
void population_engine_combat_start_session(map_session_data*, PopulationCombatStartMode, int, int) { ++combats; }
void population_engine_start_shell_vendor(map_session_data*, PopulationEngine*) {}

// @production

void reset() {
	shell = {};
	shell.prev = &shell;
	assigned_map.town = false;
	has_cells = warp_allowed = true;
	attempts = warps = rescheduled = combats = 0;
}

int main() {
	reset();
	population_engine_respawn_shell_timer(6, 100, shell.id, 0);
	CHECK(!warps && shell.pop.respawn_timer == 7);
	population_engine_respawn_shell_timer(7, 100, shell.id, 0);
	CHECK(attempts == 3 && warps == 1);
	CHECK(shell.m == 1 && shell.x == 45 && shell.y == 42 && shell.prev);
	CHECK(!shell.dead && shell.battle_status.hp == 462 && shell.status.hp == 462);
	CHECK(shell.battle_status.sp == 30 && shell.status.sp == 30);
	CHECK(shell.pop.respawn_timer == INVALID_TIMER && shell.pop.target_id == 0 && combats == 1);

	reset();
	has_cells = false;
	population_engine_respawn_shell_timer(7, 100, shell.id, 0);
	CHECK(!warps && shell.prev && shell.dead && rescheduled == 1 && retry_tick == 1100);
	has_cells = true;
	population_engine_respawn_shell_timer(17, 1100, shell.id, 0);
	CHECK(warps == 1 && !shell.dead && shell.battle_status.hp == 462);

	reset();
	warp_allowed = false;
	population_engine_respawn_shell_timer(7, 100, shell.id, 0);
	CHECK(warps == 1 && !combats && rescheduled == 1 && shell.dead);

	reset();
	shell.pop.arena_team = 1;
	population_engine_respawn_shell_timer(7, 100, shell.id, 0);
	CHECK(!warps && !rescheduled && shell.dead);

	reset();
	shell.pop.event_run = 9;
	population_engine_respawn_shell_timer(7, 100, shell.id, 0);
	CHECK(!warps && !rescheduled && shell.dead);
	return 0;
}
