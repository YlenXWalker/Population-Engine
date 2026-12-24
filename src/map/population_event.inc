// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder

// Included by population_engine.cpp. Coordinates single-map-server Event Manager
// rounds and event-owned Population entrants without external cluster state.

namespace population_event {

constexpr uint16 maximum_members = 64;
constexpr uint16 bombring = 1, dice = 2, lms = 3, poring_catcher = 4, nvz = 5, poring_hunter = 6;
constexpr std::size_t population_target = 6, maximum_population = 4;
constexpr t_tick default_entry_duration_ms = 90000;
constexpr t_tick default_run_duration_ms = 1200000;
constexpr int64 default_reward_points = 10;

enum Phase : uint8 { idle = 0, entry = 1, playing = 2, finished = 3, aborted = 4 };
enum class LmsOutcome : uint8 { fighting, human_win, population_win, draw };

constexpr std::array<const char*, 6> names = {
	"Event_Bombring", "Event_Dice", "Event_LMS", "Poring_Catcher", "Event_NvZ", "Poring_Hunter"
};
constexpr std::array<const char*, 6> maps = {
	"quiz_02", "quiz_02", "06guild_01", "poring_w01", "quiz_01", "pvp_n_1-2"
};
constexpr std::array<const char*, 5> required_arenas = {
	"quiz_02", "06guild_01", "poring_w01", "quiz_01", "pvp_n_1-2"
};
constexpr std::array<uint16, 6> xs = { 59, 55, 0, 100, 42, 0 };
constexpr std::array<uint16, 6> ys = { 345, 87, 0, 100, 369, 0 };

bool valid_type( uint16 t ) {
	return t >= 1 && t <= 6;
}

unsigned reward_minimum( uint16 t ) {
	return t == lms || t == nvz || t == poring_hunter ? 2u : 1u;
}

unsigned population_fill( std::size_t humans ) {
	return humans && humans < population_target
		? static_cast<unsigned>( std::min( maximum_population, population_target - humans ) )
		: 0u;
}

LmsOutcome lms_outcome( std::size_t humans, std::size_t shells ) {
	if ( !humans )
		return shells ? LmsOutcome::population_win : LmsOutcome::draw;
	return humans == 1 && !shells ? LmsOutcome::human_win : LmsOutcome::fighting;
}

uint64 next_run_id = 1;
uint64 current_run = 0;
uint16 current_type = 0;
Phase current_phase = Phase::idle;
t_tick entry_until = 0;
t_tick deadline = 0;
bool rewards_eligible = false;
bool finishing = false;
int32 last_auto_hour_key = -1;
std::set<uint32> members;
std::set<uint32> rewarded;
std::unordered_map<uint64, unsigned> script_refs;

struct PopulationRound {
	uint64 run = 0;
	int16 map = -1;
	uint16 type = 0;
	bool no_pvp_rank = false;
	bool no_skill = false;
	std::vector<uint32> entrants;
	std::vector<int32> shells;
} population_round;

bool arenas_available() {
	for ( const char* arena : required_arenas ) {
		if ( map_mapname2mapid( arena ) < 0 )
			return false;
	}
	return map_mapname2mapid( "prontera" ) >= 0;
}

bool active_run() {
	return arenas_available() && current_run != 0 && valid_type( current_type ) &&
		   ( current_phase == Phase::entry || current_phase == Phase::playing );
}

uint16 event_type_from_name( const char* name ) {
	if ( !name )
		return 0;
	for ( unsigned i = 0; i < names.size(); ++i ) {
		const auto len = std::strlen( names[i] );
		if ( std::strncmp( name, names[i], len ) == 0 && ( !name[len] || name[len] == ':' ) )
			return static_cast<uint16>( i + 1 );
	}
	return 0;
}

bool member( const map_session_data& sd ) {
	return active_run() && !population_engine_is_transient( sd ) && sd.pop.event_member == current_run &&
		   sd.m == map_mapname2mapid( maps[current_type - 1] ) && !pc_isdead( &sd );
}

void broadcast_event( const std::string& message ) {
	intif_broadcast( message.c_str(), message.size() + 1, BC_DEFAULT );
}

void notify_lms_members( uint64 run, const char* message ) {
	if ( !run )
		return;
	const int16 map = map_mapname2mapid( maps[lms - 1] );
	if ( map < 0 )
		return;
	auto* iter = mapit_getallusers();
	while ( auto* sd = static_cast<map_session_data*>( mapit_next( iter ) ) ) {
		if ( sd->m == map && sd->pop.event_member == run && sd->fd > 0 )
			clif_displaymessage( sd->fd, message );
	}
	mapit_free( iter );
}

void announce_lms( const std::string& text ) {
	broadcast_event( "LMS: " + text );
}

void stop_event_population() {
	if ( !population_round.run )
		return;
	auto round = std::move( population_round );
	population_round = {};
	population_engine_event_stop( round.run, round.shells );
	for ( const auto cid : round.entrants ) {
		auto* sd = map_charid2sd( cid );
		if ( sd && sd->m == round.map )
			sd->pop.arena_eliminated = false;
	}
	const auto* mapdata = round.map >= 0 ? map_getmapdata( round.map ) : nullptr;
	if ( round.type == lms && mapdata && mapdata->cell ) {
		map_setmapflag( round.map, MF_PVP, false );
		map_setmapflag( round.map, MF_PVP_NOCALCRANK, round.no_pvp_rank );
		map_setmapflag( round.map, MF_NOSKILL, round.no_skill );
	}
}

void cleanup_arenas( bool run_reset_scripts ) {
	stop_event_population();
	members.clear();
	rewarded.clear();
	auto* iter = mapit_getallusers();
	while ( auto* sd = static_cast<map_session_data*>( mapit_next( iter ) ) ) {
		if ( population_engine_is_transient( *sd ) )
			continue;
		for ( const char* arena : required_arenas ) {
			if ( sd->m != map_mapname2mapid( arena ) )
				continue;
			sd->pop.event_member = 0;
			sd->pop.event_reservation = 0;
			sd->pop.event_joining = true;
			break;
		}
	}
	mapit_free( iter );
	if ( run_reset_scripts && arenas_available() ) {
		for ( const char* name : names )
			npc_event_do( ( std::string( name ) + "::OnReset" ).c_str() );
		npc_event_do( "World_Event_UI::OnCleanup" );
	}
}

void end_run( Phase terminal_phase, bool run_reset_scripts = true ) {
	current_phase = terminal_phase;
	finishing = false;
	rewards_eligible = false;
	cleanup_arenas( run_reset_scripts );
}

void finish_lms( const std::string& outcome ) {
	announce_lms( outcome );
	stop_event_population();
	finishing = true;
}

map_session_data* population_fighter( int32 id ) {
	auto* shell = map_id2sd( id );
	if ( !shell || shell->pop.event_run != population_round.run || shell->m != population_round.map ||
		 !shell->prev || pc_isdead( shell ) || shell->pop.arena_eliminated )
		return nullptr;
	return shell;
}

void start_event_population() {
	if ( !g_population_engine_running )
		return;
	const int16 map = map_mapname2mapid( maps[current_type - 1] );
	if ( map < 0 )
		return;
	const auto fill = population_fill( static_cast<std::size_t>( std::max<int32>( 0, chrif_event_count( map ) ) ) );
	if ( !fill )
		return;
	population_round.run = current_run;
	population_round.type = current_type;
	population_round.map = map;
	if ( !population_engine_event_spawn( map, current_run, fill, xs[current_type - 1],
										 ys[current_type - 1], population_round.shells ) ) {
		stop_event_population();
		return;
	}
	broadcast_event( "[Event Manager] " + std::to_string( fill ) + " Population entrants joined." );
}

struct EventMobSearch {
	map_session_data* shell;
	mob_data* target = nullptr;
	int priority = INT_MAX;
};

int32 select_event_mob( block_list* bl, va_list args ) {
	auto& search = *va_arg( args, EventMobSearch* );
	auto* mob = BL_CAST( BL_MOB, bl );
	if ( !mob || status_isdead( *mob ) )
		return 0;
	const auto type = population_round.type;
	int priority = distance_bl( search.shell, mob );
	if ( type == bombring && mob->mob_id != 1904 )
		return 0;
	if ( type == nvz && mob->mob_id != 1036 )
		return 0;
	if ( type == poring_catcher &&
		 ( mob->world_event_run != population_round.run || std::strcmp( mob->name, "Poring" ) != 0 ) )
		return 0;
	if ( type == poring_hunter ) {
		if ( mob->world_event_run != population_round.run || ( mob->mob_id != 1002 && mob->mob_id != 1113 ) )
			return 0;
		if ( mob->mob_id == 1113 )
			priority -= 3;
	}
	if ( priority < search.priority ) {
		search.target = mob;
		search.priority = priority;
	}
	return 0;
}

void tick_event_population() {
	const auto type = population_round.type;
	if ( !population_round.run || type == lms || type == dice || !active_run() ||
		 current_run != population_round.run || current_phase != Phase::playing || finishing )
		return;

	const bool survival = type == bombring || type == nvz;
	for ( const auto id : population_round.shells ) {
		auto* shell = population_fighter( id );
		if ( !shell || unit_is_walking( shell ) )
			continue;
		EventMobSearch search{ shell };
		map_foreachinrange( select_event_mob, shell, survival ? 7 : AREA_SIZE, BL_MOB, &search );
		if ( search.target ) {
			if ( survival ) {
				if ( unit_escape( shell, search.target, 5 ) )
					continue;
			} else {
				const auto range = status_get_range( shell );
				if ( battle_check_range( shell, search.target, range ) ) {
					unit_attack( shell, search.target->id, 1 );
					continue;
				}
				if ( unit_walktobl( shell, search.target, range, 0 ) )
					continue;
			}
		}
		int16 x = shell->x, y = shell->y;
		if ( map_search_freecell( shell, shell->m, &x, &y, 6, 6, 0 ) )
			unit_walktoxy( shell, x, y, 0 );
	}
}

void tick_lms() {
	if ( !population_round.run || population_round.type != lms || !active_run() ||
		 current_run != population_round.run || current_phase != Phase::playing )
		return;

	std::vector<map_session_data*> living;
	for ( const auto cid : population_round.entrants ) {
		auto* sd = map_charid2sd( cid );
		if ( sd && member( *sd ) && sd->prev && !sd->state.warping && !sd->pop.arena_eliminated )
			living.push_back( sd );
	}
	const std::size_t humans = living.size();
	for ( const auto id : population_round.shells ) {
		auto* shell = map_id2sd( id );
		if ( !shell || shell->pop.event_run != population_round.run || shell->m != population_round.map ) {
			finish_lms( "The round was canceled because a Population opponent was removed." );
			return;
		}
		if ( shell->prev && !pc_isdead( shell ) && !shell->pop.arena_eliminated )
			living.push_back( shell );
	}

	switch ( lms_outcome( humans, living.size() - humans ) ) {
		case LmsOutcome::human_win:
			chrif_event_reward( living.front(), current_run );
			finish_lms( std::string( living.front()->status.name ) + " wins!" );
			return;
		case LmsOutcome::population_win:
			finish_lms( "Population wins!" );
			return;
		case LmsOutcome::draw:
			finish_lms( "The round is a draw." );
			return;
		case LmsOutcome::fighting:
			break;
	}

	for ( std::size_t i = humans; i < living.size(); ++i ) {
		auto* shell = living[i];
		map_session_data* target = nullptr;
		map_session_data* closest = nullptr;
		const int range = status_get_range( shell );
		int nearest = INT_MAX;
		int closest_gap = INT_MAX;
		bool in_attack_range = false;
		for ( auto* fighter : living ) {
			if ( fighter == shell )
				continue;
			const int gap = distance_bl( shell, fighter );
			if ( gap < closest_gap ) {
				closest = fighter;
				closest_gap = gap;
			}
			if ( gap >= nearest )
				continue;
			const bool attackable = battle_check_range( shell, fighter, range );
			if ( attackable || ( gap <= MAX_WALKPATH &&
				 unit_can_reach_bl( shell, fighter, gap + 1, 0, nullptr, nullptr ) ) ) {
				target = fighter;
				nearest = gap;
				in_attack_range = attackable;
			}
		}
		if ( population_engine_lms_cast_skill( *shell, target ) )
			continue;
		if ( in_attack_range ) {
			if ( unit_is_walking( shell ) )
				unit_stop_walking( shell, USW_FIXPOS | USW_RELEASE_TARGET );
			unit_attack( shell, target->id, 1 );
			continue;
		}
		if ( !closest || unit_is_walking( shell ) || !unit_can_move( shell ) )
			continue;
		if ( target && unit_walktobl( shell, target, range, 0 ) )
			continue;

		unit_stop_attack( shell );
		const int dx = closest->x - shell->x;
		const int dy = closest->y - shell->y;
		for ( const int stride : { 10, 5, 2 } ) {
			const int16 x = shell->x + static_cast<int16>( std::clamp( dx, -stride, stride ) );
			const int16 y = shell->y + static_cast<int16>( std::clamp( dy, -stride, stride ) );
			if ( unit_walktoxy( shell, x, y, 0 ) ||
				 ( x != shell->x && unit_walktoxy( shell, x, shell->y, 0 ) ) ||
				 ( y != shell->y && unit_walktoxy( shell, shell->x, y, 0 ) ) )
				break;
		}
	}
}

bool start_run( uint16 type ) {
	if ( !arenas_available() || !valid_type( type ) || active_run() )
		return false;
	cleanup_arenas( true );
	current_run = next_run_id++;
	current_type = type;
	current_phase = Phase::entry;
	const t_tick now = gettick();
	t_tick entry_ms = default_entry_duration_ms;
#ifdef INTEGRATION_TEST
	if ( std::getenv( "RATHENA_INTEGRATION_TEST" ) )
		entry_ms = 2000;
#endif
	entry_until = now + entry_ms;
	deadline = entry_until + default_run_duration_ms;
	rewards_eligible = false;
	finishing = false;
	npc_event_do( ( std::string( names[type - 1] ) + "::OnStart" ).c_str() );
	if ( type != lms )
		broadcast_event( "[Event Manager] Registration is open. Use @eventjoin to join." );
	return true;
}

void maybe_start_hourly_event() {
	const std::time_t now_time = std::time( nullptr );
	const std::tm* local = std::localtime( &now_time );
	if ( !local )
		return;
	const int32 hour_key = local->tm_year * 10000 + local->tm_yday * 24 + local->tm_hour;
	if ( last_auto_hour_key < 0 ) {
		last_auto_hour_key = hour_key;
		return;
	}
	if ( local->tm_min == 0 && hour_key != last_auto_hour_key ) {
		last_auto_hour_key = hour_key;
		if ( !active_run() )
			start_run( static_cast<uint16>( ( local->tm_hour % 6 ) + 1 ) );
	}
}

} // namespace population_event

