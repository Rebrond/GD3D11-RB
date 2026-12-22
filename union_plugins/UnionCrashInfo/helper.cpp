#include "protocol.h"

#include <DbgHelp.h>
#include <Psapi.h>
#include <TlHelp32.h>
#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

std::string utf8(const wchar_t* value) {
  if (!value || !*value) return {};
  const int length = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
  if (length < 2) return {};
  std::string result(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value, -1, result.data(), length, nullptr, nullptr);
  result.pop_back();
  return result;
}

std::string clean(std::string value) {
  for (char& c : value)
    if (c == '\r' || c == '\n' || c == '`') c = ' ';
  if (value.size() > 1000) {
    size_t end = 1000;
    while (end && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
    value.resize(end);
  }
  return value;
}

std::string hex(uintptr_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << std::uppercase << value;
  return out.str();
}

std::string measured(DWORD mib_value) {
  return mib_value ? std::to_string(mib_value) + " MiB" : "unknown";
}

std::string measured_count(DWORD value) {
  return value ? std::to_string(value) : "unknown";
}

std::string timestamp(const SYSTEMTIME& value) {
  char buffer[32]{};
  std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02u %02u:%02u:%02u",
                value.wYear, value.wMonth, value.wDay,
                value.wHour, value.wMinute, value.wSecond);
  return buffer;
}

std::string game_clock(int hour, int minute) {
  char buffer[16]{};
  std::snprintf(buffer, sizeof(buffer), "%02d:%02d", hour, minute);
  return buffer;
}

std::string short_text(std::string value, size_t limit) {
  if (value.size() <= limit) return value;
  size_t end = limit;
  while (end && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
  value.resize(end);
  return value;
}

std::filesystem::path precrash_path(const std::filesystem::path& root,
                                    DWORD pid, ULONGLONG nonce) {
  return root / (L"precrash_pid" + std::to_wstring(pid) + L"_" +
                 std::to_wstring(nonce) + L".md");
}

bool copy_snapshot(const uci::Shared& shared, uci::Snapshot& destination,
                   uci::Snapshot& scratch) {
  for (int attempt = 0; attempt < 4; ++attempt) {
    const LONG index = shared.active_snapshot & 1;
    const LONG before = shared.snapshot_seq[index];
    if (before & 1) continue;
    scratch = shared.snapshots[index];
    MemoryBarrier();
    const LONG after = shared.snapshot_seq[index];
    if (before == after && !(after & 1) && index == (shared.active_snapshot & 1)) {
      destination = scratch;
      return true;
    }
  }
  return false;
}

template <typename Char, size_t N>
void terminate_text(Char (&buffer)[N]) {
  buffer[N - 1] = 0;
}

void read_game_snapshot(const uci::Shared& shared, uci::Snapshot& destination,
                        uci::Snapshot& scratch) {
  const bool consistent = copy_snapshot(shared, destination, scratch);
  destination.game_snapshot_consistent = consistent;
  terminate_text(destination.zen);
  terminate_text(destination.script_dat);
  terminate_text(destination.player_guild_name);
  terminate_text(destination.target_name);
  terminate_text(destination.target_type);
  terminate_text(destination.target_vob);
  terminate_text(destination.dialogue_npc);
  terminate_text(destination.dialogue_mode);
  terminate_text(destination.bug_reporter);
  terminate_text(destination.bug_changes);
}

bool write_text(const std::filesystem::path& path, const std::string& text) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  size_t offset = 0;
  while (offset < text.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - offset, 1 << 20));
    if (!WriteFile(file, text.data() + offset, chunk, &written, nullptr) || !written) break;
    offset += written;
  }
  CloseHandle(file);
  return offset == text.size();
}

std::filesystem::path new_report_dir(const std::filesystem::path& root, DWORD pid) {
  SYSTEMTIME now{};
  GetLocalTime(&now);
  wchar_t day[32], name[80];
  swprintf_s(day, L"%04u-%02u-%02u", now.wYear, now.wMonth, now.wDay);
  swprintf_s(name, L"crash_%02u-%02u-%02u_%03u_pid%lu", now.wHour, now.wMinute,
             now.wSecond, now.wMilliseconds, pid);
  const auto parent = root / L"Reports" / day;
  std::error_code error;
  std::filesystem::create_directories(parent, error);
  if (error) return {};
  for (unsigned i = 0; i != 100; ++i) {
    const auto candidate = parent / (std::wstring(name) + L"_" + std::to_wstring(i));
    if (std::filesystem::create_directory(candidate, error)) return candidate;
    if (error && error != std::errc::file_exists) return {};
    error.clear();
  }
  return {};
}

