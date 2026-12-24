#include "test_common.hpp"

#include <climits>
#include <unordered_map>

constexpr int INVALID_TIMER = -1;
constexpr int CLR_TELEPORT = 0, SETPOS_OK = 0, IM_NONE = 0;
enum { MF_PVP, MF_PVP_NOCALCRANK, MF_NOSAVE, MF_NOPENALTY, MF_NOMEMO,
	MF_NOTELEPORT, MF_NOWARPTO, MF_NOBRANCH, MF_NOVENDING, MF_NOBUYINGSTORE };
#define IS_POPULATION_ENGINE_ACCOUNT_ID(id) ((id) >= 95000000)
#define TIMER_FUNC(name) int name(int tid, t_tick tick, int id, intptr_t)

struct point { uint16 map, x, y; };
union u_mapflag_args { point nosave; };
struct map_session_data {
	int32 id = 0, fd = 0, bg_id = 0, bg_queue_id = 0;
	bool dead = false, companion = false;
	int16 m = 1, x = 40, y = 50;
	uint16 mapindex = 1;
	void* prev = this;
	struct { uint32 char_id = 0; int32 party_id = 0; } status;
	struct { bool active = true, pc_loaded = true, warping = false, vending = false, buyingstore = false; } state;
	struct { struct { bool warp = false; } cant; } sc;
	struct { bool arena_eliminated = false; int arena_team = 0; uint32 arena_owner = 0; uint64_t event_member = 0; } pop;
};
struct Party {
	struct { struct { uint32 char_id, account_id; bool leader; } member[12]{}; } party;
};
struct MapData {
	int instance_id;
	uint16 index;
	char name[12]{};
	bool nosave = false;
};
struct InstanceMap { int16 m; };
struct Instance { std::vector<InstanceMap> map; };

std::map<int32, Party> parties;
std::map<uint32, map_session_data> players;
std::map<int32, map_session_data> shells;
std::vector<map_session_data*> g_population_engine_pcs;
std::map<int16, MapData> maps{{1, {0, 1}}};
std::map<int32, std::shared_ptr<Instance>> instances;
std::map<int, std::string> messages;
int32 next_instance = 100, next_shell = 10000;
int entrance_failure = 0, spawns_before_failure = -1;
t_tick now = 1000;

struct Timer { t_tick tick; int (*handler)(int, t_tick, int, intptr_t); int id; };
std::map<int, Timer> timers;
int next_timer = 1;

bool population_engine_arena_can_enter(const map_session_data&, int32);
bool population_engine_arena_is_closing(int32);
void population_engine_arena_on_instance_destroy(int32);