static void population_event_shutdown() {
	if ( population_event::current_run != 0 )
		population_event::end_run( population_event::Phase::aborted, false );
	population_event::current_run = 0;
	population_event::current_type = 0;
	population_event::current_phase = population_event::Phase::idle;
	population_event::script_refs.clear();
}

static TIMER_FUNC( population_engine_event_timer ) {
	using namespace population_event;
	if ( !arenas_available() )
		return 0;

	const t_tick now = gettick();

	// Transfer pending entrants once any dialog script has closed.
	std::vector<map_session_data*> pending_transfers;
	auto* iter = mapit_getallusers();
	while ( auto* sd = static_cast<map_session_data*>( mapit_next( iter ) ) ) {
		if ( !population_engine_is_transient( *sd ) && sd->pop.event_joining && sd->npc_id == 0 )
			pending_transfers.push_back( sd );
	}
	mapit_free( iter );

	for ( auto* sd : pending_transfers ) {
		const bool to_arena = sd->pop.event_reservation != 0 && current_phase == Phase::entry &&
							  sd->pop.event_reservation == current_run && valid_type( sd->pop.event_type );
		const uint16 dest_map = mapindex_name2id( to_arena ? maps[sd->pop.event_type - 1] : "prontera" );
		const int16 dest_x = to_arena ? xs[sd->pop.event_type - 1] : 150;
		const int16 dest_y = to_arena ? ys[sd->pop.event_type - 1] : 150;
		if ( to_arena ) {
			status_change_clear( sd, 3 );
			status_percent_heal( sd, 100, 100 );
			if ( sd->pop.event_type == nvz )
				sc_start( sd, sd, SC_DECREASEAGI, 100, 10, 600000 );
		}
		if ( pc_setpos( sd, dest_map, dest_x, dest_y, CLR_TELEPORT ) == SETPOS_OK )
			sd->pop.event_joining = false;
	}

	if ( current_phase == Phase::entry && DIFF_TICK( now, entry_until ) >= 0 ) {
		const int16 arena_map = map_mapname2mapid( maps[current_type - 1] );
		const int32 humans = arena_map >= 0 ? chrif_event_count( arena_map ) : 0;
		if ( humans <= 0 ) {
			if ( current_type == lms )
				notify_lms_members( current_run, "[Event Manager] LMS closed before combat." );
			end_run( Phase::aborted );
		} else {
			current_phase = Phase::playing;
			rewards_eligible = static_cast<unsigned>( humans ) >= reward_minimum( current_type );
			if ( current_type != lms )
				start_event_population();
			npc_event_do( ( std::string( names[current_type - 1] ) + "::OnRun" ).c_str() );
		}
	} else if ( current_phase == Phase::playing && DIFF_TICK( now, deadline ) >= 0 ) {
		if ( current_type == lms && !finishing )
			announce_lms( "Time expired. The round is a draw." );
		end_run( Phase::aborted );
	}

	tick_lms();
	tick_event_population();

	if ( current_phase == Phase::playing && finishing ) {
		const auto it = script_refs.find( current_run );
		if ( it == script_refs.end() || it->second == 0 )
			end_run( Phase::finished );
	}

	maybe_start_hourly_event();
	return 0;
}

