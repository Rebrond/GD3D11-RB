#include "protocol.h"

#include <algorithm>
using std::min;
using std::max;

#include <ZenGin/zGothicAPI.h>
#include <climits>
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>

namespace {
using namespace Gothic_II_Addon;

HMODULE self_module = nullptr;
uci::Shared* shared = nullptr;
HANDLE mapping = nullptr;
HANDLE crash_event = nullptr;
HANDLE done_event = nullptr;
HANDLE ready_event = nullptr;
HANDLE stop_event = nullptr;
HANDLE helper_process = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER prior_filter = nullptr;
thread_local bool inside_crash_filter = false;
ULONGLONG last_sample = 0;
bool attempted_start = false;
int sample_ms = 1000;
int wait_ms = 15000;
bool show_memory_warning = true;
bool show_memory_meter = false;
DWORD last_warning_draw = 0;
DWORD last_meter_draw = 0;
std::filesystem::path system_dir;
std::wstring mapping_name, crash_name;
using ReporterSnapshotFn = int(__cdecl*)(char*, int);
using ReporterStampFn = DWORD(__cdecl*)();
HMODULE last_reporter_module = nullptr;
DWORD last_reporter_stamp = 0;
bool reporter_initialized = false;

template <size_t N>
void copy_wide(wchar_t (&to)[N], const wchar_t* from) {
  wcsncpy_s(to, N, from ? from : L"", _TRUNCATE);
}

template <size_t N>
void copy_ansi(wchar_t (&to)[N], const char* from) {
  to[0] = 0;
  if (!from) return;
  const int length = static_cast<int>(strnlen_s(from, N - 1));
  const int written = MultiByteToWideChar(1250, 0, from, length, to, static_cast<int>(N - 1));
  if (written > 0) to[written] = 0;
}

int option(const wchar_t* key, int fallback, int minimum, int maximum) {
  const auto path = (system_dir / L"UnionCrashInfo.ini").wstring();
  const int value = GetPrivateProfileIntW(L"UnionCrashInfo", key, fallback, path.c_str());
  return std::clamp(value, minimum, maximum);
}

void game_state(uci::Snapshot& snap) {
  if (!player || !ogame) return;
  oCWorld* world = ogame->GetGameWorld();
  if (!world) return;
  snap.world_ready = true;
  snap.world_sample_tick = snap.tick;
  snap.game_clock_ready = false;
  if (oCWorldTimer* timer = ogame->GetWorldTimer()) {
    snap.game_day = timer->GetDay();
    timer->GetTime(snap.game_hour, snap.game_minute);
    snap.game_clock_ready = true;
  }
  snap.target_is_npc = false;
  snap.target_name[0] = 0;
  snap.target_type[0] = 0;
  snap.target_vob[0] = 0;
  snap.dialogue_npc[0] = 0;
  snap.dialogue_mode[0] = 0;
  snap.zen[0] = 0;
  snap.script_dat[0] = 0;
  copy_ansi(snap.zen, world->worldFilename.ToChar());
  if (ogame->infoman && ogame->infoman->p)
    copy_ansi(snap.script_dat, ogame->infoman->p->mainfile.ToChar());
  const zVEC3 position = player->GetPositionWorld();
  snap.player_x = position[VX];
  snap.player_y = position[VY];
  snap.player_z = position[VZ];
  snap.player_guild = player->GetGuild();
  copy_ansi(snap.player_guild_name, player->GetGuildName().ToChar());
  if (zCVob* focus = player->GetFocusVob()) {
    copy_ansi(snap.target_vob, focus->GetObjectName().ToChar());
    if (zCClassDef* type = focus->_GetClassDef())
      copy_ansi(snap.target_type, type->className.ToChar());
    if (oCNpc* npc = zDYNAMIC_CAST<oCNpc>(focus)) {
      snap.target_is_npc = true;
      copy_ansi(snap.target_name, npc->GetName(0).ToChar());
      snap.target_guild = npc->GetGuild();
      snap.target_attitude = npc->GetAttitude(player);
    } else if (oCItem* item = zDYNAMIC_CAST<oCItem>(focus)) {
      copy_ansi(snap.target_name, item->GetName(0).ToChar());
    } else if (oCMOB* mob = zDYNAMIC_CAST<oCMOB>(focus)) {
      copy_ansi(snap.target_name, mob->GetName().ToChar());
    }
  }
  auto& dialogue = oCInformationManager::GetInformationManager();
  if (dialogue.Npc && dialogue.Player == player && !dialogue.IsDone) {
    copy_ansi(snap.dialogue_npc, dialogue.Npc->GetName(0).ToChar());
    copy_wide(snap.dialogue_mode, L"aktywny");
  }
}

void reporter_state(uci::Snapshot& snap) {
  HMODULE module = GetModuleHandleW(L"UnionBugReporter.dll");
  if (module != last_reporter_module) reporter_initialized = false;
  last_reporter_module = module;
  if (!module) {
    snap.bug_reporter[0] = 0;
    snap.bug_changes[0] = 0;
    return;
  }
  const auto stamp_fn = reinterpret_cast<ReporterStampFn>(
      GetProcAddress(module, "UBR_CrashChangeStamp"));
  const DWORD stamp = stamp_fn ? stamp_fn() : 0;
  if (stamp_fn && reporter_initialized && stamp == last_reporter_stamp) return;
  snap.bug_reporter[0] = 0;
  snap.bug_changes[0] = 0;
  const auto reporter_snapshot = reinterpret_cast<ReporterSnapshotFn>(
      GetProcAddress(module, "UBR_CopyCrashContext"));
  if (reporter_snapshot)
    reporter_snapshot(snap.bug_reporter, static_cast<int>(sizeof(snap.bug_reporter)));
  const auto reporter_changes = reinterpret_cast<ReporterSnapshotFn>(
      GetProcAddress(module, "UBR_CopyCrashChanges"));
  if (reporter_changes)
    reporter_changes(snap.bug_changes, static_cast<int>(sizeof(snap.bug_changes)));
  reporter_initialized = true;
  last_reporter_stamp = stamp;
}

void sample() {
  if (!shared || shared->crash_started) return;
  const ULONGLONG now = GetTickCount64();
  if (now - last_sample < static_cast<ULONGLONG>(sample_ms)) return;
  last_sample = now;
  const LONG old_index = shared->active_snapshot & 1;
  const LONG next_index = old_index ^ 1;
  InterlockedIncrement(&shared->snapshot_seq[next_index]);
  try {
  auto& snap = shared->snapshots[next_index];
  std::memcpy(&snap, &shared->snapshots[old_index], offsetof(uci::Snapshot, modules));
  snap.tick = now;
  snap.process_uptime_ms = now - shared->session_nonce;
  snap.process_id = GetCurrentProcessId();
  game_state(snap);
  reporter_state(snap);
  InterlockedIncrement(&shared->snapshot_seq[next_index]);
  InterlockedExchange(&shared->active_snapshot, next_index);
  } catch (...) {
    InterlockedIncrement(&shared->snapshot_seq[next_index]);
    throw;
  }
}

void draw_memory_warning() {
  if (!show_memory_warning || !shared || !player || !ogame ||
      shared->crash_started) return;
  zCView* view = ogame->array_view[oCGame::GAME_VIEW_SCREEN];
  if (!view) return;
  const DWORD now = GetTickCount();
  const DWORD measured = static_cast<DWORD>(shared->warning_tick);
  if (!measured) return;
  const LONG flags = shared->warning_flags;
  const LONG free_virtual_mb = shared->warning_free_virtual_mb;
  const LONG largest_block_mb = shared->warning_largest_block_mb;
  MemoryBarrier();
  if (static_cast<DWORD>(shared->warning_tick) != measured) return;
  if (now - measured > static_cast<DWORD>(sample_ms * 3)) return;
  if (!(flags & 3) || now - last_warning_draw < 1000) return;
  last_warning_draw = now;

  char line[160]{};
  std::snprintf(line, sizeof(line),
      "WARNING: game memory low - free addresses: %ld MiB, block: %ld MiB",
      free_virtual_mb, largest_block_mb);
  zSTRING warning(line);
  zSTRING consequence("A crash is possible soon");
  const int margin = 180;
  const int x1 = std::max(0, 8192 - margin - view->FontSize(warning));
  const int x2 = std::max(0, 8192 - margin - view->FontSize(consequence));
  // With the meter on, the warning goes below its four lines.
  const int y = show_memory_meter ? 40 + 4 * (view->FontY() + 20) + 60 : 180;
  zCOLOR orange(255, 180, 45, 255);
  constexpr float kWarningLifetimeMs = 1100.0f;
  view->PrintTimed(x1, y, warning, kWarningLifetimeMs, &orange);
  view->PrintTimed(x2, y + view->FontY() + 35, consequence, kWarningLifetimeMs, &orange);
}

void draw_memory_meter() {
  if (!show_memory_meter || !shared || !player || !ogame || shared->crash_started) return;
  zCView* view = ogame->array_view[oCGame::GAME_VIEW_SCREEN];
  if (!view) return;
  const DWORD now = GetTickCount();
  const DWORD measured = static_cast<DWORD>(shared->warning_tick);
  if (!measured) return;
  const LONG values[4] = {shared->warning_working_mb, shared->warning_private_mb,
                          shared->warning_free_virtual_mb, shared->warning_largest_block_mb};
  MemoryBarrier();
  if (static_cast<DWORD>(shared->warning_tick) != measured) return;
  if (now - measured > static_cast<DWORD>(sample_ms * 3)) return;
  if (now - last_meter_draw < 1000) return;
  last_meter_draw = now;
  static const char* const labels[4] = {"WorkingSet", "PrivateUsage", "AvailVirtual", "LargestBlock"};
  zCOLOR color(255, 235, 190, 255);
  for (int i = 0; i < 4; ++i) {
    char line[64]{};
    std::snprintf(line, sizeof(line), "%s: %ld MB", labels[i], values[i]);
    zSTRING text(line);
    const int x = std::max(0, 8192 - 120 - view->FontSize(text));
    view->PrintTimed(x, 40 + i * (view->FontY() + 20), text, 1100.0f, &color);
  }
}

LONG WINAPI on_crash(EXCEPTION_POINTERS* exception) {
  if (!shared || !exception || !exception->ExceptionRecord || !exception->ContextRecord)
    return prior_filter ? prior_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
  if (inside_crash_filter) return EXCEPTION_CONTINUE_SEARCH;
  inside_crash_filter = true;
  if (InterlockedCompareExchange(&shared->crash_started, 1, 0) != 0) {
    HANDLE waits[2] = {done_event, helper_process};
    if (done_event && helper_process) WaitForMultipleObjects(2, waits, FALSE, wait_ms);
    const LONG result = prior_filter ? prior_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
    inside_crash_filter = false;
    return result;
  }
  auto& crash = shared->crash;
  const auto* record = exception->ExceptionRecord;
  crash.thread_id = GetCurrentThreadId();
  crash.code = record->ExceptionCode;
  crash.flags = record->ExceptionFlags;
  crash.address = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
  crash.parameter_count = std::min<DWORD>(record->NumberParameters, EXCEPTION_MAXIMUM_PARAMETERS);
  for (DWORD i = 0; i < crash.parameter_count; ++i)
    crash.parameters[i] = record->ExceptionInformation[i];
  crash.context = *exception->ContextRecord;
  MemoryBarrier();
  if (crash_event) {
    SetEvent(crash_event);
    HANDLE waits[2] = {done_event, helper_process};
    if (done_event && helper_process)
      WaitForMultipleObjects(2, waits, FALSE, wait_ms);
  }
  const LONG result = prior_filter ? prior_filter(exception) : EXCEPTION_CONTINUE_SEARCH;
  inside_crash_filter = false;
  return result;
}

void close_startup_resources() {
  if (stop_event) SetEvent(stop_event);
  if (shared) UnmapViewOfFile(shared);
  shared = nullptr;
  if (helper_process) CloseHandle(helper_process);
  if (ready_event) CloseHandle(ready_event);
  if (done_event) CloseHandle(done_event);
  if (stop_event) CloseHandle(stop_event);
  if (crash_event) CloseHandle(crash_event);
  if (mapping) CloseHandle(mapping);
  helper_process = ready_event = done_event = stop_event = crash_event = mapping = nullptr;
}

void log_start_error(const char* stage, DWORD code) noexcept {
  try {
    std::filesystem::path dir = system_dir;
    if (dir.empty()) {
      wchar_t exe[MAX_PATH]{};
      if (GetModuleFileNameW(nullptr, exe, MAX_PATH))
        dir = std::filesystem::path(exe).parent_path();
    }
    if (dir.empty()) return;
    const auto path = dir / L"UnionCrashInfo_start_error.txt";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    char line[256]{};
    const int count = std::snprintf(line, sizeof(line),
        "UnionCrashInfo: start failed (%s), code %lu\r\n", stage, code);
    if (count > 0) {
      DWORD written = 0;
      WriteFile(file, line, static_cast<DWORD>(std::min<int>(count, static_cast<int>(sizeof(line) - 1))),
                &written, nullptr);
    }
    CloseHandle(file);
  } catch (...) {}
}

bool running_on_wine() {
  if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
    if (GetProcAddress(ntdll, "wine_get_version")) return true;
  // Heuristic fallback when the export is hidden: Wine/Proton prefixes have this key, Windows normally
  // does not (a stale or imported key would turn the plugin off; RunOnWine=1 overrides).
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Wine", 0, KEY_READ, &key) == ERROR_SUCCESS) {
    RegCloseKey(key);
    return true;
  }
  return false;
}

