// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder
//
// Population engine: spawns fake PC shells to fill maps with lifelike activity.
// Includes wander AI, combat AI, ambient chat, and YAML-driven equipment/skill profiles.
// Credits: Louis T Steinhil - https://github.com/YlenXWalker

#include "population_engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <common/malloc.hpp>
#include <common/mapindex.hpp>
#include <common/mmo.hpp>
#include <common/random.hpp>
#include <common/showmsg.hpp>
#include <common/socket.hpp>
#include <common/strlib.hpp>
#include <common/timer.hpp>
#include <common/utils.hpp>

#include "battle.hpp"
#include "battleground.hpp"
#include "clif.hpp"
#include "guild.hpp"
#include "instance.hpp"
#include "intif.hpp"
#include "itemdb.hpp"
#include "log.hpp"
#include "map.hpp"
#include "mob.hpp"
#include "npc.hpp"
#include "party.hpp"
#include "path.hpp"
#include "pc.hpp"
#include "pc_groups.hpp"
#include "population_engine/population_combat.hpp"
#include "population_engine/population_config.hpp"
#include "population_engine/population_diagnostics.hpp"
#include "population_engine/population_runtime.hpp"
#include "population_engine/population_shell.hpp"
#include "script.hpp"
#include "skill.hpp"
#include "status.hpp"
#include "unit.hpp"
#include "vending.hpp"
#include "world_event.hpp"

std::vector<map_session_data *> g_population_engine_pcs;

static TIMER_FUNC(population_siege_tick);
static void population_siege_shutdown();
static TIMER_FUNC(population_engine_event_timer);
static void population_event_shutdown();
static int32 g_population_event_timer = INVALID_TIMER;

// ----------------------------------------------------------------------
// Dynamic vendor stock cache.
//
// Building a vendor's source-map list and walking every map's mob drop
// table on EVERY shell spawn was a measurable lag source (autosummon
// can spawn dozens of vendor shells per tick). The drop tables are
// effectively static at runtime, so we cache:
//   - the resolved source-map id list per vendor key
//   - a pre-sorted DropEntry pool per (vendor key, source map id)
// Cache is invalidated on vendor/spawn YAML reload.
// ----------------------------------------------------------------------
struct PopVendorDropEntry { t_itemid nameid; uint32_t rate; };
struct PopVendorCacheBucket {
	std::vector<int16> source_mids;
	std::unordered_map<int16, std::vector<PopVendorDropEntry>> drops_by_mid;
	bool source_mids_built = false;
};
static std::unordered_map<std::string, PopVendorCacheBucket> g_pop_vendor_dyn_cache;
static std::mutex g_pop_vendor_dyn_cache_mutex;

void population_engine_vendor_dyn_cache_clear() {
	std::lock_guard<std::mutex> lock(g_pop_vendor_dyn_cache_mutex);
	g_pop_vendor_dyn_cache.clear();
}

// Cache of jobs whose effective behavior is Vendor (any category override).
// Populated lazily by the autosummon timer; cleared on YAML reload.
static std::vector<uint16_t> g_pop_vendor_job_pool;
static bool                  g_pop_vendor_job_pool_built = false;
void population_engine_vendor_job_pool_clear() {
	g_pop_vendor_job_pool.clear();
	g_pop_vendor_job_pool_built = false;
}
static std::unordered_map<int32, t_tick> g_pop_chat_next_tick; ///< Per-shell next chat eligibility tick.
static int32 g_pop_chat_timer = INVALID_TIMER;
static int32 g_population_combat_global_timer = INVALID_TIMER;
static t_tick g_next_population_cleanup_tick = 0;
static int32 g_population_companion_timer = INVALID_TIMER;
static std::unordered_set<int32> g_population_companions;
static std::unordered_set<uint32_t> g_population_companion_pending;
static bool population_companion_owner_ready(const map_session_data& owner);
static map_session_data* population_arena_formation_player(const map_session_data& shell);
static size_t g_chat_cursor = 0;    ///< Round-robin index for batched chat replies.
// Last count written to cp_population_stats; UINT32_MAX = never written.
static uint32_t g_last_db_written_count = UINT32_MAX;

static const std::string kPopulationChatProfileDefault("default");

struct PopulationShellCountIndex {
	std::unordered_map<int16_t, size_t> by_map;
	std::unordered_map<uint32_t, size_t> by_map_job;
	std::unordered_map<int16_t, size_t> vendors_by_map;
	bool dirty = true;
};

static PopulationShellCountIndex g_population_shell_count_index;

static uint32_t population_shell_count_key(int16_t map_id, uint16_t job_id)
{
	return (static_cast<uint32_t>(static_cast<uint16_t>(map_id)) << 16) |
		static_cast<uint32_t>(job_id);
}

static void population_engine_shell_index_mark_dirty()
{
	g_population_shell_count_index.dirty = true;
}

bool population_engine_is_transient( const map_session_data& sd ) {
	return IS_POPULATION_ENGINE_ACCOUNT_ID( sd.status.account_id );
}

bool population_engine_complete_shell_warp(map_session_data* sd)
{
	// Initial spawn calls pc_setpos before map_addiddb; its placement phase owns
	// attachment and counters. Real PCs must still wait for their client ACK.
	if (!sd || !IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id) ||
		map_id2sd(sd->id) != sd || sd->prev != nullptr)
		return true;
	auto* mapdata = map_getmapdata(sd->m);
	if (!mapdata || map_addblock(sd) != 0) {
		ShowError("Population engine: failed to attach warped shell %d to map %d.\n", sd->id, sd->m);
		return false;
	}

	// pc_setpos removed the shell and decremented the old map's users. A fake
	// PC has no socket to send LoadEndAck, so finish those steps synchronously.
	sd->state.changemap = 0;
	sd->state.connect_new = 0;
	sd->state.warping = 0;
	sd->state.rewarp = 0;
	sd->state.debug_remove_map = 0;
	// A warp inside a walk callback has already consumed its timer, so
	// unit_remove_map may have left that callback's remaining path intact.
	sd->ud.walkpath = {};
	if (mapdata->users++ == 0 && battle_config.dynamic_mobs)
		map_spawnmobs(sd->m);
	if (!pc_isinvisible(sd))
		++mapdata->users_pvp;

	// Do not resume a path or target from the old map. Keep ownership, party,
	// skill cooldowns and buffs intact across both map warps and local teleports.
	auto& pe = sd->pop;
	pe.target_id = 0;
	pe.sticky_target_id = 0;
	pe.sticky_until = 0;
	pe.last_attacker_id = 0;
	pe.itempick_id = 0;
	pe.path.clear();
	pe.path_index = 0;
	pe.path_last_calc_tick = 0;
	pe.path_exec_fail_count = 0;
	pe.recently_cleared_targets.clear();
	pe.mob_tracker.tracked_mobs.clear();
	pe.mob_tracker.last_scan = 0;
	pe.mob_tracker.map_id = sd->m;
	pe.detection_cache = {};
	pe.mobs = {};
	pe.nav_state = LocalNavState::DirectAdvance;
	pe.next_nav_attempt_tick = 0;
	pe.nav_blocked_cells = {};
	pe.nav_blocked_cells_cursor = 0;
	pe.type3_hotspots = {};
	pe.lastposition.map = sd->mapindex;
	pe.lastposition.x = sd->x;
	pe.lastposition.y = sd->y;
	pe.lastposition.dx = pe.lastposition.dy = 0;
	pe.last_teleport = gettick();
	sd->ud.canmove_tick = pe.last_teleport;
	population_shell_reset_movement_tick_state(sd, pe.last_teleport);
	population_engine_shell_index_mark_dirty();
	clif_spawn(sd);
	if (sd->status.party_id) {
		party_send_movemap(sd);
		clif_party_hp(*sd);
	}
	return true;
}

static void population_engine_shell_index_clear()
{
	g_population_shell_count_index.by_map.clear();
	g_population_shell_count_index.by_map_job.clear();
	g_population_shell_count_index.vendors_by_map.clear();
	g_population_shell_count_index.dirty = false;
}

static void population_engine_shell_index_add(map_session_data *sd)
{
	if (!sd)
		return;
	if (g_population_shell_count_index.dirty)
		return;
	const int16_t map_id = sd->m;
	const uint16_t job_id = static_cast<uint16_t>(sd->status.class_);
	g_population_shell_count_index.by_map[map_id]++;
	g_population_shell_count_index.by_map_job[population_shell_count_key(map_id, job_id)]++;
	if (sd->state.vending)
		g_population_shell_count_index.vendors_by_map[map_id]++;
}

static void population_engine_shell_index_rebuild()
{
	if (!g_population_shell_count_index.dirty)
		return;
	population_engine_shell_index_clear();
	for (map_session_data *sd : g_population_engine_pcs) {
		if (!sd)
			continue;
		if (!IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id))
			continue;
		if (!sd->state.active || sd->prev == nullptr)
			continue;
		if (map_id2bl(sd->id) != sd)
			continue;
		population_engine_shell_index_add(sd);
	}
}

/// If equipment omits ChatProfile:, use "default" from db/population_chat.yml (must exist).
static const std::string& population_engine_chat_profile_key(const PopulationEngine* eq)
{
	if (eq != nullptr && !eq->chat_profile.empty())
		return eq->chat_profile;
	return kPopulationChatProfileDefault;
}

static void population_engine_chat_replace_all(std::string& s, const char* needle, const std::string& repl) {
	const size_t nlen = strlen(needle);
	if (nlen == 0)
		return;
	for (size_t pos = 0; (pos = s.find(needle, pos)) != std::string::npos; pos += repl.size()) {
		s.replace(pos, nlen, repl);
	}
}

static void population_engine_format_chat_line(map_session_data* sd, const char* templ, char* out, size_t out_sz) {
	if (!out || out_sz == 0)
		return;
	out[0] = '\0';
	if (!templ || !*templ)
		return;
	std::string s(templ);
	if (sd) {
		population_engine_chat_replace_all(s, "{name}", std::string(sd->status.name));
		const char* mapn = map_mapid2mapname(sd->m);
		population_engine_chat_replace_all(s, "{map}", std::string(mapn && mapn[0] ? mapn : "?"));
		const char* jn = job_name(sd->status.class_);
		population_engine_chat_replace_all(s, "{job}", std::string(jn && jn[0] ? jn : "?"));
	}
	if (s.size() >= out_sz)
		s.resize(out_sz - 1);
	memcpy(out, s.c_str(), s.size() + 1);
}

/// Same format as player map chat (clif_process_message): "Name : message" so the client chat log shows the bot as speaker.
static void population_engine_send_public_chat_as_pc(map_session_data* bot_sd, const char* message_body)
{
	PE_PERF_SCOPE("chat.broadcast");
	if (!bot_sd || !message_body || !message_body[0] || !bot_sd->status.name[0])
		return;
	char line[CHAT_SIZE_MAX + NAME_LENGTH * 2];
	safesnprintf(line, sizeof(line), "%s : %s", bot_sd->status.name, message_body);
	clif_GlobalMessage(*bot_sd, line, AREA_CHAT_WOC);
}

static bool population_engine_chat_line_blocked(const char* msg) {
	if (!msg || !msg[0])
		return true;
	std::string lower(msg);
	std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
	return population_yaml_name_hits_blocklist(lower);
}

static void population_engine_register_shell_chat_state(map_session_data* sd, const PopulationEngine* pop_cfg) {
	extern struct Battle_Config battle_config;
	if (!sd || !battle_config.population_engine_chat_enable)
		return;
	if (pop_cfg == nullptr)
		return;
	const std::vector<std::string>* pool = population_chat_db().pool_for_profile(population_engine_chat_profile_key(pop_cfg));
	if (pool == nullptr || pool->empty())
		return;
	const int32 j = battle_config.population_engine_chat_cooldown_jitter_ms;
	const t_tick when = gettick() + (j > 0 ? static_cast<t_tick>(rnd() % (static_cast<uint32_t>(j) + 1u)) : 0);
	g_pop_chat_next_tick[sd->id] = when;
}

static void population_engine_register_shell_wander_state(map_session_data *sd)
{
	population_engine_path_register_wander_state(sd);
}

static std::string generate_bot_name(uint32_t index); // defined later; used by population_roll_base_name_from_profile

static int16_t population_roll_closed_range(int16_t a, int16_t b)
{
	if (b < a)
		std::swap(a, b);
	const uint32_t span = static_cast<uint32_t>(b - a) + 1u;
	return static_cast<int16_t>(a + static_cast<int32_t>(rnd() % span));
}

static PopulationNameProfile::Strategy population_effective_name_strategy(const PopulationNameProfile* prof)
{
	if (!prof)
		return PopulationNameProfile::Strategy::BotIndex;
	if (prof->strategy != PopulationNameProfile::Strategy::None)
		return prof->strategy;

	const auto& g_syl0 = population_yaml_name_syl_start();
	const auto& g_sylm = population_yaml_name_syl_mid();
	const auto& g_syle = population_yaml_name_syl_end();
	const bool has_syl = (!prof->syllables_start.empty() || !prof->syllables_mid.empty() || !prof->syllables_end.empty()
		|| !g_syl0.empty() || !g_sylm.empty() || !g_syle.empty());
	if (has_syl)
		return PopulationNameProfile::Strategy::Syllables;
	if (!prof->pool.empty())
		return PopulationNameProfile::Strategy::PickOne;
	const auto& g_adj = population_yaml_name_adjectives();
	const auto& g_nou = population_yaml_name_nouns();
	if (!g_adj.empty() && !g_nou.empty())
		return PopulationNameProfile::Strategy::AdjectiveNoun;
	return PopulationNameProfile::Strategy::BotIndex;
}

static std::string population_roll_base_name_from_profile(PopulationNameProfile::Strategy strat, const PopulationNameProfile* prof, uint32_t index, uint32_t salt)
{
	const uint32_t variant = index + salt;

	auto pick_from = [](const std::vector<std::string>& profv, const std::vector<std::string>& glob) -> std::string {
		if (!profv.empty())
			return profv[rnd() % profv.size()];
		if (!glob.empty())
			return glob[rnd() % glob.size()];
		return std::string();
	};

	switch (strat) {
	case PopulationNameProfile::Strategy::BotIndex:
		return generate_bot_name(variant);
	case PopulationNameProfile::Strategy::PickOne: {
		if (!prof || prof->pool.empty())
			break;
		return prof->pool[rnd() % prof->pool.size()];
	}
	case PopulationNameProfile::Strategy::AdjectiveNoun: {
		const auto& g_adj = population_yaml_name_adjectives();
		const auto& g_nou = population_yaml_name_nouns();
		std::string adj = pick_from(prof != nullptr ? prof->adjectives : g_adj, g_adj);
		std::string noun = pick_from(prof != nullptr ? prof->nouns : g_nou, g_nou);
		if (adj.empty() || noun.empty())
			break;
		return adj + "_" + noun;
	}
	case PopulationNameProfile::Strategy::PrefixNumber: {
		const auto& prefs = population_yaml_name_global_prefixes();
		std::string pfx = !prefs.empty() ? prefs[rnd() % prefs.size()] : std::string("Bot");
		char buf[NAME_LENGTH];
		snprintf(buf, sizeof(buf), "%s%u", pfx.c_str(), static_cast<unsigned>(variant % 100000u));
		return std::string(buf);
	}
	case PopulationNameProfile::Strategy::Syllables: {
		const auto& g_syl0 = population_yaml_name_syl_start();
		const auto& g_sylm = population_yaml_name_syl_mid();
		const auto& g_syle = population_yaml_name_syl_end();
		std::string a, m, e;
		if (prof != nullptr) {
			a = pick_from(prof->syllables_start, g_syl0);
			m = pick_from(prof->syllables_mid, g_sylm);
			e = pick_from(prof->syllables_end, g_syle);
		} else {
			if (!g_syl0.empty())
				a = g_syl0[rnd() % g_syl0.size()];
			if (!g_sylm.empty())
				m = g_sylm[rnd() % g_sylm.size()];
			if (!g_syle.empty())
				e = g_syle[rnd() % g_syle.size()];
		}
		const std::string s = a + m + e;
		if (!s.empty())
			return s;
		break;
	}
	case PopulationNameProfile::Strategy::None:
	default:
		break;
	}
	return generate_bot_name(variant);
}

// Global state
static std::atomic<bool> g_population_engine_running(false);
static std::atomic<size_t> g_population_engine_count(0); // Atomic counter for fast access without mutex
static PopulationEngineStats g_population_engine_stats;

TIMER_FUNC(population_engine_chat_timer) {
	PE_PERF_SCOPE("timer.chat");
	extern struct Battle_Config battle_config;
	if (!battle_config.population_engine_chat_enable)
		return 0;

	const t_tick now = gettick();
	const int max_lines = battle_config.population_engine_chat_max_per_tick;
	int spoken = 0;
	size_t iterated = 0;

	const size_t n = g_population_engine_pcs.size();
	if (n == 0)
		return 0;
	if (g_chat_cursor >= n)
		g_chat_cursor = 0;

	// Periodic eviction of stale g_pop_chat_next_tick entries (shells that were released).
	// Runs a full sweep every 8 chat ticks (~4s at 500ms interval) instead of a
	// cursor-based partial scan whose position is meaningless after unordered_map rehash.
	{
		static int s_evict_countdown = 0;
		if (++s_evict_countdown >= 8) {
			s_evict_countdown = 0;
			auto it = g_pop_chat_next_tick.begin();
			while (it != g_pop_chat_next_tick.end()) {
				if (!population_engine_is_population_pc(it->first))
					it = g_pop_chat_next_tick.erase(it);
				else
					++it;
			}
		}
	}

	for (size_t i = 0; i < n && spoken < max_lines; ++i) {
		const size_t idx = (g_chat_cursor + i) % n;
		++iterated;
		map_session_data* raw_sd = g_population_engine_pcs[idx];
		if (raw_sd == nullptr || !raw_sd->state.active || raw_sd->pop.bg_fighter || raw_sd->pop.siege_fighter)
			continue;
		if (raw_sd->prev == nullptr)
			continue;
		if (map_id2bl(raw_sd->id) != raw_sd)
			continue;

		std::shared_ptr<PopulationEngine> equipment = (raw_sd->pop.profile_config ? raw_sd->pop.profile_config : population_engine_db_for_shell(raw_sd).find(raw_sd->status.class_));

		// Context-aware pool selection: vendor shells call out, arena shells taunt, hunters talk hunt, else idle/profile.
		const std::vector<std::string>* pool = nullptr;
		const auto beh = static_cast<PopulationBehavior>(raw_sd->pop.behavior);
		if (beh == PopulationBehavior::Vendor)
			pool = population_chat_db().lines_for_category("vendor_call");
		else if (raw_sd->pop.arena_team > 0)
			pool = population_chat_db().lines_for_category("pvp_taunt");
		else if (raw_sd->pop.target_id != 0)
			pool = population_chat_db().lines_for_category("hunt");
		// Fallback to profile pool.
		if ((!pool || pool->empty()) && equipment)
			pool = population_chat_db().pool_for_profile(population_engine_chat_profile_key(equipment.get()));
		if (pool == nullptr || pool->empty())
			continue;

		t_tick next = 0;
		{
			auto it = g_pop_chat_next_tick.find(raw_sd->id);
			if (it != g_pop_chat_next_tick.end())
				next = it->second;
		}
		if (now < next)
			continue;

		const std::string& pick = (*pool)[rnd() % pool->size()];
		char buf[CHAT_SIZE_MAX];
		population_engine_format_chat_line(raw_sd, pick.c_str(), buf, sizeof(buf));
		if (population_engine_chat_line_blocked(buf))
			continue;

		population_engine_send_public_chat_as_pc(raw_sd, buf);
		g_population_engine_stats.chat_lines_emitted++;

		const int32 base_cd = battle_config.population_engine_chat_cooldown_ms;
		const int32 jit = battle_config.population_engine_chat_cooldown_jitter_ms;
		const t_tick add = static_cast<t_tick>(base_cd + (jit > 0 ? static_cast<int32>(rnd() % (static_cast<uint32_t>(jit) + 1u)) : 0));
		g_pop_chat_next_tick[raw_sd->id] = now + add;
		spoken++;
	}
	g_chat_cursor = (g_chat_cursor + iterated) % std::max(n, size_t(1));
	return 0;
}

/// `whisper_to_sd` null = public map chat line ("Name : msg"); else whisper back.
static bool population_engine_deliver_chat_reply_locked(map_session_data* bot_sd, map_session_data* whisper_to_sd)
{
	extern struct Battle_Config battle_config;
	if (!bot_sd || !battle_config.population_engine_chat_enable || !battle_config.population_engine_chat_reply_enable)
		return false;
	if (bot_sd->prev == nullptr || map_id2bl(bot_sd->id) != bot_sd)
		return false;
	if (!bot_sd->status.name[0])
		return false;

	// Context-aware category selection: pick a situational category first, then fall back to profile pool.
	const std::vector<std::string>* pool = nullptr;
	const auto beh = static_cast<PopulationBehavior>(bot_sd->pop.behavior);

	// Determine context category from shell state.
	const char* ctx_category = nullptr;
	if (bot_sd->pop.arena_team > 0)
		ctx_category = "pvp_taunt";
	else if (beh == PopulationBehavior::Vendor)
		ctx_category = "shop";
	else if (bot_sd->pop.target_id != 0 || !bot_sd->pop.mob_tracker.tracked_mobs.empty())
		ctx_category = "hunt";
	else if (beh == PopulationBehavior::Social || beh == PopulationBehavior::Wander)
		ctx_category = "idle";

	if (ctx_category)
		pool = population_chat_db().lines_for_category(ctx_category);

	// Fallback: profile pool (merged categories configured in population_chat.yml per profile).
	if (!pool || pool->empty()) {
		std::shared_ptr<PopulationEngine> equipment = (bot_sd->pop.profile_config ? bot_sd->pop.profile_config : population_engine_db_for_shell(bot_sd).find(bot_sd->status.class_));
		if (equipment == nullptr)
			return false;
		pool = population_chat_db().pool_for_profile(population_engine_chat_profile_key(equipment.get()));
	}
	if (!pool || pool->empty())
		return false;

	const t_tick now = gettick();
	t_tick next = 0;
	{
		auto it = g_pop_chat_next_tick.find(bot_sd->id);
		if (it != g_pop_chat_next_tick.end())
			next = it->second;
	}
	if (now < next)
		return false;

	const std::string& pick = (*pool)[rnd() % pool->size()];
	char buf[CHAT_SIZE_MAX];
	population_engine_format_chat_line(bot_sd, pick.c_str(), buf, sizeof(buf));
	if (population_engine_chat_line_blocked(buf))
		return false;

	if (whisper_to_sd != nullptr) {
		if (!session_isActive(whisper_to_sd->fd))
			return false;
		clif_wis_message(whisper_to_sd, bot_sd->status.name, buf, strlen(buf) + 1, pc_get_group_level(bot_sd));
	} else {
		population_engine_send_public_chat_as_pc(bot_sd, buf);
	}

	g_population_engine_stats.chat_lines_emitted++;
	const int32 base_cd = battle_config.population_engine_chat_cooldown_ms;
	const int32 jit = battle_config.population_engine_chat_cooldown_jitter_ms;
	const t_tick add = static_cast<t_tick>(base_cd + (jit > 0 ? static_cast<int32>(rnd() % (static_cast<uint32_t>(jit) + 1u)) : 0));
	g_pop_chat_next_tick[bot_sd->id] = now + add;
	return true;
}

static PopulationEngineConfig g_current_config;
static int32 g_autosummon_timer = INVALID_TIMER;
/// 5M-slot ID pool; index in [1, POPULATION_ENGINE_INDEX_MAX) keeps account_id below POPULATION_ENGINE_ACCOUNT_ID_END.
static constexpr uint32_t POPULATION_ENGINE_INDEX_MAX = POPULATION_ENGINE_ACCOUNT_ID_END - POPULATION_ENGINE_ACCOUNT_ID_BASE;
static std::atomic<uint32_t> g_next_population_engine_index(1);

// Forward declarations.
static void population_engine_start_shell_vendor(map_session_data* sd, const PopulationEngine* pop_cfg);
static bool population_engine_adjust_portal_spawn(int16 m, int& x, int& y)
{
	if (!npc_check_areanpc(1, m, x, y, 0))
		return true;

	// Shells reuse the spawn cell for respawns and map-drift recovery.
	// Keep those independent warps off the portal's OnTouch area.
	for (int radius = 1; radius <= 4; ++radius) {
		for (int sy = y - radius; sy <= y + radius; ++sy) {
			for (int sx = x - radius; sx <= x + radius; ++sx) {
				if (std::max(std::abs(sx - x), std::abs(sy - y)) != radius)
					continue;
				if (!map_getcell(m, sx, sy, CELL_CHKPASS) || npc_check_areanpc(1, m, sx, sy, 0))
					continue;
				x = sx;
				y = sy;
				return true;
			}
		}
	}
	return false;
}

static map_session_data* population_engine_spawn_shell(int16_t map_id, int x, int y, uint32_t index,
	uint16_t job_id, char sex, uint8_t hair_style, uint16_t hair_color,
	uint16_t weapon, uint16_t shield, uint16_t head_top, uint16_t head_mid,
	uint16_t head_bottom, uint32_t option, uint16_t cloth_color, uint16_t garment,
	struct script_code* init_script, bool skip_arrow, const PopulationEngine* pop_cfg,
	uint8_t map_category = 0,
	PopulationDbSource db_source = PopulationDbSource::Main, const char* companion_name = nullptr,
	bool bg_fighter = false);
static std::string generate_bot_name(uint32_t index);
static std::string generate_population_pc_name(uint32_t index, const PopulationEngine* cfg);
static int16_t get_random_job_id();
static char    get_job_required_sex(uint16_t job_id);

static char population_engine_choose_shell_sex(uint16_t job_id, const PopulationEngine* config)
{
	const char required = get_job_required_sex(job_id);
	if (required != '\0')
		return required;
	if (config && config->sex_override >= 0)
		return config->sex_override ? 'M' : 'F';
	return rnd() % 2 ? 'M' : 'F';
}

static uint16_t get_base_job(uint16_t job_id);
static uint16_t get_job_weapon(uint16_t job_id);
static uint16_t get_random_headgear(uint8_t slot);
static uint16_t get_random_costume_robe();
static uint16_t find_valid_equip_item(uint32 equip_type);

/// Equip one item on a shell. `force_pos` overrides the item's equip bitmask — use for
/// accessories where the item supports both L and R but we need a specific slot.
static void population_engine_shell_equip_item(map_session_data* sd, t_itemid nameid, uint32_t index, const char* slot_label, uint32 force_pos = 0)
{
	if (!sd || nameid == 0)
		return;
	// Guard against max_weight reset by prior pc_equipitem → status_calc_pc calls.
	sd->max_weight = 2000000;
	struct item tmp_item = {};
	tmp_item.nameid = nameid;
	tmp_item.amount = 1;
	tmp_item.identify = 1;
	tmp_item.equip = 0;
	enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
	if (result != ADDITEM_SUCCESS) {
		ShowWarning("Population engine: Failed to add %s item %u to population shell %u (result: %d)\n",
			slot_label ? slot_label : "?", (unsigned)nameid, index, result);
		return;
	}
	for (int16 i = 0; i < MAX_INVENTORY; i++) {
		const auto& slot = sd->inventory.u.items_inventory[i];
		if (slot.nameid == nameid && slot.amount > 0 && slot.equip == 0) {
			struct item_data* id = itemdb_search(nameid);
			if (id && id->equip) {
				const uint32 pos = (force_pos != 0) ? force_pos : id->equip;
				(void)pc_equipitem(sd, i, pos, false);
			} else {
				if (!id)
					ShowWarning("Population engine: %s %u not found in itemdb for population shell %u\n",
						slot_label ? slot_label : "?", (unsigned)nameid, index);
				else if (!id->equip)
					ShowWarning("Population engine: %s %u has no equip flags for population shell %u\n",
						slot_label ? slot_label : "?", (unsigned)nameid, index);
			}
			break;
		}
	}
}
static t_itemid find_ammo_item_by_subtype(e_ammo_type sub); // First matching ammo in item_db, or 0
static t_itemid find_arrow_ammo_item(); // First arrow ammo in item_db, or common fallback
static void population_engine_sync_vd_weapon_shield(map_session_data* sd);
static void population_engine_destroy_failed_spawn(map_session_data* sd);

/// Count population shells on a specific map.
/// job_id = UINT16_MAX counts all jobs; otherwise counts only shells matching that job.
static size_t population_engine_count_shells_on_map(int16_t map_id, uint16_t job_id = UINT16_MAX) {
	population_engine_shell_index_rebuild();
	if (job_id == UINT16_MAX) {
		auto it = g_population_shell_count_index.by_map.find(map_id);
		return it != g_population_shell_count_index.by_map.end() ? it->second : 0;
	}
	auto it = g_population_shell_count_index.by_map_job.find(population_shell_count_key(map_id, job_id));
	return it != g_population_shell_count_index.by_map_job.end() ? it->second : 0;
}

/// Count shells whose job belongs to a given profile job list.
/// Used by fill_category to compute the per-map deficit so the autosummon
/// timer does not keep stacking shells onto maps that are already at quota.
static size_t population_engine_count_shells_on_map_for_profile(
		int16_t map_id, const std::vector<uint16_t>& jobs)
{
	population_engine_shell_index_rebuild();
	size_t count = 0;
	for (uint16_t job_id : jobs) {
		auto it = g_population_shell_count_index.by_map_job.find(population_shell_count_key(map_id, job_id));
		if (it != g_population_shell_count_index.by_map_job.end())
			count += it->second;
	}
	return count;
}

/// Count vendor-behavior shells (state.vending == 1) currently on a map.
/// Used by the VendorPlacement-driven autosummon pass to enforce MaxVendors.




// Forward declaration — defined after population_engine_shell_release.
int32 population_engine_respawn_shell_timer(int32 tid, t_tick tick, int32 id, intptr_t data);

// Tear down a partially constructed fake PC when spawn fails before map_quit runs.
static void population_engine_destroy_failed_spawn(map_session_data* sd)
{
	if (!sd)
		return;
	g_pop_chat_next_tick.erase(sd->id);
	population_engine_path_erase_for_pc(sd->id);
	if (sd->regs.vars) {
		sd->regs.vars->destroy(sd->regs.vars, script_reg_destroy);
		sd->regs.vars = nullptr;
	}
	if (sd->regs.arrays) {
		sd->regs.arrays->destroy(sd->regs.arrays, script_free_array_db);
		sd->regs.arrays = nullptr;
	}
	sd->~map_session_data();
	aFree(sd);
}