bool chrif_event_enabled() {
	return population_event::arenas_available();
}

uint64 chrif_event_capture( const char* event, int32 rid, uint64 requested ) {
	using namespace population_event;
	const uint16 type = event_type_from_name( event );
	if ( !arenas_available() || !type )
		return 0;
	auto* sd = map_id2sd( rid );
	const uint64 run = requested ? requested : ( sd ? sd->pop.event_member : 0 );
	return active_run() && run == current_run && type == current_type ? run : UINT64_MAX;
}

uint64 chrif_event_script_begin( int32 oid, int32 pos, int32 /*rid*/, uint64 requested ) {
	using namespace population_event;
	if ( !arenas_available() )
		return 0;
	auto* nd = map_id2nd( oid );
	const uint16 type = nd ? event_type_from_name( nd->exname ) : 0;
	if ( !type )
		return 0;
	for ( int i = 0; i < nd->u.scr.label_list_num; ++i ) {
		if ( nd->u.scr.label_list[i].pos == pos &&
			 ( std::strcmp( nd->u.scr.label_list[i].name, "OnInit" ) == 0 ||
			   std::strcmp( nd->u.scr.label_list[i].name, "OnReset" ) == 0 ) )
			return UINT64_MAX - 1;
	}
	const uint64 run = requested ? requested : current_run;
	if ( !active_run() || run != current_run || type != current_type )
		return UINT64_MAX;
	++script_refs[run];
	return run;
}