void start_helper() {
  if (attempted_start) return;
  attempted_start = true;
  wchar_t module_path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(self_module, module_path, MAX_PATH);
  if (!length || length >= MAX_PATH) {
    log_start_error("GetModuleFileNameW", GetLastError());
    return;
  }
  const auto dll_dir = std::filesystem::path(module_path).parent_path();
  system_dir = _wcsicmp(dll_dir.filename().c_str(), L"autorun") == 0
                   ? dll_dir.parent_path() : dll_dir;
  sample_ms = option(L"SampleMs", 1000, 250, 10000);
  wait_ms = option(L"CrashWaitMs", 15000, 1000, 120000);
  show_memory_warning = option(L"ShowMemoryWarning", 1, 0, 1) == 1;
  show_memory_meter = option(L"ShowMemoryMeter", 0, 0, 1) == 1;
  const bool crash_reports = option(L"CrashReports", 0, 0, 1) == 1;
  const bool memory_log = option(L"MemoryLogMs", 0, 0, INT_MAX) != 0;
  // Nothing uses the helper's measurements: do not start it (it samples the game every second).
  if (!crash_reports && !show_memory_warning && !show_memory_meter && !memory_log) return;
  // Under Wine/Proton each remote memory query is answered inside the game process, so the
  // helper's address-space scan makes the game stutter, and the values are unreliable there.
  if (running_on_wine() && option(L"RunOnWine", 0, 0, 1) != 1) return;
  const auto helper = dll_dir / L"UnionCrashInfoHelper.exe";
  if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES) {
    log_start_error("helper missing", GetLastError());
    return;
  }
  const DWORD pid = GetCurrentProcessId();
  const auto nonce = std::to_wstring(GetTickCount64());
  const auto prefix = L"Local\\UnionCrashInfo_" + std::to_wstring(pid) + L"_" + nonce;
  mapping_name = prefix + L"_map";
  crash_name = prefix + L"_crash";
  mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               sizeof(uci::Shared), mapping_name.c_str());
  if (!mapping) {
    log_start_error("CreateFileMappingW", GetLastError());
    return;
  }
  shared = static_cast<uci::Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                 sizeof(uci::Shared)));
  if (!shared) {
    log_start_error("MapViewOfFile", GetLastError());
    close_startup_resources();
    return;
  }
  ZeroMemory(shared, sizeof(uci::Shared));
  shared->version = uci::kProtocolVersion;
  shared->size = sizeof(uci::Shared);
  shared->session_nonce = GetTickCount64();
  crash_event = CreateEventW(nullptr, TRUE, FALSE, crash_name.c_str());
  done_event = CreateEventW(nullptr, TRUE, FALSE, (crash_name + L"_done").c_str());
  ready_event = CreateEventW(nullptr, TRUE, FALSE, (crash_name + L"_ready").c_str());
  stop_event = CreateEventW(nullptr, TRUE, FALSE, (crash_name + L"_stop").c_str());
  if (!crash_event || !done_event || !ready_event || !stop_event) {
    log_start_error("CreateEventW", GetLastError());
    close_startup_resources();
    return;
  }
  const std::wstring root = (system_dir / L"UnionCrashInfo").wstring();
  std::wstring command = L"\"" + helper.wstring() + L"\" " + std::to_wstring(pid) +
      L" \"" + mapping_name + L"\" \"" + crash_name +
      L"\" \"" + root + L"\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION process{};
  if (CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE,
                     CREATE_NO_WINDOW, nullptr, dll_dir.c_str(), &startup, &process)) {
    helper_process = process.hProcess;
    CloseHandle(process.hThread);
    HANDLE waits[2] = {ready_event, helper_process};
    const DWORD ready = WaitForMultipleObjects(2, waits, FALSE, 2000);
    if (ready == WAIT_OBJECT_0) {
      DeleteFileW((system_dir / L"UnionCrashInfo_start_error.txt").c_str());
      // The crash handler only matters when reports are written.
      if (crash_reports) prior_filter = SetUnhandledExceptionFilter(on_crash);
    } else {
      DWORD failure = ready == WAIT_TIMEOUT ? WAIT_TIMEOUT : GetLastError();
      if (ready == WAIT_OBJECT_0 + 1) GetExitCodeProcess(helper_process, &failure);
      log_start_error(ready == WAIT_TIMEOUT ? "helper timeout" :
                      ready == WAIT_OBJECT_0 + 1 ? "helper exited" :
                      "WaitForMultipleObjects", failure);
      close_startup_resources();
    }
  } else {
    log_start_error("CreateProcessW", GetLastError());
    close_startup_resources();
  }
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() {
  try { start_helper(); } catch (...) {
    log_start_error("Game_Init exception", 0);
    close_startup_resources();
  }
}

extern "C" __declspec(dllexport) void Game_Loop() {
  try { sample(); draw_memory_meter(); draw_memory_warning(); } catch (...) {
    if (shared) InterlockedIncrement(&shared->sample_failures);
  }
}

extern "C" __declspec(dllexport) void Game_Exit() {
  if (shared && !shared->crash_started)
    InterlockedExchange(&shared->clean_shutdown, 1);
}