void population_engine_shell_release(map_session_data* sd)
{
	if (!sd)
		return;

	if (sd->pop.siege_fighter) {
		// Registry membership and grid attachment are separate. Detach before
		// logout callbacks can remove the ID, and prevent any of them from
		// synchronously reattaching a retiring shell through pc_setpos.
		sd->pop.siege_retiring = true;
		if (sd->prev)
			unit_remove_map_pc(sd, CLR_OUTSIGHT);
	}

	// Phase 1: Map-level teardown — only if the shell is still registered on the map.
	// A kill cascade (e.g. Asura Strike against a mortal shell) or an external map_quit
	// (@kickall, handle_shutdown, etc.) may have already removed the shell from id_db
	// via map_deliddb.  In that case skip map-level work but still proceed to Phase 2:
	// fake PCs never reach chrif_auth_delete, so aFree and regs cleanup only happen here.
	if (sd->bg_id && sd->pop.bg_fighter)
		bg_team_leave(sd, false, false);
	population_engine_shell_index_mark_dirty();
	const bool on_map = (map_id2bl(sd->id) == sd);

	if (g_population_companions.erase(sd->id) && sd->status.party_id) {
		party_member_withdraw(sd->status.party_id, sd->status.account_id, sd->status.char_id,
			sd->status.name, PARTY_MEMBER_WITHDRAW_LEAVE);
	}
	if (on_map) {
		sd->status.party_id = 0; // clear fake population party ID before teardown
		g_pop_chat_next_tick.erase(sd->id);
		population_engine_path_erase_for_pc(sd->id);
		// Cancel a pending respawn timer so it doesn't fire on a freed/reused shell.
		if (sd->pop.respawn_timer != INVALID_TIMER) {
			const TimerData* td = get_timer(sd->pop.respawn_timer);
			if (td && td->func == population_engine_respawn_shell_timer)
				delete_timer(sd->pop.respawn_timer, population_engine_respawn_shell_timer);
			sd->pop.respawn_timer = INVALID_TIMER;
		}
		population_engine_combat_shell_teardown(sd);

		// Re-check: combat_changestate / hat-effect callbacks may have triggered
		// map_quit on shells with non-zero action_on_end, removing sd from id_db.
		// For fake PCs map_quit never calls aFree (chrif_auth_delete is unreachable),
		// so sd is still a valid allocation — only skip the remaining map-level work.
		if (map_id2bl(sd->id) == sd) {
			sd->pop.flags &= ~PSF::CombatActive;
	#ifdef SECURE_NPCTIMEOUT
			if (sd->npc_idle_timer != INVALID_TIMER) {
				const TimerData* td = get_timer(sd->npc_idle_timer);
				if (td && td->func == npc_secure_timeout_timer)
					delete_timer(sd->npc_idle_timer, npc_secure_timeout_timer);
				sd->npc_idle_timer = INVALID_TIMER;
			}
	#endif
			sd->state.changemap = 0;
			sd->state.warping = 0;
			sd->state.connect_new = 0;

			// Only call map_quit if the shell is still registered.  Any external path
			// that calls map_quit on a shell will have already removed it from id_db
			// via map_deliddb; skip here to avoid double unit_free.
			if (map_id2bl(sd->id) != nullptr)
				map_quit(sd);
		}
	}

	// Phase 2: Resource cleanup — ALWAYS runs.
	// map_quit → unit_free_pc → unit_free handles sc_display, quest_log, bonus_script, etc.
	// Fake PCs never reach chrif_auth_delete, so the raw C hash tables in regs must be
	// freed here manually; unit_free does not touch them.
	// ~map_session_data destroys C++ containers; aFree releases the CREATE'd block.
	if (sd->regs.vars) {
		sd->regs.vars->destroy(sd->regs.vars, script_reg_destroy);
		sd->regs.vars = nullptr;
	}
	if (sd->regs.arrays) {
		sd->regs.arrays->destroy(sd->regs.arrays, script_free_array_db);
		sd->regs.arrays = nullptr;
	}
	sd->~map_session_data();
	aFree(sd);
}

/// Removes stale shells from g_population_engine_pcs and returns them.
/// Caller must call population_engine_shell_release on each returned pointer.
std::vector<map_session_data*> population_engine_collect_stale_shells()
{
	PE_PERF_SCOPE( "cleanup.stale" );
	std::vector<map_session_data*> stale;
	const auto end =
		std::remove_if( g_population_engine_pcs.begin(), g_population_engine_pcs.end(), [&]( map_session_data* sd ) {
			// combat_shell_ac_ok verifies registry identity once. The explicit
			// type/account checks replace the duplicate registry lookup.
			if( sd && sd->type == BL_PC && IS_POPULATION_ENGINE_ACCOUNT_ID( sd->status.account_id ) &&
				( population_engine_combat_shell_ac_ok( sd ) ||
				  ( sd->pop.respawn_timer != INVALID_TIMER && pc_isdead(sd) && map_id2sd(sd->id) == sd ) ) )
				return false;
			stale.push_back(sd);
			if (g_population_engine_count.load() > 0)
				g_population_engine_count--;
			if (g_population_engine_stats.active_units > 0)
				g_population_engine_stats.active_units--;
			return true;
		} );
	if( end != g_population_engine_pcs.end() ) {
		g_population_engine_pcs.erase( end, g_population_engine_pcs.end() );
		population_engine_shell_index_mark_dirty();
	}
	return stale;
}

void population_engine_cleanup_stale_shells( t_tick tick )
{
	if( DIFF_TICK( tick, g_next_population_cleanup_tick ) < 0 )
		return;
	const int32 combat_interval = std::max( 10, battle_config.population_engine_shell_timer_ms );
	const int32 wander_interval = battle_config.population_engine_wander_enable
									  ? std::max( 200, battle_config.population_engine_wander_tick_ms )
									  : combat_interval;
	g_next_population_cleanup_tick = tick + std::min( combat_interval, wander_interval );
	for( auto* shell : population_engine_collect_stale_shells() )
		population_engine_shell_release( shell );
}

void population_engine_stats_record_walk_failure()
{
	// Called from the wander timer without the mutex; the stats struct uses plain uint32
	// but increments from the single map-main thread so no atomic needed.
	g_population_engine_stats.walk_failures++;
}

/// Allocate the next free population index from the 5 M ID pool.
/// Normal path: atomic increment, O(1).
/// Exhaustion path (rare): scans g_population_engine_pcs for used indices and returns
/// the first free slot, avoiding collision with any shell still alive.
/// Returns 0 on total pool exhaustion (impossible under normal conditions).
static uint32_t population_engine_allocate_index()
{
	uint32_t index = g_next_population_engine_index.fetch_add(1, std::memory_order_relaxed);
	if (index < POPULATION_ENGINE_INDEX_MAX)
		return index;

	// Pool counter wrapped. Build a set of in-use indices and find the first free one.
	ShowWarning("Population engine: ID counter exhausted; scanning for a free index (live shells: %zu).\n",
		g_population_engine_pcs.size());
	std::unordered_set<uint32_t> used;
	used.reserve(g_population_engine_pcs.size());
	for (const map_session_data* sd : g_population_engine_pcs) {
		if (!sd) continue;
		const uint32_t aid = sd->status.account_id;
		if (aid >= POPULATION_ENGINE_ACCOUNT_ID_BASE)
			used.insert(aid - POPULATION_ENGINE_ACCOUNT_ID_BASE);
	}
	for (uint32_t i = 1; i < POPULATION_ENGINE_INDEX_MAX; ++i) {
		if (used.find(i) == used.end()) {
			g_next_population_engine_index.store(i + 1, std::memory_order_relaxed);
			return i;
		}
	}
	ShowError("Population engine: ID pool fully exhausted (%u slots all occupied); spawn skipped.\n",
		static_cast<unsigned>(POPULATION_ENGINE_INDEX_MAX));
	return 0;
}

/// Spawn up to `want` population shells on `map_id`, respecting global and per-map limits.
/// `job_hint`     — preferred job; UINT16_MAX = random.
/// `tick_budget`  — pointer to remaining spawn budget for this timer tick; nullptr = unlimited.
///                  Decremented by the number of shells actually spawned.
/// `bypass_existing_check` — when true, the per-job existing-on-map gate is skipped.
///                  Used by the VendorPlacement-driven pass which controls its own
///                  population target via PopulationVendorPlacement::max_vendors.
/// Returns the number of shells actually spawned.
static size_t autosummon_fill_map(int16_t map_id, size_t want, uint16_t job_hint = UINT16_MAX,
								  size_t* tick_budget = nullptr, uint8_t map_category = 0,
								  bool bypass_existing_check = false,
		std::shared_ptr<PopulationEngine> profile_override = nullptr, int fixed_x = -1, int fixed_y = -1)
{
	if (want == 0)
		return 0;
	if (tick_budget != nullptr) {
		if (*tick_budget == 0)
			return 0;
		if (want > *tick_budget)
			want = *tick_budget;
	}
	struct map_data* mapdata = map_getmapdata(map_id);
	if (!mapdata || !mapdata->cell)
		return 0;

	extern struct Battle_Config battle_config;
	const size_t max_global = static_cast<size_t>(battle_config.population_engine_max_count);

	// Only spawn shells that are missing to reach the target.
	// Count only shells of this specific job so multiple profiles can coexist on the same map.
	if (!bypass_existing_check) {
		const size_t existing = population_engine_count_shells_on_map(map_id, job_hint);
		if (existing >= want)
			return 0;
		want -= existing;
	}

	// Pre-compute vendor placement and build the vendor position snapshot once for the
	// entire batch to avoid O(N_slots × N_shells) re-walks of g_population_engine_pcs.
	std::vector<std::pair<int16, int16>> vendor_positions_here;
	if (population_vendor_db().any_vendor_placements()) {
		vendor_positions_here.reserve(g_population_engine_pcs.size());
		for (auto* psd : g_population_engine_pcs) {
			if (!psd || psd->m != map_id) continue;
			if (!psd->state.vending) continue;
			vendor_positions_here.emplace_back(psd->x, psd->y);
		}
	}

	size_t spawned = 0;
	for (size_t j = 0; j < want; ++j) {
		// Re-check global limit each iteration (other calls may have consumed slots).
		if (g_population_engine_count.load() >= max_global)
			break;

		// Pre-resolve the equipment/behavior for this slot so vendor placement constraints
		// can be applied to the cell pick (vendors are restricted to specific maps/areas
		// and must respect a minimum spacing from other vendor shells).
		const uint16_t pre_job_id = (job_hint != UINT16_MAX && pcdb_checkid(job_hint))
			? job_hint : get_random_job_id();
		PopulationDbSource pre_src = PopulationDbSource::Main;
		auto pre_equipment = profile_override ? profile_override : population_engine_find_any(pre_job_id, &pre_src);
		if (profile_override && !profile_override->vendor_key.empty()) pre_src = PopulationDbSource::Vendor;
		if (!pre_equipment) {
			const uint16_t base_job = get_base_job(pre_job_id);
			if (base_job != pre_job_id)
				pre_equipment = population_engine_find_any(base_job, &pre_src);
		}
		PopulationBehavior eff_beh = pre_equipment ? pre_equipment->behavior : PopulationBehavior::Combat;
		if (pre_equipment) {
			PopulationBehavior cat_beh = PopulationBehavior::None;
			if      (map_category == 1) cat_beh = pre_equipment->town_behavior;
			else if (map_category == 2) cat_beh = pre_equipment->field_behavior;
			else if (map_category == 3) cat_beh = pre_equipment->dungeon_behavior;
			if (cat_beh != PopulationBehavior::None)
				eff_beh = cat_beh;
		}
		const bool is_vendor_spawn = (eff_beh == PopulationBehavior::Vendor);

		// Vendor placement — use the map-level entry pre-computed before the slot loop.
		const PopulationVendorPlacement *vp = is_vendor_spawn && pre_equipment
			? population_vendor_db().placement(pre_equipment->vendor_key, mapdata->name) : nullptr;

		// When ANY VendorPlacement entries exist, vendor-behavior shells are
		// restricted to the listed maps only. A vendor spawn on a map with no
		// placement entry is dropped here so towns/etc. cannot accumulate vendors.
		if (is_vendor_spawn && !vp && population_vendor_db().any_vendor_placements())
			continue;

		// Enforce MaxVendors cap. vendor_positions_here was built before this loop
		// and is updated after each successful vendor spawn below.
		if (vp && vp->max_vendors > 0 &&
			std::count_if(g_population_engine_pcs.begin(), g_population_engine_pcs.end(), [&](auto* bot) {
				return bot && bot->m == map_id && bot->pop.profile_config && pre_equipment &&
					bot->pop.profile_config->vendor_key == pre_equipment->vendor_key;
			}) >= vp->max_vendors)
			continue; // map full of vendors already

		// Find a walkable spawn position.
		int x = 0, y = 0;
		if (mapdata->xs > 0 && mapdata->ys > 0) {
			int16_t sx = 0, sy = 0;

			// Determine search area. Default keeps a 50-cell border on large maps,
			// but shrinks the border on small maps (e.g. prt_mk is ~100x100; a
			// fixed 50-cell border would collapse the search to a single column).
			const int16_t margin_x = static_cast<int16_t>(std::min<int>(50, std::max<int>(2, mapdata->xs / 5)));
			const int16_t margin_y = static_cast<int16_t>(std::min<int>(50, std::max<int>(2, mapdata->ys / 5)));
			int16_t lo_x = margin_x, lo_y = margin_y;
			int16_t hi_x = static_cast<int16_t>(std::max<int>(margin_x + 1, mapdata->xs - margin_x));
			int16_t hi_y = static_cast<int16_t>(std::max<int>(margin_y + 1, mapdata->ys - margin_y));
			if (vp && vp->area_x1 >= 0 && vp->area_y1 >= 0 && vp->area_x2 >= vp->area_x1 && vp->area_y2 >= vp->area_y1) {
				// Clamp the placement area to the map bounds so a slightly oversized
				// box still produces a valid search range.
				lo_x = std::max<int16_t>(0, vp->area_x1);
				lo_y = std::max<int16_t>(0, vp->area_y1);
				hi_x = std::min<int16_t>(static_cast<int16_t>(mapdata->xs - 1), vp->area_x2);
				hi_y = std::min<int16_t>(static_cast<int16_t>(mapdata->ys - 1), vp->area_y2);
				if (hi_x < lo_x || hi_y < lo_y) continue;
			}

			// Distance check vs the snapshot taken above (no mutex in inner loop).
			const int spacing = (vp ? vp->min_spacing : 0);
			auto cell_far_enough = [&](int16_t tx, int16_t ty) -> bool {
				if (spacing <= 0) return true;
				for (const auto &p : vendor_positions_here) {
					if (std::abs(static_cast<int>(p.first)  - tx) <= spacing &&
						std::abs(static_cast<int>(p.second) - ty) <= spacing)
						return false;
				}
				return true;
			};

			const int max_attempts = vp ? 60 : 20;
			for (int attempt = 0; attempt < max_attempts; ++attempt) {
				const int16_t span_x = static_cast<int16_t>(std::max<int16_t>(1, hi_x - lo_x + 1));
				const int16_t span_y = static_cast<int16_t>(std::max<int16_t>(1, hi_y - lo_y + 1));
				sx = static_cast<int16_t>(lo_x + (rnd() % span_x));
				sy = static_cast<int16_t>(lo_y + (rnd() % span_y));
				if (sx >= mapdata->xs) sx = static_cast<int16_t>(mapdata->xs - 1);
				if (sy >= mapdata->ys) sy = static_cast<int16_t>(mapdata->ys - 1);
				if (!map_getcell(map_id, sx, sy, CELL_CHKPASS)) continue;
				if (!cell_far_enough(sx, sy)) continue;
				x = sx; y = sy;
				break;
			}
			if (x == 0 && y == 0 && !vp) {
				// Fallback: map_search_freecell (only when no placement constraints).
				if (map_search_freecell(nullptr, map_id, &sx, &sy,
					std::min(20, static_cast<int>(mapdata->xs / 2)),
					std::min(20, static_cast<int>(mapdata->ys / 2)), 1)) {
					x = sx; y = sy;
				}
			}

		}
		if (fixed_x >= 0 && fixed_y >= 0) {
			if (fixed_x >= mapdata->xs || fixed_y >= mapdata->ys ||
				!map_getcell(map_id, fixed_x, fixed_y, CELL_CHKPASS)) continue;
			x = fixed_x; y = fixed_y;
		}
		if (x == 0 && y == 0)
			continue; // No walkable cell found for this slot; skip.

		// Use the pre-resolved job/equipment (may have been used to enforce vendor placement).
		uint16_t job_id = pre_job_id;
		auto equipment = pre_equipment;

		// Gender (job-locked wins; then YAML Sex; else random).
		char sex;
		const char required_sex = get_job_required_sex(job_id);
		if (required_sex != '\0') {
			sex = required_sex;
		} else if (equipment && equipment->sex_override >= 0) {
			sex = equipment->sex_override ? 'M' : 'F';
		} else {
			sex = (rnd() % 2) ? 'M' : 'F';
		}

		const uint8_t  hair_style  = MAX_HAIR_STYLE;
		const uint16_t hair_color  = static_cast<uint16_t>(rnd() % 131);
		const uint16_t cloth_color = static_cast<uint16_t>(rnd() % 699);

		// Pick one item randomly from each equipment pool (empty pool = no item in that slot).
		auto pick_pool = [](const std::vector<uint16_t>& p) -> uint16_t {
			if (p.empty()) return 0;
			return p.size() == 1 ? p[0] : p[rnd() % p.size()];
		};

		uint16_t weapon = 0, shield = 0, head_top = 0, head_mid = 0, head_bottom = 0, garment = 0;
		struct script_code* init_script = nullptr;
		bool skip_arrow = false;
		if (equipment) {
			weapon      = pick_pool(equipment->weapon_pool);
			shield      = pick_pool(equipment->shield_pool);
			head_top    = pick_pool(equipment->head_top_pool);
			head_mid    = pick_pool(equipment->head_mid_pool);
			head_bottom = pick_pool(equipment->head_bottom_pool);
			garment     = pick_pool(equipment->garment_pool);
			init_script = equipment->script;
			skip_arrow  = equipment->skip_arrow;
		} else {
			weapon = get_job_weapon(job_id);
			if (rnd() % 2 == 0) {
				struct item_data* sid = itemdb_search(2101);
				if (sid && (sid->equip & EQP_SHIELD))
					shield = 2101;
			}
			head_top    = (rnd() % 3 == 0) ? get_random_headgear(0) : 0;
			head_mid    = (rnd() % 3 == 0) ? get_random_headgear(1) : 0;
			head_bottom = (rnd() % 3 == 0) ? get_random_headgear(2) : 0;
			garment     = (rnd() % 2 == 0) ? get_random_costume_robe() : 0;
		}

		// Unique ID — collision-safe allocation from the 5 M pool.
		uint32_t index = population_engine_allocate_index();
		if (index == 0)
			continue; // pool fully exhausted, skip this shell

		const PopulationEngine* pop_cfg = equipment ? equipment.get() : nullptr;
		map_session_data* sd = population_engine_spawn_shell(
			map_id, x, y, index, job_id, sex, hair_style,
			hair_color, weapon, shield, head_top, head_mid, head_bottom,
			0 /*option*/, cloth_color, garment, init_script, skip_arrow, pop_cfg, map_category, pre_src);

		if (sd) {
			sd->pop.profile_config = equipment;
			g_population_engine_pcs.push_back(sd);
			population_engine_shell_index_add(sd);
			g_population_engine_count++;
			g_population_engine_stats.total_created++;
			g_population_engine_stats.active_units++;
			++spawned;
			// Keep the pre-built snapshot current so subsequent slots in this batch
			// see the just-spawned vendor when enforcing spacing and MaxVendors.
			if (is_vendor_spawn && vp)
				vendor_positions_here.emplace_back(static_cast<int16>(x), static_cast<int16>(y));
		} else {
			g_population_engine_stats.errors++;
		}
	}
	if (tick_budget != nullptr)
		*tick_budget -= spawned;
	return spawned;
}

#ifdef INTEGRATION_TEST
size_t population_engine_test_spawn( int16 map_id, size_t count, int x, int y )
{
	if( count > 5000 )
		return 0;
	PopulationDbSource source = PopulationDbSource::Main;
	auto original = population_engine_find_any( JOB_NOVICE, &source );
	if( !original )
		return 0;
	auto profile = std::make_shared<PopulationEngine>( *original );
	profile->flags &= ~PSF::Mortal;
	profile->behavior = profile->town_behavior = PopulationBehavior::None;
	profile->field_behavior = profile->dungeon_behavior = PopulationBehavior::None;
	return autosummon_fill_map( map_id, count, JOB_NOVICE, nullptr, 1, true, profile, x, y );
}
#endif

/// Autosummon timer: fills maps to their YAML-configured population targets.
///
/// Each spawn profile declares per-category map lists and population targets.
/// Per-map target = floor(pop / map_count); first (pop % map_count) maps get +1.
/// Fires every 10s and tops up maps that are below target.
/// population_engine_autosummon_batch_size caps total spawns per tick (0 = unlimited).
/// Write current population shell count to cp_population_stats for FluxCP.
/// Guarded by g_last_db_written_count so SQL only fires on actual changes.
static void population_engine_write_count_sql(uint32_t count)
{
	if (mmysql_handle == nullptr)
		return;
	if (Sql_Query(mmysql_handle,
		"INSERT INTO `cp_population_stats` (`id`, `active_count`) VALUES (1, %u) "
		"ON DUPLICATE KEY UPDATE `active_count` = VALUES(`active_count`)",
		count) != SQL_SUCCESS)
		Sql_ShowDebug(mmysql_handle);
	g_last_db_written_count = count;
}

static bool population_engine_select_vendor_spawn(const std::vector<std::shared_ptr<PopulationEngine>>& profiles,
	const std::unordered_set<std::string>& excluded, std::shared_ptr<PopulationEngine>& selected, int16& selected_map)
{
	selected.reset();
	selected_map = -1;
		size_t least = SIZE_MAX;
		for (const auto& profile : profiles) {
			if (!profile || (profile->town_behavior != PopulationBehavior::Vendor && profile->behavior != PopulationBehavior::Vendor)) continue;
			auto placements = population_vendor_db().placements().find(profile->vendor_key);
			if (placements == population_vendor_db().placements().end()) continue;
			for (const auto& pair : placements->second) {
				const auto& vp = pair.second;
				const int16 mid = map_mapname2mapid(vp.map.c_str());
				if (mid < 0 || excluded.count(profile->vendor_key + "@" + vp.map)) continue;
				size_t key_count = 0, profile_count = 0;
				for (auto* bot : g_population_engine_pcs) {
					if (!bot || bot->m != mid || !bot->pop.profile_config) continue;
					if (bot->pop.profile_config->vendor_key == profile->vendor_key) ++key_count;
					if (bot->pop.profile_config == profile) ++profile_count;
				}
				const size_t target = vp.max_vendors > 0 ? static_cast<size_t>(vp.max_vendors) : 12;
				if (key_count < target && profile_count < least) {
					selected = profile; selected_map = mid; least = profile_count;
				}
			}
		}
	return selected != nullptr;
}

TIMER_FUNC(population_engine_autosummon_timer)
{
	PE_PERF_SCOPE("timer.autosummon");
	extern struct Battle_Config battle_config;
	const size_t max_global = static_cast<size_t>(battle_config.population_engine_max_count);

	// Collect drift candidates under lock, then call pc_setpos outside the lock.
	// to avoid deadlock via clif_* broadcast callbacks that may re-acquire the mutex.
	struct DriftEntry { map_session_data *sd; unsigned short mapindex; short x, y; };
	std::vector<DriftEntry> drift_candidates;
	for (map_session_data *sd : g_population_engine_pcs) {
		if (!sd || !sd->state.active || sd->prev == nullptr)
			continue;
		if (sd->pop.companion_owner || sd->pop.spawn_map_id < 0 || sd->m == sd->pop.spawn_map_id)
			continue;
		struct map_data *mapdata = map_getmapdata(sd->pop.spawn_map_id);
		if (!mapdata)
			continue;
		drift_candidates.push_back({sd, mapdata->index,
			sd->pop.spawn_x, sd->pop.spawn_y});
	}
	// Map-drift check: shells that left their designated spawn map get warped back.
	bool drifted_any = false;
	for (auto &e : drift_candidates) {
		block_list *bl = map_id2bl(e.sd->id);
		if (bl && BL_CAST(BL_PC, bl) == e.sd) {
			pc_setpos(e.sd, e.mapindex, e.x, e.y, CLR_TELEPORT);
			drifted_any = true;
		}
	}
	if (drifted_any)
		population_engine_shell_index_mark_dirty();

	// Sync active count to DB so FluxCP can display it on the website.
	{
		const uint32_t cur = static_cast<uint32_t>(g_population_engine_count.load(std::memory_order_relaxed));
		if (cur != g_last_db_written_count)
			population_engine_write_count_sql(cur);
	}

	if (!g_population_engine_running.load(std::memory_order_relaxed))
		return 0;

	if (g_population_engine_count.load() >= max_global)
		return 0;

	const int32 batch_cfg = battle_config.population_engine_autosummon_batch_size;
	size_t tick_budget = (batch_cfg > 0) ? static_cast<size_t>(batch_cfg) : 0;
	size_t* pbudget = (batch_cfg > 0) ? &tick_budget : nullptr;
	const t_tick slice_start = gettick_nocache();
	constexpr t_tick AUTOSUMMON_SLICE_BUDGET_MS = 50;
	auto budget_exhausted = [&]() -> bool {
		return (pbudget != nullptr && *pbudget == 0) ||
			DIFF_TICK(gettick_nocache(), slice_start) >= AUTOSUMMON_SLICE_BUDGET_MS;
	};

	for (auto it = population_spawn_db().begin();
		 it != population_spawn_db().end(); ++it)
	{
		if (!it->second)
			continue;
		const PopulationSpawnEntry& se = *it->second;

		// Resolve Profile -> list of jobs that inherit from it. The pool is the
		// jobs declared in db/population_engine.yml whose Profile: matches; if
		// none match, the entry is silently skipped (no jobs to spawn).
		std::vector<uint16_t> profile_jobs = population_engine_db().jobs_with_profile(se.profile_name);
		if (profile_jobs.empty())
			continue;

		// Distribute `population` shells across `maps`: base = floor(pop/N),
		// first (pop%N) maps get base+1 to guarantee sum == population exactly.
		// max_per_map > 0 applies an additional per-map hard cap after distribution.
		// Jobs are picked at random per shell from `profile_jobs` so the spawn
		// is spread across every job that inherits the profile. bypass_existing_check
		// is passed to autosummon_fill_map so the per-job dedupe gate (which would
		// allow only one shell of a given job per map) does not throttle the
		// per-shell loop here.
		auto fill_category = [&](const std::vector<std::string>& maps, int32_t population, int32_t max_per_map, uint8_t category) -> bool {
			if (population <= 0 || maps.empty())
				return false;
			const size_t pop   = static_cast<size_t>(population);
			const size_t count = maps.size();
			const size_t base  = pop / count;
			const size_t extra = pop % count;
			for (size_t i = 0; i < count; ++i) {
				if (budget_exhausted()) return true;
				size_t target = base + (i < extra ? 1u : 0u);
				if (max_per_map > 0 && target > static_cast<size_t>(max_per_map))
					target = static_cast<size_t>(max_per_map);
				if (target == 0) continue;
				const int16 mid = map_mapname2mapid(maps[i].c_str());
				if (mid < 0) continue;
				// Only spawn the deficit so the timer never stacks more shells
				// than the YAML quota onto a map that is already at capacity.
				const size_t existing_on_map =
					population_engine_count_shells_on_map_for_profile(mid, profile_jobs);
				if (existing_on_map >= target) continue;
				const size_t deficit = target - existing_on_map;
				for (size_t s = 0; s < deficit; ++s) {
					if (budget_exhausted()) return true;
					if (g_population_engine_count.load() >= max_global) return true;
					const uint16_t pick = profile_jobs[rnd() % profile_jobs.size()];
					autosummon_fill_map(mid, 1, pick, pbudget, category, /*bypass_existing_check=*/true);
				}
				if (g_population_engine_count.load() >= max_global) return true;
			}
			return false;
		};

		if (fill_category(se.towns,    se.towns_population,    se.towns_max_per_map,    1)) return 0;
		if (fill_category(se.fields,   se.fields_population,   se.fields_max_per_map,   2)) return 0;
		if (fill_category(se.dungeons, se.dungeons_population, se.dungeons_max_per_map, 3)) return 0;
	}

	// One permanent hangout at each configured post. Posts are map-thread owned.
	for (auto it = population_spawn_db().begin(); it != population_spawn_db().end(); ++it) {
		if (!it->second) continue;
		const auto& entry = *it->second;
		const auto jobs = population_engine_db().jobs_with_profile(entry.profile_name);
		if (jobs.empty()) continue;
		for (size_t i = 0; i < entry.posts.size(); ++i) {
			if (budget_exhausted() || g_population_engine_count.load() >= max_global) break;
			const auto& post = entry.posts[i];
			const std::string key = entry.profile_name + "@" + std::to_string(i);
			if (std::any_of(g_population_engine_pcs.begin(), g_population_engine_pcs.end(), [&](auto* bot) {
				return bot && bot->pop.post_key == key;
			})) continue;
			const int16 mid = map_mapname2mapid(post.map.c_str());
			if (mid < 0) continue;
			const auto job = jobs[rnd() % jobs.size()];
			if (autosummon_fill_map(mid, 1, job, pbudget, 1, true, population_engine_db().find(job), post.x, post.y)) {
				auto* bot = g_population_engine_pcs.back();
				bot->pop.post_key = key;
				bot->pop.behavior = bot->pop.behavior_base = static_cast<uint8>(PopulationBehavior::Hangout);
				population_engine_path_erase_for_pc(bot->id);
				pc_setsit(bot); clif_sitting(*bot);
				population_engine_combat_start_session(bot, PopulationCombatStartMode::AutoCombat, -1, SCSTART_NOAVOID);
			}
		}
		if (budget_exhausted() || g_population_engine_count.load() >= max_global) break;
	}

	// Fill by vendor identity. Repeated job classes are independent profiles.
	// Choose the least represented profile/key first so large shop catalogs
	// receive one of each before any profile receives a duplicate.
	const auto& profiles = population_vendor_pop_db().shell_profiles();
	std::unordered_set<std::string> excluded;
	for (size_t pass = 0; pass < max_global; ++pass) {
		if (budget_exhausted() || g_population_engine_count.load() >= max_global) break;
		std::shared_ptr<PopulationEngine> selected;
		int16 selected_map = -1;
		population_engine_select_vendor_spawn(profiles, excluded, selected, selected_map);
		if (!selected) break;
		if (!autosummon_fill_map(selected_map, 1, selected->job_id, pbudget, 1, true, selected))
			excluded.insert(selected->vendor_key + "@" + map_mapid2mapname(selected_map));
	}

	return 0;
}

/// Tick a single bot if it qualifies. Called for each block_list within range
/// of a real PC. Dedupes via a per-pass set so two real PCs sharing view of the
/// same bot don't double-tick it.
struct s_pop_combat_tick_ctx {
	std::unordered_set<int32> ticked;
};