bool chrif_event_script_allowed( uint64 run ) {
	using namespace population_event;
	return !arenas_available() || !run || run == UINT64_MAX - 1 ||
		   ( run != UINT64_MAX && active_run() && current_run == run );
}

void chrif_event_script_end( uint64 run ) {
	using namespace population_event;
	if ( !run || run >= UINT64_MAX - 1 )
		return;
	auto it = script_refs.find( run );
	if ( it != script_refs.end() && it->second ) {
		if ( --it->second == 0 )
			script_refs.erase( it );
	}
}

uint64 chrif_event_mob_run( const char* event, int16 map ) {
	using namespace population_event;
	const uint16 type = event_type_from_name( event );
	if ( !arenas_available() || !type )
		return 0;
	return active_run() && current_phase == Phase::playing && type == current_type &&
				   map == map_mapname2mapid( maps[current_type - 1] )
			   ? current_run
			   : UINT64_MAX;
}

void chrif_event_npc_reload() {
	using namespace population_event;
	if ( !arenas_available() )
		return;
	if ( active_run() )
		end_run( Phase::aborted, false );
	script_refs.clear();
}

uint64 chrif_event_run() {
	return population_event::active_run() ? population_event::current_run : 0;
}

int32 chrif_event_type() {
	return population_event::arenas_available() ? population_event::current_type : 0;
}