std::vector<uci::Module> live_modules(HANDLE process) {
  std::vector<uci::Module> result;
  if (!process) return result;
  std::vector<HMODULE> handles(256);
  DWORD needed = 0;
  for (;;) {
    if (!EnumProcessModulesEx(process, handles.data(),
                              static_cast<DWORD>(handles.size() * sizeof(HMODULE)),
                              &needed, LIST_MODULES_ALL)) return {};
    if (needed <= handles.size() * sizeof(HMODULE)) break;
    const size_t count = needed / sizeof(HMODULE) + 16;
    if (count > 4096) return {};
    handles.resize(count);
  }
  const size_t count = std::min<size_t>(needed / sizeof(HMODULE), handles.size());
  result.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    MODULEINFO info{};
    if (!GetModuleInformation(process, handles[i], &info, sizeof(info))) continue;
    uci::Module module{};
    module.base = reinterpret_cast<uintptr_t>(info.lpBaseOfDll);
    module.size = info.SizeOfImage;
    GetModuleFileNameExW(process, handles[i], module.path, MAX_PATH);
    result.push_back(module);
  }
  return result;
}

DWORD mib(ULONGLONG bytes) {
  return static_cast<DWORD>(std::min<ULONGLONG>(bytes / (1024 * 1024), 0xffffffff));
}

DWORD thread_count(DWORD pid) {
  HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (list == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  DWORD count = 0;
  if (Thread32First(list, &entry)) do {
    if (entry.th32OwnerProcessID == pid) ++count;
  } while (Thread32Next(list, &entry));
  CloseHandle(list);
  return count;
}

struct Environment {
  std::vector<uci::Module> modules;
  std::unordered_map<std::wstring, ULONGLONG> first_seen;
  std::unordered_set<std::wstring> active;
  ULONGLONG baseline_tick = 0;
  ULONGLONG last_risk_tick = 0;
  uci::RiskEvent risks[uci::kMaxRiskEvents]{};
  DWORD risk_count = 0;
  bool baseline_ready = false;
  DWORD module_total = 0;
  DWORD largest_free_mb = 0;
  DWORD free_virtual_mb = 0;
  DWORD free_physical_mb = 0;
  DWORD free_commit_mb = 0;
  DWORD private_mb = 0;
  DWORD working_set_mb = 0;
  DWORD handles = 0;
  DWORD threads = 0;
  // Address-space breakdown (MiB) for the diagnostic memory log
  DWORD image_mb = 0, mapped_mb = 0, private_commit_mb = 0, private_reserve_mb = 0;
  DWORD reserve_only_mb = 0, free_regions = 0;
};

struct Thresholds {
  DWORD free_virtual, largest_block, free_physical, free_commit;
};

void refresh_memory(HANDLE process, Environment& env) {
  env.free_virtual_mb = 0;
  env.largest_free_mb = 0;
  env.private_mb = 0;
  env.working_set_mb = 0;
  env.free_physical_mb = 0;
  env.free_commit_mb = 0;
  env.handles = 0;
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  const uintptr_t maximum = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);
  uintptr_t address = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
  ULONGLONG total_free = 0;
  SIZE_T largest = 0;
  ULONGLONG image = 0, mapped = 0, private_commit = 0, private_reserve = 0, reserve_only = 0;
  DWORD free_regions = 0;
  bool complete = true;
  while (address < maximum) {
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQueryEx(process, reinterpret_cast<const void*>(address),
                        &region, sizeof(region)) || !region.RegionSize) {
      complete = false;
      break;
    }
    if (region.State == MEM_FREE) {
      total_free += region.RegionSize;
      largest = std::max(largest, region.RegionSize);
      ++free_regions;
    } else {
      if (region.State == MEM_RESERVE) reserve_only += region.RegionSize;
      if (region.Type == MEM_IMAGE) image += region.RegionSize;
      else if (region.Type == MEM_MAPPED) mapped += region.RegionSize;
      else if (region.State == MEM_COMMIT) private_commit += region.RegionSize;
      else private_reserve += region.RegionSize;
    }
    const uintptr_t next = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    if (next <= address) { complete = false; break; }
    address = next;
  }
  if (complete) {
    env.free_virtual_mb = std::max<DWORD>(1, mib(total_free));
    env.largest_free_mb = std::max<DWORD>(1, mib(largest));
    env.image_mb = mib(image);
    env.mapped_mb = mib(mapped);
    env.private_commit_mb = mib(private_commit);
    env.private_reserve_mb = mib(private_reserve);
    env.reserve_only_mb = mib(reserve_only);
    env.free_regions = free_regions;
  }
  PROCESS_MEMORY_COUNTERS_EX usage{};
  usage.cb = sizeof(usage);
  if (GetProcessMemoryInfo(process,
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&usage), sizeof(usage))) {
    env.private_mb = mib(usage.PrivateUsage);
    env.working_set_mb = mib(usage.WorkingSetSize);
  }
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  if (GlobalMemoryStatusEx(&memory)) {
    env.free_physical_mb = mib(memory.ullAvailPhys);
    env.free_commit_mb = mib(memory.ullAvailPageFile);
  }
  GetProcessHandleCount(process, &env.handles);
}