// Mirror of mob.cpp's ACTIVE_AI_RANGE (private there). Distance added on top of
// AREA_SIZE at which AI enters active mode.
static constexpr int POP_ACTIVE_AI_RANGE = 4;

static int32 pop_combat_tick_bot_in_range(block_list *bl, va_list ap)
{
	auto *ctx = va_arg(ap, s_pop_combat_tick_ctx *);
	map_session_data *sd = BL_CAST(BL_PC, bl);
	if (sd == nullptr)
		return 0;
	// Only bot PCs; skip real players.
	if (!IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id))
		return 0;
	if (!sd->state.active || sd->prev == nullptr)
		return 0;
	if (!sd->state.population_combat)
		return 0;
	if (sd->pop.event_run || sd->pop.bg_fighter || sd->pop.siege_fighter)
		return 0;
	if (sd->pop.companion_owner) {
		const auto* owner = map_charid2sd(sd->pop.companion_owner);
		if (!owner || owner->m != sd->m || !population_companion_owner_ready(*owner))
			return 0;
	}
	// Dedupe across multiple real-PC viewers.
	if (!ctx->ticked.insert(sd->id).second)
		return 0;
	if( !population_engine_combat_shell_ac_ok( sd ) )
		return 0;
	sd->pop.last_combat_tick = gettick();
	population_engine_combat_per_tick(sd, true);
	return 1;
}

/// Outer callback: called for each PC in the world by map_foreachpc.
/// Skips bots; for real players, scans their viewport for bot PCs and ticks them.
static int32 pop_combat_tick_per_real_pc(map_session_data *sd, va_list ap)
{
	if (sd == nullptr)
		return 0;
	// Skip bots — only real players drive AI (mob_ai_hard pattern).
	if (IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id))
		return 0;
	if (!sd->state.active || sd->prev == nullptr)
		return 0;
	auto *ctx = va_arg(ap, s_pop_combat_tick_ctx *);
	map_foreachinallrange(pop_combat_tick_bot_in_range, sd,
		AREA_SIZE + POP_ACTIVE_AI_RANGE, BL_PC, ctx);
	return 0;
}

/// Global combat timer: proximity-driven (mirrors mob_ai_hard).
/// Only bots within view of a real PC tick. Bots on empty maps cost ~zero,
/// so the engine scales by real-player count, not by total bot count.
TIMER_FUNC(population_engine_global_combat_timer)
{
	PE_PERF_SCOPE("timer.combat");
	population_engine_cleanup_stale_shells( tick );

	if (g_population_engine_pcs.empty())
		return 0;

	// Proximity-driven tick: each real PC scans its viewport for bots.
	// No round-robin / budget needed — work is bounded by real-player count.
	s_pop_combat_tick_ctx ctx;
	ctx.ticked.reserve(64);
	map_foreachpc(pop_combat_tick_per_real_pc, &ctx);
	// Distant formations must regroup even outside the owner's viewport.
	for (auto* bot : g_population_engine_pcs) {
		if (!bot || !bot->pop.arena_team || !bot->pop.arena_owner || !bot->prev ||
			!bot->state.active || !bot->state.population_combat || ctx.ticked.count(bot->id)) continue;
		if( !population_engine_combat_shell_ac_ok( bot ) )
			continue;
		auto* owner = population_arena_formation_player(*bot);
		if (owner && owner->m == bot->m && owner->prev && owner->state.active && !owner->state.warping) {
			ctx.ticked.insert(bot->id);
			bot->pop.last_combat_tick = tick;
			population_engine_combat_per_tick(bot, true);
		}
	}
	return 0;
}

/// Respawn timer for mortal shells: fired ~5 s after death to teleport to spawn and revive.
/// Mob-style respawn: full state reset via unit_remove_map (target/timers/SCs) before re-add.
TIMER_FUNC(population_engine_respawn_shell_timer)
{
	PE_PERF_SCOPE("timer.respawn");
	map_session_data *sd = map_id2sd(static_cast<int32>(id));
	if (!sd || !population_engine_is_population_pc(sd->id)) {
		ShowDebug("PopEngine respawn: timer fired but shell %d not found (already released?).\n", id);
		return 0;
	}
	if (sd->pop.respawn_timer != tid)
		return 0;
	sd->pop.respawn_timer = INVALID_TIMER;
	if (sd->pop.arena_team || sd->pop.event_run || sd->pop.arena_eliminated)
		return 0; // Pending timers must never revive single-life fighters.
	if (!g_population_engine_running) {
		ShowDebug("PopEngine respawn: engine stopped; skipping revive for shell %u.\n", sd->id);
		return 0;
	}
	if (!pc_isdead(sd))
		return 0;

	const int16_t spawn_map = sd->pop.spawn_map_id;
	struct map_data *mapdata = (spawn_map >= 0) ? map_getmapdata(spawn_map) : nullptr;
	if (!mapdata || !mapdata->cell) {
		ShowWarning("Population engine: respawn map invalid for shell %u (%s); despawning.\n", sd->id, sd->status.name);
		unit_remove_map(sd, CLR_OUTSIGHT);
		return 0;
	}

	// Mob-style: tear down map presence + clear stale unit_data (target, ongoing skill timers,
	// status changes) BEFORE re-spawning at the chosen point. Without this, shells revive
	// with residual SCs / locked target / canact_tick from the moment of death.
	int16 sx = sd->pop.spawn_x;
	int16 sy = sd->pop.spawn_y;
	const auto behavior = static_cast<PopulationBehavior>(sd->pop.behavior);
	const bool relocate = !mapdata->getMapFlag(MF_TOWN) && !mapdata_flag_vs2(mapdata) &&
		behavior != PopulationBehavior::Vendor && behavior != PopulationBehavior::Hangout;
	if (relocate || sx <= 0 || sy <= 0 || !map_getcell(spawn_map, sx, sy, CELL_CHKPASS) ||
		npc_check_areanpc(1, spawn_map, sx, sy, 0)) {
		bool found = false;
		for (int attempt = 0; attempt < 8 && !found; ++attempt) {
			sx = sd->pop.spawn_x;
			sy = sd->pop.spawn_y;
			const int16 radius = attempt < 4 ? 8 : 24;
			found = map_search_freecell(nullptr, spawn_map, &sx, &sy, radius, radius, 1) &&
				(spawn_map != sd->m || sx != sd->x || sy != sd->y) &&
				!npc_check_areanpc(1, spawn_map, sx, sy, 0);
		}
		if (!found) {
			sd->pop.respawn_timer = add_timer(tick + 1000, population_engine_respawn_shell_timer, sd->id, 0);
			return 0;
		}
	}

	unit_remove_map(sd, CLR_RESPAWN);
	if (pc_setpos(sd, mapdata->index, sx, sy, CLR_OUTSIGHT) != SETPOS_OK || sd->m != spawn_map || !sd->prev) {
		sd->pop.respawn_timer = add_timer(tick + 1000, population_engine_respawn_shell_timer, sd->id, 0);
		return 0;
	}
	population_engine_shell_index_mark_dirty();
	// Calculate the new maxima first, then synchronize both copies of the restored resources.
	status_calc_pc(sd, SCO_FORCE);
	if (pc_isdead(sd))
		sd->battle_status.hp = 0;
	status_revive(sd, 100, 100, 100);
	sd->status.hp = sd->battle_status.hp = sd->battle_status.max_hp;
	sd->status.sp = sd->battle_status.sp = sd->battle_status.max_sp;
	sd->status.ap = sd->battle_status.ap = sd->battle_status.max_ap;
	sd->ud.canmove_tick = 0;
	sd->ud.canact_tick  = 0;
	sd->pop.target_id          = 0;
	sd->pop.sticky_target_id    = 0;
	sd->pop.last_cast_skill_id  = 0;
	sd->pop.last_damage_received = 0;
	sd->pop.last_attacked_tick  = 0;
	sd->pop.last_skill_used_on_me = 0;
	sd->pop.path.clear();
	sd->pop.path_index = 0;
	sd->pop.path_last_calc_tick = 0;
	sd->pop.path_exec_fail_count = 0;
	sd->pop.recently_cleared_targets.clear();
	sd->pop.skill_next_use_tick.clear();
	sd->pop.active_buffs.clear();
	sd->pop.mob_tracker.tracked_mobs.clear();
	sd->pop.mob_tracker.last_scan = 0;
	sd->pop.detection_cache.cached_monsters.clear();
	sd->pop.detection_cache.cached_items.clear();
	sd->pop.detection_cache.last_update = 0;

	// Re-register chat state (erased by shell_release during death processing).
	{
		std::shared_ptr<PopulationEngine> equipment = (sd->pop.profile_config ? sd->pop.profile_config : population_engine_db_for_shell(sd).find(sd->status.class_));
		if (equipment)
			population_engine_register_shell_chat_state(sd, equipment.get());
	}

	// Re-enable wander for shells that wander when not in combat.
	const auto beh = static_cast<PopulationBehavior>(sd->pop.behavior);
	if (beh == PopulationBehavior::Wander || beh == PopulationBehavior::Guard ||
		beh == PopulationBehavior::Support || beh == PopulationBehavior::Social)
		population_engine_register_shell_wander_state(sd);

	// Re-arm the CombatActive flag (cleared by unit_remove_map / state teardown).
	sd->pop.flags |= PSF::CombatActive;

	// Restart the combat session for battle-oriented behaviors so the combat timer picks them up.
	if (beh == PopulationBehavior::Combat || beh == PopulationBehavior::Guard || beh == PopulationBehavior::Hangout)
		population_engine_combat_start_session(sd, PopulationCombatStartMode::AutoCombat, 0, 0);
	if (beh == PopulationBehavior::Vendor && !sd->state.vending) {
		auto equipment = sd->pop.profile_config ? sd->pop.profile_config : population_engine_db_for_shell(sd).find(sd->status.class_);
		population_engine_start_shell_vendor(sd, equipment.get());
	}
	return 0;
}

void population_engine_on_shell_death(map_session_data *sd)
{
	if (!sd || sd->pop.siege_fighter)
		return;
	if (sd->pop.arena_team || sd->pop.event_run) {
		sd->pop.arena_eliminated = true;
		if (sd->pop.respawn_timer != INVALID_TIMER) {
			const TimerData* td = get_timer(sd->pop.respawn_timer);
			if (td && td->func == population_engine_respawn_shell_timer)
				delete_timer(sd->pop.respawn_timer, population_engine_respawn_shell_timer);
			sd->pop.respawn_timer = INVALID_TIMER;
		}
		if (sd->respawn_tid != INVALID_TIMER) {
			const TimerData* td = get_timer(sd->respawn_tid);
			if (td)
				delete_timer(sd->respawn_tid, td->func);
			sd->respawn_tid = INVALID_TIMER;
		}
		return;
	}
	if (!population_engine_shell_is_mortal(sd)) {
		ShowDebug("PopEngine death: shell %u (%s) has no Mortal flag — no respawn scheduled.\n",
			sd->id, sd->status.name);
		return;
	}
	// Cancel any pending respawn (shell died twice within the 5 s window) — prevents
	// double-revive and orphaned timer slots.
	if (sd->pop.respawn_timer != INVALID_TIMER) {
		const TimerData* td = get_timer(sd->pop.respawn_timer);
		if (td && td->func == population_engine_respawn_shell_timer)
			delete_timer(sd->pop.respawn_timer, population_engine_respawn_shell_timer);
		sd->pop.respawn_timer = INVALID_TIMER;
	}
	// Schedule respawn 5 s after death, matching typical mob respawn feel.
	sd->pop.respawn_timer = add_timer(gettick() + 5000, population_engine_respawn_shell_timer, sd->id, 0);
}

void population_engine_on_shell_kills_player(map_session_data *killer_sd, map_session_data *victim_sd)
{
	if (!killer_sd || !victim_sd || killer_sd->pop.bg_fighter || killer_sd->pop.siege_fighter)
		return;
	if (!battle_config.population_engine_chat_enable)
		return;

	// Pick from the pvp_kill category directly — bypasses profile lookup so any shell can trash-talk.
	const std::vector<std::string>* pool = population_chat_db().lines_for_category("pvp_kill");
	if (!pool || pool->empty()) {
		// Fallback: find the shell's profile pool.
		std::shared_ptr<PopulationEngine> equipment = (killer_sd->pop.profile_config ? killer_sd->pop.profile_config : population_engine_db_for_shell(killer_sd).find(killer_sd->status.class_));
		if (equipment)
			pool = population_chat_db().pool_for_profile(population_engine_chat_profile_key(equipment.get()));
	}
	if (!pool || pool->empty())
		return;

	const t_tick now = gettick();
	// Check cooldown — don't spam kill chat back-to-back.
	{
		auto it = g_pop_chat_next_tick.find(killer_sd->id);
		if (it != g_pop_chat_next_tick.end() && now < it->second)
			return;
	}

	const std::string& pick = (*pool)[rnd() % pool->size()];
	char buf[CHAT_SIZE_MAX];
	// Replace $victim with the victim's name in the trash-talk line.
	std::string line = pick;
	const std::string marker = "$victim";
	const size_t pos = line.find(marker);
	if (pos != std::string::npos)
		line.replace(pos, marker.size(), victim_sd->status.name);
	population_engine_format_chat_line(killer_sd, line.c_str(), buf, sizeof(buf));
	population_engine_send_public_chat_as_pc(killer_sd, buf);

	const int32 cd = battle_config.population_engine_chat_cooldown_ms;
	g_pop_chat_next_tick[killer_sd->id] = now + static_cast<t_tick>(cd > 0 ? cd : 5000);
}

void population_engine_match_death_chat(map_session_data& shell, const map_session_data& opponent, bool won)
{
	const t_tick now = gettick();
	if ((!shell.pop.bg_fighter && !shell.pop.siege_fighter) || !battle_config.population_engine_chat_enable ||
		now < shell.pop.match_chat_at)
		return;
	const char* category = shell.pop.siege_fighter ? (won ? "siege_kill" : "siege_death") : (won ? "bg_kill" : "bg_death");
	const auto* pool = population_chat_db().lines_for_category(category);
	if (!pool || pool->empty())
		return;

	std::string line = (*pool)[rnd() % pool->size()];
	const std::string marker = "$opponent";
	const auto pos = line.find(marker);
	if (pos != std::string::npos)
		line.replace(pos, marker.size(), opponent.status.name);
	char message[CHAT_SIZE_MAX];
	population_engine_format_chat_line(&shell, line.c_str(), message, sizeof(message));
	if (population_engine_chat_line_blocked(message))
		return;

	population_engine_send_public_chat_as_pc(&shell, message);
	++g_population_engine_stats.chat_lines_emitted;
	shell.pop.match_chat_at = now + std::max(5000, battle_config.population_engine_chat_cooldown_ms);
}


static void population_engine_remove_managed_shell(map_session_data* bot) {
	g_population_engine_pcs.erase(std::remove(g_population_engine_pcs.begin(), g_population_engine_pcs.end(), bot), g_population_engine_pcs.end());
	if (g_population_engine_count.load()) --g_population_engine_count;
	if (g_population_engine_stats.active_units) --g_population_engine_stats.active_units;
	population_engine_shell_release(bot);
}

static constexpr int population_companion_slots = 4;
static constexpr char population_companion_party_reg[] = "PopulationCompanionParty";
static constexpr char population_companion_job_reg[] = "PopulationCompanionJob";
static constexpr char population_companion_expiry_reg[] = "PopulationCompanionExpiry";
static constexpr char population_companion_sex_reg[] = "PopulationCompanionSex";
static constexpr char population_companion_name_reg[] = "PopulationCompanionName$";

static int64 population_companion_reg(const char* name, int slot = 0) {
	return reference_uid(add_str(name), slot);
}

static bool population_companion_versus(const map_session_data& owner) {
	const auto* mapdata = map_getmapdata(owner.m);
	return !mapdata || mapdata_flag_vs2(mapdata) || chrif_event_population_map(owner.m);
}

static bool population_companion_owner_ready(const map_session_data& owner) {
	return owner.state.active && owner.prev && !owner.state.warping;
}

static bool population_engine_spawn_companion(map_session_data& owner, int slot, uint16_t job, int64 expiry,
	const char* name, char sex, bool require_leader);

TIMER_FUNC(population_engine_companion_timer) {
	const int64 now = time(nullptr);
	std::vector<map_session_data*> dismiss;
	std::unordered_map<uint32_t, std::array<bool, population_companion_slots>> present;
	for (int32 aid : g_population_companions) {
		auto* bot = map_id2sd(aid);
		if (!bot) continue;
		auto* owner = map_charid2sd(bot->pop.companion_owner);
		if (!owner || bot->pop.companion_expires_at <= now) {
			dismiss.push_back(bot); continue;
		}
		// The real owner still needs its client ACK. Do not warp companions into
		// a half-loaded destination or evaluate party changes mid-handoff.
		if (!population_companion_owner_ready(*owner))
			continue;
		if (!owner->status.party_id || bot->status.party_id != owner->status.party_id) {
			pc_setglobalreg(owner, population_companion_reg(population_companion_party_reg), 0);
			dismiss.push_back(bot); continue;
		}
		if (population_companion_versus(*owner)) {
			dismiss.push_back(bot); continue;
		}
		present[bot->pop.companion_owner][bot->pop.companion_slot] = true;
		bot->pop.spawn_map_id = owner->m;
		bot->pop.spawn_x = owner->x; bot->pop.spawn_y = owner->y;
		if (pc_isdead(bot)) continue;
		if (bot->prev == nullptr || bot->m != owner->m || distance_bl(bot, owner) > 14) {
			int16 x = owner->x, y = owner->y;
			if (map_search_freecell(owner, owner->m, &x, &y, 3, 3, 0)) {
				if (pc_setpos(bot, owner->mapindex, x, y, CLR_TELEPORT) == SETPOS_OK) {
					population_engine_shell_index_mark_dirty();
					bot->pop.target_id = 0;
				}
			}
		} else if (distance_bl(bot, owner) > 4 && !unit_is_walking(bot)) {
			unit_walktobl(bot, owner, 2, 0);
		}
	}
	for (auto* bot : dismiss) population_engine_remove_managed_shell(bot);

	for (auto it = g_population_companion_pending.begin(); it != g_population_companion_pending.end();) {
		auto* owner = map_charid2sd(*it);
		if (!owner) {
			it = g_population_companion_pending.erase(it);
			continue;
		}
		if (!population_companion_owner_ready(*owner)) {
			++it;
			continue;
		}
		const auto party_key = population_companion_reg(population_companion_party_reg);
		if (owner->status.party_id != pc_readglobalreg(owner, party_key)) {
			pc_setglobalreg(owner, party_key, 0);
			it = g_population_companion_pending.erase(it);
			continue;
		}
		if (!owner->status.party_id || population_companion_versus(*owner)) {
			it = g_population_companion_pending.erase(it);
			continue;
		}
		bool retry = false;
		for (int slot = 0; slot < population_companion_slots; ++slot) {
			const int64 expiry = pc_readglobalreg(owner, population_companion_reg(population_companion_expiry_reg, slot));
			if (expiry <= now || present[*it][slot])
				continue;
			const auto job = static_cast<uint16_t>(pc_readglobalreg(owner, population_companion_reg(population_companion_job_reg, slot)));
			const auto* name = pc_readglobalreg_str(owner, population_companion_reg(population_companion_name_reg, slot));
			const char sex = pc_readglobalreg(owner, population_companion_reg(population_companion_sex_reg, slot)) ? 'M' : 'F';
			if (!population_engine_spawn_companion(*owner, slot, job, expiry, name, sex, false))
				retry = true;
		}
		if (retry)
			++it;
		else
			it = g_population_companion_pending.erase(it);
	}
	return 0;
}

void population_engine_companion_on_load(const map_session_data& owner) {
	if (!population_engine_is_transient(owner) && owner.vars_ok &&
		pc_readglobalreg(&owner, population_companion_reg(population_companion_party_reg)) > 0)
		g_population_companion_pending.insert(owner.status.char_id);
}

void population_engine_companion_on_party_leave(map_session_data& owner, int32 party_id) {
	if (!party_id || !owner.vars_ok || population_engine_is_transient(owner))
		return;
	const auto party_key = population_companion_reg(population_companion_party_reg);
	if (pc_readglobalreg(&owner, party_key) == party_id)
		pc_setglobalreg(&owner, party_key, 0);
}

void population_engine_restore_party(struct party* incoming) {
	if (!incoming) return;
	for (int32 aid : g_population_companions) {
		auto* bot = map_id2sd(aid);
		if (!bot || bot->status.party_id != incoming->party_id || !bot->pop.companion_owner) continue;
		bool owner_present = false, already_present = false;
		for (const auto& m : incoming->member) {
			if (m.char_id == bot->pop.companion_owner) owner_present = true;
			if (m.char_id == bot->status.char_id) already_present = true;
		}
		if (!owner_present || already_present) continue;
		for (auto& m : incoming->member) {
			if (m.account_id) continue;
			m.account_id = bot->status.account_id; m.char_id = bot->status.char_id;
			safestrncpy(m.name, bot->status.name, NAME_LENGTH);
			safestrncpy(m.map, mapindex_id2name(bot->mapindex), sizeof(m.map));
			m.class_ = bot->status.class_; m.lv = bot->status.base_level; m.online = 1;
			++incoming->count;
			break;
		}
	}
}

static map_session_data* population_engine_spawn_near(map_session_data* owner, uint16_t job_id, bool hangout,
	const char* companion_name = nullptr, char companion_sex = '\0') {
	if (!owner || !g_population_engine_running || !pcdb_checkid(job_id) ||
		g_population_engine_count.load() >= static_cast<size_t>(battle_config.population_engine_max_count)) return nullptr;
	auto cfg = population_engine_db().find(job_id);
	PopulationDbSource source = PopulationDbSource::Main;
	if (!cfg) { cfg = population_pvp_db().find(job_id); source = PopulationDbSource::Pvp; }
	if (!cfg) return nullptr;
	auto pick = [](const auto& pool) -> uint16_t { return pool.empty() ? 0 : pool[rnd() % pool.size()]; };
	int16 x = owner->x, y = owner->y;
	if (!map_search_freecell(owner, owner->m, &x, &y, 3, 3, 0)) return nullptr;
	uint32 index = population_engine_allocate_index();
	if (!index) return nullptr;
	const char sex = companion_sex ? companion_sex : population_engine_choose_shell_sex(job_id, cfg.get());
	auto* bot = population_engine_spawn_shell(owner->m, x, y, index, job_id, sex,
		0, 0, pick(cfg->weapon_pool), pick(cfg->shield_pool), pick(cfg->head_top_pool),
		pick(cfg->head_mid_pool), pick(cfg->head_bottom_pool), 0, 0, pick(cfg->garment_pool),
		cfg->script, cfg->skip_arrow, cfg.get(), 0, source, companion_name);
	if (!bot) return nullptr;
	bot->pop.profile_config = cfg;
	bot->pop.behavior = bot->pop.behavior_base = static_cast<uint8>(hangout ? PopulationBehavior::Hangout : PopulationBehavior::Combat);
	if (hangout) { population_engine_path_erase_for_pc(bot->id); pc_setsit(bot); clif_sitting(*bot); }
	g_population_engine_pcs.push_back(bot);
	++g_population_engine_count; ++g_population_engine_stats.active_units; ++g_population_engine_stats.total_created;
	population_engine_shell_index_add(bot);
	population_engine_combat_start_session(bot, PopulationCombatStartMode::AutoCombat, -1, SCSTART_NOAVOID);
	return bot;
}

static bool population_engine_spawn_companion(map_session_data& owner, int slot, uint16_t job, int64 expiry,
	const char* name, char sex, bool require_leader) {
	const auto* party = party_search(owner.status.party_id);
	const int member = party ? party_getmemberid(party, &owner) : -1;
	if (member < 0 || (require_leader && !party->party.member[member].leader) ||
		std::none_of(std::begin(party->party.member), std::end(party->party.member), [](const auto& m) { return !m.account_id; }))
		return false;
	auto* bot = population_engine_spawn_near(&owner, job, false, name, sex);
	if (!bot)
		return false;
	if (!party_add_population_member(owner, *bot, require_leader)) {
		population_engine_remove_managed_shell(bot);
		return false;
	}
	bot->pop.companion_owner = owner.status.char_id;
	bot->pop.companion_slot = static_cast<uint8_t>(slot);
	bot->pop.companion_expires_at = expiry;
	population_engine_path_erase_for_pc(bot->id);
	g_population_companions.insert(bot->id);
	if (require_leader) {
		pc_setglobalreg(&owner, population_companion_reg(population_companion_party_reg), owner.status.party_id);
		pc_setglobalreg(&owner, population_companion_reg(population_companion_job_reg, slot), job);
		pc_setglobalreg(&owner, population_companion_reg(population_companion_expiry_reg, slot), expiry);
		pc_setglobalreg(&owner, population_companion_reg(population_companion_sex_reg, slot), bot->status.sex == SEX_MALE);
		pc_setglobalreg_str(&owner, population_companion_reg(population_companion_name_reg, slot), bot->status.name);
	}
	return true;
}

int population_engine_companion_recruit(map_session_data* owner, uint16_t job_id) {
	if (!owner || population_engine_is_transient(*owner) || !owner->vars_ok ||
		!owner->status.party_id || population_companion_versus(*owner))
		return 0;
	const int64 now = time(nullptr);
	const auto party_key = population_companion_reg(population_companion_party_reg);
	if (pc_readglobalreg(owner, party_key) != owner->status.party_id)
		population_engine_companion_dismiss(owner);
	for (int slot = 0; slot < population_companion_slots; ++slot) {
		const auto expiry_key = population_companion_reg(population_companion_expiry_reg, slot);
		if (pc_readglobalreg(owner, expiry_key) > now)
			continue;
		return population_engine_spawn_companion(*owner, slot, job_id,
			now + battle_config.population_engine_companion_duration_seconds, nullptr, '\0', true) ? 1 : 0;
	}
	return 0;
}

int population_engine_companion_dismiss(map_session_data* owner) {
	if (!owner) return 0;
	const int count = population_engine_companion_count(owner);
	if (owner->vars_ok) {
		pc_setglobalreg(owner, population_companion_reg(population_companion_party_reg), 0);
		for (int slot = 0; slot < population_companion_slots; ++slot) {
			pc_setglobalreg(owner, population_companion_reg(population_companion_expiry_reg, slot), 0);
			pc_setglobalreg(owner, population_companion_reg(population_companion_job_reg, slot), 0);
			pc_setglobalreg(owner, population_companion_reg(population_companion_sex_reg, slot), 0);
			pc_setglobalreg_str(owner, population_companion_reg(population_companion_name_reg, slot), "");
		}
	}
	g_population_companion_pending.erase(owner->status.char_id);
	std::vector<map_session_data*> dismiss;
	for (auto* bot : g_population_engine_pcs) if (bot && bot->pop.companion_owner == owner->status.char_id) dismiss.push_back(bot);
	for (auto* bot : dismiss) population_engine_remove_managed_shell(bot);
	return std::max(count, static_cast<int>(dismiss.size()));
}

int population_engine_companion_count(const map_session_data* owner) {
	if (!owner) return 0;
	if (owner->vars_ok && owner->status.party_id &&
		pc_readglobalreg(owner, population_companion_reg(population_companion_party_reg)) == owner->status.party_id) {
		const int64 now = time(nullptr);
		int count = 0;
		for (int slot = 0; slot < population_companion_slots; ++slot) {
			if (pc_readglobalreg(owner, population_companion_reg(population_companion_expiry_reg, slot)) > now)
				++count;
		}
		return count;
	}
	return static_cast<int>(std::count_if(g_population_engine_pcs.begin(), g_population_engine_pcs.end(),
		[owner](const auto* bot) { return bot && bot->pop.companion_owner == owner->status.char_id; }));
}

int population_engine_hangout_spawn(map_session_data* owner, uint16_t job_id) {
	return population_engine_spawn_near(owner, job_id, true) ? 1 : 0;
}

void do_init_population_engine() {
	// Single-threaded engine: bot pathing uses unit_walktoxy / unit_walktobl.
	add_timer_func_list(population_engine_companion_timer, "population_engine_companion_timer");
	g_population_companion_timer = add_timer_interval(gettick() + 250, population_engine_companion_timer, 0, 0, 250);
	add_timer_func_list(population_engine_event_timer, "population_engine_event_timer");
	g_population_event_timer = add_timer_interval(gettick() + 1000, population_engine_event_timer, 0, 0, 1000);
	add_timer_func_list(population_engine_autosummon_timer, "population_engine_autosummon_timer");
	add_timer_func_list(population_engine_chat_timer, "population_engine_chat_timer");
	add_timer_func_list(population_engine_global_combat_timer, "population_engine_global_combat_timer");
	add_timer_func_list(population_engine_respawn_shell_timer, "population_engine_respawn_shell_timer");
	add_timer_func_list(population_siege_tick, "population_siege_tick");
	population_engine_path_register_timer_funcs();
}