int32 chrif_event_phase() {
	return population_event::arenas_available() ? population_event::current_phase : 0;
}

bool chrif_event_population_map( int16 map ) {
	using namespace population_event;
	return active_run() && map == map_mapname2mapid( maps[current_type - 1] );
}

bool chrif_event_population_kill_allowed( const map_session_data& shell, uint64 run, const char* event ) {
	using namespace population_event;
	if ( !run || run != population_round.run || shell.pop.event_run != run || !active_run() ||
		 current_run != run || current_phase != Phase::playing || !population_fighter( shell.id ) )
		return false;
	switch ( population_round.type ) {
		case poring_catcher:
			return std::strcmp( event, "Poring_Catcher::OnMobKilledWin" ) == 0;
		case poring_hunter:
			return std::strcmp( event, "Poring_Hunter::OnKillPoring" ) == 0 ||
				   std::strcmp( event, "Poring_Hunter::OnKillDrops" ) == 0 ||
				   std::strcmp( event, "Poring_Hunter::OnKillPoporing" ) == 0;
		default:
			return false;
	}
}

void chrif_event_population_dice( uint64 run, int winner ) {
	using namespace population_event;
	if ( !run || run != population_round.run || !active_run() || current_run != run ||
		 current_type != dice || current_phase != Phase::playing || winner < 0 || winner > 4 )
		return;
	constexpr int16 first_box_x = 37, box_spacing = 12, box_y = 63;
	for ( const auto id : population_round.shells ) {
		auto* shell = population_fighter( id );
		if ( !shell )
			continue;
		if ( !winner ) {
			const int16 x = first_box_x + box_spacing * ( rnd() % 4 );
			if ( unit_movepos( shell, x, box_y, 0, false ) )
				clif_slide( *shell, x, box_y );
		} else {
			const int16 x = first_box_x + box_spacing * ( winner - 1 );
			if ( std::abs( shell->x - x ) > 4 || shell->y < 52 || shell->y > 73 )
				status_kill( shell );
		}
	}
}