void refresh_modules(HANDLE process, DWORD pid, ULONGLONG uptime,
                     Environment& env) {
  env.threads = thread_count(pid);

  auto current = live_modules(process);
  if (current.empty()) return;
  if (!env.baseline_ready) {
    env.baseline_ready = true;
    env.baseline_tick = uptime;
  }
  std::unordered_set<std::wstring> active;
  for (auto& module : current) {
    const std::wstring key = *module.path ? module.path : std::to_wstring(module.base);
    active.insert(key);
    if (!env.active.count(key)) env.first_seen[key] = uptime;
    module.first_seen_tick = env.first_seen[key];
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (*module.path && GetFileAttributesExW(module.path, GetFileExInfoStandard, &data))
      module.modified = data.ftLastWriteTime;
  }
  env.active.swap(active);
  std::stable_sort(current.begin(), current.end(), [](const auto& a, const auto& b) {
    return a.first_seen_tick > b.first_seen_tick;
  });
  env.module_total = static_cast<DWORD>(current.size());
  env.modules = std::move(current);
}

DWORD risk_flags(const Environment& env, const Thresholds& thresholds) {
  DWORD flags = 0;
  if (env.free_virtual_mb && env.free_virtual_mb <= thresholds.free_virtual) flags |= 1;
  if (env.largest_free_mb && env.largest_free_mb <= thresholds.largest_block) flags |= 2;
  if (thresholds.free_physical && env.free_physical_mb &&
      env.free_physical_mb <= thresholds.free_physical) flags |= 4;
  if (env.free_commit_mb && env.free_commit_mb <= thresholds.free_commit) flags |= 8;
  return flags;
}

bool record_risk(Environment& env, ULONGLONG now, ULONGLONG start,
                 DWORD flags) {
  if (!flags || (env.risk_count && now - env.last_risk_tick < 30000))
    return false;
  env.last_risk_tick = now;
  if (env.risk_count == uci::kMaxRiskEvents) {
    for (unsigned i = 1; i < uci::kMaxRiskEvents; ++i)
      env.risks[i - 1] = env.risks[i];
    --env.risk_count;
  }
  auto& risk = env.risks[env.risk_count++];
  risk = {};
  risk.tick = now - start;
  risk.free_virtual_mb = env.free_virtual_mb;
  risk.largest_free_mb = env.largest_free_mb;
  risk.free_physical_mb = env.free_physical_mb;
  risk.free_commit_mb = env.free_commit_mb;
  if (flags & 1) wcscat_s(risk.reason, L"few addresses; ");
  if (flags & 2) wcscat_s(risk.reason, L"small block; ");
  if (flags & 4) wcscat_s(risk.reason, L"low RAM; ");
  if (flags & 8) wcscat_s(risk.reason, L"low commit; ");
  return true;
}

void merge_environment(uci::Snapshot& snap, const Environment& env,
                       ULONGLONG now, ULONGLONG start, DWORD pid) {
  snap.tick = now;
  snap.process_uptime_ms = now - start;
  snap.process_id = pid;
  snap.private_mb = env.private_mb;
  snap.working_set_mb = env.working_set_mb;
  snap.free_virtual_mb = env.free_virtual_mb;
  snap.largest_free_mb = env.largest_free_mb;
  snap.free_physical_mb = env.free_physical_mb;
  snap.free_pagefile_mb = env.free_commit_mb;
  snap.handles = env.handles;
  snap.threads = env.threads;
  snap.module_baseline_tick = env.baseline_tick;
  snap.module_total = env.module_total;
  snap.module_count = std::min<DWORD>(env.module_total, uci::kMaxModules);
  for (DWORD i = 0; i < snap.module_count; ++i) snap.modules[i] = env.modules[i];
  snap.risk_count = env.risk_count;
  for (DWORD i = 0; i < env.risk_count; ++i) snap.risks[i] = env.risks[i];
}

bool was_in_snapshot(const uci::Snapshot& snap, uintptr_t base) {
  for (DWORD i = 0; i < snap.module_count && i < uci::kMaxModules; ++i)
    if (snap.modules[i].base == base) return true;
  return false;
}

std::string module_for(const std::vector<uci::Module>& live,
                       const uci::Snapshot& snap, uintptr_t address) {
  for (const auto& module : live) {
    if (address >= module.base && address - module.base < module.size)
      return clean(utf8(module.path)) + "+" + hex(address - module.base);
  }
  for (DWORD i = 0; i < snap.module_count && i < uci::kMaxModules; ++i) {
    const auto& module = snap.modules[i];
    if (address >= module.base && address - module.base < module.size)
      return clean(utf8(module.path)) + "+" + hex(address - module.base);
  }
  return "unknown module";
}