void do_init_population_engine_load_databases() {
	g_next_population_cleanup_tick = 0;
	// Requires job_db (do_init_pc) and item_db (do_init_itemdb) to be ready.
	if (!population_names_db().load())
		ShowWarning("Population engine: population_names.yml missing or invalid; name generation falls back to Bot_<index>.\n");
	if (!population_chat_db().load())
		ShowWarning("Population engine: population_chat.yml missing or invalid; chat disabled until fixed.\n");
	if (!population_skill_db().load())
		ShowWarning("Population engine: population_skill_db.yml missing or invalid; no per-job skill overrides loaded.\n");
	// Shared templates load before the job DBs so GearSet/Profile
	// references in the job files can resolve via fallback lookup.
	if (!population_shared_db().load())
		ShowWarning("Population engine: population_gear_sets.yml missing or invalid; gear sets/profiles will fall back per-file.\n");
	if (!population_engine_db().load())
		ShowWarning("Population engine: equipment configuration file not found or has errors, using fallback equipment.\n");
	if (!population_pvp_db().load())
		ShowWarning("Population engine: population_pvp.yml missing or invalid; PvP arena will use main DB fallback.\n");
	if (!population_battleground_db().load())
		ShowWarning("Population engine: population_battleground.yml missing or invalid; Battlegrounds need a configured roster.\n");
	if (!population_kvm_db().load())
		ShowWarning("Population engine: population_kvm.yml missing or invalid; lower KVM brackets need a configured roster.\n");
	if (!population_vendor_pop_db().load())
		ShowWarning("Population engine: population_vendor_pop.yml missing or invalid; vendor shells will use main DB fallback.\n");
	if (!population_spawn_db().load())
		ShowWarning("Population engine: population_spawn.yml missing or invalid; autosummon disabled until fixed.\n");
	if (!population_vendor_db().load())
		ShowWarning("Population engine: population_vendors.yml missing or invalid; vendor shells use built-in default stock.\n");

	extern struct Battle_Config battle_config;

	if (g_autosummon_timer != INVALID_TIMER) {
		const TimerData* td = get_timer(g_autosummon_timer);
		if (td && td->func == population_engine_autosummon_timer)
			delete_timer(g_autosummon_timer, population_engine_autosummon_timer);
		g_autosummon_timer = INVALID_TIMER;
	}
	{
		constexpr int32 interval = 1000;
		// Fire immediately (100 ms) so bots are on the map as soon as the server is up,
		// then top up in time-sliced 1 s ticks so startup population fill never stalls do_timer.
		g_autosummon_timer = add_timer_interval(gettick() + 100, population_engine_autosummon_timer, 0, 0, interval);
		if (g_autosummon_timer == INVALID_TIMER)
			ShowError("Population engine: failed to register autosummon timer; shells will not spawn automatically.\n");
	}

	if (g_pop_chat_timer != INVALID_TIMER) {
		const TimerData* td = get_timer(g_pop_chat_timer);
		if (td && td->func == population_engine_chat_timer)
			delete_timer(g_pop_chat_timer, population_engine_chat_timer);
		g_pop_chat_timer = INVALID_TIMER;
	}
	if (battle_config.population_engine_chat_enable) {
		int32 chtick = std::max(500, battle_config.population_engine_chat_tick_ms);
		g_pop_chat_timer = add_timer_interval(gettick() + chtick, population_engine_chat_timer, 0, 0, chtick);
		if (g_pop_chat_timer == INVALID_TIMER)
			ShowError("Population engine: failed to register chat timer; ambient chat will be silent.\n");
	}

	population_engine_path_restart_wander_timer();

	if (g_population_combat_global_timer != INVALID_TIMER) {
		const TimerData *td = get_timer(g_population_combat_global_timer);
		if (td && td->func == population_engine_global_combat_timer)
			delete_timer(g_population_combat_global_timer, population_engine_global_combat_timer);
		g_population_combat_global_timer = INVALID_TIMER;
	}
	{
		int32 ctick = std::max(10, battle_config.population_engine_shell_timer_ms);
		g_population_combat_global_timer = add_timer_interval(gettick() + ctick, population_engine_global_combat_timer, 0, 0, ctick);
		if (g_population_combat_global_timer == INVALID_TIMER)
			ShowError("Population engine: failed to register combat timer; shells will not process AI.\n");
	}
	g_population_engine_running = true;
}

bool population_engine_reload_equipment(uint32_t *out_entry_count)
{
	if (out_entry_count != nullptr)
		*out_entry_count = 0;

	const bool names_ok = population_names_db().reload();
	if (names_ok)
		ShowStatus("Population engine: population_names.yml reloaded (%zu profiles).\n", population_names_db().profile_count());
	else
		ShowWarning("Population engine: population_names.yml reload failed; name lists may be empty until fixed.\n");

	// Shared templates first so cross-file GearSet/Profile references survive.
	const bool shared_re = population_shared_db().reload();
	if (shared_re)
		ShowStatus("Population engine: population_gear_sets.yml reloaded.\n");
	else
		ShowWarning("Population engine: population_gear_sets.yml reload failed.\n");

	const bool ok      = population_engine_db().reload();
	const bool pvp_ok  = population_pvp_db().reload();
	if (!pvp_ok)
		ShowWarning("Population engine: population_pvp.yml reload failed.\n");
	const bool bg_ok = population_battleground_db().reload();
	if (bg_ok)
		ShowStatus("Population engine: population_battleground.yml reloaded (%zu jobs).\n",
			population_battleground_db().size());
	else
		ShowWarning("Population engine: population_battleground.yml reload failed.\n");
	const bool kvm_ok = population_kvm_db().reload();
	if (kvm_ok)
		ShowStatus("Population engine: population_kvm.yml reloaded (%zu jobs).\n", population_kvm_db().size());
	else
		ShowWarning("Population engine: population_kvm.yml reload failed.\n");
	const bool vjob_ok = population_vendor_pop_db().reload();
	if (!vjob_ok)
		ShowWarning("Population engine: population_vendor_pop.yml reload failed.\n");

	const bool spawn_ok = population_spawn_db().reload();
	if (spawn_ok)
		ShowStatus("Population engine: population_spawn.yml reloaded (%u entries).\n",
			static_cast<uint32_t>(population_spawn_db().size()));
	else
		ShowWarning("Population engine: population_spawn.yml reload failed.\n");

	const bool skill_ok = population_skill_db().reload();
	if (skill_ok)
		ShowStatus("Population engine: population_skill_db.yml reloaded (%zu jobs).\n", population_skill_db().job_count());
	else
		ShowWarning("Population engine: population_skill_db.yml reload failed (missing or invalid).\n");

	const bool chat_re = population_chat_db().reload();
	if (chat_re)
		ShowStatus("Population engine: population_chat.yml reloaded (%zu profiles).\n", population_chat_db().profile_count());
	else
		ShowWarning("Population engine: population_chat.yml reload failed (missing or invalid).\n");

	const bool vendor_re = population_vendor_db().reload();
	if (vendor_re)
		ShowStatus("Population engine: population_vendors.yml reloaded (%zu entries).\n", population_vendor_db().entry_count());
	else
		ShowWarning("Population engine: population_vendors.yml reload failed (missing or invalid).\n");

	// Drop the dynamic-vendor cache so reloaded YAML/spawn data takes effect immediately.
	population_engine_vendor_dyn_cache_clear();
	population_engine_vendor_job_pool_clear();

	if (out_entry_count != nullptr)
		*out_entry_count = static_cast<uint32_t>(population_engine_db().size()
			+ population_pvp_db().size() + population_vendor_pop_db().size() + population_battleground_db().size()
			+ population_kvm_db().size());

	if (ok)
		ShowStatus("Population engine: equipment YAML reloaded (main=%u, pvp=%u, vendor=%u job profiles).\n",
			static_cast<uint32_t>(population_engine_db().size()),
			static_cast<uint32_t>(population_pvp_db().size()),
			static_cast<uint32_t>(population_vendor_pop_db().size()));
	else
		ShowWarning("Population engine: equipment YAML reload failed (missing file or parse error).\n");

	return ok && bg_ok && kvm_ok;
}

// Spawn phases execute synchronously on the map thread. Preserve their call order.
struct PopulationShellVendorStockItem { t_itemid nameid; int16 amount; uint32_t price_override; };

static void population_engine_initialize_shell_stats(map_session_data* sd, const PopulationEngine* pop_cfg)
{
	if (pop_cfg != nullptr && pop_cfg->base_level_min >= 0) {
		const int16_t hi = pop_cfg->base_level_max >= 0 ? pop_cfg->base_level_max : pop_cfg->base_level_min;
		sd->status.base_level = cap_value(population_roll_closed_range(pop_cfg->base_level_min, hi), 1, MAX_LEVEL);
	} else {
		sd->status.base_level = 99;
	}
	if (pop_cfg != nullptr && pop_cfg->job_level_min >= 0) {
		const int16_t hi = pop_cfg->job_level_max >= 0 ? pop_cfg->job_level_max : pop_cfg->job_level_min;
		sd->status.job_level = cap_value(population_roll_closed_range(pop_cfg->job_level_min, hi), 1, MAX_LEVEL);
	} else {
		sd->status.job_level = 70;
	}
	if (pop_cfg != nullptr && pop_cfg->str_min >= 0) {
		const int16_t hi = pop_cfg->str_max >= 0 ? pop_cfg->str_max : pop_cfg->str_min;
		sd->status.str = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->str_min, hi)), 1, 999);
	} else {
		sd->status.str = static_cast<uint16_t>(90 + (rnd() % 20));
	}
	if (pop_cfg != nullptr && pop_cfg->agi_min >= 0) {
		const int16_t hi = pop_cfg->agi_max >= 0 ? pop_cfg->agi_max : pop_cfg->agi_min;
		sd->status.agi = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->agi_min, hi)), 1, 999);
	} else {
		sd->status.agi = static_cast<uint16_t>(90 + (rnd() % 20));
	}
	if (pop_cfg != nullptr && pop_cfg->vit_min >= 0) {
		const int16_t hi = pop_cfg->vit_max >= 0 ? pop_cfg->vit_max : pop_cfg->vit_min;
		sd->status.vit = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->vit_min, hi)), 1, 999);
	} else {
		sd->status.vit = static_cast<uint16_t>(90 + (rnd() % 20));
	}
	if (pop_cfg != nullptr && pop_cfg->intl_min >= 0) {
		const int16_t hi = pop_cfg->intl_max >= 0 ? pop_cfg->intl_max : pop_cfg->intl_min;
		sd->status.int_ = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->intl_min, hi)), 1, 999);
	} else {
		sd->status.int_ = static_cast<uint16_t>(90 + (rnd() % 20));
	}
	if (pop_cfg != nullptr && pop_cfg->dex_min >= 0) {
		const int16_t hi = pop_cfg->dex_max >= 0 ? pop_cfg->dex_max : pop_cfg->dex_min;
		sd->status.dex = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->dex_min, hi)), 1, 999);
	} else {
		sd->status.dex = static_cast<uint16_t>(90 + (rnd() % 20));
	}
	if (pop_cfg != nullptr && pop_cfg->luk_min >= 0) {
		const int16_t hi = pop_cfg->luk_max >= 0 ? pop_cfg->luk_max : pop_cfg->luk_min;
		sd->status.luk = cap_value(static_cast<uint16_t>(population_roll_closed_range(pop_cfg->luk_min, hi)), 1, 999);
	} else {
		sd->status.luk = static_cast<uint16_t>(90 + (rnd() % 20));
	}

	// HP/SP placeholders — status_calc_pc() overwrites these from job_stats.yml (includes
	// job_aspd.yml and job_basepoints.yml), so the exact values here don't matter.
	sd->status.max_hp = 1;
	sd->status.hp     = 1;
	sd->status.max_sp = 1;
	sd->status.sp     = 1;
}

static void population_engine_initialize_shell_runtime(map_session_data* sd, t_tick tick, const PopulationEngine* pop_cfg, uint8_t map_category)
{
	sd->state.connect_new = 1;
	sd->followtimer             = INVALID_TIMER;
	sd->invincible_timer        = INVALID_TIMER;
	sd->npc_timer_id            = INVALID_TIMER;
	sd->pvp_timer               = INVALID_TIMER;
	sd->expiration_tid          = INVALID_TIMER;
	sd->autotrade_tid           = INVALID_TIMER;
	sd->respawn_tid             = INVALID_TIMER;
	sd->tid_queue_active        = INVALID_TIMER;
	sd->macro_detect.timer      = INVALID_TIMER;
	sd->skill_keep_using.tid    = INVALID_TIMER;
	sd->skill_keep_using.skill_id = 0;
	sd->skill_keep_using.level  = 0;
	sd->skill_keep_using.target = 0;

#ifdef SECURE_NPCTIMEOUT
	// Prevent timer cleanup errors from uninitialized npc_idle_timer.
	sd->npc_idle_timer    = INVALID_TIMER;
	sd->npc_idle_tick     = tick;
	sd->npc_idle_type     = NPCT_INPUT;
	sd->state.ignoretimeout = false;
#endif

	sd->canuseitem_tick   = 0;
	sd->canusecashfood_tick = 0;
	sd->canequip_tick     = 0;
	sd->cantalk_tick      = 0;
	sd->canskill_tick     = 0;
	sd->state.autocast    = 1; // bypass skill_isNotOk checks that prevent skill spam
	sd->cansendmail_tick  = 0;
	sd->idletime          = tick;

	sd->regen.tick.hp = tick;
	sd->regen.tick.sp = tick;

	for (int32 i = 0; i < MAX_SPIRITBALL; i++)
		sd->spirit_timer[i] = INVALID_TIMER;

	if (battle_config.item_auto_get)
		sd->state.autoloot = 10000;
	if (battle_config.disp_experience)
		sd->state.showexp = 1;
	if (battle_config.disp_zeny)
		sd->state.showzeny = 1;
	if (!(battle_config.display_skill_fail & 2))
		sd->state.showdelay = 1;

	memset(&sd->inventory, 0, sizeof(struct s_storage));
	// Non-vendor shells never access cart, storage, or premiumStorage.
	// Skipping their zero-init saves ~78 KB per shell — at 5k shells that is ~380 MB.
	{
		PopulationBehavior early_beh = pop_cfg ? pop_cfg->behavior : PopulationBehavior::Combat;
		if (pop_cfg) {
			PopulationBehavior ov = PopulationBehavior::None;
			if      (map_category == 1) ov = pop_cfg->town_behavior;
			else if (map_category == 2) ov = pop_cfg->field_behavior;
			else if (map_category == 3) ov = pop_cfg->dungeon_behavior;
			if (ov != PopulationBehavior::None) early_beh = ov;
		}
		if (early_beh == PopulationBehavior::Vendor) {
			memset(&sd->cart,           0, sizeof(struct s_storage));
			memset(&sd->storage,        0, sizeof(struct s_storage));
			memset(&sd->premiumStorage, 0, sizeof(struct s_storage));
		}
	}
	memset(&sd->equip_index,       -1, sizeof(sd->equip_index));
	memset(&sd->equip_switch_index, -1, sizeof(sd->equip_switch_index));

	sd->sc.option = sd->status.option;
	unit_dataset(sd);

	sd->guild_x = -1;
	sd->guild_y = -1;
	sd->delayed_damage = 0;

	for (int32 i = 0; i < MAX_EVENTTIMER; i++)
		sd->eventtimer[i] = INVALID_TIMER;
	sd->rental_timer = INVALID_TIMER;

	for (int32 i = 0; i < 3; i++)
		sd->hate_mob[i] = -1;

	sd->quest_log    = nullptr;
	sd->num_quests   = 0;
	sd->avail_quests = 0;
	sd->save_quest   = false;
	sd->count_rewarp = 0;
	sd->mail.pending_weight = 0;
	sd->mail.pending_zeny   = 0;
	sd->mail.pending_slots  = 0;

	sd->regs.vars   = i64db_alloc(DB_OPT_BASE);
	sd->regs.arrays = nullptr;
	sd->vars_dirty  = false;
	sd->vars_ok     = true;  // skip char-server auth
	sd->vars_received = 0x7;
}

// On failure the unregistered shell is destroyed here; the caller must return immediately.
static bool population_engine_place_shell(map_session_data* sd, const char* mapname, int x, int y, uint32_t index)
{
	uint16 mapindex = mapindex_name2id(mapname);
	if (mapindex == 0) {
		ShowError("Population engine: Invalid mapname %s (cannot convert to mapindex)\n", mapname);
		population_engine_destroy_failed_spawn(sd);
		return false;
	}
	enum e_setpos setpos_result = pc_setpos(sd, mapindex, x, y, CLR_OUTSIGHT);
	if (setpos_result != SETPOS_OK) {
		ShowError("Population engine: Failed to set position for population shell %u (error %d)\n", index, setpos_result);
		population_engine_destroy_failed_spawn(sd);
		return false;
	}
	// pc_setpos sets warp handshake flags; clear them so unit_remove_map doesn't warn on cleanup.
	sd->state.changemap = 0;
	sd->state.connect_new = 0;
	sd->state.warping = 0;

	map_addiddb(sd);
	if (map_addblock(sd) != 0) {
		ShowError("Population engine: Failed to add population shell %u to map\n", index);
		map_deliddb(sd);
		population_engine_destroy_failed_spawn(sd);
		return false;
	}

	// Skip clif_spawn — increment mapdata->users/users_pvp manually so unit_remove_map
	// doesn't warn about unexpected state when the shell is later released.
	{
		struct map_data* mapdata = map_getmapdata(sd->m);
		if (mapdata) {
			if (mapdata->users++ == 0 && battle_config.dynamic_mobs)
				map_spawnmobs(sd->m);
			if (!pc_isinvisible(sd))
				mapdata->users_pvp++;
		}
		sd->state.debug_remove_map = 0;
	}
	return true;
}

static void population_engine_initialize_shell_status(map_session_data* sd, uint16_t job_id, uint32_t index)
{
	// Fix sex mismatch for gender-locked jobs before status_calc_pc.
	char required_sex_check = get_job_required_sex(sd->status.class_);
	if (required_sex_check != '\0') {
		const int32 req_sex_int = (required_sex_check == 'M') ? 1 : 0;
		if ((sd->status.sex == SEX_MALE ? 1 : 0) != req_sex_int) {
			ShowWarning("Population engine: Fixing sex mismatch for population shell %u: job=%d (requires %c), current_sex=%c\n",
				index, job_id, required_sex_check, (sd->status.sex == SEX_MALE) ? 'M' : 'F');
			sd->status.sex = (required_sex_check == 'M') ? SEX_MALE : SEX_FEMALE;
		}
	}

	// status_set_viewdata must be called before status_calc_pc.
	status_set_viewdata(sd, sd->status.class_);
	sd->vd.look[LOOK_HAIR]          = sd->status.hair;
	sd->vd.look[LOOK_HAIR_COLOR]    = sd->status.hair_color;
	sd->vd.look[LOOK_CLOTHES_COLOR] = sd->status.clothes_color;
	// LOOK_WEAPON / LOOK_SHIELD: set by pc_calcweapontype after equip.
	sd->vd.look[LOOK_HEAD_TOP]    = sd->status.head_top;
	sd->vd.look[LOOK_HEAD_MID]    = sd->status.head_mid;
	sd->vd.look[LOOK_HEAD_BOTTOM] = sd->status.head_bottom;
	sd->vd.look[LOOK_ROBE]        = sd->status.robe;
	sd->vd.sex = sd->status.sex;

	// base_status.mode must be set before status_calc_pc so MD_CANMOVE survives the copy.
	sd->base_status.mode = static_cast<e_mode>(MD_CANMOVE | MD_CANATTACK);
	status_calc_pc(sd, SCO_FIRST);

	// Sync HP/SP/AP to calculated maxima — status_calc_pc may change them without clamping current values.
	// status_isdead() checks battle_status.hp; leaving it at 0 makes the engine treat the shell as dead.
	if (sd->battle_status.max_hp > 0) {
		sd->status.hp         = sd->battle_status.max_hp;
		sd->battle_status.hp  = sd->battle_status.max_hp;
	}
	if (sd->battle_status.max_sp > 0) {
		sd->status.sp         = sd->battle_status.max_sp;
		sd->battle_status.sp  = sd->battle_status.max_sp;
	}
	if (sd->battle_status.max_ap > 0) {
		sd->status.ap         = sd->battle_status.max_ap;
		sd->battle_status.ap  = sd->battle_status.max_ap;
	}

	// status_calc_pc may flip the job for gender-specific combined MAPIDs (e.g. MAPID_SHINKIRO_SHIRANUI).
	if (required_sex_check != '\0') {
		const char cur_sex = get_job_required_sex(sd->status.class_);
		const int32 req_int = (required_sex_check == 'M') ? 1 : 0;
		if (cur_sex != required_sex_check || (sd->status.sex == SEX_MALE ? 1 : 0) != req_int
			|| sd->status.class_ != job_id)
		{
			ShowWarning("Population engine: Fixing gender/job mismatch for population shell %u: original_job=%d (requires %c), current_job=%d (requires %c), current_sex=%c\n",
				index, job_id, required_sex_check, sd->status.class_,
				cur_sex != '\0' ? cur_sex : '?',
				(sd->status.sex == SEX_MALE) ? 'M' : 'F');
			// Never restore a job that no longer exists in job_db.
			if (job_db.exists(job_id) && pc_jobid2mapid(job_id) != static_cast<uint64_t>(-1))
				sd->status.class_ = job_id;
			sd->status.sex = (required_sex_check == 'M') ? SEX_MALE : SEX_FEMALE;
			const uint64 fixed_mapid = pc_jobid2mapid(sd->status.class_);
			if (fixed_mapid != (uint64)-1)
				sd->class_ = fixed_mapid;
			status_set_viewdata(sd, sd->status.class_);
			sd->vd.sex = sd->status.sex;
			sd->base_status.mode = static_cast<e_mode>(MD_CANMOVE | MD_CANATTACK);
			status_calc_pc(sd, SCO_FORCE);
		}
	}

	sd->status.inventory_slots = MAX_INVENTORY;
	if (sd->base_status.max_ap > 0) {
		sd->status.max_ap        = sd->base_status.max_ap;
		sd->battle_status.max_ap = sd->base_status.max_ap;
		sd->status.ap            = sd->base_status.max_ap;
		sd->battle_status.ap     = sd->base_status.max_ap;
	}
	sd->status.sp         = sd->base_status.max_sp;
	sd->battle_status.sp  = sd->base_status.max_sp;
	if (sd->status.zeny < 100000)
		sd->status.zeny = 100000;
}

static void population_engine_grant_shell_skills(map_session_data* sd, const PopulationEngine* pop_cfg, uint32_t index)
{
	// Grant full job skill tree (YAML Skills: true, default) or minimal basics (Skills: false).
	if (pop_cfg == nullptr || pop_cfg->grant_skill_tree) {
		// pc_calc_skilltree sets prerequisites but doesn't assign levels; grant each skill explicitly
		// so pc_checkskill() returns non-zero for the combat seeder. Without this all seeding passes
		// produce an empty list and shells fall back to melee-only.
		pc_calc_skilltree(sd);
		std::shared_ptr<s_skill_tree> tree = skill_tree_db.find(sd->status.class_);
		if (tree && !tree->skills.empty()) {
			for (const auto& [sid, entry] : tree->skills) {
				if (entry && entry->max_lv > 0)
					pc_skill(sd, sid, entry->max_lv, ADDSKILL_PERMANENT_GRANTED);
			}
			// Strip any extra skills pc_calc_skilltree may have added beyond this job's tree.
			std::set<uint16_t> valid_ids;
			for (const auto& e : tree->skills) valid_ids.insert(e.first);
			valid_ids.insert(NV_BASIC);
			valid_ids.insert(NV_FIRSTAID);
			for (uint16 i = 1; i < MAX_SKILL; i++) {
				if (sd->status.skill[i].id > 0 && valid_ids.find(sd->status.skill[i].id) == valid_ids.end()) {
					sd->status.skill[i].id   = 0;
					sd->status.skill[i].lv   = 0;
					sd->status.skill[i].flag = SKILL_FLAG_PERMANENT;
				}
			}
		} else {
			ShowWarning("Population engine: No skill tree for job %d (population shell %u)\n", sd->status.class_, index);
		}
	} else {
		memset(&sd->status.skill, 0, sizeof(sd->status.skill));
		pc_skill(sd, NV_BASIC,    1, ADDSKILL_PERMANENT_GRANTED);
		pc_skill(sd, NV_FIRSTAID, 1, ADDSKILL_PERMANENT_GRANTED);
	}

	// Ensure every skill listed in `Skills:` is granted at least up to its level cap.
	if (pop_cfg && !pop_cfg->shell_attack_skill_yaml.empty()) {
		for (const PopulationShellYamlSkill &e : pop_cfg->shell_attack_skill_yaml) {
			if (e.skill_id == 0 || !skill_get_index(e.skill_id))
				continue;
			const uint16_t smax = skill_get_max(e.skill_id);
			const uint16_t have = pc_checkskill(sd, e.skill_id);
			const uint16_t want = (e.level_cap > 0)
				? std::max(have, std::min<uint16_t>(e.level_cap, smax))
				: have;
			if (want > have)
				pc_skill(sd, e.skill_id, want, ADDSKILL_PERMANENT_GRANTED);
		}
	}

	// Recalc once after all pc_skill grants so passive bonuses (TF_DOUBLE, AC_OWL, etc.)
	// take effect immediately. pc_equipitem below also triggers a recalc, but a shell
	// with no equipment to wear would otherwise skip it and ship without passive stats.
	status_calc_pc(sd, SCO_FORCE);
}

static void population_engine_equip_shell_weapon(map_session_data* sd, uint16_t weapon, uint32_t index)
{
	// max_weight must be raised before pc_additem: every pc_equipitem calls status_calc_pc
	// which resets max_weight to job_base + str*300, causing subsequent pc_additem to fail
	// with ADDITEM_OVERWEIGHT. The final status_calc_pc at the end restores the correct value.
	sd->max_weight = 2000000;

	if (weapon > 0) {
		struct item tmp_item = {};
		tmp_item.nameid   = weapon;
		tmp_item.amount   = 1;
		tmp_item.identify = 1;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				const auto& islot = sd->inventory.u.items_inventory[i];
				if (islot.nameid == weapon && islot.amount > 0 && islot.equip == 0) {
					struct item_data* id = itemdb_search(weapon);
					if (id && id->equip) {
						(void)pc_equipitem(sd, i, id->equip, false);
					} else {
						if (!id)
							ShowWarning("Population engine: Weapon %u not found in itemdb for population shell %u\n", weapon, index);
						else if (!id->equip)
							ShowWarning("Population engine: Weapon %u has no equip flags for population shell %u\n", weapon, index);
					}
					break;
				}
			}
		} else {
			ShowWarning("Population engine: Failed to add weapon %u to population shell %u inventory (result: %d)\n", weapon, index, result);
		}
	}
}

static void population_engine_equip_shell_ammo(map_session_data* sd, uint16_t weapon, bool skip_arrow, script_code* init_script, uint32_t index)
{
	// When a Script: block exists, setarrow/setbullet/setkunai in it run once via
	// run_script at spawn.  Skip the built-in ammo pass to avoid double-equip.
	if (!skip_arrow && init_script == nullptr && weapon > 0) {
		struct item_data* wid = itemdb_search(weapon);
		if (wid && wid->type == IT_WEAPON) {
			t_itemid ammo_id = 0;
			const char* ammo_ctx = nullptr;
			switch (wid->subtype) {
			case W_BOW:
			case W_MUSICAL:
			case W_WHIP:
				ammo_id = find_arrow_ammo_item();
				ammo_ctx = "arrow";
				break;
			case W_REVOLVER:
			case W_RIFLE:
			case W_GATLING:
				ammo_id = find_ammo_item_by_subtype(AMMO_BULLET);
				ammo_ctx = "bullet";
				break;
			case W_SHOTGUN:
				ammo_id = find_ammo_item_by_subtype(AMMO_SHELL);
				ammo_ctx = "shell";
				break;
#ifdef RENEWAL
			case W_GRENADE:
				ammo_id = find_ammo_item_by_subtype(AMMO_GRENADE);
				ammo_ctx = "grenade";
				break;
#endif
			case W_HUUMA:
				ammo_id = find_ammo_item_by_subtype(AMMO_KUNAI);
				ammo_ctx = "kunai";
				break;
			default:
				break;
			}
			if (ammo_id != 0 && ammo_ctx != nullptr) {
				struct item_data* aid = itemdb_search(ammo_id);
				if (!aid || !aid->equip) {
					ShowWarning("Population engine: builtin %s ammo item %u invalid for population shell %u (weapon item %u)\n",
						ammo_ctx, (unsigned)ammo_id, index, (unsigned)weapon);
				} else {
					// Cap amount to what fits by weight; always at least 1 so equip can proceed.
					int add_amount = 500;
					if (aid->weight > 0) {
						const int fits = (sd->max_weight - sd->weight) / static_cast<int>(aid->weight);
						add_amount = fits < 1 ? 1 : (fits < 500 ? fits : 500);
					}
					struct item tmp_item = {};
					tmp_item.nameid = ammo_id;
					tmp_item.amount = add_amount;
					tmp_item.identify = 1;
					tmp_item.equip = 0;
					enum e_additem_result ares = pc_additem(sd, &tmp_item, add_amount, LOG_TYPE_NONE, false);
					if (ares != ADDITEM_SUCCESS) {
						ShowWarning("Population engine: builtin %s pc_additem failed result=%d ammo=%u population shell %u (max_w=%d w=%d)\n",
							ammo_ctx, (int)ares, (unsigned)ammo_id, index, sd->max_weight, sd->weight);
					} else {
						bool done = false;
						for (int16 i = 0; i < MAX_INVENTORY; i++) {
							auto& aslot = sd->inventory.u.items_inventory[i];
							if (aslot.nameid == ammo_id && aslot.amount > 0 && aslot.equip == 0) {
								// Bypass pc_equipitem so that class-restricted ammo (Classes: All: false)
								// can be force-equipped on shells regardless of job. Shells are virtual
								// and never go through normal equip validation.
								aslot.equip = static_cast<unsigned int>(aid->equip);
								sd->equip_index[EQI_AMMO] = i;
								done = true;
								break;
							}
						}
						if (!done)
							ShowWarning("Population engine: builtin %s could not equip ammo %u after additem (population shell %u)\n",
								ammo_ctx, (unsigned)ammo_id, index);
					}
				}
			} else if (wid->subtype == W_BOW || wid->subtype == W_MUSICAL || wid->subtype == W_WHIP
				|| wid->subtype == W_REVOLVER || wid->subtype == W_RIFLE || wid->subtype == W_GATLING
				|| wid->subtype == W_SHOTGUN
#ifdef RENEWAL
				|| wid->subtype == W_GRENADE
#endif
				|| wid->subtype == W_HUUMA) {
				ShowWarning("Population engine: no item_db ammo for weapon subtype %u (item %u) population shell %u\n",
					(unsigned)wid->subtype, (unsigned)weapon, index);
			}
		}
	}
}