const Party* party_search(int32 id) {
	const auto iter = parties.find(id);
	return iter == parties.end() ? nullptr : &iter->second;
}
map_session_data* map_charid2sd(uint32 id) {
	const auto iter = players.find(id);
	return iter == players.end() ? nullptr : &iter->second;
}
map_session_data* map_id2sd(int32 id) {
	const auto iter = shells.find(id);
	return iter == shells.end() ? nullptr : &iter->second;
}
const MapData* map_getmapdata(int16 m) { return &maps.at(m); }
uint16 map_id2index(int16 mid) { return maps.at(mid).index; }
void map_setmapflag(int16, int, bool) {}
void map_setmapflag_sub(int16 mid, int flag, bool on, const u_mapflag_args* args) {
	if (flag == MF_NOSAVE && args && args->nosave.map == 0)
		maps.at(mid).nosave = on;
}
bool population_engine_is_transient(const map_session_data& sd) { return sd.pop.arena_team != 0; }
bool pc_isdead(const map_session_data* sd) { return sd->dead; }
void pc_setstand(map_session_data*, bool) {}
void pc_setrestartvalue(map_session_data* sd, int) { sd->dead = false; }
void clif_displaymessage(int fd, const char* message) { messages[fd] = message; }
int population_engine_companion_count(const map_session_data* sd) { return sd->companion ? 1 : 0; }
int distance_bl(const map_session_data* src, const map_session_data* dst) {
	return std::max(std::abs(src->x - dst->x), std::abs(src->y - dst->y));
}
t_tick gettick() { return now; }
int32 add_timer(t_tick tick, int (*handler)(int, t_tick, int, intptr_t), int id, intptr_t) {
	timers.emplace(next_timer, Timer{tick, handler, id});
	return next_timer++;
}
void delete_timer(int32 id, int (*)(int, t_tick, int, intptr_t)) { timers.erase(id); }
void advance(t_tick elapsed) {
	now += elapsed;
	for (auto iter = timers.begin(); iter != timers.end();) {
		const auto [tid, timer] = *iter++;
		if (timer.tick <= now) {
			timers.erase(tid);
			timer.handler(tid, now, timer.id, 0);
		}
	}
}
bool instance_search_db_name(const char* name) { return std::string(name) == "Population Arena"; }
int32 instance_create(int32, const char*, int mode) {
	if (mode != IM_NONE)
		return -1;
	const int32 id = next_instance++;
	auto room = std::make_shared<Instance>();
	room->map.push_back({static_cast<int16>(id)});
	instances[id] = room;
	auto& map = maps[id];
	map.instance_id = id;
	map.index = static_cast<uint16>(id);
	std::snprintf(map.name, sizeof(map.name), "%d", id);
	return id;
}
bool instance_destroy(int32 id) {
	population_engine_arena_on_instance_destroy(id);
	maps.erase(static_cast<int16>(id));
	return instances.erase(id) != 0;
}
int pc_setpos(map_session_data* sd, uint16 index, int16 x, int16 y, int) {
	const int instance = maps.at(index).instance_id;
	if (instance && (sd->id == entrance_failure || !population_engine_arena_can_enter(*sd, instance)))
		return 1;
	if (sd->sc.cant.warp && !population_engine_arena_is_closing(maps.at(sd->m).instance_id))
		return 1;
	sd->m = sd->mapindex = index;
	sd->x = x;
	sd->y = y;
	sd->state.warping = (instance != 0);
	sd->prev = instance ? nullptr : sd;
	return SETPOS_OK;
}
bool population_engine_arena_rally(const char*, int team, int16& x, int16& y) {
	x = team == 1 ? 34 : 20;
	y = 20;
	return true;
}
int population_engine_arena_start(const char* map, int count, int x, int y, uint16, int team, uint32 owner) {
	if (spawns_before_failure == 0)
		return 0;
	if (spawns_before_failure > 0)
		--spawns_before_failure;
	auto& shell = shells[++next_shell];
	shell.id = next_shell;
	shell.m = static_cast<int16>(std::stoi(map));
	shell.x = x;
	shell.y = y;
	shell.pop.arena_team = team;
	shell.pop.arena_owner = owner;
	g_population_engine_pcs.push_back(&shell);
	return count;
}
void population_engine_arena_stop(const char* map) {
	const int16 mid = static_cast<int16>(std::stoi(map));
	const auto removed = std::remove_if(g_population_engine_pcs.begin(), g_population_engine_pcs.end(), [mid](const auto* shell) {
		if (shell->m != mid)
			return false;
		shells.erase(shell->id);
		return true;
	});
	g_population_engine_pcs.erase(removed, g_population_engine_pcs.end());
}

// @production

map_session_data& add_player(uint32 id, int32 party_id = 0) {
	auto& player = players[id];
	player.id = player.fd = id;
	player.status.char_id = id;
	player.status.party_id = party_id;
	return player;
}
void add_party(uint32 leader, int count) {
	auto& roster = parties[leader].party.member;
	for (int i = 0; i < count; ++i) {
		const uint32 id = leader + i;
		add_player(id, leader);
		roster[i] = {id, id, i == 0};
	}
}
void finish_loading() {
	for (auto& [id, sd] : players) {
		if (sd.state.warping) {
			sd.state.warping = false;
			sd.prev = &sd;
		}
	}
	advance(500);
}