std::string short_module_for(const std::vector<uci::Module>& live,
                             const uci::Snapshot& snap, uintptr_t address) {
  const std::string full = module_for(live, snap, address);
  const size_t plus = full.rfind('+');
  if (plus == std::string::npos) return short_text(full, 120);
  const size_t separator = full.find_last_of("\\/", plus);
  const std::string name = full.substr(separator == std::string::npos ? 0 : separator + 1,
                                       plus - (separator == std::string::npos ? 0 : separator + 1));
  const std::string offset = full.substr(plus);
  return short_text(name, offset.size() < 120 ? 120 - offset.size() : 0) + offset;
}

std::string snapshot_text(const uci::Snapshot& snap, bool full) {
  std::ostringstream out;
  out << "Game snapshot: " << (snap.game_snapshot_consistent ? "consistent" :
      "stale (previous consistent snapshot or no data)") << "\n";
  out << "Time since the tool started: " << snap.process_uptime_ms / 1000 << " s\n";
  out << "PID: " << snap.process_id << "\n";
  out << "Process memory: private " << measured(snap.private_mb) << ", working set "
      << measured(snap.working_set_mb) << "\n";
  out << "Free 32-bit address space: " << measured(snap.free_virtual_mb)
      << ", largest free block " << measured(snap.largest_free_mb) << "\n";
  out << "Free system RAM: " << measured(snap.free_physical_mb)
      << "; free commit limit: " << measured(snap.free_pagefile_mb) << "\n";
  out << "Handles: " << measured_count(snap.handles)
      << "; threads: " << measured_count(snap.threads) << "\n";
  if (snap.world_ready) {
    out << "Last world state: " << ((snap.tick - snap.world_sample_tick) / 1000)
        << " s before the snapshot\n";
    if (snap.game_clock_ready) out << "Game time: day " << snap.game_day
                                   << ", " << game_clock(snap.game_hour, snap.game_minute) << "\n";
    out << "ZEN: " << clean(utf8(snap.zen)) << "\n";
    out << "Parser script file: " << clean(utf8(snap.script_dat)) << "\n";
    out << "Hero XYZ: " << snap.player_x << " / " << snap.player_y << " / " << snap.player_z << "\n";
    out << "Hero guild: " << clean(utf8(snap.player_guild_name))
        << " (" << snap.player_guild << ")\n";
    out << "Cel: " << clean(utf8(snap.target_name)) << "; type: "
        << clean(utf8(snap.target_type)) << "; VOB: " << clean(utf8(snap.target_vob)) << "\n";
    if (snap.target_is_npc) out << "Target NPC: guild " << snap.target_guild
                                << ", attitude " << snap.target_attitude << "\n";
    if (*snap.dialogue_npc) out << "Dialogue: " << clean(utf8(snap.dialogue_npc))
                                << "; mode " << clean(utf8(snap.dialogue_mode)) << "\n";
  } else {
    out << "World state: not available yet\n";
  }
  if (*snap.bug_reporter) out << "\nUnionBugReporter (last state from game memory):\n"
                              << snap.bug_reporter << "\n";
  else out << "UnionBugReporter: no current data or no new DLL export\n";
  if (!full) return out.str();
  out << "\nMemory alarms (oldest first):\n";
  for (DWORD i = 0; i < snap.risk_count && i < uci::kMaxRiskEvents; ++i) {
    const auto& risk = snap.risks[i];
    out << "- t=" << risk.tick << " ms: " << clean(utf8(risk.reason))
        << "; virtual " << risk.free_virtual_mb << " MiB; largest block "
        << risk.largest_free_mb << " MiB; RAM " << risk.free_physical_mb
        << " MiB; commit " << risk.free_commit_mb << " MiB\n";
  }
  out << "\nLoaded modules: " << snap.module_count << "/" << snap.module_total
      << " (load detection is approximate to the sampling interval):\n";
  std::vector<const uci::Module*> modules;
  for (DWORD i = 0; i < snap.module_count && i < uci::kMaxModules; ++i)
    modules.push_back(&snap.modules[i]);
  std::stable_sort(modules.begin(), modules.end(), [](const auto* a, const auto* b) {
    return a->first_seen_tick > b->first_seen_tick;
  });
  for (const auto* module : modules) {
    SYSTEMTIME utc{};
    const bool have_date = FileTimeToSystemTime(&module->modified, &utc) != FALSE;
    out << "- " << clean(utf8(module->path)) << " | base " << hex(module->base)
        << " | size " << module->size << " | first seen t="
        << module->first_seen_tick << " ms | file modified UTC "
        << (have_date ? timestamp(utc) : "unknown") << "\n";
  }
  return out.str();
}