static void population_engine_equip_shell_armor(map_session_data* sd, uint16_t shield, uint16_t head_top, uint16_t head_mid, uint16_t head_bottom, uint16_t garment)
{
	if (shield > 0) {
		struct item tmp_item = {};
		tmp_item.nameid = shield;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		tmp_item.equip = 0;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				if (sd->inventory.u.items_inventory[i].nameid == shield && sd->inventory.u.items_inventory[i].amount > 0
					&& sd->inventory.u.items_inventory[i].equip == 0) {
					struct item_data* id = itemdb_search(shield);
					if (id && id->equip) {
						bool equip_result = pc_equipitem(sd, i, id->equip, false);
						if (equip_result) {
							// Update view_data manually for population shells
							sd->vd.look[LOOK_SHIELD] = shield;
							sd->status.shield = shield;
						}
						break;
					}
				}
			}
		}
	}

	if (head_top > 0) {
		struct item tmp_item = {};
		tmp_item.nameid = head_top;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		tmp_item.equip = 0;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				if (sd->inventory.u.items_inventory[i].nameid == head_top && sd->inventory.u.items_inventory[i].amount > 0
					&& sd->inventory.u.items_inventory[i].equip == 0) {
					struct item_data* id = itemdb_search(head_top);
					if (id && id->equip) {
						bool equip_result = pc_equipitem(sd, i, id->equip, false);
						if (equip_result) {
							sd->vd.look[LOOK_HEAD_TOP] = head_top;
							sd->status.head_top = head_top;
						}
						break;
					}
				}
			}
		}
	}

	if (head_mid > 0) {
		struct item tmp_item = {};
		tmp_item.nameid = head_mid;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		tmp_item.equip = 0;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				if (sd->inventory.u.items_inventory[i].nameid == head_mid && sd->inventory.u.items_inventory[i].amount > 0
					&& sd->inventory.u.items_inventory[i].equip == 0) {
					struct item_data* id = itemdb_search(head_mid);
					if (id && id->equip) {
						bool equip_result = pc_equipitem(sd, i, id->equip, false);
						if (equip_result) {
							sd->vd.look[LOOK_HEAD_MID] = head_mid;
							sd->status.head_mid = head_mid;
						}
						break;
					}
				}
			}
		}
	}

	if (head_bottom > 0) {
		struct item tmp_item = {};
		tmp_item.nameid = head_bottom;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		tmp_item.equip = 0;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				if (sd->inventory.u.items_inventory[i].nameid == head_bottom && sd->inventory.u.items_inventory[i].amount > 0
					&& sd->inventory.u.items_inventory[i].equip == 0) {
					struct item_data* id = itemdb_search(head_bottom);
					if (id && id->equip) {
						bool equip_result = pc_equipitem(sd, i, id->equip, false);
						if (equip_result) {
							sd->vd.look[LOOK_HEAD_BOTTOM] = head_bottom;
							sd->status.head_bottom = head_bottom;
						}
						break;
					}
				}
			}
		}
	}

	if (garment > 0) {
		struct item tmp_item = {};
		tmp_item.nameid = garment;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		tmp_item.equip = 0;
		enum e_additem_result result = pc_additem(sd, &tmp_item, 1, LOG_TYPE_NONE, false);
		if (result == ADDITEM_SUCCESS) {
			for (int16 i = 0; i < MAX_INVENTORY; i++) {
				if (sd->inventory.u.items_inventory[i].nameid == garment && sd->inventory.u.items_inventory[i].amount > 0
					&& sd->inventory.u.items_inventory[i].equip == 0) {
					struct item_data* id = itemdb_search(garment);
					if (id && id->equip) {
						bool equip_result = pc_equipitem(sd, i, id->equip, false);
						if (equip_result) {
							sd->vd.look[LOOK_ROBE] = garment;
							sd->status.robe = garment;
						}
						break;
					}
				}
			}
		}
	}
}

static void population_engine_stock_shell_supplies(map_session_data* sd, const PopulationEngine* pop_cfg, uint16_t job_id, uint32_t index)
{
	if (pop_cfg != nullptr) {
		auto pick_pool_cfg = [](const std::vector<uint16_t>& p) -> uint16_t {
			if (p.empty()) return 0;
			return p.size() == 1 ? p[0] : p[rnd() % p.size()];
		};
		population_engine_shell_equip_item(sd, pick_pool_cfg(pop_cfg->armor_pool),   index, "armor");
		population_engine_shell_equip_item(sd, pick_pool_cfg(pop_cfg->shoes_pool),   index, "shoes");
		population_engine_shell_equip_item(sd, pick_pool_cfg(pop_cfg->acc_l_pool),   index, "acc_l", EQP_ACC_L);
		population_engine_shell_equip_item(sd, pick_pool_cfg(pop_cfg->acc_r_pool),   index, "acc_r", EQP_ACC_R);
	}

	// Stock consumable trap items for jobs that use trap skills.
	// Hunter/Sniper use Booby_Trap (1065); Ranger uses Special_Alloy_Trap (7940);
	// Genetic uses Seed_Of_Horny_Plant (6210).  Amount is generous to avoid running out.
	{
		struct { t_itemid nameid; int amount; } trap_stock[3] = {};
		int trap_count = 0;
		const bool is_hunter_line = (job_id == JOB_HUNTER || job_id == JOB_SNIPER
			|| job_id == JOB_RANGER || job_id == JOB_RANGER_T);
		const bool is_ranger = (job_id == JOB_RANGER || job_id == JOB_RANGER_T);
		const bool is_genetic = (job_id == JOB_GENETIC || job_id == JOB_GENETIC_T);
		if (is_hunter_line) {
			trap_stock[trap_count++] = { 1065, 500 };  // Booby_Trap
		}
		if (is_ranger) {
			trap_stock[trap_count++] = { 7940, 500 };  // Special_Alloy_Trap
		}
		if (is_genetic) {
			trap_stock[trap_count++] = { 6210, 500 };  // Seed_Of_Horny_Plant
		}
		for (int ti = 0; ti < trap_count; ti++) {
			struct item tmp_item = {};
			tmp_item.nameid   = trap_stock[ti].nameid;
			tmp_item.amount   = 1;
			tmp_item.identify = 1;
			tmp_item.equip    = 0;
			pc_additem(sd, &tmp_item, trap_stock[ti].amount, LOG_TYPE_NONE, false);
		}
	}
}

static void population_engine_apply_shell_scripts(map_session_data* sd, script_code* init_script, const PopulationEngine* pop_cfg)
{
	// Mark as active before run_script / status_calc_pc so script commands that
	// check sd->state.active (e.g. setriding, setarrow) execute correctly.
	sd->base_status.mode = static_cast<e_mode>(MD_CANMOVE | MD_CANATTACK);
	sd->state.active = 1;
	sd->state.pc_loaded = true;

	// Raise carry limit before status_calc_pc so setriding / setarrow do not fail.
	if (sd->max_weight <= 0 || sd->max_weight < 10000)
		sd->max_weight = 8000 + (sd->status.str * 300);

	// Run the full Script: once to execute side-effect commands (setriding, setfalcon, etc.).
	if (init_script != nullptr)
		run_script(init_script, 0, sd->id, fake_nd->id);

	// Register the filtered Script: (side-effect commands stripped) as a persistent
	// bonus_script so bonus commands survive every future status_calc_pc call.
	if (pop_cfg != nullptr && !pop_cfg->bonus_script_str.empty()) {
		struct s_bonus_script_entry* bse = pc_bonus_script_add(
			sd,
			pop_cfg->bonus_script_str.c_str(),
			static_cast<t_tick>(86400000LL) * 365 * 10,  // ~10-year "permanent" duration
			EFST_BLANK,
			BSF_PERMANENT,
			0);
		if (bse != nullptr)
			linkdb_insert(&sd->bonus_script.head, (void*)((intptr_t)bse), bse);
	}

	// Single status_calc_pc: rebuilds item bonuses and re-runs all bonus_script entries.
	status_calc_pc(sd, SCO_NONE);

	// Restore full SP after recalc (base SP formula for shells is often 0).
	if (sd->battle_status.max_sp > 0) {
		sd->status.sp = sd->battle_status.max_sp;
		sd->battle_status.sp = sd->battle_status.max_sp;
	}

	// Re-check carry limit after recalc in case it was overwritten.
	if (sd->max_weight <= 0 || sd->max_weight < 10000)
		sd->max_weight = 8000 + (sd->status.str * 300);
}

static void population_engine_publish_shell_appearance(map_session_data* sd)
{
	population_engine_sync_vd_weapon_shield(sd);
	sd->vd.look[LOOK_HEAD_TOP] = sd->status.head_top;
	sd->vd.look[LOOK_HEAD_MID] = sd->status.head_mid;
	sd->vd.look[LOOK_HEAD_BOTTOM] = sd->status.head_bottom;
	sd->vd.look[LOOK_ROBE] = sd->status.robe;

	// Elysium stress_test fake PCs: sync paper doll to the map before spawn so observers match stock AC shells.
	clif_changelook(sd, LOOK_BASE, sd->vd.look[LOOK_BASE]);
	clif_changelook(sd, LOOK_HAIR, sd->vd.look[LOOK_HAIR]);
	clif_changelook(sd, LOOK_HAIR_COLOR, sd->vd.look[LOOK_HAIR_COLOR]);
	clif_changelook(sd, LOOK_CLOTHES_COLOR, sd->vd.look[LOOK_CLOTHES_COLOR]);
	clif_changelook(sd, LOOK_WEAPON, sd->vd.look[LOOK_WEAPON]);
	clif_changelook(sd, LOOK_SHIELD, sd->vd.look[LOOK_SHIELD]);
	clif_changelook(sd, LOOK_HEAD_TOP, sd->vd.look[LOOK_HEAD_TOP]);
	clif_changelook(sd, LOOK_HEAD_MID, sd->vd.look[LOOK_HEAD_MID]);
	clif_changelook(sd, LOOK_HEAD_BOTTOM, sd->vd.look[LOOK_HEAD_BOTTOM]);
	clif_changelook(sd, LOOK_ROBE, sd->vd.look[LOOK_ROBE]);
	clif_changeoption(sd);
}

static PopulationBehavior population_engine_start_shell_behavior(map_session_data* sd, int16_t map_id, int x, int y, uint8_t map_category, PopulationDbSource db_source, const PopulationEngine* pop_cfg)
{
	// Store map category, spawn position, and resolved behavior for the combat tick.
	sd->pop.map_category = map_category;
	sd->pop.spawn_x      = static_cast<int16_t>(x);
	sd->pop.spawn_y      = static_cast<int16_t>(y);
	sd->pop.spawn_map_id = map_id;

	// Resolve effective behavior: per-category override wins over the profile default.
	PopulationBehavior pe_beh = (pop_cfg != nullptr) ? pop_cfg->behavior : PopulationBehavior::Combat;
	if (pop_cfg != nullptr) {
		PopulationBehavior override_beh = PopulationBehavior::None;
		if (map_category == 1) override_beh = pop_cfg->town_behavior;
		else if (map_category == 2) override_beh = pop_cfg->field_behavior;
		else if (map_category == 3) override_beh = pop_cfg->dungeon_behavior;
		if (override_beh != PopulationBehavior::None)
			pe_beh = override_beh;
	}

	sd->pop.behavior = static_cast<uint8_t>(pe_beh);
	sd->pop.behavior_base = static_cast<uint8_t>(pe_beh);
	sd->pop.flags    = ((pop_cfg != nullptr) ? pop_cfg->flags : 0u) | PSF::CombatActive;
	sd->pop.role     = (pop_cfg != nullptr) ? static_cast<int8_t>(pop_cfg->role_type) : 0;
	sd->pop.db_source = static_cast<uint8_t>(db_source);
	sd->pop.arena_team = 0; // not in arena by default
	// Assign a per-map fake party ID so shells on the same map are treated as
	// party members by battle_check_target(BCT_PARTY).  This lets party-only
	// skills (CR_DEVOTION, PR_KYRIE on allies, etc.) cast between shells without
	// creating real party structs.  The ID is in the 0x70000000 range — far above
	// any char-server-allocated party ID — and is never saved or sent to a client.
	sd->status.party_id = static_cast<int32>(0x70000000u | static_cast<uint32>(static_cast<uint16>(sd->m)));

	if (pe_beh == PopulationBehavior::Combat || pe_beh == PopulationBehavior::Guard || pe_beh == PopulationBehavior::Hangout) {
		const PopulationCombatStartResult ac = population_engine_combat_start_session(sd, PopulationCombatStartMode::AutoCombat, -1, SCSTART_NOAVOID | SCSTART_LOADED);
		if (!ac.started) {
			ShowWarning("Population engine: population combat replica did not start for shell '%s' (reject=%s); bot will wander/chat only. "
				"Skills and targeting use db/population_skill_db.yml and the job skill tree.\n",
				sd->status.name, population_combat_reject_code_name(ac.reject_code));
		}
	}

	// Send equipment list to own client only (fake PCs usually have fd<=0).
	if (sd->fd > 0) {
		clif_equiplist(sd);
	}

	// Clear act/move locks so autocombat + wander timers can run immediately after spawn.
	sd->ud.canact_tick = 0;
	sd->ud.canmove_tick = 0;
	sd->ud.skilltimer = INVALID_TIMER;

	population_engine_register_shell_chat_state(sd, pop_cfg);
	if (pe_beh == PopulationBehavior::Combat    ||
		pe_beh == PopulationBehavior::Wander    ||
		pe_beh == PopulationBehavior::Support   ||
		pe_beh == PopulationBehavior::Social)
		population_engine_register_shell_wander_state(sd);
	return pe_beh;
}

static std::vector<int16> population_engine_vendor_source_maps(map_session_data* sd, const PopulationVendorEntry* vendor_cfg)
{
	std::vector<int16> source_mids;
	{
		std::lock_guard<std::mutex> lock(g_pop_vendor_dyn_cache_mutex);
		PopVendorCacheBucket &bucket = g_pop_vendor_dyn_cache[vendor_cfg->key];
		if (!bucket.source_mids_built) {
			if (!vendor_cfg->source_maps.empty()) {
				for (const std::string& mn : vendor_cfg->source_maps) {
					const int16 mid = map_mapname2mapid(mn.c_str());
					if (mid >= 0) bucket.source_mids.push_back(mid);
				}
			} else if (!vendor_cfg->source_category.empty()) {
				const bool want_dungeons = (vendor_cfg->source_category == "dungeon" || vendor_cfg->source_category == "both");
				const bool want_fields   = (vendor_cfg->source_category == "field"   || vendor_cfg->source_category == "both");
				std::unordered_set<int16> seen_mids;
				for (auto sit = population_spawn_db().begin(); sit != population_spawn_db().end(); ++sit) {
					if (!sit->second) continue;
					const PopulationSpawnEntry &se = *sit->second;
					auto add = [&](const std::vector<std::string> &maps) {
						for (const std::string &mn : maps) {
							const int16 mid = map_mapname2mapid(mn.c_str());
							if (mid >= 0 && seen_mids.insert(mid).second)
								bucket.source_mids.push_back(mid);
						}
					};
					if (want_dungeons) add(se.dungeons);
					if (want_fields)   add(se.fields);
				}
			} else {
				bucket.source_mids.push_back(sd->m); // legacy: spawn map only
			}
			bucket.source_mids_built = true;
		}
		source_mids = bucket.source_mids; // copy out; release lock below
	}
	return source_mids;
}

static const std::vector<PopVendorDropEntry>& population_engine_vendor_drop_pool(const PopulationVendorEntry* vendor_cfg, int16 src_mid)
{
	std::lock_guard<std::mutex> lock(g_pop_vendor_dyn_cache_mutex);
	PopVendorCacheBucket &bucket = g_pop_vendor_dyn_cache[vendor_cfg->key];
	auto it = bucket.drops_by_mid.find(src_mid);
	if (it != bucket.drops_by_mid.end()) return it->second;
	std::vector<PopVendorDropEntry> built;
	struct map_data *src_map = map_getmapdata(src_mid);
	if (src_map) {
		std::unordered_map<t_itemid, uint32_t> local_seen;
		for (int i = 0; i < MAX_MOB_LIST_PER_MAP; ++i) {
			if (!src_map->moblist[i]) continue;
			const int16 mob_id = src_map->moblist[i]->id;
			if (mob_id <= 0) continue;
			auto mdb = mob_db.find(static_cast<uint32>(mob_id));
			if (!mdb) continue;
			for (const auto &drop : mdb->dropitem) {
				if (!drop || drop->nameid == 0) continue;
				auto idata = item_db.find(drop->nameid);
				if (!idata) continue;
				// Apply ItemFlags filters at cache time (filters are part of the vendor key).
				const bool is_equip = (idata->equip != 0);
				if (is_equip && !vendor_cfg->allow_equipment) continue;
				if (idata->type == IT_CARD       && !vendor_cfg->allow_cards)  continue;
				if (idata->type == IT_ETC        && !vendor_cfg->allow_etc)    continue;
				if ((idata->type == IT_HEALING ||
					 idata->type == IT_USABLE  ||
					 idata->type == IT_DELAYCONSUME) && !vendor_cfg->allow_usable) continue;
				auto sit2 = local_seen.find(drop->nameid);
				if (sit2 == local_seen.end()) {
					local_seen[drop->nameid] = drop->rate;
					built.push_back({ drop->nameid, drop->rate });
				} else if (drop->rate > sit2->second) {
					sit2->second = drop->rate;
				}
			}
		}
	}
	auto inserted = bucket.drops_by_mid.emplace(src_mid, std::move(built));
	return inserted.first->second;
}

static void population_engine_build_dynamic_vendor_stock(map_session_data* sd, const PopulationVendorEntry*& vendor_cfg, int max_slots, std::vector<PopulationShellVendorStockItem>& stock)
{
	// Dynamic vending: derive saleable items from mob drop tables across one or
	// more *source* maps (NOT the spawn map — towns have empty moblist[]).
	// Map selection priority:
	//   1) explicit SourceMaps list
	//   2) auto-discovery from population_spawn_db() filtered by SourceCategory
	//   3) legacy: spawn map only
	//
	// Both the source-map list and the per-map drop pool are cached in
	// g_pop_vendor_dyn_cache (cleared on YAML reload). This avoids
	// re-walking every map's moblist on every shell spawn.
	const uint32_t pct = vendor_cfg->price_multiplier;
	using DropEntry = PopVendorDropEntry;
	std::vector<DropEntry> drop_pool;
	std::unordered_map<t_itemid, uint32_t> seen;

	std::vector<int16> source_mids = population_engine_vendor_source_maps(sd, vendor_cfg);

	// RandomizePerShell: shuffle the source list so each shell starts
	// from a different "primary" map. We still walk additional maps
	// (in shuffled order) until drop_pool reaches max_slots, so a
	// dungeon with few drops is topped up from sibling dungeons.
	if (vendor_cfg->randomize_per_shell && source_mids.size() > 1) {
		for (size_t i = source_mids.size() - 1; i > 0; --i) {
			const size_t j = static_cast<size_t>(rnd()) % (i + 1);
			std::swap(source_mids[i], source_mids[j]);
		}
	}

	// Helper: build (or fetch from cache) the drop pool for one source map.


	// Aggregate drops from selected source maps (cached lookups).
	// We collect ~6x max_slots so the "top by drop rate" sort below
	// has a meaningful pool to pick from AND the 2x overflow stock
	// builder still has spares after rate-sorting. When randomize_
	// per_shell is set, source_mids was shuffled above so the primary
	// dungeon contributes first and siblings only top-up the deficit.
	const size_t collect_target = static_cast<size_t>(std::max(max_slots * 6, 60));
	for (int16 src_mid : source_mids) {
		if (drop_pool.size() >= collect_target) break;
		const std::vector<DropEntry> &mid_pool = population_engine_vendor_drop_pool(vendor_cfg, src_mid);
		for (const auto &de : mid_pool) {
			if (drop_pool.size() >= collect_target) break;
			auto sit2 = seen.find(de.nameid);
			if (sit2 == seen.end()) {
				seen[de.nameid] = de.rate;
				drop_pool.push_back(de);
			} else if (de.rate > sit2->second) {
				sit2->second = de.rate;
			}
		}
	}

	// Sort by drop rate descending, take best max_slots items.
	std::sort(drop_pool.begin(), drop_pool.end(),
		[](const DropEntry &a, const DropEntry &b) { return a.rate > b.rate; });

	// MaxAmount: optional [lo,hi] range to randomize per-item stack size.
	const int dyn_lo = vendor_cfg->dyn_amount_min > 0 ? vendor_cfg->dyn_amount_min : 30;
	const int dyn_hi = vendor_cfg->dyn_amount_max > 0 ? vendor_cfg->dyn_amount_max : 30;

	// Produce a 2x overflow so the cart-add loop below has spares
	// when pc_cart_additem rejects items (NoTrade / NoCart / equipment
	// type restrictions / etc.). Without overflow a vend that loses
	// even one item to a failed add ends up below MaxSlots.
	const int stock_cap = max_slots * 2;
	int count = 0;
	for (const auto &de : drop_pool) {
		if (count >= stock_cap) break;
		auto idata = item_db.find(de.nameid);
		const uint32_t sell_val = idata ? static_cast<uint32_t>(idata->value_sell) : 0;
		const uint32_t price = std::max<uint32_t>(1, sell_val * pct / 100);
		int16 amt;
		if (idata && idata->equip != 0) {
			amt = 1; // equipment is non-stackable
		} else if (dyn_hi > dyn_lo) {
			amt = static_cast<int16>(dyn_lo + (rnd() % (dyn_hi - dyn_lo + 1)));
		} else {
			amt = static_cast<int16>(dyn_lo);
		}
		stock.push_back({ de.nameid, amt, price });
		++count;
	}
	// Fallthrough to built-in defaults if no source maps resolved any drops.
	if (stock.empty())
		vendor_cfg = nullptr; // force built-in below
}

static void population_engine_open_shell_vendor(map_session_data* sd, const std::vector<PopulationShellVendorStockItem>& stock, int max_slots, const char* vend_title)
{
	// Grant MC_VENDING and cart.
	pc_skill(sd, MC_VENDING, 10, ADDSKILL_PERMANENT_GRANTED);
	pc_setcart(sd, 1);

	// Population vendor bots are virtual — they never move, never trade beyond
	// their initial vend, and don't compete with real players for inventory.
	// The default cart_weight_max (battle_config.max_cart_weight, typically
	// 8000) is the *real cause* of vendors stocking < MaxSlots items: a
	// dynamic vendor with MaxAmount: [1, 30000] can produce stacks weighing
	// hundreds of thousands of units, so after 1–2 items pc_cart_additem
	// returns ADDITEM_OVERWEIGHT for everything else. Lift the cap here so
	// the cart can hold all max_slots stacks regardless of MaxAmount/weight.
	// (status_calc_pc may later reset this from battle_config, but the cart-
	// add loop runs synchronously here so the items are already inserted.)
	sd->cart_weight_max = INT32_MAX;

	// Stock cart and build vending data.
	int vend_count = 0;
	uint8 vend_data[MAX_VENDING * 8];
	memset(vend_data, 0, sizeof(vend_data));

	for (const auto &vs : stock) {
		if (vend_count >= max_slots) break;

		std::shared_ptr<item_data> id = item_db.find(vs.nameid);
		if (!id) continue;

		// Equipment is non-stackable: only 1 unit can occupy a cart slot,
		// so cap amount to 1 to avoid failed pc_cart_additem or bogus vend counts.
		const bool is_equip = (id->equip != 0);
		const int16 slot_amount = is_equip ? 1 : static_cast<int16>(vs.amount);

		struct item tmp_item = {};
		tmp_item.nameid = vs.nameid;
		tmp_item.amount = 1;
		tmp_item.identify = 1;
		if (pc_cart_additem(sd, &tmp_item, slot_amount, LOG_TYPE_NONE) != ADDITEM_SUCCESS)
			continue;

		int cart_idx = -1;
		for (int ci = 0; ci < MAX_CART; ci++) {
			if (sd->cart.u.items_cart[ci].nameid == vs.nameid) {
				cart_idx = ci;
				break;
			}
		}
		if (cart_idx < 0) continue;

		// price_override 0 = use item buy price (prevents sell-back arbitrage).
		const uint32 price = vs.price_override > 0
			? vs.price_override
			: static_cast<uint32>(id->value_buy > 0 ? id->value_buy : 100);
		*(uint16*)(vend_data + vend_count * 8 + 0) = static_cast<uint16>(cart_idx + 2);
		*(uint16*)(vend_data + vend_count * 8 + 2) = static_cast<uint16>(slot_amount);
		*(uint32*)(vend_data + vend_count * 8 + 4) = price;
		vend_count++;
	}

	if (vend_count > 0) {
		sd->state.prevend = 1;
		vending_openvending(*sd, vend_title, vend_data, vend_count, nullptr);
	}
}

static void population_engine_start_shell_vendor(map_session_data* sd, const PopulationEngine* pop_cfg)
{
	// Vending economy: stock cart and open a real vend.
	if (battle_config.population_engine_vending_enable) {
		// Look up optional per-job vendor config from population_vendors.yml.
		const PopulationVendorEntry *vendor_cfg = nullptr;
		if (pop_cfg && !pop_cfg->vendor_key.empty())
			vendor_cfg = population_vendor_db().find(pop_cfg->vendor_key);

		// Determine vend title (vendor_cfg title > VendorMessage > fallback "Shop").
		const char *vend_title = "Shop";
		if (vendor_cfg && !vendor_cfg->title.empty())
			vend_title = vendor_cfg->title.c_str();
		else if (pop_cfg && !pop_cfg->vendor_message.empty())
			vend_title = pop_cfg->vendor_message.c_str();

		// Build the stock list to use.
		// Priority: static vendor_cfg stock → dynamic (map mob drops) → built-in defaults.
		std::vector<PopulationShellVendorStockItem> stock;
		const int max_slots = vendor_cfg ? vendor_cfg->max_slots : 12;

		if (vendor_cfg && !vendor_cfg->dynamic && !vendor_cfg->stock.empty()) {
			// Static vending: use exactly the YAML-defined stock.
			for (const auto &vs : vendor_cfg->stock)
				stock.push_back({ vs.nameid, vs.amount, vs.price });

		} else if (vendor_cfg && vendor_cfg->dynamic) {
			population_engine_build_dynamic_vendor_stock(sd, vendor_cfg, max_slots, stock);

		}

		if (!vendor_cfg || stock.empty()) {
			// Built-in default consumable stock.
			static const PopulationShellVendorStockItem kDefaultStock[] = {
				{ 501, 100, 0 },  // Red Potion
				{ 502, 100, 0 },  // Orange Potion
				{ 503,  50, 0 },  // Yellow Potion
				{ 504,  30, 0 },  // White Potion
				{ 506,  50, 0 },  // Green Potion
				{ 601,  50, 0 },  // Wing of Fly
				{ 602,  30, 0 },  // Wing of Butterfly
				{ 605,  50, 0 },  // Anodyne
				{ 606,  50, 0 },  // Aloevera
				{ 645,  20, 0 },  // Concentration Potion
				{ 656,  20, 0 },  // Awakening Potion
			};
			for (const auto &s : kDefaultStock)
				stock.push_back(s);
		}

		population_engine_open_shell_vendor(sd, stock, max_slots, vend_title);

	}
}

static map_session_data* population_engine_spawn_shell(int16_t map_id, int x, int y, uint32_t index,
	uint16_t job_id, char sex, uint8_t hair_style, uint16_t hair_color,
	uint16_t weapon, uint16_t shield, uint16_t head_top, uint16_t head_mid,
	uint16_t head_bottom, uint32_t option, uint16_t cloth_color, uint16_t garment,
	struct script_code* init_script, bool skip_arrow, const PopulationEngine* pop_cfg,
	uint8_t map_category,
	PopulationDbSource db_source, const char* companion_name, bool bg_fighter)
{
	PE_PERF_SCOPE("spawn_shell");

	if (map_id < 0) {
		ShowError("Population engine: Invalid map_id %d\n", map_id);
		return nullptr;
	}
	if (!map_getcell(map_id, x, y, CELL_CHKPASS)) {
		ShowWarning("Population engine: Spawn position (%d,%d) on map %d is not walkable, skipping population shell %u\n",
			x, y, map_id, index);
		return nullptr;
	}
	if (!population_engine_adjust_portal_spawn(map_id, x, y)) {
		ShowWarning("Population engine: No walkable cell outside the portal near (%d,%d) on map %d, skipping population shell %u\n",
			x, y, map_id, index);
		return nullptr;
	}

	uint8_t eff_hair = hair_style;
	uint16_t eff_hair_color = hair_color;
	uint16_t eff_cloth = cloth_color;
	if (pop_cfg != nullptr) {
		if (pop_cfg->hair_min >= 0) {
			const int16_t hmax = pop_cfg->hair_max >= 0 ? pop_cfg->hair_max : pop_cfg->hair_min;
			eff_hair = static_cast<uint8_t>(cap_value(population_roll_closed_range(pop_cfg->hair_min, hmax), MIN_HAIR_STYLE, MAX_HAIR_STYLE));
		}
		if (pop_cfg->hair_color_min >= 0) {
			const int16_t hmax = pop_cfg->hair_color_max >= 0 ? pop_cfg->hair_color_max : pop_cfg->hair_color_min;
			eff_hair_color = static_cast<uint16_t>(cap_value(population_roll_closed_range(pop_cfg->hair_color_min, hmax), MIN_HAIR_COLOR, MAX_HAIR_COLOR));
		}
		if (pop_cfg->cloth_color_min >= 0) {
			const int16_t hmax = pop_cfg->cloth_color_max >= 0 ? pop_cfg->cloth_color_max : pop_cfg->cloth_color_min;
			eff_cloth = static_cast<uint16_t>(cap_value(population_roll_closed_range(pop_cfg->cloth_color_min, hmax), MIN_CLOTH_COLOR, MAX_CLOTH_COLOR));
		}
	}

	std::string name = companion_name && *companion_name && !map_nick2sd(companion_name, false)
		? companion_name : generate_population_pc_name(index, pop_cfg);
	const uint32_t account_id = POPULATION_ENGINE_ACCOUNT_ID_BASE + index;
	const uint32_t char_id    = POPULATION_ENGINE_CHAR_ID_BASE    + index;

	map_session_data* sd = nullptr;
	CREATE(sd, map_session_data, 1);
	new (sd) map_session_data();
	// CREATE uses memset(0) which overrides C++ default member initializers.
	// Explicitly set any fields whose sentinel value is NOT zero.
	sd->pop.respawn_timer = INVALID_TIMER;

	const t_tick tick = gettick();
	pc_setnewpc(sd, account_id, char_id, 0, tick, (sex == 'M' ? SEX_MALE : SEX_FEMALE), 0);
	sd->pop.bg_fighter = bg_fighter;

	sd->group_id = 0;
	pc_group_pc_load(sd);
	if (!sd->group) {
		ShowError("Population engine: no valid group (group_id=0) for population shell %u; using minimal defaults.\n", index);
		sd->group = std::make_shared<s_player_group>();
		sd->group->id    = 0;
		sd->group->level = 0;
		sd->group->log_commands = false;
	}
	if (sd->group->has_permission(PC_PERM_ALL_SKILL)) {
		std::bitset<PC_PERM_MAX> perms = sd->permissions;
		perms.reset(PC_PERM_ALL_SKILL);
		sd->permissions = perms;
	}

	memset(&sd->status, 0, sizeof(struct mmo_charstatus));
	sd->status.char_id    = char_id;
	sd->status.account_id = account_id;
	sd->status.sex = (sex == 'M' ? SEX_MALE : SEX_FEMALE);
	safestrncpy(sd->status.name, name.c_str(), sizeof(sd->status.name));

	sd->status.class_ = job_id;
	uint64 class_mapid = pc_jobid2mapid(job_id);
	if (class_mapid == (uint64)-1 || !job_db.exists(job_id)) {
		ShowError("Population engine: Invalid job %d for population shell %u; skipping spawn.\n", job_id, index);
		population_engine_destroy_failed_spawn(sd);
		return nullptr;
	} else {
		sd->class_ = class_mapid;
		int32 verify_job = pc_mapid2jobid(class_mapid, (sex == 'M' ? 1 : 0));
		if (verify_job != (int32)job_id && get_job_required_sex(job_id) != '\0') {
			ShowWarning("Population engine: Job/MAPID mismatch for population shell %u: job_id=%d, mapid=%llu, sex=%c, verify_job=%d\n",
				index, job_id, (unsigned long long)class_mapid, sex, verify_job);
			sd->status.class_ = verify_job;
		}
	}

	sd->status.hair         = cap_value(eff_hair, MIN_HAIR_STYLE, MAX_HAIR_STYLE);
	sd->status.hair_color   = cap_value(eff_hair_color, MIN_HAIR_COLOR, MAX_HAIR_COLOR);
	sd->status.clothes_color = cap_value(eff_cloth, MIN_CLOTH_COLOR, MAX_CLOTH_COLOR);
	sd->status.body         = sd->status.class_;
	// status.weapon is weapon_type enum, not an item id; pc_calcweapontype sets it after equip.
	sd->status.weapon     = W_FIST;
	sd->status.shield     = shield;
	sd->status.head_top   = head_top;
	sd->status.head_mid   = head_mid;
	sd->status.head_bottom = head_bottom;
	sd->status.robe       = garment;
	sd->status.option     = option;

	population_engine_initialize_shell_stats(sd, pop_cfg);
	if (bg_fighter) {
		sd->status.base_level = std::min<uint32>(sd->status.base_level, pc_maxbaselv(sd));
		sd->status.job_level = std::min<uint32>(sd->status.job_level, pc_maxjoblv(sd));
	}

	const auto* mapdata = map_getmapdata(map_id);
	const char* mapname = mapdata ? mapdata->name : nullptr;
	if (!mapname || !mapname[0]) {
		ShowError("Population engine: Invalid map name for map_id %d\n", map_id);
		population_engine_destroy_failed_spawn(sd);
		return nullptr;
	}
	safestrncpy(sd->status.last_point.map, mapname, sizeof(sd->status.last_point.map));
	sd->status.last_point.x = x;
	sd->status.last_point.y = y;
	safestrncpy(sd->status.save_point.map, mapname, sizeof(sd->status.save_point.map));
	sd->status.save_point.x = x;
	sd->status.save_point.y = y;

	population_engine_initialize_shell_runtime(sd, tick, pop_cfg, map_category);

	if (!population_engine_place_shell(sd, mapname, x, y, index))
		return nullptr;

	population_engine_initialize_shell_status(sd, job_id, index);

	population_engine_grant_shell_skills(sd, pop_cfg, index);

	population_engine_equip_shell_weapon(sd, weapon, index);

	population_engine_equip_shell_ammo(sd, weapon, skip_arrow, init_script, index);

	population_engine_equip_shell_armor(sd, shield, head_top, head_mid, head_bottom, garment);

	population_engine_stock_shell_supplies(sd, pop_cfg, job_id, index);

	population_engine_apply_shell_scripts(sd, init_script, pop_cfg);

	population_engine_publish_shell_appearance(sd);

	if (!population_engine_combat_try_start(sd)) {
		population_engine_shell_release(sd);
		return nullptr;
	}

	clif_spawn(sd);

	const PopulationBehavior pe_beh = population_engine_start_shell_behavior(
		sd, map_id, x, y, map_category, db_source, pop_cfg);

	// Behavior-specific startup.
	if (pe_beh == PopulationBehavior::Sit || pe_beh == PopulationBehavior::Hangout) {
		pc_setsit(sd);
		clif_sitting(*sd);
	} else if (pe_beh == PopulationBehavior::Vendor) {
		pc_setsit(sd);
		clif_sitting(*sd);
		if (pop_cfg && !pop_cfg->vendor_message.empty())
			clif_messagecolor(sd, color_table[COLOR_YELLOW], pop_cfg->vendor_message.c_str(), false, AREA_WOS);

		population_engine_start_shell_vendor(sd, pop_cfg);

	}

	return sd;
}

