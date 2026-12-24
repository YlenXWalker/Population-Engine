// Copyright (c) rAthena Dev Teams - Licensed under GNU GPL
// For more information, see LICENCE in the main folder
//
// Single-server Event Manager admission, run-fenced scripts, rewards, and
// event-owned Population entrant API (implemented in population_event.inc).

#ifndef MAP_WORLD_EVENT_HPP
#define MAP_WORLD_EVENT_HPP

#include <common/cbasetypes.hpp>

class map_session_data;

// Single-server Event Manager admission, run-fenced scripts, and reward delivery.
bool chrif_event_enabled();
uint64 chrif_event_capture( const char* event, int32 rid, uint64 requested );
uint64 chrif_event_script_begin( int32 oid, int32 pos, int32 rid, uint64 requested );
bool chrif_event_script_allowed( uint64 run );
void chrif_event_script_end( uint64 run );
uint64 chrif_event_mob_run( const char* event, int16 map );
void chrif_event_npc_reload();
uint64 chrif_event_run();
int32 chrif_event_type();
int32 chrif_event_phase();
bool chrif_event_reward( map_session_data* sd, uint64 run );
void chrif_event_complete( uint64 run );
bool chrif_event_admin( map_session_data* sd, uint16 type, bool reset );
bool chrif_event_join( map_session_data* sd, uint16 type );
bool chrif_event_warp_allowed( const map_session_data& sd, uint16 target );
void chrif_event_arrived( map_session_data* sd );
void chrif_event_depart( map_session_data* sd );
bool chrif_event_is_member( const map_session_data& sd, uint64 run );
int32 chrif_event_count( int16 m );

// Event-owned Population shells and LMS combat.
bool chrif_event_population_map( int16 map );
bool chrif_event_population_kill_allowed( const map_session_data& shell, uint64 run, const char* event );
void chrif_event_population_dice( uint64 run, int winner );
int32 chrif_event_population_alive( uint64 run );
int64 chrif_event_population_score( uint64 run );
void chrif_event_lms_start( uint64 run );
bool chrif_event_lms_active_map( int16 map );
bool chrif_event_lms_fighter( const map_session_data& sd );

#endif /* MAP_WORLD_EVENT_HPP */