int32 chrif_event_population_alive( uint64 run ) {
	using namespace population_event;
	if ( !run || run != population_round.run || !active_run() || current_run != run ||
		 current_phase != Phase::playing )
		return 0;
	return static_cast<int32>( std::count_if( population_round.shells.begin(), population_round.shells.end(),
		[]( int32 id ) { return population_fighter( id ) != nullptr; } ) );
}

int64 chrif_event_population_score( uint64 run ) {
	using namespace population_event;
	if ( !run || run != population_round.run || !active_run() || current_run != run ||
		 current_type != poring_hunter || current_phase != Phase::playing )
		return 0;
	int64 score = 0;
	for ( const auto id : population_round.shells ) {
		if ( auto* shell = population_fighter( id ) )
			score = std::max<int64>( score, pc_readreg( shell, add_str( "@phunter_points" ) ) );
	}
	return score;
}

bool chrif_event_lms_active_map( int16 map ) {
	using namespace population_event;
	return population_round.run != 0 && population_round.type == lms && population_round.map == map;
}

bool chrif_event_lms_fighter( const map_session_data& sd ) {
	using namespace population_event;
	if ( !chrif_event_lms_active_map( sd.m ) || !active_run() || current_run != population_round.run )
		return false;
	if ( population_engine_is_transient( sd ) )
		return sd.pop.event_run == population_round.run;
	return sd.pop.event_member == population_round.run &&
		   std::find( population_round.entrants.begin(), population_round.entrants.end(), sd.status.char_id ) !=
			   population_round.entrants.end();
}