bool write_dump(const std::filesystem::path& path, HANDLE process, DWORD pid,
                const uci::Crash& crash, bool full_memory, DWORD* failure) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) { *failure = GetLastError(); return false; }
  EXCEPTION_RECORD record{};
  record.ExceptionCode = crash.code;
  record.ExceptionFlags = crash.flags;
  record.ExceptionAddress = reinterpret_cast<void*>(crash.address);
  record.NumberParameters = std::min<DWORD>(crash.parameter_count, EXCEPTION_MAXIMUM_PARAMETERS);
  for (DWORD i = 0; i < record.NumberParameters; ++i)
    record.ExceptionInformation[i] = crash.parameters[i];
  CONTEXT context = crash.context;
  EXCEPTION_POINTERS pointers{&record, &context};
  MINIDUMP_EXCEPTION_INFORMATION exception{crash.thread_id, &pointers, FALSE};
  const auto flags = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo |
      MiniDumpWithFullMemoryInfo | MiniDumpWithUnloadedModules |
      MiniDumpWithIndirectlyReferencedMemory |
      (full_memory ? MiniDumpWithFullMemory : MiniDumpNormal));
  const bool ok = MiniDumpWriteDump(process, pid, file, flags, &exception, nullptr, nullptr) != FALSE;
  *failure = ok ? 0 : GetLastError();
  CloseHandle(file);
  if (!ok) DeleteFileW(path.c_str());
  return ok;
}