int main() {
	for (int size = 1; size <= 10; ++size) {
		const uint32 leader = size * 20;
		add_party(leader, size);
		CHECK(!*population_engine_arena_check(players.at(leader), size));
		CHECK(*population_engine_arena_check(players.at(leader), size + 1));
		if (size > 1)
			CHECK(*population_engine_arena_check(players.at(leader), size - 1));
	}
	add_party(240, 11);
	CHECK(*population_engine_arena_check(players.at(240), 10));
	auto& outsider = add_player(300);
	CHECK(!*population_engine_arena_check(outsider, 1) && *population_engine_arena_check(outsider, 2));
	auto& leader_a = players.at(40);
	auto& member_a = players.at(41);
	auto& leader_b = players.at(60);
	const std::vector<uint16> two_jobs(2), three_jobs(3);

	CHECK(*population_engine_arena_register(member_a, two_jobs));
	member_a.state.active = false;
	CHECK(*population_engine_arena_register(leader_a, two_jobs));
	member_a.state.active = true;
	member_a.companion = true;
	CHECK(*population_engine_arena_register(leader_a, two_jobs));
	member_a.companion = false;
	CHECK(!*population_engine_arena_register(leader_a, two_jobs));
	CHECK(*population_engine_arena_register(leader_a, two_jobs));
	CHECK(!*population_engine_arena_register(leader_b, three_jobs));
	advance(100);
	const int16 first = leader_a.m, second = leader_b.m;
	CHECK(first != second && first != 1 && second != 1 && shells.empty());
	CHECK(maps.at(first).nosave && maps.at(second).nosave && !maps.at(1).nosave);
	maps.at(first).nosave = false;
	CHECK(population_engine_arena_restore_instance_flags(first) && maps.at(first).nosave);
	CHECK(!population_engine_arena_can_enter(outsider, first));
	CHECK(!population_engine_arena_can_enter(member_a, second));
	finish_loading();
	CHECK(shells.size() == 5 && member_a.m == first && messages[member_a.fd].find("Fight!") != std::string::npos);
	CHECK(population_engine_arena_player_on_team(member_a, leader_a.status.char_id));
	CHECK(!population_engine_arena_cancel(member_a));
	leader_a.dead = leader_a.pop.arena_eliminated = true;
	advance(500);
	CHECK(instances.size() == 2);
	for (const auto& [id, shell] : shells) {
		if (shell.m == first) {
			CHECK(population_arena_formation_player(shell) == &member_a);
			shells.at(id).dead = true;
		}
	}
	member_a.sc.cant.warp = true;
	advance(500);
	CHECK(!leader_a.dead && leader_a.m == 1 && member_a.m == 1 && member_a.x == 40 && member_a.y == 50);
	CHECK(messages[member_a.fd].find("Victory") != std::string::npos);
	CHECK(instances.size() == 1 && shells.size() == 3 && leader_b.m == second);
	auto& member_b = players.at(61);
	CHECK(pc_setpos(&member_b, 1, 42, 50, 0) == SETPOS_OK);
	CHECK(!population_engine_arena_can_enter(member_b, second));
	players.erase(62);
	leader_b.dead = true;
	advance(500);
	CHECK(instances.empty() && shells.empty() && messages[leader_b.fd].find("Defeat") != std::string::npos);

	member_a.sc.cant.warp = false;
	CHECK(!*population_engine_arena_register(leader_a, two_jobs));
	parties.at(40).party.member[1] = {300, 300, false};
	advance(100);
	CHECK(instances.empty() && leader_a.m == 1 && member_a.m == 1);
	parties.at(40).party.member[1] = {41, 41, false};

	entrance_failure = member_a.id;
	CHECK(!*population_engine_arena_register(leader_a, two_jobs));
	advance(100);
	CHECK(instances.empty() && shells.empty() && leader_a.m == 1 && member_a.m == 1);
	entrance_failure = 0;

	spawns_before_failure = 1;
	CHECK(!*population_engine_arena_register(leader_a, two_jobs));
	advance(100);
	finish_loading();
	CHECK(instances.empty() && shells.empty() && timers.empty() && leader_a.m == 1 && member_a.m == 1);
	spawns_before_failure = -1;

	auto& large_party = players.at(200);
	CHECK(!*population_engine_arena_register(large_party, std::vector<uint16>(10)));
	advance(100);
	finish_loading();
	CHECK(instances.size() == 1 && shells.size() == 10);
	advance(600000);
	CHECK(instances.empty() && shells.empty() && timers.empty() && messages[large_party.fd].find("draw") != std::string::npos);
	return 0;
}
