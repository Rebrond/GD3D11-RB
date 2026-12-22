#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdint>

static_assert(sizeof(void*) == 4, "UnionCrashInfo targets the 32-bit Gothic II process");

namespace uci {

constexpr unsigned kProtocolVersion = 4;
constexpr unsigned kMaxModules = 256;
constexpr unsigned kMaxRiskEvents = 16;

struct Module {
  uintptr_t base;
  DWORD size;
  ULONGLONG first_seen_tick;
  FILETIME modified;
  wchar_t path[MAX_PATH];
};

struct RiskEvent {
  ULONGLONG tick;
  DWORD free_virtual_mb;
  DWORD largest_free_mb;
  DWORD free_physical_mb;
  DWORD free_commit_mb;
  wchar_t reason[96];
};

struct Snapshot {
  ULONGLONG tick;
  ULONGLONG process_uptime_ms;
  ULONGLONG world_sample_tick;
  DWORD process_id;
  DWORD private_mb;
  DWORD working_set_mb;
  DWORD free_virtual_mb;
  DWORD largest_free_mb;
  DWORD free_physical_mb;
  DWORD free_pagefile_mb;
  DWORD handles;
  DWORD threads;
  bool game_snapshot_consistent;
  DWORD risk_count;
  RiskEvent risks[kMaxRiskEvents];
  bool world_ready;
  bool game_clock_ready;
  int game_day, game_hour, game_minute;
  bool target_is_npc;
  float player_x, player_y, player_z;
  int player_guild;
  int target_guild;
  int target_attitude;
  wchar_t zen[160];
  wchar_t script_dat[160];
  wchar_t player_guild_name[96];
  wchar_t target_name[160];
  wchar_t target_type[96];
  wchar_t target_vob[160];
  wchar_t dialogue_npc[160];
  wchar_t dialogue_mode[48];
  char bug_reporter[16384];
  char bug_changes[81920];
  DWORD module_count;
  DWORD module_total;
  ULONGLONG module_baseline_tick;
  Module modules[kMaxModules];
};

struct Crash {
  DWORD thread_id;
  DWORD code;
  DWORD flags;
  uintptr_t address;
  DWORD parameter_count;
  uintptr_t parameters[EXCEPTION_MAXIMUM_PARAMETERS];
  CONTEXT context;
};

struct Shared {
  DWORD version;
  DWORD size;
  ULONGLONG session_nonce;
  volatile LONG active_snapshot;
  volatile LONG snapshot_seq[2];
  volatile LONG crash_started;
  volatile LONG clean_shutdown;
  volatile LONG sample_failures;
  volatile LONG warning_tick;
  volatile LONG warning_free_virtual_mb;
  volatile LONG warning_largest_block_mb;
  volatile LONG warning_flags;
  volatile LONG warning_private_mb;  // published with the warning_* set (v4, memory meter)
  volatile LONG warning_working_mb;
  Snapshot snapshots[2];
  Crash crash;
};

}  // namespace uci