void write_precrash(const std::filesystem::path& root, const uci::Snapshot& snap,
                    ULONGLONG nonce) {
  std::error_code error;
  std::filesystem::create_directories(root, error);
  if (error) return;
  const auto target = precrash_path(root, snap.process_id, nonce);
  const auto temp = target.wstring() + L".tmp";
  std::string body = "# UnionCrashInfo - early alarm, crash not confirmed\n\n";
  body += snapshot_text(snap, true);
  if (*snap.bug_changes) body += std::string("\n\n") + snap.bug_changes;
  if (write_text(std::filesystem::path(temp), body))
    MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void write_crash(const std::filesystem::path& root, HANDLE process, DWORD pid,
                 const uci::Snapshot& snap, const uci::Crash& crash,
                 bool signaled, DWORD exit_code, bool full_memory,
                 LONG sample_failures) {
  const auto dir = new_report_dir(root, pid);
  if (dir.empty()) return;
  if (signaled) {
    std::ostringstream emergency;
    emergency << "UnionCrashInfo: unhandled exception " << hex(crash.code)
              << " at " << hex(crash.address) << "; PID " << pid
              << "; thread " << crash.thread_id << "\n";
    write_text(dir / L"report.md", emergency.str());
  }
  const auto live = live_modules(process);
  DWORD dump_error = 0;
  const bool dump = signaled && process &&
      write_dump(dir / L"crash.dmp", process, pid, crash, full_memory, &dump_error);
  std::ostringstream out;
  out << "# UnionCrashInfo - crash report\n\n";
  SYSTEMTIME report_time{};
  GetLocalTime(&report_time);
  out << "Report time: " << timestamp(report_time) << "\n";
  out << "Status: " << (signaled ? "unhandled exception" : "sudden process end; cause unknown") << "\n";
  out << "Game snapshot read errors: " << sample_failures << "\n";
  if (signaled) {
    out << "Code: " << hex(crash.code) << "; address: " << hex(crash.address)
        << "; module: " << module_for(live, snap, crash.address) << "\n";
    out << "Thread: " << crash.thread_id << "; EIP: " << hex(crash.context.Eip)
        << "; ESP: " << hex(crash.context.Esp) << "; EBP: " << hex(crash.context.Ebp) << "\n";
    if (crash.code == EXCEPTION_ACCESS_VIOLATION && crash.parameter_count >= 2) {
      const char* operation = crash.parameters[0] == 0 ? "read" :
                              crash.parameters[0] == 1 ? "write" :
                              crash.parameters[0] == 8 ? "execute" : "unknown operation";
      out << "Access violation: " << operation << " at " << hex(crash.parameters[1]) << "\n";
    }
    if (process && crash.context.Esp) {
      uintptr_t stack_words[64]{};
      SIZE_T received = 0;
      MEMORY_BASIC_INFORMATION region{};
      const bool region_ok = VirtualQueryEx(process,
          reinterpret_cast<const void*>(crash.context.Esp), &region, sizeof(region)) &&
          region.State == MEM_COMMIT;
      const uintptr_t region_end = region_ok
          ? reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize : 0;
      const SIZE_T available = region_end > crash.context.Esp
          ? region_end - crash.context.Esp : 0;
      const SIZE_T requested = std::min<SIZE_T>(sizeof(stack_words), available);
      if (requested >= sizeof(uintptr_t) &&
          ReadProcessMemory(process, reinterpret_cast<const void*>(crash.context.Esp),
                            stack_words, requested, &received)) {
        out << "Possible code addresses on the stack (not a reliable call stack):\n";
        unsigned printed = 0;
        for (size_t i = 0; i < received / sizeof(uintptr_t) && printed < 20; ++i) {
          const auto module = module_for(live, snap, stack_words[i]);
          if (module == "unknown module") continue;
          out << "- ESP+" << i * sizeof(uintptr_t) << ": " << hex(stack_words[i])
              << " " << module << "\n";
          ++printed;
        }
      }
    }
  } else {
    out << "Process exit code: " << hex(exit_code) << "\n";
    if (exit_code == 0)
      out << "Code 0 does not rule out a fatal Gothic error (parser, assertion or crash window).\n";
  }
  out << "Minidump: " << (dump ? "crash.dmp" : "none") << "\n";
  if (dump) out << "Full memory in the minidump: " << (full_memory ? "yes" : "no") << "\n";
  if (signaled && !dump) out << "Minidump write error: " << dump_error << "\n";
  out << "Daedalus changes: " << (*snap.bug_changes ? "zmiany.md" : "not available") << "\n";
  out << "\n" << snapshot_text(snap, true);
  if (!live.empty()) {
    out << "\nModules read from the process at the crash (" << live.size() << "):\n";
    for (const auto& module : live)
      out << "- " << clean(utf8(module.path)) << " | base " << hex(module.base)
          << " | size " << module.size
          << (was_in_snapshot(snap, module.base) ? " | in the last snapshot" :
                                            " | not in the last snapshot") << "\n";
  } else if (signaled) out << "\nModule list from the process: read failed; the snapshot was used.\n";
  out << "\nThe last manual UnionBugReporter report, if any, is in the separate folder System/UnionBugReporter/Reports.\n";
  const auto final_report = dir / L"report.tmp";
  const auto report_text = out.str();
  if (write_text(final_report, report_text) &&
      !MoveFileExW(final_report.c_str(), (dir / L"report.md").c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    write_text(dir / L"report.md", report_text);
  if (*snap.bug_changes) write_text(dir / L"zmiany.md", snap.bug_changes);

  std::ostringstream discord;
  discord << "```\nUnionCrashInfo: " << (signaled ? "unhandled exception" : "sudden game end") << "\n";
  if (signaled) discord << "Kod " << hex(crash.code) << " | "
                        << short_module_for(live, snap, crash.address) << "\n";
  discord << "Session: " << snap.process_uptime_ms / 1000 << " s | ZEN: "
          << short_text(clean(utf8(snap.zen)), 120) << "\n";
  if (!snap.game_snapshot_consistent)
    discord << "Game snapshot: stale (previous consistent snapshot or no data)\n";
  if (snap.game_clock_ready) discord << "Game clock: day " << snap.game_day
                                     << " " << game_clock(snap.game_hour, snap.game_minute) << "\n";
  discord << "Memory: private " << measured(snap.private_mb) << " | free virtual "
          << measured(snap.free_virtual_mb) << " | RAM " << measured(snap.free_physical_mb) << "\n";
  if (snap.world_ready) discord << "XYZ: " << snap.player_x << "/" << snap.player_y
                                << "/" << snap.player_z << " | target: "
                                << short_text(clean(utf8(snap.target_name)), 120) << "\n";
  if (snap.module_count || !live.empty()) {
    discord << "DLLs detected last since the tool started (not proof of the cause): ";
    unsigned shown = 0;
    std::vector<std::wstring> shown_paths;
    auto show_module = [&](const uci::Module& module) {
      const std::filesystem::path module_path(module.path);
      if (_wcsicmp(module_path.extension().c_str(), L".dll") != 0) return;
      const std::wstring path = module_path.wstring();
      for (const auto& prior : shown_paths)
        if (_wcsicmp(path.c_str(), prior.c_str()) == 0) return;
      if (shown++) discord << ", ";
      discord << short_text(clean(utf8(module_path.filename().c_str())), 60);
      shown_paths.push_back(path);
    };
    if (snap.module_count && snap.module_total <= uci::kMaxModules) {
      for (auto it = live.rbegin(); it != live.rend() && shown < 3; ++it) {
        if (!was_in_snapshot(snap, it->base)) show_module(*it);
      }
    }
    for (DWORD i = 0; i < snap.module_count && shown < 3; ++i) {
      if (snap.modules[i].first_seen_tick <= snap.module_baseline_tick) continue;
      show_module(snap.modules[i]);
    }
    if (!shown) discord << "none";
    discord << "\n";
  }
  discord << "Full data and DLL list: report.md";
  if (dump) discord << " | dump: crash.dmp";
  if (*snap.bug_changes) discord << " | changes: zmiany.md";
  discord << "\n```\n";
  write_text(dir / L"discord.md", discord.str());
}

void append_memory_log(const std::filesystem::path& root, DWORD pid, ULONGLONG nonce,
                       ULONGLONG now, const Environment& env, const uci::Snapshot& snap) {
  std::error_code ignored;
  std::filesystem::create_directories(root, ignored);
  const auto path = root / (L"memlog_pid" + std::to_wstring(pid) + L"_" + std::to_wstring(nonce) + L".csv");
  HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  char zen[256]{};
  WideCharToMultiByte(CP_UTF8, 0, snap.zen, -1, zen, sizeof(zen) - 1, nullptr, nullptr);
  for (char* c = zen; *c; ++c) if (*c == ';' || *c == '\r' || *c == '\n') *c = ' ';
  SYSTEMTIME t{};
  GetLocalTime(&t);
  // No throwing calls between CreateFileW and CloseHandle.
  static const char header[] =
      "time;uptime_s;working_mb;private_mb;free_virtual_mb;largest_block_mb;world_ready;zen;"
      "image_mb;mapped_mb;private_commit_mb;private_reserve_mb;reserve_only_mb;free_regions\r\n";
  char row[512]{};
  const int length = std::snprintf(row, sizeof(row), "%02u:%02u:%02u;%llu;%lu;%lu;%lu;%lu;%d;%s;%lu;%lu;%lu;%lu;%lu;%lu\r\n",
                t.wHour, t.wMinute, t.wSecond, (now - nonce) / 1000,
                env.working_set_mb, env.private_mb, env.free_virtual_mb, env.largest_free_mb,
                snap.game_snapshot_consistent && snap.world_ready ? 1 : 0, zen,
                env.image_mb, env.mapped_mb, env.private_commit_mb, env.private_reserve_mb,
                env.reserve_only_mb, env.free_regions);
  DWORD written = 0;
  if (GetFileSize(file, nullptr) == 0)
    WriteFile(file, header, sizeof(header) - 1, &written, nullptr);
  if (length > 0)
    WriteFile(file, row, static_cast<DWORD>(std::min<int>(length, sizeof(row) - 1)), &written, nullptr);
  CloseHandle(file);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 5) return 2;
  wchar_t* end = nullptr;
  const unsigned long pid_value = wcstoul(argv[1], &end, 10);
  if (!pid_value || !end || *end) return 2;
  const DWORD pid = static_cast<DWORD>(pid_value);
  HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, argv[2]);
  HANDLE crash_event = OpenEventW(SYNCHRONIZE, FALSE, argv[3]);
  HANDLE done_event = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(argv[3]) + L"_done").c_str());
  HANDLE ready_event = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(argv[3]) + L"_ready").c_str());
  HANDLE stop_event = OpenEventW(SYNCHRONIZE, FALSE, (std::wstring(argv[3]) + L"_stop").c_str());
  HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ |
                               PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid);
  if (!mapping || !crash_event || !done_event || !ready_event ||
      !stop_event || !process) return 3;
  auto* shared = static_cast<uci::Shared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(uci::Shared)));
  if (!shared || shared->version != uci::kProtocolVersion ||
      shared->size != sizeof(uci::Shared)) return 4;
  auto snapshot = std::make_unique<uci::Snapshot>();
  auto scratch = std::make_unique<uci::Snapshot>();
  SetEvent(ready_event);
  const std::filesystem::path root(argv[4]);
  const auto ini = (root.parent_path() / L"UnionCrashInfo.ini").wstring();
  // Crash reports (report.md, discord.md, crash.dmp, early alarms) only with CrashReports=1;
  // the memory measurement for the in-game warning always runs.
  const bool crash_reports = GetPrivateProfileIntW(L"UnionCrashInfo", L"CrashReports", 0,
                                                   ini.c_str()) == 1;
  const bool full_memory = GetPrivateProfileIntW(L"UnionCrashInfo", L"DumpFullMemory", 0,
                                                 ini.c_str()) == 1;
  const DWORD module_ms = std::clamp<DWORD>(
      GetPrivateProfileIntW(L"UnionCrashInfo", L"ModuleSampleMs", 5000, ini.c_str()),
      1000, 60000);
  const DWORD sample_ms = std::clamp<DWORD>(
      GetPrivateProfileIntW(L"UnionCrashInfo", L"SampleMs", 1000, ini.c_str()),
      250, 10000);
  const Thresholds thresholds{
      std::clamp<DWORD>(GetPrivateProfileIntW(L"UnionCrashInfo", L"WarnFreeVirtualMB", 256, ini.c_str()), 16, 4096),
      std::clamp<DWORD>(GetPrivateProfileIntW(L"UnionCrashInfo", L"WarnLargestBlockMB", 64, ini.c_str()), 8, 1024),
      std::clamp<DWORD>(GetPrivateProfileIntW(L"UnionCrashInfo", L"WarnFreePhysicalMB", 0, ini.c_str()), 0, 4096),
      std::clamp<DWORD>(GetPrivateProfileIntW(L"UnionCrashInfo", L"WarnFreeCommitMB", 512, ini.c_str()), 32, 4096)};
  // Diagnostic memory log (off by default): one CSV row every MemoryLogMs, bounded by MemoryLogMaxMin.
  const DWORD log_ms = static_cast<DWORD>(GetPrivateProfileIntW(L"UnionCrashInfo", L"MemoryLogMs", 0, ini.c_str()));
  const ULONGLONG log_limit_ms = 60000ULL * std::clamp<DWORD>(
      GetPrivateProfileIntW(L"UnionCrashInfo", L"MemoryLogMaxMin", 240, ini.c_str()), 1, 1440);
  const ULONGLONG log_start = GetTickCount64();
  ULONGLONG last_log = 0;
  Environment environment;
  ULONGLONG last_modules = 0;
  HANDLE waits[3] = {crash_event, stop_event, process};
  for (;;) {
    const DWORD which = WaitForMultipleObjects(3, waits, FALSE, sample_ms);
    if (which == WAIT_OBJECT_0) {
      if (crash_reports) {
        try {
          read_game_snapshot(*shared, *snapshot, *scratch);
          refresh_memory(process, environment);
          merge_environment(*snapshot, environment, GetTickCount64(), shared->session_nonce, pid);
          write_crash(root, process, pid, *snapshot, shared->crash, true, 0, full_memory,
                      shared->sample_failures);
        } catch (...) { /* The parent must be released even if reporting fails. */ }
      }
      SetEvent(done_event);
      if (!crash_reports) RemoveDirectoryW(root.c_str());  // Succeeds only when the directory is empty.
      break;
    }
    if (which == WAIT_OBJECT_0 + 1) break;
    if (which == WAIT_OBJECT_0 + 2) {
      DWORD exit_code = 0;
      GetExitCodeProcess(process, &exit_code);
      if (crash_reports && !shared->clean_shutdown) {
        try {
          read_game_snapshot(*shared, *snapshot, *scratch);
          merge_environment(*snapshot, environment, GetTickCount64(), shared->session_nonce, pid);
          write_crash(root, nullptr, pid, *snapshot, shared->crash, false, exit_code,
                      full_memory, shared->sample_failures);
        } catch (...) {}
      }
      else {
        const auto precrash = precrash_path(root, pid, shared->session_nonce);
        DeleteFileW(precrash.c_str());
        DeleteFileW((precrash.wstring() + L".tmp").c_str());
        RemoveDirectoryW(root.c_str());  // Succeeds only when the directory is empty.
      }
      break;
    }
    if (which == WAIT_TIMEOUT) {
      try {
        const ULONGLONG now = GetTickCount64();
        refresh_memory(process, environment);
        const DWORD flags = risk_flags(environment, thresholds);
        InterlockedExchange(&shared->warning_tick, 0);
        InterlockedExchange(&shared->warning_free_virtual_mb, environment.free_virtual_mb);
        InterlockedExchange(&shared->warning_largest_block_mb, environment.largest_free_mb);
        InterlockedExchange(&shared->warning_flags, flags);
        InterlockedExchange(&shared->warning_private_mb, environment.private_mb);
        InterlockedExchange(&shared->warning_working_mb, environment.working_set_mb);
        InterlockedExchange(&shared->warning_tick, static_cast<LONG>(now));
        if (log_ms && now - log_start < log_limit_ms && now - last_log >= log_ms) {
          last_log = now;
          read_game_snapshot(*shared, *snapshot, *scratch);
          append_memory_log(root, pid, shared->session_nonce, now, environment, *snapshot);
        }
        if (!last_modules || now - last_modules >= module_ms) {
          refresh_modules(process, pid, now - shared->session_nonce, environment);
          last_modules = now;
        }
        if (record_risk(environment, now, shared->session_nonce, flags)) {
          read_game_snapshot(*shared, *snapshot, *scratch);
          merge_environment(*snapshot, environment, now, shared->session_nonce, pid);
          if (crash_reports) write_precrash(root, *snapshot, shared->session_nonce);
        }
      } catch (...) { /* A failed sample must not stop crash capture. */ }
      continue;
    }
    break;
  }
  UnmapViewOfFile(shared);
  CloseHandle(process);
  CloseHandle(done_event);
  CloseHandle(ready_event);
  CloseHandle(stop_event);
  CloseHandle(crash_event);
  CloseHandle(mapping);
  return 0;
}