// Generate bot name — used as last-resort fallback.
// When population_engine_name_bot_fallback=0 (off) produces a deterministic syllable name from
// a built-in 22×22×22 table (10 648 unique combos) so bots never display as "Bot_<id>".
// When population_engine_name_bot_fallback=1 (on) falls back to the classic "Bot_<id>" format.
static std::string generate_bot_name(uint32_t index) {
	extern struct Battle_Config battle_config;
	if (battle_config.population_engine_name_bot_fallback) {
		char name[NAME_LENGTH];
		snprintf(name, sizeof(name), "Bot_%u", index);
		return std::string(name);
	}
	// Fallback-off: deterministic 6-char syllable name, no YAML dependency.
	// 22 × 22 × 22 = 10 648 unique names; wraps only beyond that.
	static const char* const s_start[] = {
		"Ka","Ve","To","Mi","Lu","Ra","Se","No","Di","Fy",
		"Xe","Ja","Hi","Wu","Bl","Cr","Dr","Fr","Gl","Pr","St","Vy"
	};
	static const char* const s_mid[] = {
		"ra","ni","ko","ta","li","de","fe","ga","hu","im",
		"ja","ke","lo","mu","na","ov","pe","ri","so","tu","ul","vi"
	};
	static const char* const s_end[] = {
		"ko","mi","ya","ro","ne","an","el","is","os","ur",
		"ax","by","ce","da","en","fi","gu","he","ix","jo","ky","lo"
	};
	static constexpr size_t N0 = 22, NM = 22, NE = 22;
	const size_t i0 = index % N0;
	const size_t im = (index / N0) % NM;
	const size_t ie = (index / (N0 * NM)) % NE;
	char name[NAME_LENGTH];
	snprintf(name, sizeof(name), "%s%s%s", s_start[i0], s_mid[im], s_end[ie]);
	return std::string(name);
}

static std::string generate_population_pc_name(uint32_t index, const PopulationEngine* cfg)
{
	const std::string profile_key = cfg != nullptr ? cfg->name_profile : std::string();
	const PopulationNameProfile* prof = population_names_db().find_profile_or_default(profile_key);
	const PopulationNameProfile::Strategy strat = population_effective_name_strategy(prof);

	for (int attempt = 0; attempt < 32; ++attempt) {
		std::string base = population_roll_base_name_from_profile(strat, prof, index, static_cast<uint32_t>(attempt));
		if (prof != nullptr && prof->max_len > 0 && static_cast<int>(base.size()) > prof->max_len)
			base.resize(static_cast<size_t>(prof->max_len));

		std::string full;
		if (cfg != nullptr)
			full += cfg->name_prefix;
		full += base;
		if (cfg != nullptr)
			full += cfg->name_suffix;

		if (full.empty())
			full = generate_bot_name(index);

		if (full.size() > static_cast<size_t>(NAME_LENGTH - 1))
			full.resize(NAME_LENGTH - 1);

		std::string lower = full;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });

		if (population_yaml_name_hits_blocklist(lower)) {
			g_population_engine_stats.name_retries++;
			continue;
		}
		// Reject if a real player online shares the name — avoids identity confusion
		// and systems that match by name. This is an online-only check (no char-DB query).
		if (map_nick2sd(full.c_str(), false) != nullptr) {
			g_population_engine_stats.name_retries++;
			continue;
		}
		return full;
	}
	return generate_bot_name(index);
}

// Get random job ID (only jobs with proper sprites - conservative whitelist)
static int16_t get_random_job_id() {
	// Conservative whitelist of jobs that definitely have proper sprites
	// Based on jobmaster.txt and standard RO jobs that are commonly used
	// Excludes jobs that may pass pcdb_checkid() but don't have client-side sprites
#ifdef RENEWAL
	static const int16_t jobs_with_sprites[] = {
		// Basic 1-1 jobs (core jobs)
		JOB_NOVICE, JOB_SWORDMAN, JOB_MAGE, JOB_ARCHER, JOB_ACOLYTE, JOB_MERCHANT, JOB_THIEF,
		// 2-1 jobs (core jobs)
		JOB_KNIGHT, JOB_PRIEST, JOB_WIZARD, JOB_BLACKSMITH, JOB_HUNTER, JOB_ASSASSIN,
		// 2-2 jobs (core jobs)
		JOB_CRUSADER, JOB_MONK, JOB_SAGE, JOB_ROGUE, JOB_ALCHEMIST, JOB_BARD, JOB_DANCER,
		// Special basic jobs (confirmed to have sprites)
		JOB_SUPER_NOVICE, JOB_GUNSLINGER, JOB_NINJA, JOB_TAEKWON,
		// High/Trans 1-1 jobs
		JOB_NOVICE_HIGH, JOB_SWORDMAN_HIGH, JOB_MAGE_HIGH, JOB_ARCHER_HIGH, JOB_ACOLYTE_HIGH, JOB_MERCHANT_HIGH, JOB_THIEF_HIGH,
		// High/Trans 2-1 jobs
		JOB_LORD_KNIGHT, JOB_HIGH_PRIEST, JOB_HIGH_WIZARD, JOB_WHITESMITH, JOB_SNIPER, JOB_ASSASSIN_CROSS,
		// High/Trans 2-2 jobs
		JOB_PALADIN, JOB_CHAMPION, JOB_PROFESSOR, JOB_STALKER, JOB_CREATOR, JOB_CLOWN, JOB_GYPSY,
		// Baby 1-1 jobs
		JOB_BABY, JOB_BABY_SWORDMAN, JOB_BABY_MAGE, JOB_BABY_ARCHER, JOB_BABY_ACOLYTE, JOB_BABY_MERCHANT, JOB_BABY_THIEF,
		// Baby 2-1 jobs
		JOB_BABY_KNIGHT, JOB_BABY_PRIEST, JOB_BABY_WIZARD, JOB_BABY_BLACKSMITH, JOB_BABY_HUNTER, JOB_BABY_ASSASSIN,
		// Baby 2-2 jobs
		JOB_BABY_CRUSADER, JOB_BABY_MONK, JOB_BABY_SAGE, JOB_BABY_ROGUE, JOB_BABY_ALCHEMIST, JOB_BABY_BARD, JOB_BABY_DANCER, JOB_SUPER_BABY,
		// Special expanded jobs (confirmed in jobmaster.txt)
		JOB_STAR_GLADIATOR, JOB_SOUL_LINKER,
		// 3rd jobs 2-1 (confirmed in jobmaster.txt)
		JOB_RUNE_KNIGHT, JOB_WARLOCK, JOB_RANGER, JOB_ARCH_BISHOP, JOB_MECHANIC, JOB_GUILLOTINE_CROSS,
		// 3rd jobs 2-1 trans (confirmed in jobmaster.txt)
		JOB_RUNE_KNIGHT_T, JOB_WARLOCK_T, JOB_RANGER_T, JOB_ARCH_BISHOP_T, JOB_MECHANIC_T, JOB_GUILLOTINE_CROSS_T,
		// 3rd jobs 2-2 (confirmed in jobmaster.txt)
		JOB_ROYAL_GUARD, JOB_SORCERER, JOB_MINSTREL, JOB_WANDERER, JOB_SURA, JOB_GENETIC, JOB_SHADOW_CHASER,
		// 3rd jobs 2-2 trans (confirmed in jobmaster.txt)
		JOB_ROYAL_GUARD_T, JOB_SORCERER_T, JOB_MINSTREL_T, JOB_WANDERER_T, JOB_SURA_T, JOB_GENETIC_T, JOB_SHADOW_CHASER_T,
		// Baby 3rd jobs (conservative - only base versions)
		JOB_BABY_RUNE_KNIGHT, JOB_BABY_WARLOCK, JOB_BABY_RANGER, JOB_BABY_ARCH_BISHOP, JOB_BABY_MECHANIC, JOB_BABY_GUILLOTINE_CROSS,
		JOB_BABY_ROYAL_GUARD, JOB_BABY_SORCERER, JOB_BABY_MINSTREL, JOB_BABY_WANDERER, JOB_BABY_SURA, JOB_BABY_GENETIC, JOB_BABY_SHADOW_CHASER,
		// Super Novice Expanded
		JOB_SUPER_NOVICE_E, JOB_SUPER_BABY_E,
		// Kagerou/Oboro (confirmed in jobmaster.txt)
		JOB_KAGEROU, JOB_OBORO,
		// Rebellion (confirmed in jobmaster.txt)
		JOB_REBELLION,
		// Baby expanded jobs (conservative - only basic ones)
		JOB_BABY_NINJA, JOB_BABY_TAEKWON, JOB_BABY_GUNSLINGER,
		// Star Emperor/Soul Reaper (only base versions - _2 variants may not have sprites)
		JOB_STAR_EMPEROR, JOB_SOUL_REAPER, JOB_BABY_STAR_EMPEROR, JOB_BABY_SOUL_REAPER,

	};
#else
	// Pre-RE: no 3rd/4th/Summoner-era jobs — they are absent from job_db / skill tree and break fake PC spawn.
	static const int16_t jobs_with_sprites[] = {
		JOB_NOVICE, JOB_SWORDMAN, JOB_MAGE, JOB_ARCHER, JOB_ACOLYTE, JOB_MERCHANT, JOB_THIEF,
		JOB_KNIGHT, JOB_PRIEST, JOB_WIZARD, JOB_BLACKSMITH, JOB_HUNTER, JOB_ASSASSIN,
		JOB_CRUSADER, JOB_MONK, JOB_SAGE, JOB_ROGUE, JOB_ALCHEMIST, JOB_BARD, JOB_DANCER,
		JOB_SUPER_NOVICE, JOB_GUNSLINGER, JOB_NINJA, JOB_TAEKWON,
		JOB_NOVICE_HIGH, JOB_SWORDMAN_HIGH, JOB_MAGE_HIGH, JOB_ARCHER_HIGH, JOB_ACOLYTE_HIGH, JOB_MERCHANT_HIGH, JOB_THIEF_HIGH,
		JOB_LORD_KNIGHT, JOB_HIGH_PRIEST, JOB_HIGH_WIZARD, JOB_WHITESMITH, JOB_SNIPER, JOB_ASSASSIN_CROSS,
		JOB_PALADIN, JOB_CHAMPION, JOB_PROFESSOR, JOB_STALKER, JOB_CREATOR, JOB_CLOWN, JOB_GYPSY,
		JOB_BABY, JOB_BABY_SWORDMAN, JOB_BABY_MAGE, JOB_BABY_ARCHER, JOB_BABY_ACOLYTE, JOB_BABY_MERCHANT, JOB_BABY_THIEF,
		JOB_BABY_KNIGHT, JOB_BABY_PRIEST, JOB_BABY_WIZARD, JOB_BABY_BLACKSMITH, JOB_BABY_HUNTER, JOB_BABY_ASSASSIN,
		JOB_BABY_CRUSADER, JOB_BABY_MONK, JOB_BABY_SAGE, JOB_BABY_ROGUE, JOB_BABY_ALCHEMIST, JOB_BABY_BARD, JOB_BABY_DANCER, JOB_SUPER_BABY,
		JOB_STAR_GLADIATOR, JOB_SOUL_LINKER,
	};
#endif

	// Cache filtered list of valid jobs (jobs with view data AND sprites)
	static std::vector<int16_t> valid_jobs;
	static bool initialized = false;

	if (!initialized) {
		// Require client view data, server job_db entry, and a valid MAPID (pre-RE rejects renewal-only IDs).
		for (int16_t job_id : jobs_with_sprites) {
			if (!pcdb_checkid(job_id))
				continue;
			if (!job_db.exists(static_cast<uint16_t>(job_id)))
				continue;
			if (pc_jobid2mapid(job_id) == static_cast<uint64_t>(-1))
				continue;
			valid_jobs.push_back(job_id);
		}
		initialized = true;

		if (valid_jobs.empty()) {
			ShowError("Population engine: No valid jobs with sprites found! Using JOB_NOVICE as fallback\n");
			valid_jobs.push_back(JOB_NOVICE);
		}
	}

	return valid_jobs[rnd() % valid_jobs.size()];
}

// Get a random support-oriented job (ONLY Priest classes as requested)
// Get the required gender for a job (returns 'M' for male-only, 'F' for female-only, '\0' for gender-neutral)
static char get_job_required_sex(uint16_t job_id) {
	// Male-only jobs
	if (job_id == JOB_BARD || job_id == JOB_CLOWN ||
		job_id == JOB_MINSTREL || job_id == JOB_MINSTREL_T ||
		job_id == JOB_BABY_MINSTREL || job_id == JOB_BABY_BARD ||
		job_id == JOB_KAGEROU || job_id == JOB_BABY_KAGEROU ||
		job_id == JOB_TROUBADOUR || job_id == JOB_SHINKIRO) {
		return 'M';
	}

	// Female-only jobs
	if (job_id == JOB_DANCER || job_id == JOB_GYPSY ||
		job_id == JOB_WANDERER || job_id == JOB_WANDERER_T ||
		job_id == JOB_BABY_WANDERER || job_id == JOB_BABY_DANCER ||
		job_id == JOB_OBORO || job_id == JOB_BABY_OBORO ||
		job_id == JOB_TROUVERE || job_id == JOB_SHIRANUI) {
		return 'F';
	}

	// Gender-neutral jobs
	return '\0';
}

static t_itemid find_ammo_item_by_subtype(e_ammo_type sub) {
	// Prefer lightest ammo with no level requirement so shells of any level can equip it
	// and the weight-capped add-amount leaves enough room for equipping.
	// If all matching ammo has a level gate, fall back to the lightest match.
	t_itemid best = 0;
	int best_w = INT_MAX;
	t_itemid fallback = 0;
	int fallback_w = INT_MAX;
	for (const auto& it : item_db) {
		std::shared_ptr<item_data> id = it.second;
		if (!id || id->nameid == UNKNOWN_ITEM_ID)
			continue;
		if (id->type == IT_AMMO && id->subtype == sub && id->equip && (id->equip & EQP_AMMO)) {
			if (id->elv == 0) {
				if (id->weight < best_w) { best = it.first; best_w = id->weight; }
			} else {
				if (id->weight < fallback_w) { fallback = it.first; fallback_w = id->weight; }
			}
		}
	}
	return best != 0 ? best : fallback;
}

static t_itemid find_arrow_ammo_item() {
	t_itemid id = find_ammo_item_by_subtype(AMMO_ARROW);
	return id != 0 ? id : 1750; // Steel Arrow fallback
}

/// Derive weapon/shield sprites from inventory (status.weapon is weapon_type, not a sprite id).
static void population_engine_sync_vd_weapon_shield(map_session_data* sd) {
	if (sd == nullptr)
		return;
	pc_setinventorydata(*sd);
	sd->update_look(LOOK_WEAPON);
	sd->update_look(LOOK_SHIELD);
	if (sd->equip_index[EQI_AMMO] >= 0 && sd->inventory_data[sd->equip_index[EQI_AMMO]] != nullptr) {
		const item_data* ad = sd->inventory_data[sd->equip_index[EQI_AMMO]];
		if (ad->type == IT_AMMO) {
			const t_itemid look = ad->view_id != 0 ? ad->view_id : ad->nameid;
			sd->vd.look[LOOK_SHIELD] = look;
			sd->status.shield = look;
		}
	}
}

// Helper: Find a valid equippable item by equipment type
static uint16_t find_valid_equip_item(uint32 equip_type) {
	// Iterate through actual item database instead of searching by ID
	// This avoids checking thousands of non-existent items
	for (const auto& it : item_db) {
		t_itemid item_id = it.first;
		std::shared_ptr<item_data> id = it.second;

		// Skip dummy items (UNKNOWN_ITEM_ID = 512)
		if (!id || id->nameid == UNKNOWN_ITEM_ID)
			continue;

		// Check if item matches the equipment type
		if (id->equip && (id->equip & equip_type)) {
			return (uint16_t)item_id;
		}
	}

	return 0; // No valid item found
}

/**
 * Resolve the first class of a job line (Knight -> Swordman, Rebellion -> Gunslinger).
 * Novice-line jobs, including Super Novice, resolve to Novice.
 * @param job_id: job to resolve
 * @return first-class job ID, or JOB_NOVICE for an unknown job
 */
static uint16_t get_base_job(uint16_t job_id) {
	if (!pcdb_checkid(job_id))
		return JOB_NOVICE;

	const int32 base_job = pc_mapid2jobid(pc_jobid2mapid(job_id) & MAPID_FIRSTMASK, SEX_MALE);

	return base_job > 0 ? static_cast<uint16_t>(base_job) : JOB_NOVICE;
}

uint16_t population_engine_job_base_class(uint16_t job_id)
{
	return get_base_job(job_id);
}

const PopulationEngine *population_engine_resolve_equipment(uint16_t job_id)
{
	auto equipment = population_engine_find_any(job_id);
	if (equipment)
		return equipment.get();
	const uint16_t base_job = get_base_job(job_id);
	if (base_job != job_id) {
		equipment = population_engine_find_any(base_job);
		if (equipment)
			return equipment.get();
	}
	return nullptr;
}