void chrif_event_lms_start( uint64 run ) {
	using namespace population_event;
	if ( !active_run() || finishing || population_round.run || run != current_run ||
		 current_phase != Phase::playing || current_type != lms )
		return;

	const int16 map = map_mapname2mapid( maps[lms - 1] );
	const auto* mapdata = map >= 0 ? map_getmapdata( map ) : nullptr;
	if ( !mapdata || !mapdata->cell ) {
		finish_lms( "The arena is unavailable." );
		return;
	}
	population_round.run = run;
	population_round.type = lms;
	population_round.map = map;
	population_round.no_pvp_rank = mapdata->getMapFlag( MF_PVP_NOCALCRANK );
	population_round.no_skill = mapdata->getMapFlag( MF_NOSKILL );
	auto* it = mapit_getallusers();
	while ( auto* sd = static_cast<map_session_data*>( mapit_next( it ) ) ) {
		if ( member( *sd ) && sd->prev && !sd->state.warping && !population_engine_is_transient( *sd ) ) {
			sd->pop.arena_eliminated = false;
			population_round.entrants.push_back( sd->status.char_id );
		}
	}
	mapit_free( it );
	const auto humans = population_round.entrants.size();
	if ( !humans ) {
		finish_lms( "The round was canceled because too few players remain." );
		return;
	}
	const unsigned fill = g_population_engine_running ? population_fill( humans ) : 0u;
	if ( fill > 0 && !population_engine_lms_spawn( map, run, static_cast<int>( fill ), population_round.shells ) ) {
		finish_lms( "The round was canceled because a Population opponent could not spawn." );
		return;
	}
	if ( humans == 1 && fill == 0 ) {
		finish_lms( "The round was canceled because too few players remain." );
		return;
	}
	map_setmapflag( map, MF_PVP_NOCALCRANK, true );
	map_setmapflag( map, MF_NOSKILL, false );
	map_setmapflag( map, MF_PVP, true );
	announce_lms( std::to_string( humans ) + ( humans == 1 ? " player and " : " players and " ) +
				  std::to_string( fill ) + " Population opponents. Fight!" );
}

bool chrif_event_reward( map_session_data* sd, uint64 run ) {
	using namespace population_event;
	if ( !sd || !member( *sd ) || current_run != run || current_phase != Phase::playing || !rewards_eligible ||
		 !rewarded.insert( sd->status.char_id ).second )
		return false;
	const int32 reg = add_str( "#EVENT_POINTS" );
	const int64 current = std::max<int64>( 0, pc_readaccountreg( sd, reg ) );
	const int64 updated = current > INT64_MAX - default_reward_points ? INT64_MAX : current + default_reward_points;
	pc_setaccountreg( sd, reg, updated );
	if ( sd->fd > 0 ) {
		const auto message = "[Event Manager] You gained " + std::to_string( default_reward_points ) +
							 " Event Points. You now have " + std::to_string( updated ) + " Event Points.";
		clif_displaymessage( sd->fd, message.c_str() );
	}
	return true;
}

void chrif_event_complete( uint64 run ) {
	using namespace population_event;
	if ( active_run() && run == current_run && current_phase == Phase::playing )
		finishing = true;
}