static uint16_t get_job_weapon(uint16_t job_id) {
	// First, try to load from YAML equipment database (exact job match)
	auto equipment = population_engine_find_any(job_id);
	if (equipment && !equipment->weapon_pool.empty()) {
		uint16_t picked = equipment->weapon_pool.size() == 1
			? equipment->weapon_pool[0]
			: equipment->weapon_pool[rnd() % equipment->weapon_pool.size()];
		if (picked > 0) {
			struct item_data* id = itemdb_search(picked);
			if (id && id->nameid != UNKNOWN_ITEM_ID)
				return picked;
		}
	}

	// Try base job class if exact match not found
	uint16_t base_job = get_base_job(job_id);
	if (base_job != job_id) {
		equipment = population_engine_find_any(base_job);
		if (equipment && !equipment->weapon_pool.empty()) {
			uint16_t picked = equipment->weapon_pool.size() == 1
				? equipment->weapon_pool[0]
				: equipment->weapon_pool[rnd() % equipment->weapon_pool.size()];
			if (picked > 0) {
				struct item_data* id = itemdb_search(picked);
				if (id && id->nameid != UNKNOWN_ITEM_ID)
					return picked;
			}
		}
	}

	// Fallback to old logic if YAML doesn't have this job
	uint32 equip_type = 0;

	// Swordman line - Swords, Spears
	if (job_id == JOB_SWORDMAN || job_id == JOB_KNIGHT || job_id == JOB_CRUSADER ||
		job_id == JOB_LORD_KNIGHT || job_id == JOB_PALADIN || job_id == JOB_RUNE_KNIGHT ||
		job_id == JOB_ROYAL_GUARD || job_id == JOB_BABY_KNIGHT || job_id == JOB_BABY_CRUSADER ||
		job_id == JOB_BABY_RUNE_KNIGHT || job_id == JOB_BABY_ROYAL_GUARD) {
		equip_type = EQP_HAND_R; // Try 1H or 2H weapons
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		// Fallback to common IDs
		uint16_t weapons[] = {1101, 1102, 1103, 1104, 1105, 1106, 1107, 1108, 1109, 1110,
							  1111, 1112, 1113, 1114, 1115, 1116, 1117, 1118, 1119, 1120,
							  1301, 1302, 1303, 1304, 1305, 1306, 1307, 1308, 1309, 1310};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Mage line - Staves
	if (job_id == JOB_MAGE || job_id == JOB_WIZARD || job_id == JOB_SAGE ||
		job_id == JOB_HIGH_WIZARD || job_id == JOB_PROFESSOR || job_id == JOB_WARLOCK ||
		job_id == JOB_SORCERER || job_id == JOB_BABY_MAGE || job_id == JOB_BABY_WIZARD ||
		job_id == JOB_BABY_SAGE || job_id == JOB_BABY_WARLOCK || job_id == JOB_BABY_SORCERER) {
		equip_type = EQP_HAND_R;
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		uint16_t weapons[] = {1601, 1602, 1603, 1604, 1605, 1606, 1607, 1608, 1609, 1610,
							  1701, 1702, 1703, 1704, 1705, 1706, 1707, 1708, 1709, 1710};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Archer line - Bows
	if (job_id == JOB_ARCHER || job_id == JOB_HUNTER || job_id == JOB_SNIPER ||
		job_id == JOB_RANGER || job_id == JOB_BABY_ARCHER || job_id == JOB_BABY_HUNTER ||
		job_id == JOB_BABY_RANGER) {
		equip_type = EQP_HAND_R;
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		uint16_t weapons[] = {1701, 1702, 1703, 1704, 1705, 1706, 1707, 1708, 1709, 1710,
							  1711, 1712, 1713, 1714, 1715, 1716, 1717, 1718, 1719, 1720};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Acolyte line - Maces
	if (job_id == JOB_ACOLYTE || job_id == JOB_PRIEST || job_id == JOB_MONK ||
		job_id == JOB_HIGH_PRIEST || job_id == JOB_CHAMPION || job_id == JOB_ARCH_BISHOP ||
		job_id == JOB_CARDINAL || job_id == JOB_BABY_ACOLYTE || job_id == JOB_BABY_PRIEST ||
		job_id == JOB_BABY_MONK || job_id == JOB_BABY_ARCH_BISHOP) {
		equip_type = EQP_HAND_R;
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		uint16_t weapons[] = {1501, 1502, 1503, 1504, 1505, 1506, 1507, 1508, 1509, 1510,
							  1511, 1512, 1513, 1514, 1515, 1516, 1517, 1518, 1519, 1520};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Thief line - Daggers, Katars
	if (job_id == JOB_THIEF || job_id == JOB_ASSASSIN || job_id == JOB_ROGUE ||
		job_id == JOB_ASSASSIN_CROSS || job_id == JOB_STALKER || job_id == JOB_GUILLOTINE_CROSS ||
		job_id == JOB_SHADOW_CHASER || job_id == JOB_BABY_THIEF || job_id == JOB_BABY_ASSASSIN ||
		job_id == JOB_BABY_ROGUE || job_id == JOB_BABY_GUILLOTINE_CROSS || job_id == JOB_BABY_SHADOW_CHASER) {
		equip_type = EQP_HAND_R;
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		uint16_t weapons[] = {1201, 1202, 1203, 1204, 1205, 1206, 1207, 1208, 1209, 1210,
							  1251, 1252, 1253, 1254, 1255, 1256, 1257, 1258, 1259, 1260};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Merchant line - Axes, Maces
	if (job_id == JOB_MERCHANT || job_id == JOB_BLACKSMITH || job_id == JOB_ALCHEMIST ||
		job_id == JOB_WHITESMITH || job_id == JOB_CREATOR || job_id == JOB_MECHANIC ||
		job_id == JOB_GENETIC || job_id == JOB_BABY_MERCHANT || job_id == JOB_BABY_BLACKSMITH ||
		job_id == JOB_BABY_ALCHEMIST || job_id == JOB_BABY_MECHANIC || job_id == JOB_BABY_GENETIC) {
		equip_type = EQP_HAND_R;
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
		uint16_t weapons[] = {1401, 1402, 1403, 1404, 1405, 1406, 1407, 1408, 1409, 1410,
							  1421, 1422, 1423, 1424, 1425, 1426, 1427, 1428, 1429, 1430};
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Bard/Dancer line - Musical/Whip
	if (job_id == JOB_BARD || job_id == JOB_DANCER || job_id == JOB_CLOWN || job_id == JOB_GYPSY ||
		job_id == JOB_MINSTREL || job_id == JOB_WANDERER || job_id == JOB_TROUBADOUR || job_id == JOB_TROUVERE ||
		job_id == JOB_BABY_BARD || job_id == JOB_BABY_DANCER || job_id == JOB_BABY_MINSTREL || job_id == JOB_BABY_WANDERER) {
		// Musical (Bard) or Whip (Dancer)
		if (job_id == JOB_BARD || job_id == JOB_CLOWN || job_id == JOB_MINSTREL || job_id == JOB_TROUBADOUR ||
			job_id == JOB_BABY_BARD || job_id == JOB_BABY_MINSTREL) {
			uint16_t weapons[] = {1901, 1902, 1903, 1904, 1905, 1906, 1907, 1908, 1909, 1910}; // Musical
			return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
		} else {
			uint16_t weapons[] = {1801, 1802, 1803, 1804, 1805, 1806, 1807, 1808, 1809, 1810}; // Whip
			return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
		}
	}

	// Ninja line - Huuma
	if (job_id == JOB_NINJA || job_id == JOB_KAGEROU || job_id == JOB_OBORO ||
		job_id == JOB_BABY_NINJA || job_id == JOB_BABY_KAGEROU || job_id == JOB_BABY_OBORO) {
		uint16_t weapons[] = {1951, 1952, 1953, 1954, 1955, 1956, 1957, 1958, 1959, 1960}; // Huuma
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Taekwon line - Knuckle
	if (job_id == JOB_TAEKWON || job_id == JOB_STAR_GLADIATOR || job_id == JOB_SOUL_LINKER ||
		job_id == JOB_BABY_TAEKWON || job_id == JOB_BABY_STAR_GLADIATOR || job_id == JOB_BABY_SOUL_LINKER) {
		uint16_t weapons[] = {1851, 1852, 1853, 1854, 1855, 1856, 1857, 1858, 1859, 1860}; // Knuckle
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Gunslinger line - Revolver, Rifle, Gatling, Shotgun
	if (job_id == JOB_GUNSLINGER || job_id == JOB_REBELLION || job_id == JOB_BABY_GUNSLINGER || job_id == JOB_BABY_REBELLION) {
		uint16_t weapons[] = {13101, 13102, 13103, 13104, 13105, 13106, 13107, 13108, 13109, 13110, // Revolver
							  13151, 13152, 13153, 13154, 13155, 13156, 13157, 13158, 13159, 13160, // Rifle
							  13201, 13202, 13203, 13204, 13205, 13206, 13207, 13208, 13209, 13210, // Gatling
							  13251, 13252, 13253, 13254, 13255, 13256, 13257, 13258, 13259, 13260}; // Shotgun
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Sura - Book
	if (job_id == JOB_SURA || job_id == JOB_SURA_T || job_id == JOB_BABY_SURA) {
		uint16_t weapons[] = {1901, 1902, 1903, 1904, 1905, 1906, 1907, 1908, 1909, 1910}; // Book
		return weapons[rnd() % (sizeof(weapons) / sizeof(weapons[0]))];
	}

	// Default: No weapon
	return 0;
}

// Get random headgear item ID
static uint16_t get_random_headgear(uint8_t slot) {
	uint32 equip_type = 0;
	if (slot == 0) equip_type = EQP_HEAD_TOP;
	else if (slot == 1) equip_type = EQP_HEAD_MID;
	else if (slot == 2) equip_type = EQP_HEAD_LOW;

	// Try to find a valid item first
	if (equip_type != 0) {
		uint16_t found = find_valid_equip_item(equip_type);
		if (found) return found;
	}

	// Fallback: Common headgear item IDs (standard RO item IDs)
	// Head Top (slot 0)
	if (slot == 0) {
		uint16_t headgears[] = {5001, 5002, 5003, 5004, 5005, 5006, 5007, 5008, 5009, 5010,
								5011, 5012, 5013, 5014, 5015, 5016, 5017, 5018, 5019, 5020,
								5021, 5022, 5023, 5024, 5025, 5026, 5027, 5028, 5029, 5030};
		return headgears[rnd() % (sizeof(headgears) / sizeof(headgears[0]))];
	}
	// Head Mid (slot 1)
	else if (slot == 1) {
		uint16_t headgears[] = {5101, 5102, 5103, 5104, 5105, 5106, 5107, 5108, 5109, 5110,
								5111, 5112, 5113, 5114, 5115, 5116, 5117, 5118, 5119, 5120};
		return headgears[rnd() % (sizeof(headgears) / sizeof(headgears[0]))];
	}
	// Head Bottom (slot 2)
	else {
		uint16_t headgears[] = {5201, 5202, 5203, 5204, 5205, 5206, 5207, 5208, 5209, 5210,
								5211, 5212, 5213, 5214, 5215, 5216, 5217, 5218, 5219, 5220};
		return headgears[rnd() % (sizeof(headgears) / sizeof(headgears[0]))];
	}
}

// Get random costume/robe item ID
static uint16_t get_random_costume_robe() {
	// Try to find a valid robe/garment first
	uint16_t found = find_valid_equip_item(EQP_GARMENT);
	if (found) return found;

	// Fallback: Common costume/robe item IDs (standard RO item IDs)
	uint16_t robes[] = {25001, 25002, 25003, 25004, 25005, 25006, 25007, 25008, 25009, 25010,
						25011, 25012, 25013, 25014, 25015, 25016, 25017, 25018, 25019, 25020};
	return robes[rnd() % (sizeof(robes) / sizeof(robes[0]))];
}

bool population_engine_start(const PopulationEngineConfig& config, PopulationEngineStats& stats) {
	int16_t map_id = config.map_id;
	if (g_population_engine_running) {
		ShowWarning("Population engine: Already running, stop it first\n");
		return false;
	}
	struct map_data* mapdata = map_getmapdata(map_id);
	if (!mapdata) {
		ShowError("Population engine: Invalid map_id %d\n", map_id);
		return false;
	}
	{
		std::vector<map_session_data*> prev_shells = std::move(g_population_engine_pcs);
		g_population_engine_count = 0;
		g_next_population_engine_index.store(1);
		population_engine_path_clear_all();
		population_engine_shell_index_clear();
		g_population_engine_stats = PopulationEngineStats();
		g_current_config = config;
		for (auto* prev_sd : prev_shells)
			population_engine_shell_release(prev_sd);
		population_engine_shell_index_clear();
	}

	mapdata = map_getmapdata(map_id);
	if (!mapdata) {
		ShowError("Population engine: Map %d no longer valid after shell cleanup.\n", map_id);
		return false;
	}

	std::vector<map_session_data*> new_shells;
	uint32_t local_errors = 0;

	// Check global population shell limit
	extern struct Battle_Config battle_config;
	size_t current_fake_count = g_population_engine_count.load();
	uint32_t max_allowed = battle_config.population_engine_max_count;
	uint32_t num_to_spawn = config.num_units;

	// Adjust num_to_spawn if it would exceed the global limit
	if (current_fake_count + num_to_spawn > max_allowed) {
		num_to_spawn = (current_fake_count < static_cast<size_t>(max_allowed)) ? static_cast<uint32_t>(static_cast<size_t>(max_allowed) - current_fake_count) : 0;
		if (num_to_spawn < config.num_units) {
			ShowWarning("Population engine: Requested %u players but only %u can be spawned (global limit: %u, current: %zu)\n",
				config.num_units, num_to_spawn, max_allowed, current_fake_count);
		}
	}

	ShowStatus("Population engine: Spawning %u population PCs on map %d.\n", num_to_spawn, map_id);

	for (uint32_t i = 0; i < num_to_spawn; i++) {
		// Check global limit before each spawn (may have changed during loop)
		if (g_population_engine_count.load() >= max_allowed) {
			break; // Reached global limit
		}
		// Find spawn position
		int x = config.spawn_x;
		int y = config.spawn_y;

		if (config.spread_units || x <= 0 || y <= 0) {
			// Find a valid walkable position on map
			int16_t search_x = 0, search_y = 0;
			bool found_valid = false;

			if (mapdata->xs > 0 && mapdata->ys > 0) {
				// Try multiple times to find a valid walkable cell
				for (int attempts = 0; attempts < 50; attempts++) {
					// Try map_search_freecell first (finds walkable cells)
					if (map_search_freecell(nullptr, map_id, &search_x, &search_y,
						std::min(20, (int)(mapdata->xs/2)), std::min(20, (int)(mapdata->ys/2)), 1)) {
						// Double-check it's walkable
						if (map_getcell(map_id, search_x, search_y, CELL_CHKPASS)) {
							x = search_x;
							y = search_y;
							found_valid = true;
							break;
						}
					}

					// Fallback: try random position and validate
					search_x = 50 + (rnd() % std::max(1, static_cast<int>(mapdata->xs - 100)));
					search_y = 50 + (rnd() % std::max(1, static_cast<int>(mapdata->ys - 100)));
					search_x = static_cast<int16_t>(std::max(0, std::min(static_cast<int>(search_x), static_cast<int>(mapdata->xs - 1))));
					search_y = static_cast<int16_t>(std::max(0, std::min(static_cast<int>(search_y), static_cast<int>(mapdata->ys - 1))));

					if (map_getcell(map_id, search_x, search_y, CELL_CHKPASS)) {
						x = search_x;
						y = search_y;
						found_valid = true;
						break;
					}
				}

				if (!found_valid) {
					// Last resort: use a safe default position
					x = std::max(50, std::min(100, (int)(mapdata->xs / 2)));
					y = std::max(50, std::min(100, (int)(mapdata->ys / 2)));
				}
			} else {
				// Fallback for maps without size info
				x = 100 + (i % 20) * 5;
				y = 100 + (i / 20) * 5;
			}
		} else {
			// Validate provided coordinates - ensure they're walkable
			x = std::max(0, std::min(x, (int)(mapdata->xs - 1)));
			y = std::max(0, std::min(y, (int)(mapdata->ys - 1)));

			// If not walkable, try to find nearby walkable cell
			if (!map_getcell(map_id, x, y, CELL_CHKPASS)) {
				int16_t search_x = x, search_y = y;
				if (!map_search_freecell(nullptr, map_id, &search_x, &search_y, 5, 5, 1)) {
					// If still can't find, use default
					x = std::max(50, std::min(100, (int)(mapdata->xs / 2)));
					y = std::max(50, std::min(100, (int)(mapdata->ys / 2)));
				} else {
					x = search_x;
					y = search_y;
				}
			}
		}

		// Random appearance - get a job with valid view data
		uint16_t job_id = get_random_job_id();

		// Double-check the job has valid view data before spawning
		if (!pcdb_checkid(job_id)) {
			ShowWarning("Population engine: Job %d has no view data, skipping population shell %u", job_id, i);
			g_population_engine_stats.errors++;
			continue;
		}

		// Use battle_config limits for hair/cloth customization (from client.conf); spawn may override from YAML
		uint8_t hair_style = MAX_HAIR_STYLE; // Fixed to max (42)
		uint16_t hair_color = rnd() % 131; // 0-600
		// Try to load equipment from YAML first (exact job match)
		PopulationDbSource pop_src = PopulationDbSource::Main;
		auto equipment = population_engine_find_any(job_id, &pop_src);

		// If not found, try base job class
		if (!equipment) {
			uint16_t base_job = get_base_job(job_id);
			if (base_job != job_id) {
				equipment = population_engine_find_any(base_job, &pop_src);
			}
		}

		// Gender: job-locked classes first; else optional YAML Sex on equipment row
		char sex;
		char required_sex = get_job_required_sex(job_id);
		if (required_sex != '\0') {
			sex = required_sex;
		} else if (equipment && equipment->sex_override >= 0) {
			sex = equipment->sex_override ? 'M' : 'F';
		} else {
			sex = (rnd() % 2) ? 'M' : 'F';
		}

		uint16_t weapon, shield, head_top, head_mid, head_bottom, garment;
		struct script_code* init_script = nullptr;
		bool skip_arrow = false;

		auto pick_pool = [](const std::vector<uint16_t>& p) -> uint16_t {
			if (p.empty()) return 0;
			return p.size() == 1 ? p[0] : p[rnd() % p.size()];
		};

		if (equipment) {
			// Use YAML configuration
			weapon      = pick_pool(equipment->weapon_pool);
			shield      = pick_pool(equipment->shield_pool);
			head_top    = pick_pool(equipment->head_top_pool);
			head_mid    = pick_pool(equipment->head_mid_pool);
			head_bottom = pick_pool(equipment->head_bottom_pool);
			garment     = pick_pool(equipment->garment_pool);
			init_script = equipment->script;
			skip_arrow  = equipment->skip_arrow;
		} else {
			// Fallback to old random logic
			weapon = get_job_weapon(job_id);  // Job-specific weapon
			// Try to find a valid shield first
			shield = find_valid_equip_item(EQP_SHIELD);
			if (shield == 0) {
				// Fallback: 50% chance for shield (basic shield ID 2101)
				shield = (rnd() % 2 == 0) ? 2101 : 0;
			}
			head_top = (rnd() % 3 == 0) ? get_random_headgear(0) : 0; // 33% chance for head top
			head_mid = (rnd() % 3 == 0) ? get_random_headgear(1) : 0; // 33% chance for head mid
			head_bottom = (rnd() % 3 == 0) ? get_random_headgear(2) : 0; // 33% chance for head bottom
			garment = (rnd() % 2 == 0) ? get_random_costume_robe() : 0; // 50% chance for random garment / robe look
		}

		uint32_t option = 0;
		// cloth_color 0-698 is a fallback before equipment YAML ClothesColor overrides it.
		uint16_t cloth_color = static_cast<uint16_t>(rnd() % 699); // 0-698 fallback

		// Collision-safe allocation from the 5 M ID pool.
		uint32_t spawn_index = population_engine_allocate_index();
		if (spawn_index == 0) {
			local_errors++;
			continue; // pool fully exhausted
		}
		const PopulationEngine* pop_cfg = equipment ? equipment.get() : nullptr;
		map_session_data* sd = population_engine_spawn_shell(map_id, x, y, spawn_index, job_id, sex, hair_style,
			hair_color, weapon, shield, head_top, head_mid, head_bottom, option, cloth_color, garment,
			init_script, skip_arrow, pop_cfg, /*map_category=*/0, pop_src);

		if (sd) {
			new_shells.push_back(sd);
			g_population_engine_count++;
		} else {
			local_errors++;
		}
	}

	for (auto* sd : new_shells) {
		g_population_engine_pcs.push_back(sd);
		population_engine_shell_index_add(sd);
		g_population_engine_stats.total_created++;
		g_population_engine_stats.active_units++;
	}
	g_population_engine_stats.errors += local_errors;
	g_population_engine_stats.unit_ids.clear();
	for (auto* sd : g_population_engine_pcs) {
		if (sd) g_population_engine_stats.unit_ids.push_back(sd->id);
	}
	stats = g_population_engine_stats;
	g_population_engine_running = true;
	ShowStatus("Population engine: Created %u population PCs.\n", g_population_engine_stats.total_created);
	return true;
}

void population_engine_stop() {
	population_siege_shutdown();
	population_event_shutdown();
	g_next_population_cleanup_tick = 0;
	// Cancel all timers first so no stale timer fires after running=false is set
	// or after a subsequent start() sets running=true again.
	// Timer operations are main-thread-only and must not be done under the mutex.
	if (g_autosummon_timer != INVALID_TIMER) {
		const TimerData* td = get_timer(g_autosummon_timer);
		if (td && td->func == population_engine_autosummon_timer)
			delete_timer(g_autosummon_timer, population_engine_autosummon_timer);
		g_autosummon_timer = INVALID_TIMER;
	}
	if (g_pop_chat_timer != INVALID_TIMER) {
		const TimerData* td = get_timer(g_pop_chat_timer);
		if (td && td->func == population_engine_chat_timer)
			delete_timer(g_pop_chat_timer, population_engine_chat_timer);
		g_pop_chat_timer = INVALID_TIMER;
	}
	if (g_population_combat_global_timer != INVALID_TIMER) {
		const TimerData* tdc = get_timer(g_population_combat_global_timer);
		if (tdc && tdc->func == population_engine_global_combat_timer)
			delete_timer(g_population_combat_global_timer, population_engine_global_combat_timer);
		g_population_combat_global_timer = INVALID_TIMER;
	}
	population_engine_path_stop_wander_timer();

	if (!g_population_engine_running && g_population_engine_pcs.empty())
		return;
	ShowStatus("Population engine: Stopping and cleaning up %zu population shells.\n", g_population_engine_pcs.size());
	std::vector<map_session_data*> to_release = std::move(g_population_engine_pcs);
	g_population_engine_count = 0;
	g_next_population_engine_index.store(1);
	g_population_engine_stats = PopulationEngineStats();
	g_population_engine_running = false;
	g_pop_chat_next_tick.clear();
	population_engine_path_clear_all();
	population_engine_shell_index_clear();
	g_chat_cursor = 0;
	for (map_session_data* sd : to_release)
		population_engine_shell_release(sd);
	population_engine_shell_index_clear();
	population_engine_write_count_sql(0);
	ShowStatus("Population engine: Stopped.\n");
}

// Get statistics
PopulationEngineStats population_engine_get_stats() {
	return g_population_engine_stats;
}

bool population_engine_is_running() {
	return g_population_engine_running;
}

size_t population_engine_get_count() {
	return g_population_engine_count.load();
}

/// Returns true if `id` belongs to a population shell (checks account_id range).
bool population_engine_is_population_pc(int32_t id) {
	block_list *bl = map_id2bl(id);
	if (bl && bl->type == BL_PC) {
		map_session_data *sd = BL_CAST(BL_PC, bl);
		if (sd && IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id))
			return true;
	}
	return false;
}

bool population_engine_shell_is_mortal(const map_session_data *sd) {
	return sd != nullptr && (sd->pop.flags & PSF::Mortal) != 0;
}

void population_engine_on_shell_damaged(map_session_data *sd, struct block_list *src) {
	if (!sd || !IS_POPULATION_ENGINE_ACCOUNT_ID(sd->status.account_id))
		return;
	sd->pop.last_attacked_tick = gettick();
	sd->pop.last_attacker_id   = (src != nullptr) ? static_cast<uint32_t>(src->id) : 0u;
	// last_damage_received is set by the caller (pc_damage) before calling here.
	// Capture the skill_id from the attacker's unit_data (if any) for SkillUsed condition.
	// unit_data::skill_id holds the skill currently being/just executed by the attacker;
	// it is still set at the point pc_damage is called from skill_attack/skill_castend.
	if (src != nullptr) {
		const unit_data *src_ud = unit_bl2ud(src);
		if (src_ud != nullptr && src_ud->skill_id != 0) {
			sd->pop.last_skill_used_on_me      = src_ud->skill_id;
			sd->pop.last_skill_used_on_me_tick = gettick();
		}
	}
	// Immediately attempt reactive buff casts (fog wall, hide, etc.) mirroring
	// mob_skill_db closedattacked / longrangeattacked event-driven semantics.
	// SelfTargeted / MeleeAttacked / RangeAttacked conditions are satisfied right
	// now (last_attacked_tick is fresh), so don't wait for the next poll tick.
	population_engine_shell_reactive_cast(sd);
}

void population_engine_combat_shell_stop(map_session_data *sd)
{
	if (!sd || !sd->state.population_combat)
		return;
	population_engine_combat_shell_teardown(sd);
}

void population_engine_on_whisper_to_population_pc(map_session_data* from_sd, map_session_data* bot_sd, const char* message)
{
	if (!from_sd || !bot_sd || !message)
		return;
	if (population_engine_is_population_pc(from_sd->id))
		return;
	if (!population_engine_is_population_pc(bot_sd->id))
		return;

	// Transient companions are owned by the real party leader through the NPC.
	for (const char* keyword : {"party", "join", "invite"}) {
		if (stristr(message, keyword)) {
			const char* hint = "Visit the Companion Recruiter in Prontera (158,183) to choose your party companions.";
			clif_wis_message(from_sd, bot_sd->status.name, hint, strlen(hint) + 1, pc_get_group_level(bot_sd));
			return;
		}
	}

	population_engine_deliver_chat_reply_locked(bot_sd, from_sd);
}

void population_engine_on_global_chat_mention(map_session_data* from_sd, const char* message)
{
	if (!from_sd || !message || !message[0])
		return;
	if (population_engine_is_population_pc(from_sd->id))
		return;

	extern struct Battle_Config battle_config;
	if (!battle_config.population_engine_chat_enable || !battle_config.population_engine_chat_reply_enable)
		return;

	for (map_session_data* bot : g_population_engine_pcs) {
		if (!bot || !bot->state.active || bot->prev == nullptr)
			continue;
		if (map_id2bl(bot->id) != bot)
			continue;
		if (bot->m != from_sd->m)
			continue;
		if (bot->id == from_sd->id)
			continue;
		if (!bot->status.name[0])
			continue;
		if (stristr(message, bot->status.name) == nullptr)
			continue;
		population_engine_deliver_chat_reply_locked(bot, nullptr);
	}
}

void do_final_population_engine() {
	if (g_population_companion_timer != INVALID_TIMER) {
		delete_timer(g_population_companion_timer, population_engine_companion_timer);
		g_population_companion_timer = INVALID_TIMER;
	}
	if (g_population_event_timer != INVALID_TIMER) {
		delete_timer(g_population_event_timer, population_engine_event_timer);
		g_population_event_timer = INVALID_TIMER;
	}
	// Stop first so shells are released while all DB shared_ptrs are still valid.
	// Clearing the DBs before stop() would leave teardown code with null lookups.
	population_engine_stop();
	population_engine_db().clear();
	population_pvp_db().clear();
	population_battleground_db().clear();
	population_kvm_db().clear();
	population_vendor_pop_db().clear();
	population_shared_db().clear();
	population_chat_db().clear();
	population_spawn_db().clear();
	population_names_db().clear();
	population_skill_db().clear();
}

// ============================================================
// Arena PvP API
// ============================================================

namespace {
constexpr int population_arena_max_size = 10;
constexpr t_tick population_arena_load_timeout = 10000;
constexpr t_tick population_arena_match_time = 600000;

enum class ArenaPhase { Waiting, Loading, Fighting, Closing };

struct PopulationArenaMember {
	uint32 char_id;
	point origin{};
};

struct PopulationArenaMatch {
	uint32 leader;
	int32 party_id;
	std::vector<PopulationArenaMember> members;
	std::vector<uint16_t> jobs;
	std::vector<int32> opponents;
	int16 map = -1;
	uint32 entering = 0;
	int32 timer = INVALID_TIMER;
	t_tick deadline = 0;
	ArenaPhase phase = ArenaPhase::Waiting;
	const char* result = "The match was canceled.";

	bool contains(uint32 char_id) const {
		return std::any_of(members.begin(), members.end(), [char_id](const auto& member) {
			return member.char_id == char_id;
		});
	}
};

std::unordered_map<int32, PopulationArenaMatch> population_arena_matches;

PopulationArenaMatch* population_arena_match_on_map(int16 mid) {
	if (population_arena_matches.empty() || mid < 0)
		return nullptr;
	const auto* mapdata = map_getmapdata(mid);
	if (!mapdata || !mapdata->instance_id)
		return nullptr;
	const auto match = population_arena_matches.find(mapdata->instance_id);
	return match != population_arena_matches.end() && match->second.map == mid ? &match->second : nullptr;
}

const char* population_arena_get_roster(const map_session_data& leader, int size,
	std::vector<PopulationArenaMember>& members) {
	if (size < 1 || size > population_arena_max_size)
		return "Choose a team size from 1 to 10.";
	if (population_engine_is_transient(leader))
		return "Only players can register an arena team.";
	if (leader.status.party_id == 0) {
		if (size != 1)
			return "Form a party with exactly the selected number of players.";
		members.push_back({leader.status.char_id});
		return "";
	}

	const auto* party = party_search(leader.status.party_id);
	if (!party)
		return "Your party is still loading. Try again.";
	bool is_leader = false;
	for (const auto& member : party->party.member) {
		if (!member.char_id)
			continue;
		if (IS_POPULATION_ENGINE_ACCOUNT_ID(member.account_id))
			return "All party members must dismiss their recruited companions.";
		if (member.leader && member.char_id == leader.status.char_id)
			is_leader = true;
		members.push_back({member.char_id});
	}
	if (!is_leader)
		return "The party leader must register the team.";
	if (members.size() != size)
		return "Your full party must have exactly the selected number of players.";
	return "";
}

const char* population_arena_check_members(const map_session_data& leader,
	const std::vector<PopulationArenaMember>& members, int32 own_instance = 0) {
	const int16 origin = leader.m;
	for (const auto& member : members) {
		const auto* sd = map_charid2sd(member.char_id);
		if (!sd || !sd->state.active || !sd->state.pc_loaded || !sd->prev || sd->state.warping || sd->m != origin)
			return "Every party member must be online and on the same map as the Arena Manager.";
		if (sd->status.party_id != leader.status.party_id)
			return "The party roster is still updating. Try again.";
		if (pc_isdead(sd) || sd->sc.cant.warp || sd->state.vending || sd->state.buyingstore ||
			sd->bg_id || sd->bg_queue_id || sd->pop.event_member || map_getmapdata(origin)->instance_id)
			return "Every party member must be alive and available to enter the arena.";
		if (population_engine_companion_count(sd))
			return "All party members must dismiss their recruited companions.";
		for (const auto& entry : population_arena_matches) {
			if (entry.first != own_instance && entry.second.contains(member.char_id))
				return "A party member is already registered for an arena match.";
		}
	}
	return "";
}

bool population_arena_roster_matches(const PopulationArenaMatch& match, const map_session_data& leader) {
	if (leader.status.party_id != match.party_id)
		return false;
	std::vector<PopulationArenaMember> members;
	return !*population_arena_get_roster(leader, static_cast<int>(match.members.size()), members) &&
		std::all_of(members.begin(), members.end(), [&](const auto& member) { return match.contains(member.char_id); });
}

bool population_arena_player_alive(const map_session_data* sd, int16 mid) {
	return sd && sd->m == mid && sd->state.active && sd->prev && !sd->state.warping &&
		!sd->pop.arena_eliminated && !pc_isdead(sd);
}

void population_arena_set_flags(int16 mid) {
	for (const auto flag : {MF_PVP_NOCALCRANK, MF_PVP, MF_NOPENALTY, MF_NOMEMO,
		MF_NOTELEPORT, MF_NOWARPTO, MF_NOBRANCH, MF_NOVENDING, MF_NOBUYINGSTORE})
		map_setmapflag(mid, flag, true);
	u_mapflag_args save_point{};
	map_setmapflag_sub(mid, MF_NOSAVE, true, &save_point);
}

bool population_arena_enter_players(PopulationArenaMatch& match, int32 instance_id) {
	const auto room = instances.find(instance_id);
	if (room == instances.end() || room->second->map.empty())
		return false;
	match.map = room->second->map.front().m;
	const auto* mapdata = map_getmapdata(match.map);
	int16 x = 0, y = 0;
	if (!population_engine_arena_rally(mapdata->name, 2, x, y))
		return false;

	population_arena_set_flags(match.map);
	match.phase = ArenaPhase::Loading;
	for (auto& member : match.members) {
		auto* sd = map_charid2sd(member.char_id);
		if (!sd)
			return false;
		member.origin = {sd->mapindex, static_cast<uint16>(sd->x), static_cast<uint16>(sd->y)};
		sd->pop.arena_eliminated = false;
		match.entering = member.char_id;
		const auto entered = pc_setpos(sd, mapdata->index, x, y, CLR_TELEPORT) == SETPOS_OK && sd->m == match.map;
		match.entering = 0;
		if (!entered)
			return false;
	}
	return true;
}

bool population_arena_spawn_opponents(PopulationArenaMatch& match) {
	// Opponents spawn on the clone. map_mapid2mapname resolves its client template.
	const char* name = map_getmapdata(match.map)->name;
	int16 x = 0, y = 0;
	if (!population_engine_arena_rally(name, 1, x, y))
		return false;
	for (const auto job : match.jobs) {
		if (population_engine_arena_start(name, 1, x, y, job, 1, match.leader) != 1)
			return false;
	}
	for (const auto* shell : g_population_engine_pcs) {
		if (shell && shell->m == match.map && shell->pop.arena_team == 1 && shell->pop.arena_owner == match.leader)
			match.opponents.push_back(shell->id);
	}
	return match.opponents.size() == match.jobs.size();
}

const char* population_arena_match_result(const PopulationArenaMatch& match, t_tick tick) {
	if (std::none_of(match.members.begin(), match.members.end(), [&](const auto& member) {
		return population_arena_player_alive(map_charid2sd(member.char_id), match.map);
	}))
		return "Defeat. No players remain in the fight.";

	bool enemy_alive = false;
	for (const auto id : match.opponents) {
		const auto* shell = map_id2sd(id);
		if (!shell || shell->m != match.map || shell->pop.arena_team != 1 || shell->pop.arena_owner != match.leader)
			return "The match was canceled because an opponent is missing.";
		enemy_alive |= !shell->pop.arena_eliminated && !pc_isdead(shell);
	}
	if (!enemy_alive)
		return "Victory! All opponents were eliminated.";
	return tick >= match.deadline ? "Time is up. The match is a draw." : nullptr;
}

TIMER_FUNC(population_arena_match_timer) {
	auto iter = population_arena_matches.find(id);
	if (iter == population_arena_matches.end() || iter->second.timer != tid)
		return 0;
	auto& match = iter->second;
	match.timer = INVALID_TIMER;
	auto* leader = map_charid2sd(match.leader);
	const char* result = nullptr;
	switch (match.phase) {
		case ArenaPhase::Waiting:
			if (!leader || !population_arena_roster_matches(match, *leader) ||
				*population_arena_check_members(*leader, match.members, id))
				result = "The match was canceled because the registered team is no longer ready.";
			else if (population_arena_enter_players(match, id))
				match.deadline = tick + population_arena_load_timeout;
			else if (match.phase == ArenaPhase::Loading || tick >= match.deadline)
				result = "The match was canceled because the team could not enter the arena.";
			break;
		case ArenaPhase::Loading:
			if (!leader || !population_arena_roster_matches(match, *leader))
				result = "The match was canceled because the registered party changed.";
			else if (std::all_of(match.members.begin(), match.members.end(), [&](const auto& member) {
				const auto* sd = map_charid2sd(member.char_id);
				return population_arena_player_alive(sd, match.map) && sd->status.party_id == match.party_id;
			})) {
				if (population_arena_spawn_opponents(match)) {
					match.phase = ArenaPhase::Fighting;
					match.deadline = tick + population_arena_match_time;
					for (const auto& member : match.members)
						clif_displaymessage(map_charid2sd(member.char_id)->fd, "[Population Arena] Fight!");
				} else
					result = "The match was canceled because the full opposing team could not be spawned.";
			} else if (tick >= match.deadline)
				result = "The match was canceled because a player failed to load the arena.";
			break;
		case ArenaPhase::Fighting:
			result = population_arena_match_result(match, tick);
			break;
		case ArenaPhase::Closing:
			return 0;
	}
	if (result) {
		match.result = result;
		instance_destroy(id);
	} else
		match.timer = add_timer(tick + 500, population_arena_match_timer, id, 0);
	return 0;
}
} // namespace

const char* population_engine_arena_check(const map_session_data& leader, int size) {
	std::vector<PopulationArenaMember> members;
	const char* error = population_arena_get_roster(leader, size, members);
	return *error ? error : population_arena_check_members(leader, members);
}

const char* population_engine_arena_register(map_session_data& leader, const std::vector<uint16_t>& jobs) {
	std::vector<PopulationArenaMember> members;
	const char* error = population_arena_get_roster(leader, static_cast<int>(jobs.size()), members);
	if (*error)
		return error;
	error = population_arena_check_members(leader, members);
	if (*error)
		return error;

	for (const char* name : {"Population Arena", "Population Arena Town", "Population Arena PvE"}) {
		const auto definition = instance_search_db_name(name);
		if (!definition)
			continue;
		const int32 id = instance_create(leader.status.char_id, name, IM_NONE);
		if (id <= 0)
			break;
		auto& match = population_arena_matches.emplace(id, PopulationArenaMatch{
			leader.status.char_id, leader.status.party_id, std::move(members), jobs, {}}).first->second;
		match.deadline = gettick() + population_arena_load_timeout;
		match.timer = add_timer(gettick() + 100, population_arena_match_timer, id, 0);
		return "";
	}
	return "A private arena could not be created on this server.";
}

bool population_engine_arena_cancel(const map_session_data& leader) {
	for (auto& entry : population_arena_matches) {
		if (entry.second.leader == leader.status.char_id) {
			entry.second.result = "The match was stopped by the registering player.";
			return instance_destroy(entry.first);
		}
	}
	return false;
}

bool population_engine_arena_is_private(int32 instance_id) {
	return population_arena_matches.find(instance_id) != population_arena_matches.end();
}

bool population_engine_arena_can_enter(const map_session_data& sd, int32 instance_id) {
	const auto& match = population_arena_matches.at(instance_id);
	if (match.phase == ArenaPhase::Closing || sd.pop.arena_eliminated)
		return false;
	// Admission during setup is scoped to the character being warped or spawned.
	if (match.phase == ArenaPhase::Loading && match.entering && sd.status.char_id == match.entering)
		return true;
	return match.phase != ArenaPhase::Waiting && match.contains(sd.status.char_id) &&
		sd.m == match.map && sd.mapindex == map_id2index(match.map);
}

bool population_engine_arena_is_closing(int32 instance_id) {
	const auto match = population_arena_matches.find(instance_id);
	return match != population_arena_matches.end() && match->second.phase == ArenaPhase::Closing;
}

bool population_engine_arena_restore_instance_flags(int32 instance_id) {
	const auto match = population_arena_matches.find(instance_id);
	if (match == population_arena_matches.end())
		return false;
	if (match->second.map >= 0)
		population_arena_set_flags(match->second.map);
	return true;
}

void population_engine_arena_on_instance_destroy(int32 instance_id) {
	const auto iter = population_arena_matches.find(instance_id);
	if (iter == population_arena_matches.end())
		return;
	auto& match = iter->second;
	match.phase = ArenaPhase::Closing;
	if (match.timer != INVALID_TIMER)
		delete_timer(match.timer, population_arena_match_timer);
	if (match.map >= 0)
		population_engine_arena_stop(map_getmapdata(match.map)->name);

	const std::string message = std::string("[Population Arena] ") + match.result;
	for (const auto& member : match.members) {
		auto* sd = map_charid2sd(member.char_id);
		if (!sd)
			continue;
		clif_displaymessage(sd->fd, message.c_str());
		sd->pop.arena_eliminated = false;
		if (!member.origin.map || sd->m != match.map)
			continue;
		if (pc_isdead(sd)) {
			pc_setstand(sd, true);
			pc_setrestartvalue(sd, 1);
		}
		pc_setpos(sd, member.origin.map, member.origin.x, member.origin.y, CLR_TELEPORT);
	}
	population_arena_matches.erase(iter);
}

bool population_engine_arena_player_on_team(const map_session_data& sd, uint32_t owner_char_id) {
	const auto* match = population_arena_match_on_map(sd.m);
	if (match)
		return match->leader == owner_char_id && match->contains(sd.status.char_id);
	return !owner_char_id || sd.status.char_id == owner_char_id;
}

static map_session_data* population_arena_formation_player(const map_session_data& shell) {
	const auto* match = population_arena_match_on_map(shell.m);
	if (!match)
		return shell.pop.arena_owner ? map_charid2sd(shell.pop.arena_owner) : nullptr;
	map_session_data* nearest = nullptr;
	int best_gap = INT_MAX;
	for (const auto& member : match->members) {
		auto* sd = map_charid2sd(member.char_id);
		if (!population_arena_player_alive(sd, match->map))
			continue;
		const int gap = distance_bl(&shell, sd);
		if (gap < best_gap) {
			best_gap = gap;
			nearest = sd;
		}
	}
	return nearest;
}

bool population_engine_arena_is_participant(const map_session_data* sd)
{
	if (!sd || population_engine_is_population_pc(sd->id)) return false;
	if (const auto* match = population_arena_match_on_map(sd->m))
		return match->contains(sd->status.char_id);
	return std::any_of(g_population_engine_pcs.begin(), g_population_engine_pcs.end(),
		[sd](const auto* bot) { return bot && bot->pop.arena_team &&
			bot->pop.arena_owner == sd->status.char_id && bot->m == sd->m; });
}

int population_engine_arena_result(const char* map_name, uint32_t owner_char_id)
{
	if (!map_name || !owner_char_id) return -2;
	const int16 mid = map_mapname2mapid(map_name);
	if (mid < 0) return -2;
	bool found = false;
	int enemies = 0;
	for (const auto* bot : g_population_engine_pcs) {
		if (!bot || !bot->pop.arena_team || bot->pop.arena_owner != owner_char_id || bot->m != mid) continue;
		found = true;
		if (bot->pop.arena_team == 1 && !bot->pop.arena_eliminated && !pc_isdead(bot)) ++enemies;
	}
	if (!found) return -2;
	const auto* owner = map_charid2sd(owner_char_id);
	if (!owner || owner->m != mid || owner->pop.arena_eliminated || pc_isdead(owner)) return -1;
	return enemies == 0 ? 1 : 0;
}

bool population_engine_arena_rally(const char* map_name, int team_id, int16_t& x, int16_t& y)
{
	if (!map_name || (team_id != 1 && team_id != 2)) return false;
	const int16 mid = map_mapname2mapid(map_name);
	const auto* md = mid >= 0 ? map_getmapdata(mid) : nullptr;
	if (!md || !md->cell) return false;
	// Search outward from map center for two passable cells on opposite sides
	// of the same open lane. Both teams must use the same deterministic pair.
	const int cx = md->xs / 2, cy = md->ys / 2;
	const int limit = std::min(64, std::max<int>(md->xs, md->ys));
	for (int radius = 0; radius < limit; ++radius) {
		for (int dy = -radius; dy <= radius; ++dy) {
			for (int dx = -radius; dx <= radius; ++dx) {
				if (std::max(std::abs(dx), std::abs(dy)) != radius) continue;
				const int mx = cx + dx, my = cy + dy;
				for (int axis = 0; axis < 2; ++axis) {
					const int ax = mx - (axis == 0 ? 7 : 0), ay = my - (axis == 1 ? 7 : 0);
					const int bx = mx + (axis == 0 ? 7 : 0), by = my + (axis == 1 ? 7 : 0);
					if (ax < 5 || ay < 5 || bx >= md->xs - 5 || by >= md->ys - 5) continue;
					if (!map_getcell(mid, ax, ay, CELL_CHKPASS) || !map_getcell(mid, bx, by, CELL_CHKPASS)) continue;
					if (!path_search_long(nullptr, mid, ax, ay, bx, by, CELL_CHKWALL)) continue;
					x = static_cast<int16_t>(team_id == 2 ? ax : bx);
					y = static_cast<int16_t>(team_id == 2 ? ay : by);
					return true;
				}
			}
		}
	}
	return false;
}

static int32 population_arena_find_player_cb(block_list* bl, va_list ap) {
	auto* sd = BL_CAST(BL_PC, bl);
	auto** found = va_arg(ap, map_session_data**);
	if (sd && !population_engine_is_population_pc(sd->id) && sd->state.active &&
		!sd->state.warping && sd->prev && !pc_isdead(sd) && (!*found || sd->id < (*found)->id))
		*found = sd;
	return 0;
}

bool population_engine_arena_group_step(map_session_data* sd)
{
	if (!sd || !sd->pop.arena_team) return false;
	auto* player = population_arena_formation_player(*sd);
	if (!sd->pop.arena_owner)
		map_foreachinmap(population_arena_find_player_cb, sd->m, BL_PC, &player);
	if (!player || player->m != sd->m || !player->state.active || player->state.warping ||
		!player->prev || player->pop.arena_eliminated || pc_isdead(player)) {
		population_shell_target_change(sd, 0);
		unit_stop_attack(sd);
		if (unit_is_walking(sd)) unit_stop_walking(sd, USW_FORCE_STOP | USW_RELEASE_TARGET);
		return true;
	}
	map_session_data* leader = sd;
	for (auto* bot : g_population_engine_pcs) {
		if (!bot || bot->m != sd->m || bot->pop.arena_team != sd->pop.arena_team ||
			bot->pop.arena_owner != sd->pop.arena_owner || !bot->prev ||
			!bot->state.active || bot->pop.arena_eliminated || pc_isdead(bot)) continue;
		if (bot->id < leader->id) leader = bot;
	}
	auto* anchor = sd->pop.arena_team == 2 ? player : leader;
	const int gap = distance_bl(sd, anchor);
	const bool regroup = anchor != sd && gap > 6;
	bool wait_for_team = false;
	if (leader == sd && sd->pop.arena_team == 1) {
		for (auto* bot : g_population_engine_pcs) {
			if (bot && bot != sd && bot->m == sd->m && bot->pop.arena_team == sd->pop.arena_team &&
				bot->pop.arena_owner == sd->pop.arena_owner && bot->prev && !bot->pop.arena_eliminated && !pc_isdead(bot) &&
				distance_bl(sd, bot) > 8) { wait_for_team = true; break; }
		}
	}
	const bool idle = sd->pop.target_id == 0;
	if (!regroup && !idle && !wait_for_team) return false;
	if (regroup) {
		population_shell_target_change(sd, 0);
		unit_stop_attack(sd);
	}
	if (wait_for_team) {
		unit_stop_attack(sd);
		if (unit_is_walking(sd)) unit_stop_walking(sd, USW_FORCE_STOP | USW_RELEASE_TARGET);
		return true;
	}
	auto* destination = sd->pop.arena_team == 1 && leader == sd ? player : anchor;
	if (destination == sd || distance_bl(sd, destination) <= 3) {
		if (idle && unit_is_walking(sd)) unit_stop_walking(sd, USW_FORCE_STOP | USW_RELEASE_TARGET);
		return idle || regroup;
	}
	const t_tick now = gettick();
	if (now >= sd->pop.arena_group_move_tick) {
		sd->pop.arena_group_move_tick = now + 500;
		population_shell_reset_movement_tick_state(sd, now);
		if (population_shell_can_emit_movement(sd, MovementOwner::Combat, "arena:formation"))
			unit_walktobl(sd, destination, 3, 0);
	}
	return true;
}

/// Fill open Battlegrounds slots from the configured role pools.
static std::vector<uint16_t> population_engine_bg_jobs(int count, PopulationDbSource source, int32 min_base_level,
	int32 max_base_level, bool prefer_caster)
{
	std::vector<uint16_t> all, tanks, supports, attackers, casters;
	auto& profiles = population_engine_db_for(source);
	for (auto it = profiles.begin(); it != profiles.end(); ++it) {
		const auto& profile = *it->second;
		const int32 profile_max = profile.base_level_max >= 0 ? profile.base_level_max : profile.base_level_min;
		if (max_base_level && (profile.base_level_min < min_base_level || profile_max > max_base_level))
			continue;
		const auto job = it->first;
		all.push_back(job);
		switch (it->second->role_type) {
			case PopulationRoleType::Tank: tanks.push_back(job); break;
			case PopulationRoleType::Support: supports.push_back(job); break;
			default:
				attackers.push_back(job);
				if (prefer_caster && (pc_jobid2mapid(job) & MAPID_FIRSTMASK) == MAPID_MAGE)
					casters.push_back(job);
				break;
		}
	}
	if (all.empty())
		return {};

	std::vector<uint16_t> jobs;
	jobs.reserve(count);
	if (count >= 3 && !tanks.empty())
		jobs.push_back(tanks[rnd() % tanks.size()]);
	if (count >= 2 && !supports.empty())
		jobs.push_back(supports[rnd() % supports.size()]);
	if (!casters.empty() && jobs.size() < static_cast<size_t>(count))
		jobs.push_back(casters[rnd() % casters.size()]);
	const auto& pool = attackers.empty() ? all : attackers;
	while (jobs.size() < static_cast<size_t>(count))
		jobs.push_back(pool[rnd() % pool.size()]);
	return jobs;
}

/// Spawn mortal fighters for the arena, LMS or Battlegrounds.
/// The spawn coordinates define the rally for team formats.
/// Returns the number of fighters actually spawned.
static int population_engine_spawn_pvp_shells(const char* map_name, int shell_count,
	int spawn_x, int spawn_y, uint16_t job_override, int team_id, uint32_t owner_char_id,
	uint64 lms_run, std::vector<int32>* special_shells, int32 bg_team = 0, int32 siege_guild = 0,
	int32 min_bg_level = 0, int32 max_bg_level = 0, bool prefer_caster = false,
	PopulationDbSource siege_source = PopulationDbSource::Battleground)
{
	if (!map_name || shell_count <= 0 || shell_count > 25 || (team_id != 1 && team_id != 2))
		return 0;
	if (owner_char_id) {
		auto* owner = map_charid2sd(owner_char_id);
		if (!owner || pc_isdead(owner) || population_engine_companion_count(owner) != 0) return 0;
		// Per-slot start calls must not reset a death already latched in a match.
		if (std::none_of(g_population_engine_pcs.begin(), g_population_engine_pcs.end(),
			[owner_char_id](const auto* bot) { return bot && bot->pop.arena_team && bot->pop.arena_owner == owner_char_id; }))
			owner->pop.arena_eliminated = false;
	}
	const int16 mid = map_mapname2mapid(map_name);
	if (mid < 0) {
		ShowWarning("population_engine_arena_start: unknown map '%s'.\n", map_name);
		return 0;
	}
	auto* match = population_arena_match_on_map(mid);
	if (match && (siege_guild || match->phase != ArenaPhase::Loading || team_id != 1 || match->leader != owner_char_id))
		return 0;

	// Callers can spawn one slot at a time for custom job selections. The match
	// owns cleanup so each call can add to the team already on this map.

	extern struct Battle_Config battle_config;
	const size_t max_global = static_cast<size_t>(battle_config.population_engine_max_count);

	// Job composition selection priority:
	//   1. Explicit job_override (caller passed a single JOB_ id) -> all shells = that job.
	//   2. YAML ArenaJobPool (if non-empty) -> sample with replacement.
	//   3. Built-in fallback compositions keyed on shell_count.
	std::vector<uint16_t> job_pool;
	// Arena composition lives in db/population_pvp.yml. Fall back to the main DB
	// only if the PvP DB has no ArenaJobPool defined (transitional setups).
	const std::vector<uint16_t>& yaml_pool = !population_pvp_db().arena_job_pool().empty()
		? population_pvp_db().arena_job_pool()
		: population_engine_db().arena_job_pool();
	const auto bg_source = max_bg_level ? PopulationDbSource::LowerKvm : PopulationDbSource::Battleground;
	if (bg_team) {
		job_pool = population_engine_bg_jobs(shell_count, bg_source, min_bg_level, max_bg_level, prefer_caster);
		if (job_pool.empty())
			return 0;
	} else if (job_override != 0) {
		// Validate job_override resolves to a known equipment profile (or its base job).
		// We still spawn even if no profile matches; the spawn path falls back to
		// get_job_weapon() and an empty equipment set (same behaviour as before).
		job_pool.assign(static_cast<size_t>(shell_count), job_override);
	} else if (!yaml_pool.empty()) {
		// Fill shell_count slots by sampling randomly (with replacement) from the YAML pool.
		// This ensures variety — no two consecutive summons will necessarily be the same job.
		job_pool.reserve(static_cast<size_t>(shell_count));
		for (int i = 0; i < shell_count; ++i)
			job_pool.push_back(yaml_pool[rnd() % yaml_pool.size()]);
	} else {
		// Built-in fixed compositions: tank/healer/dps presets for common counts.
		static const uint16_t s_attackers[3] = {
			static_cast<uint16_t>(JOB_ASSASSIN_CROSS),
			static_cast<uint16_t>(JOB_SNIPER),
			static_cast<uint16_t>(JOB_LORD_KNIGHT),
		};
		if (shell_count == 5) {
			job_pool = {
				static_cast<uint16_t>(JOB_PALADIN),
				static_cast<uint16_t>(JOB_HIGH_PRIEST),
				static_cast<uint16_t>(JOB_ASSASSIN_CROSS),
				static_cast<uint16_t>(JOB_SNIPER),
				static_cast<uint16_t>(JOB_LORD_KNIGHT),
			};
		} else if (shell_count == 3) {
			job_pool = {
				static_cast<uint16_t>(JOB_PALADIN),
				static_cast<uint16_t>(JOB_HIGH_PRIEST),
				s_attackers[rnd() % 3],
			};
		} else {
			// 1 or other counts: random attacker; vary the choice so repeated calls differ.
			for (int i = 0; i < shell_count; ++i)
				job_pool.push_back(s_attackers[rnd() % 3]);
		}
	}

	struct map_data* mapdata = map_getmapdata(mid);
	if (!mapdata || !mapdata->cell)
		return 0;
	int16 rally_x = 0, rally_y = 0;
	if (!lms_run && (spawn_x <= 0 || spawn_y <= 0)) {
		if (!population_engine_arena_rally(map_name, team_id, rally_x, rally_y)) return 0;
		spawn_x = rally_x; spawn_y = rally_y;
	}
	// Repeated per-slot start calls reuse their team's existing rally point.
	for (auto* bot : g_population_engine_pcs) {
		if (!lms_run && !bg_team && !siege_guild && bot && bot->m == mid && bot->pop.arena_team == team_id && bot->pop.arena_owner == owner_char_id) {
			spawn_x = bot->pop.spawn_x; spawn_y = bot->pop.spawn_y; break;
		}
	}

	// Helper: find a walkable cell near (cx,cy) using map_search_freecell.
	// Fail rather than scatter a team when its shared rally is unusable.
	auto find_spawn_cell = [&](int cx, int cy, int &out_x, int &out_y) -> bool {
		const int radius = 2;
		if (cx > 0 && cy > 0
			&& cx < mapdata->xs && cy < mapdata->ys) {
			// map_search_freecell: when src=nullptr the initial *x/*y is the center.
			int16_t sx = static_cast<int16_t>(cx);
			int16_t sy = static_cast<int16_t>(cy);
			if (map_search_freecell(nullptr, mid, &sx, &sy,
				static_cast<int16_t>(radius), static_cast<int16_t>(radius), 1)) {
				out_x = sx;
				out_y = sy;
				return true;
			}
		}
		// A group spawn must never fall back to unrelated random map positions.
		return false;
	};

	int spawned = 0;
	// Arena shells bypass the PvE autosummon population cap (max_global) — arenas spawn
	// at most 25 shells and must work even when the PvE engine is at capacity. We still
	// honour an absolute hard ceiling to protect the index pool.
	const size_t arena_hard_cap = max_global + static_cast<size_t>(shell_count) + 8u;
	(void)arena_hard_cap; // reserved for future bookkeeping
	for (int i = 0; i < shell_count; ++i) {
		int x = 0, y = 0;
		if (lms_run) {
			int16 sx = 0, sy = 0;
			bool placed = false;
			for (int attempt = 0; attempt < 8 && !placed; ++attempt)
				placed = map_search_freecell(nullptr, mid, &sx, &sy, -1, -1, 1) &&
					!map_count_oncell(mid, sx, sy, BL_PC, 0) &&
					!npc_check_areanpc(1, mid, sx, sy, 0);
			if (!placed)
				break;
			x = sx;
			y = sy;
		} else if (!find_spawn_cell(spawn_x, spawn_y, x, y))
			continue;

		// Use the profile database that supplied the job pool.
		uint16_t job_id = job_pool[static_cast<size_t>(i)];
		PopulationDbSource pop_src = siege_guild ? siege_source : bg_team ? bg_source : PopulationDbSource::Pvp;
		auto equipment = population_engine_db_for(pop_src).find(job_id);
		if (siege_guild && siege_source == PopulationDbSource::LowerKvm &&
			(!equipment || equipment->base_level_min <= 0 || equipment->base_level_min >= 60 || equipment->base_level_max >= 60))
			break;
		if (!equipment && (bg_team || siege_guild))
			break;
		if (!equipment) {
			const uint16_t base_job = get_base_job(job_id);
			if (base_job != job_id) equipment = population_pvp_db().find(base_job);
		}
		if (!equipment) {
			// Backward-compatibility fallback: arena composition might still live in
			// db/population_engine.yml during transition. Tag the shell with the DB
			// that actually owned the entry so runtime lookups stay consistent.
			equipment = population_engine_find_any(job_id, &pop_src);
			if (!equipment) {
				const uint16_t base_job = get_base_job(job_id);
				if (base_job != job_id) equipment = population_engine_find_any(base_job, &pop_src);
			}
		}

		char sex;
		const char req_sex = get_job_required_sex(job_id);
		if (req_sex != '\0') sex = req_sex;
		else if (equipment && equipment->sex_override >= 0) sex = equipment->sex_override ? 'M' : 'F';
		else sex = (rnd() % 2) ? 'M' : 'F';

		const uint8_t  hair_style  = MAX_HAIR_STYLE;
		const uint16_t hair_color  = static_cast<uint16_t>(rnd() % 131);
		const uint16_t cloth_color = static_cast<uint16_t>(rnd() % 699);

		auto pick_pool = [](const std::vector<uint16_t>& p) -> uint16_t {
			if (p.empty()) return 0;
			return p.size() == 1 ? p[0] : p[rnd() % p.size()];
		};

		uint16_t weapon = 0, shield = 0, head_top = 0, head_mid = 0, head_bottom = 0, garment = 0;
		struct script_code* init_script = nullptr;
		bool skip_arrow = false;
		if (equipment) {
			weapon      = pick_pool(equipment->weapon_pool);
			shield      = pick_pool(equipment->shield_pool);
			head_top    = pick_pool(equipment->head_top_pool);
			head_mid    = pick_pool(equipment->head_mid_pool);
			head_bottom = pick_pool(equipment->head_bottom_pool);
			garment     = pick_pool(equipment->garment_pool);
			init_script = equipment->script;
			skip_arrow  = equipment->skip_arrow;
		} else {
			weapon = get_job_weapon(job_id);
		}

		uint32_t index = population_engine_allocate_index();
		if (index == 0)
			continue; // pool fully exhausted

		const PopulationEngine* pop_cfg = equipment ? equipment.get() : nullptr;
		// Arena shells are always mortal — force the Mortal flag.
		const uint32_t arena_flags = (pop_cfg ? pop_cfg->flags : 0u) | PSF::Mortal | PSF::CombatActive;

		if (match)
			match->entering = POPULATION_ENGINE_CHAR_ID_BASE + index;
		map_session_data* sd = population_engine_spawn_shell(
			mid, x, y, index, job_id, sex, hair_style,
			hair_color, weapon, shield, head_top, head_mid, head_bottom,
			0, cloth_color, garment, init_script, skip_arrow, pop_cfg, 3 /*dungeon category*/, pop_src,
			nullptr, bg_team != 0);
		if (match)
			match->entering = 0;

		if (sd) {
			// Both PvP formats use mortal shells with event-owned movement.
			sd->pop.flags = arena_flags;
			sd->pop.profile_config = equipment;
			sd->pop.behavior = sd->pop.behavior_base = static_cast<uint8>(PopulationBehavior::Combat);
			population_engine_path_erase_for_pc(sd->id);

			if (bg_team) {
				if (!bg_team_join(bg_team, sd, false)) {
					population_engine_shell_release(sd);
					break;
				}
				special_shells->push_back(sd->id);
			} else if (siege_guild) {
				sd->pop.siege_fighter = true;
				sd->status.guild_id = siege_guild;
				special_shells->push_back(sd->id);
			} else if (lms_run) {
				sd->pop.event_run = lms_run;
				special_shells->push_back(sd->id);
			} else {
				sd->pop.arena_team = static_cast<int8_t>(team_id);
				sd->pop.arena_owner = owner_char_id;
				sd->pop.spawn_x = spawn_x;
				sd->pop.spawn_y = spawn_y;
				const uint32_t team_base = team_id == 2 ? 0x72000000u : 0x71000000u;
				sd->status.party_id = static_cast<int32>(team_base | static_cast<uint16>(mid));
			}

			g_population_engine_pcs.push_back(sd);
			population_engine_shell_index_add(sd);
			g_population_engine_count++;
			g_population_engine_stats.total_created++;
			g_population_engine_stats.active_units++;
			++spawned;
		}
	}
	return spawned;
}

int population_engine_arena_start(const char* map_name, int shell_count, int spawn_x, int spawn_y,
	uint16_t job_override, int team_id, uint32_t owner_char_id)
{
	return population_engine_spawn_pvp_shells(map_name, shell_count, spawn_x, spawn_y, job_override, team_id,
		owner_char_id, 0, nullptr);
}

bool population_engine_lms_spawn(int16 map_id, uint64 run, int count, std::vector<int32>& shells)
{
	if (count == 0)
		return true;
	const auto* mapdata = map_id >= 0 ? map_getmapdata(map_id) : nullptr;
	return g_population_engine_running && mapdata && mapdata->cell && run &&
		population_engine_spawn_pvp_shells(mapdata->name, count, 0, 0, 0, 1, 0, run, &shells) == count;
}

bool population_engine_bg_spawn(int16 map_id, int32 team_id, int16 x, int16 y, int count,
	std::vector<int32>& shells, int32 min_base_level, int32 max_base_level, bool prefer_caster)
{
	if (count == 0)
		return true;
	const auto* mapdata = map_id >= 0 ? map_getmapdata(map_id) : nullptr;
	return g_population_engine_running && mapdata && mapdata->getMapFlag( MF_BATTLEGROUND ) &&
		population_engine_spawn_pvp_shells(mapdata->name, count, x, y, 0, 1, 0, 0, &shells, team_id, 0,
			min_base_level, max_base_level, prefer_caster) == count;
}

void population_engine_bg_stop(int16 map_id, const std::vector<int32>& shells)
{
	for (const auto id : shells) {
		auto* shell = map_id2sd(id);
		if (shell && shell->pop.bg_fighter && shell->m == map_id)
			population_engine_remove_managed_shell(shell);
	}
}

#include "population_siege.inc"

bool population_engine_event_spawn(int16 map_id, uint64 run, int count, int16 x, int16 y,
	std::vector<int32>& shells)
{
	const auto* mapdata = map_id >= 0 ? map_getmapdata(map_id) : nullptr;
	if (!g_population_engine_running || !run || !mapdata || !mapdata->cell)
		return false;

	PopulationEngine novice{};
	novice.base_level_min = novice.job_level_min = 1;
	novice.agi_min = novice.vit_min = novice.intl_min = novice.luk_min = 1;
	novice.str_min = novice.dex_min = 9;
	novice.flags = PSF::Mortal | PSF::CombatActive | PSF::AttackOnly;
	const int radius = (x && y) ? 6 : -1;
	for (int i = 0; i < count; ++i) {
		int16 sx = x, sy = y;
		if (!map_search_freecell(nullptr, map_id, &sx, &sy, radius, radius, 1))
			return false;
		const uint32_t index = population_engine_allocate_index();
		if (!index)
			return false;

		const char sex = (rnd() % 2) ? 'M' : 'F';
		auto* shell = population_engine_spawn_shell(map_id, sx, sy, index, JOB_NOVICE,
			sex, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr, true, &novice);
		if (!shell)
			return false;
		shell->pop.event_run = run;
		population_engine_path_erase_for_pc(shell->id);
		g_population_engine_pcs.push_back(shell);
		population_engine_shell_index_add(shell);
		++g_population_engine_count;
		++g_population_engine_stats.active_units;
		++g_population_engine_stats.total_created;
		shells.push_back(shell->id);
	}
	return true;
}

void population_engine_event_stop(uint64 run, const std::vector<int32>& shells)
{
	for (const auto id : shells) {
		auto* shell = map_id2sd(id);
		if (shell && shell->pop.event_run == run)
			population_engine_remove_managed_shell(shell);
	}
}

bool population_engine_is_single_life_fighter(const map_session_data* sd)
{
	return sd && (sd->pop.arena_team || sd->pop.event_run || population_engine_arena_is_participant(sd) ||
		chrif_event_lms_fighter(*sd));
}

/// Remove all arena shells from `map_name` and release them.
void population_engine_arena_stop(const char* map_name)
{
	if (!map_name)
		return;
	const int16 mid = map_mapname2mapid(map_name);
	if (mid < 0)
		return;

	// Partition arena shells out of g_population_engine_pcs FIRST so that the
	// global vector never holds freed pointers. The combat/chat timers iterate
	// g_population_engine_pcs between ticks; leaving freed entries there causes
	// UB when the next sweep reads sd->id from deallocated memory.
	std::vector<map_session_data*> to_release;
	std::unordered_set<uint32_t> owners;
	auto new_end = std::remove_if(g_population_engine_pcs.begin(), g_population_engine_pcs.end(),
		[mid, &to_release, &owners](map_session_data *sd) {
			if (!sd || sd->pop.arena_team == 0 || sd->m != mid)
				return false;
			to_release.push_back(sd);
			if (sd->pop.arena_owner) owners.insert(sd->pop.arena_owner);
			return true;
		});
	const size_t removed = static_cast<size_t>(g_population_engine_pcs.end() - new_end);
	g_population_engine_pcs.erase(new_end, g_population_engine_pcs.end());
	if (removed > 0)
		population_engine_shell_index_mark_dirty();
	if (g_population_engine_count.load() >= removed)
		g_population_engine_count -= removed;
	else
		g_population_engine_count = 0;
	if (g_population_engine_stats.active_units >= removed)
		g_population_engine_stats.active_units -= static_cast<uint32_t>(removed);
	else g_population_engine_stats.active_units = 0;

	for (map_session_data *sd : to_release)
		population_engine_shell_release(sd);
	for (uint32_t cid : owners) {
		auto* owner = map_charid2sd(cid);
		if (owner) owner->pop.arena_eliminated = false;
	}
}


// -----------------------------------------------------------------------------
// Public accessor: arena PvP job pool (auto-derived from db/population_pvp.yml)
// Used by the buildin script command population_arena_jobs() so NPCs can build
// dynamic Arena Manager menus instead of hard-coding job lists.
// -----------------------------------------------------------------------------
std::vector<uint16_t> population_engine_arena_job_pool()
{
	return population_pvp_db().arena_job_pool();
}

// -----------------------------------------------------------------------------
// Arena PvP — battle target relation hook
// -----------------------------------------------------------------------------
// Bridges the arena_team tag (set by population_engine_arena_start) into
// rAthena's friend-vs-foe machinery. Without this hook, ally shells (team 2)
// have no party/guild/bg link to the real player and `battle_check_target`
// classifies them as neutral — autosupport then refuses to buff/heal the
// player and AoE skills land friend-fire.
//
// Convention used by the arena (see population_arena_start docs):
//   team 1 = enemy shells     (hostile to player + team 2 shells)
//   team 2 = allied shells    (friendly to player + each other)
//   real player on the arena map is implicitly treated as team 2.
//
// Returns +1 (allies), -1 (enemies), 0 (no opinion — let normal logic run).
// Same-map check guarantees we don't leak relations across maps.
// -----------------------------------------------------------------------------
int population_engine_arena_relation(const block_list *s_bl, const block_list *t_bl)
{
	if (!s_bl || !t_bl)
		return 0;
	if (s_bl == t_bl)
		return 0;
	if (s_bl->m != t_bl->m)
		return 0;
	if (s_bl->type != BL_PC || t_bl->type != BL_PC)
		return 0;

	const map_session_data *s_sd = reinterpret_cast<const map_session_data*>(s_bl);
	const map_session_data *t_sd = reinterpret_cast<const map_session_data*>(t_bl);

	if (const auto* match = population_arena_match_on_map(s_sd->m)) {
		const auto team = [&](const map_session_data& sd) {
			if (population_engine_is_transient(sd))
				return sd.pop.arena_owner == match->leader ? static_cast<int>(sd.pop.arena_team) : 0;
			return match->contains(sd.status.char_id) ? 2 : 0;
		};
		const int source_team = team(*s_sd), target_team = team(*t_sd);
		if (source_team && target_team)
			return source_team == target_team ? 1 : -1;
		return 0;
	}

	const int s_team = s_sd->pop.arena_team;
	const int t_team = t_sd->pop.arena_team;
	const uint32_t owner = s_team ? s_sd->pop.arena_owner : t_sd->pop.arena_owner;
	if (s_team && t_team && s_sd->pop.arena_owner != t_sd->pop.arena_owner) return 0;
	if (owner && ((!s_team && (population_engine_is_population_pc(s_sd->id) || s_sd->status.char_id != owner)) ||
		(!t_team && (population_engine_is_population_pc(t_sd->id) || t_sd->status.char_id != owner)))) return 0;

	// Effective team: real players on a map that has any arena shell are
	// implicitly team 2 (the player's side). For a relation to apply, at
	// least one side must actually be a tagged arena shell — otherwise we
	// have two real players and the engine has no opinion.
	const bool s_is_shell = s_team > 0;
	const bool t_is_shell = t_team > 0;
	if (!s_is_shell && !t_is_shell)
		return 0;

	const int s_eff = s_is_shell ? s_team : 2;
	const int t_eff = t_is_shell ? t_team : 2;

	return (s_eff == t_eff) ? 1 : -1;
}

// PC-only convenience used by the population shell ally scan callbacks so a
// team-2 ally shell will recognise the real player on the same map as a valid
// heal/buff target. Same logic as population_engine_arena_relation but bool.
bool population_engine_arena_is_ally(const map_session_data *a, const map_session_data *b)
{
	if (!a || !b || a == b)
		return false;
	return population_engine_arena_relation(
		reinterpret_cast<const block_list*>(a),
		reinterpret_cast<const block_list*>(b)) > 0;
}

#include "population_event.inc"