bool chrif_event_admin( map_session_data* sd, uint16 type, bool reset ) {
	using namespace population_event;
	if ( !sd || !arenas_available() || !valid_type( type ) || pc_get_group_level( sd ) < 60 )
		return false;
	if ( reset ) {
		const bool was_active = active_run();
		end_run( Phase::aborted );
		if ( sd->fd > 0 ) {
			clif_displaymessage( sd->fd, was_active ? "[Event Manager] Request confirmed."
													: "[Event Manager] No active event run; arena state cleared." );
		}
		return true;
	}
	if ( active_run() ) {
		if ( sd->fd > 0 )
			clif_displaymessage( sd->fd, "[Event Manager] Event unavailable or another run is active." );
		return true;
	}
	if ( !start_run( type ) )
		return false;
	if ( sd->fd > 0 ) {
		clif_displaymessage( sd->fd, type == lms ? "[Event Manager] LMS is open. Use @eventjoin to join."
												 : "[Event Manager] Request confirmed." );
	}
	return true;
}

bool chrif_event_join( map_session_data* sd, uint16 type ) {
	using namespace population_event;
	if ( !sd || population_engine_is_transient( *sd ) || !arenas_available() || current_phase != Phase::entry ||
		 current_type != type || pc_isdead( sd ) || sd->state.autotrade || sd->bg_id != 0 )
		return false;
	if ( members.size() >= maximum_members || members.count( sd->status.char_id ) != 0 ) {
		if ( sd->fd > 0 )
			clif_displaymessage( sd->fd, "[Event Manager] Entry is closed or full." );
		return false;
	}
	if ( ( type == nvz && ( sd->status.class_ != JOB_NOVICE || sd->status.base_level != 1 ) ) ||
		 ( ( type == nvz || type == poring_hunter ) && pc_inventoryblank( sd ) != sd->status.inventory_slots ) )
		return false;
	sd->pop.event_reservation = current_run;
	sd->pop.event_type = static_cast<uint8>( type );
	sd->pop.event_joining = true;
	return true;
}

bool chrif_event_warp_allowed( const map_session_data& sd, uint16 target ) {
	using namespace population_event;
	if ( sd.pop.event_run )
		return false;
	if ( !arenas_available() )
		return true;
	for ( const char* arena : required_arenas ) {
		if ( target == mapindex_name2id( arena ) ) {
			return ( ( current_phase == Phase::entry && sd.pop.event_reservation == current_run ) ||
					 ( member( sd ) && sd.pop.event_type == current_type ) ) &&
				   target == mapindex_name2id( maps[current_type - 1] );
		}
	}
	return true;
}

void chrif_event_arrived( map_session_data* sd ) {
	using namespace population_event;
	if ( !arenas_available() || !sd || population_engine_is_transient( *sd ) || member( *sd ) )
		return;
	for ( const char* arena : required_arenas ) {
		if ( sd->m != map_mapname2mapid( arena ) )
			continue;
		if ( current_phase != Phase::entry || sd->pop.event_reservation != current_run ||
			 sd->m != map_mapname2mapid( maps[current_type - 1] ) || members.size() >= maximum_members ) {
			sd->pop.event_member = 0;
			sd->pop.event_reservation = 0;
			sd->pop.event_joining = true;
			return;
		}
		sd->pop.event_reservation = 0;
		sd->pop.event_joining = false;
		sd->pop.event_member = current_run;
		sd->pop.event_type = static_cast<uint8>( current_type );
		members.insert( sd->status.char_id );
		pc_setreg( sd, add_str( "@phunter_points" ), 0 );
		if ( current_type == lms && sd->fd > 0 )
			clif_displaymessage( sd->fd, "[Event Manager] Joined LMS. Population fills open slots after the countdown." );
		return;
	}
}

void chrif_event_depart( map_session_data* sd ) {
	using namespace population_event;
	if ( !sd || !sd->pop.event_member )
		return;
	if ( sd->pop.event_member == current_run )
		members.erase( sd->status.char_id );
	sd->pop.event_member = 0;
	sd->pop.event_reservation = 0;
}

bool chrif_event_is_member( const map_session_data& sd, uint64 run ) {
	return population_event::member( sd ) && sd.pop.event_member == run;
}

int32 chrif_event_count( int16 m ) {
	int32 count = 0;
	auto* iter = mapit_getallusers();
	while ( auto* sd = static_cast<map_session_data*>( mapit_next( iter ) ) ) {
		if ( sd->m == m && population_event::member( *sd ) )
			++count;
	}
	mapit_free( iter );
	return count;
}
