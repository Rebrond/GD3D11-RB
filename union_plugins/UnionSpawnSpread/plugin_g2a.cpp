// Union plugin for Gothic II NK 2.6 fix (written for Kroniki Myrtany): spreads the insertion of
// routine NPCs that come into range over consecutive frames instead of inserting all of them
// in one frame.
//
// Problem (HitchLog/SpawnTiming 2026-11-07, optymalizacja\FINDINGS.md): every
// SPAWN_INSERTTIME_MAX (1 s) oCSpawnManager::CheckInsertNpcs (0x777BE0, called from
// oCGame::Render at 0x6C8726 and 0x6C87F6) tail-jumps (0x777C5C) into CheckInsertNpc
// (0x7780B0). Its second part walks the NPCs whose routine way box touches the area and calls
// oCNpc::Enable (vtable slot 0xCC, call site 0x77885D) for each one that is not in a world
// (+0xB8 == 0), vtable+0x100() == 0, within SPAWN_INSERTRANGE of the manager's position
// (+0x10) and flagged "was out of range" (+0x75C bit 0x2000). One Enable costs 2-7 ms; with 3-6
// NPCs at once that is a 13-30 ms frame, once per second while running through villages.
//
// Fix (only inside the periodic pass; SpawnImmediately, which calls CheckInsertNpc directly
// for SetTime / BeamTo / ChangeLevel, is never throttled):
//   - the Enable call at 0x77885D goes to enable_thunk. Up to MaxInsertsPerPass Enables run as
//     usual; further NPCs are put into a FIFO queue (with the position the engine computed and
//     a reference) instead. The NPC itself is not touched, so the engine's next pass would
//     consider it again exactly like the original.
//   - CheckInsertNpcs calls (0x6C8726, 0x6C87F6) go to frame_hook, which first enables up to
//     MaxInsertsPerPass queued NPCs, each re-checked with the pass's own conditions (not in a
//     world, vtable+0x100() == 0, flag 0x2000, LengthApprox(manager pos - queued pos) <
//     SPAWN_INSERTRANGE); a failed check just drops the entry (the engine's next pass decides as
//     usual). Spawn-list processing and its delays (first part of CheckInsertNpc, call site
//     0x778780) and the pass cadence are unchanged.
//   - pass start/end: the tail jump 0x777C5C is replaced by a jump to pass_thunk, which marks
//     the periodic pass, calls CheckInsertNpc (0x7780B0, so detours on its entry stay in the
//     chain) and clears the mark before returning to CheckInsertNpcs' caller.
//   - SpawnImmediately's call of CheckInsertNpc (0x777BA7) goes to immediate_hook, which clears
//     the queue first (the engine re-places NPCs now; queued positions would be stale).
// The queue is drained only while the manager's spawning flag (+0x0C) is set; an entry older
// than MaxQueueAgeMs (300) is dropped (the engine's next pass recomputes it). The queue is
// cleared (references released) on every load and level change, on SpawnImmediately and when
// the spawn manager changes. If it is full (64), Enable runs immediately (original behaviour).
// Direct callers checked in the exe: CheckInsertNpc only from 0x777BA7 and 0x777C5C,
// CheckInsertNpcs only from 0x6C8726 and 0x6C87F6 (mutually exclusive branches of oCGame::Render).
//
// Settings (System\UnionSpawnSpread.ini): Mode=spread (default) | off (no patch, original);
// MaxInsertsPerPass=1 (1..64); ToggleKey (Windows key code, 0 = none) switches spread/original
// at runtime (sound: Windows "ding" = spread on, error sound = original). Log:
// System\UnionSpawnSpread.log (statistics at load begin and exit; toggles).
// Per-frame cost: two calls of frame_hook, each one compare when the queue is empty.
#include <Windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {
// ---- engine addresses (Gothic2.exe 2.6 fix, TimeDateStamp 0x3F966D87) ----
constexpr std::uintptr_t kCheckInsertNpcs = 0x00777BE0;
constexpr std::uintptr_t kFrameCallA = 0x006C8726;      // call CheckInsertNpcs in oCGame::Render
constexpr std::uintptr_t kFrameCallB = 0x006C87F6;      // call CheckInsertNpcs in oCGame::Render
constexpr std::uintptr_t kPassJumpAt = 0x00777C5C;      // jmp CheckInsertNpc (tail of CheckInsertNpcs)
constexpr std::uintptr_t kImmediateCallAt = 0x00777BA7; // call CheckInsertNpc in SpawnImmediately
constexpr std::uintptr_t kCheckInsertNpc = 0x007780B0;
constexpr std::uint32_t kManagerSpawning = 0x0C;        // oCSpawnManager: spawning enabled (checked by CheckInsertNpcs)
constexpr std::uintptr_t kRoutineEnableAt = 0x0077885D; // call [eax+0CCh] in the routine-NPC loop
constexpr std::uintptr_t kInsertRange = 0x008BACD0;     // float SPAWN_INSERTRANGE
constexpr std::uintptr_t kVecSub = 0x004889F0;          // zVEC3 operator-(zVEC3 const&, zVEC3 const&), cdecl, hidden result
constexpr std::uintptr_t kLengthApprox = 0x00490E10;    // float zVEC3::LengthApprox() const, thiscall
constexpr std::uintptr_t kObjectRelease = 0x0040C310;   // int zCObject::Release(), thiscall
constexpr std::uint32_t kManagerPos = 0x10;             // oCSpawnManager: position used by the pass
constexpr std::uint32_t kNpcWorld = 0xB8, kNpcFlags = 0x75C, kFlagOutOfRange = 0x2000;
constexpr std::uint32_t kRefCount = 0x4;                // zCObject reference counter
constexpr std::uint32_t kSlotEnable = 0xCC, kSlotBlocked = 0x100;  // oCNpc vtable slots

const std::uint8_t kFrameCallABytes[] = {0xE8, 0xB5, 0xF4, 0x0A, 0x00};  // call 00777BE0
const std::uint8_t kFrameCallBBytes[] = {0xE8, 0xE5, 0xF3, 0x0A, 0x00};  // call 00777BE0
const std::uint8_t kFrameCallBefore[] = {0x8B, 0x8D, 0x38, 0x01, 0x00, 0x00};  // mov ecx,[ebp+138h]
const std::uint8_t kImmediateCallBytes[] = {0xE8, 0x04, 0x05, 0x00, 0x00};   // call 007780B0
const std::uint8_t kImmediateCallBefore[] = {0x8B, 0xCB};                       // mov ecx,ebx
const std::uint8_t kPassJumpBytes[] = {0xE9, 0x4F, 0x04, 0x00, 0x00};        // jmp 007780B0
const std::uint8_t kPassJumpBefore[] = {0x8B, 0xCF, 0x5F, 0x83, 0xC4, 0x0C};  // mov ecx,edi; pop edi; add esp,0Ch
const std::uint8_t kEnableBytes[] = {0xFF, 0x90, 0xCC, 0x00, 0x00, 0x00};     // call [eax+0CCh]
const std::uint8_t kEnableBefore[] = {0x51, 0x8B, 0xCE, 0x89, 0x54, 0x24, 0x70};  // push ecx; mov ecx,esi; mov [esp+70h],edx
const std::uint8_t kEnableAfter[] = {0xEB, 0x0B};                               // jmp 00778870

using ThisFn = void(__thiscall*)(void*);
using EnableFn = void(__thiscall*)(void* npc, void* pos);
using IntThisFn = int(__thiscall*)(void*);
using LengthFn = float(__thiscall*)(const float*);
using VecSubFn = float*(__cdecl*)(float* result, const float* a, const float* b);

// ---- state (game thread) ----
HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
bool mode_spread = true;
bool spread_on = true;  // runtime toggle
unsigned max_per_pass = 1;
unsigned max_age_ms = 300;
UINT toggle_key = 0;
HHOOK key_hook = nullptr;
bool installed = false;

// Read/written by the naked pass_thunk.
void* g_manager = nullptr;
unsigned g_in_periodic = 0;
unsigned g_pass_enabled = 0;
unsigned g_passes = 0;

struct Pending {
  void* npc;
  float pos[3];
  ULONGLONG queued_at;
};
constexpr unsigned kQueueSize = 64;
Pending queue[kQueueSize];
unsigned q_head = 0, q_count = 0;
void* queue_manager = nullptr;

struct Stats {
  unsigned long long enabled = 0, queued = 0, drained = 0, dropped = 0, expired = 0, cleared = 0, full = 0, max_queue = 0;
  ULONGLONG since = 0;
} stats;

void note(const char* format, ...) noexcept {
  if (!log_path[0]) return;
  HANDLE file = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  char line[512];
  SYSTEMTIME t{};
  GetLocalTime(&t);
  int length = std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour,
                             t.wMinute, t.wSecond);
  va_list args;
  va_start(args, format);
  const int body = std::vsnprintf(line + length, sizeof(line) - length - 2, format, args);
  va_end(args);
  if (body > 0) length += (body < static_cast<int>(sizeof(line)) - length - 3) ? body : static_cast<int>(sizeof(line)) - length - 3;
  line[length++] = '\r';
  line[length++] = '\n';
  DWORD written = 0;
  WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(file);
}

bool system_folder(wchar_t (&path)[MAX_PATH]) noexcept {
  const DWORD count = GetModuleFileNameW(self_module, path, MAX_PATH);
  if (!count || count >= MAX_PATH) return false;
  wchar_t* slash = std::wcsrchr(path, L'\\');
  if (!slash) return false;
  *slash = 0;
  slash = std::wcsrchr(path, L'\\');
  if (slash && _wcsicmp(slash + 1, L"autorun") == 0) *slash = 0;
  return true;
}

void read_settings() noexcept {
  wchar_t dir[MAX_PATH];
  if (!system_folder(dir) || std::wcslen(dir) + 32 >= MAX_PATH) return;
  wcscpy_s(log_path, dir);
  wcscat_s(log_path, L"\\UnionSpawnSpread.log");
  wchar_t ini[MAX_PATH];
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionSpawnSpread.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionSpawnSpread.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"spread", text, 32, ini);
  mode_spread = _wcsicmp(text, L"off") != 0;
  unsigned m = GetPrivateProfileIntW(L"Settings", L"MaxInsertsPerPass", 1, ini);
  max_per_pass = m < 1 ? 1 : (m > 64 ? 64 : m);
  unsigned a = GetPrivateProfileIntW(L"Settings", L"MaxQueueAgeMs", 300, ini);
  max_age_ms = a < 50 ? 50 : (a > 1000 ? 1000 : a);
  toggle_key = GetPrivateProfileIntW(L"Settings", L"ToggleKey", 0, ini);
}

// ---- queue ----
void* vslot(void* obj, std::uint32_t slot) { return *reinterpret_cast<void**>(*reinterpret_cast<std::uintptr_t*>(obj) + slot); }
int& field_int(void* obj, std::uint32_t off) { return *reinterpret_cast<int*>(static_cast<std::uint8_t*>(obj) + off); }

void release(void* npc) { reinterpret_cast<IntThisFn>(kObjectRelease)(npc); }

void clear_queue() {
  stats.cleared += q_count;
  while (q_count) {
    release(queue[q_head].npc);
    q_head = (q_head + 1) % kQueueSize;
    --q_count;
  }
  q_head = 0;
  queue_manager = nullptr;
}

bool is_queued(void* npc) {
  for (unsigned i = 0; i < q_count; ++i)
    if (queue[(q_head + i) % kQueueSize].npc == npc) return true;
  return false;
}

void remove_queued(void* npc) {  // keeps FIFO order of the others
  unsigned w = 0;
  for (unsigned i = 0; i < q_count; ++i) {
    Pending p = queue[(q_head + i) % kQueueSize];
    if (p.npc == npc) { release(p.npc); continue; }
    queue[(q_head + w) % kQueueSize] = p;
    ++w;
  }
  q_count = w;
}

// The pass's own conditions (CheckInsertNpc 0x778650..0x77883A), with the queued position.
bool still_wanted(void* manager, const Pending& p) {
  if (field_int(p.npc, kNpcWorld) != 0) return false;
  if (reinterpret_cast<IntThisFn>(vslot(p.npc, kSlotBlocked))(p.npc) != 0) return false;
  if (!(field_int(p.npc, kNpcFlags) & kFlagOutOfRange)) return false;
  float diff[3];
  reinterpret_cast<VecSubFn>(kVecSub)(diff, reinterpret_cast<const float*>(static_cast<std::uint8_t*>(manager) + kManagerPos), p.pos);
  const float distance = reinterpret_cast<LengthFn>(kLengthApprox)(diff);
  return distance < *reinterpret_cast<const float*>(kInsertRange);
}

void report(const char* event) noexcept {
  if (!installed) return;
  const double seconds = (GetTickCount64() - stats.since) / 1000.0;
  note("%s: %.0f s, periodic passes %u, routine NPCs enabled in pass %llu, queued %llu (enabled later %llu, dropped on "
       "re-check %llu, expired %llu, cleared %llu), queue full %llu, longest queue %llu, spread %s",
       event, seconds, g_passes, stats.enabled, stats.queued, stats.drained, stats.dropped, stats.expired, stats.cleared,
       stats.full, stats.max_queue, spread_on ? "on" : "off (original)");
}

// ---- hooks ----
// Replaces `call dword ptr [eax+0CCh]` (thiscall, one stack argument, callee pops it) at
// 0x77885D: __fastcall gets ecx = npc, edx = unused, pos on the stack and pops 4 bytes, so the
// caller sees the same stack. eax/ecx/edx are clobbered by any call there.
void __fastcall enable_thunk(void* npc, void* /*edx*/, float* pos) {
  const auto enable = reinterpret_cast<EnableFn>(vslot(npc, kSlotEnable));
  if (!g_in_periodic || !spread_on) {  // SpawnImmediately or switched off: original
    enable(npc, pos);
    if (q_count) remove_queued(npc);
    return;
  }
  if (is_queued(npc)) return;  // already waiting; FIFO order kept
  if (q_count == 0 && g_pass_enabled < max_per_pass) {
    ++g_pass_enabled;
    ++stats.enabled;
    enable(npc, pos);
    return;
  }
  if (q_count >= kQueueSize) {  // full: original behaviour
    ++stats.full;
    ++stats.enabled;
    enable(npc, pos);
    return;
  }
  ++field_int(npc, kRefCount);  // keep it alive while queued (released by drain / clear)
  Pending& p = queue[(q_head + q_count) % kQueueSize];
  p.npc = npc;
  std::memcpy(p.pos, pos, sizeof(p.pos));
  p.queued_at = GetTickCount64();
  ++q_count;
  queue_manager = g_manager;
  ++stats.queued;
  if (q_count > stats.max_queue) stats.max_queue = q_count;
}

// Replaces the two `call 00777BE0` in oCGame::Render (ecx = spawn manager).
void __fastcall frame_hook(void* manager) {
  // Drained only while the engine's spawning is enabled (CheckInsertNpcs returns at once
  // otherwise); entries wait meanwhile and expire by age.
  if (q_count && manager && field_int(manager, kManagerSpawning) != 0) {
    if (manager != queue_manager) {
      clear_queue();
    } else {
      const ULONGLONG now = GetTickCount64();
      for (unsigned done = 0; q_count && done < max_per_pass;) {
        Pending p = queue[q_head];
        q_head = (q_head + 1) % kQueueSize;
        --q_count;
        if (now - p.queued_at > max_age_ms) {
          // The engine computed this position too long ago (routine/AI state may have changed):
          // leave the NPC to the engine's next pass, which recomputes everything.
          ++stats.expired;
        } else if (still_wanted(manager, p)) {
          reinterpret_cast<EnableFn>(vslot(p.npc, kSlotEnable))(p.npc, p.pos);
          ++stats.drained;
          ++done;
        } else {
          ++stats.dropped;
        }
        release(p.npc);
      }
      if (!q_count) q_head = 0;
    }
  }
  reinterpret_cast<ThisFn>(kCheckInsertNpcs)(manager);
}

// Replaces `call 007780B0` in SpawnImmediately (0x777BA7; ecx = spawn manager): the engine
// re-places NPCs now (SetTime, BeamTo, ChangeLevel), so queued positions are stale: drop them
// and let this unthrottled call decide.
void __fastcall immediate_hook(void* manager) {
  clear_queue();
  reinterpret_cast<ThisFn>(kCheckInsertNpc)(manager);
}

// Replaces `jmp 007780B0` at 0x777C5C (ecx = spawn manager, stack = CheckInsertNpcs' return
// address): marks the periodic pass around a call of CheckInsertNpc, then returns to
// CheckInsertNpcs' caller.
__declspec(naked) void pass_thunk() {
  __asm {
    mov g_manager, ecx
    mov g_pass_enabled, 0
    mov g_in_periodic, 1
    inc g_passes
    mov eax, 0x007780B0  // CheckInsertNpc
    call eax
    mov g_in_periodic, 0
    ret
  }
}

bool compatible_image() noexcept {
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  if (base != 0x00400000) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == 0x3F966D87 &&
         nt->OptionalHeader.SizeOfImage == 0x752000;
}

bool bytes_are(std::uintptr_t at, const std::uint8_t* expected, std::size_t len, const char* name) noexcept {
  if (std::memcmp(reinterpret_cast<const void*>(at), expected, len) == 0) return true;
  char found[64] = "";
  for (std::size_t i = 0; i < len && i < 16; ++i)
    std::snprintf(found + 3 * i, 4, "%02X ", reinterpret_cast<const std::uint8_t*>(at)[i]);
  note("differs: %s at 0x%08X, found %s(patched by another plugin?)", name, static_cast<unsigned>(at), found);
  return false;
}

bool write_rel(std::uintptr_t at, std::uint8_t opcode, const void* to, std::size_t len) noexcept {
  DWORD old = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(at), len, PAGE_EXECUTE_READWRITE, &old)) return false;
  auto* p = reinterpret_cast<std::uint8_t*>(at);
  const std::int32_t rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(to) - (at + 5));
  std::memcpy(p + 1, &rel, 4);
  for (std::size_t i = 5; i < len; ++i) p[i] = 0x90;
  p[0] = opcode;
  DWORD ignored = 0;
  VirtualProtect(reinterpret_cast<void*>(at), len, old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), p, len);
  return true;
}

void install() noexcept {
  if (!compatible_image()) { note("inactive: unsupported Gothic2.exe"); return; }
  bool ok = bytes_are(kFrameCallA - sizeof(kFrameCallBefore), kFrameCallBefore, sizeof(kFrameCallBefore), "before frame call A");
  ok = bytes_are(kFrameCallA, kFrameCallABytes, sizeof(kFrameCallABytes), "frame call A") && ok;
  ok = bytes_are(kFrameCallB - sizeof(kFrameCallBefore), kFrameCallBefore, sizeof(kFrameCallBefore), "before frame call B") && ok;
  ok = bytes_are(kFrameCallB, kFrameCallBBytes, sizeof(kFrameCallBBytes), "frame call B") && ok;
  ok = bytes_are(kImmediateCallAt - sizeof(kImmediateCallBefore), kImmediateCallBefore, sizeof(kImmediateCallBefore), "before immediate call") && ok;
  ok = bytes_are(kImmediateCallAt, kImmediateCallBytes, sizeof(kImmediateCallBytes), "immediate call") && ok;
  ok = bytes_are(kPassJumpAt - sizeof(kPassJumpBefore), kPassJumpBefore, sizeof(kPassJumpBefore), "before pass jump") && ok;
  ok = bytes_are(kPassJumpAt, kPassJumpBytes, sizeof(kPassJumpBytes), "pass jump") && ok;
  ok = bytes_are(kRoutineEnableAt - sizeof(kEnableBefore), kEnableBefore, sizeof(kEnableBefore), "before Enable call") && ok;
  ok = bytes_are(kRoutineEnableAt, kEnableBytes, sizeof(kEnableBytes), "routine Enable call") && ok;
  ok = bytes_are(kRoutineEnableAt + sizeof(kEnableBytes), kEnableAfter, sizeof(kEnableAfter), "after Enable call") && ok;
  if (!ok) { note("inactive: code differs from Gothic2.exe"); return; }
  HMODULE pinned = nullptr;  // patches stay until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  // Order: Enable call (alone it behaves like the original, g_in_periodic is 0), then the frame
  // and immediate calls (queue empty = original), last the pass jump that turns throttling on.
  if (!write_rel(kRoutineEnableAt, 0xE8, reinterpret_cast<const void*>(&enable_thunk), sizeof(kEnableBytes)) ||
      !write_rel(kImmediateCallAt, 0xE8, reinterpret_cast<const void*>(&immediate_hook), sizeof(kImmediateCallBytes)) ||
      !write_rel(kFrameCallA, 0xE8, reinterpret_cast<const void*>(&frame_hook), sizeof(kFrameCallABytes)) ||
      !write_rel(kFrameCallB, 0xE8, reinterpret_cast<const void*>(&frame_hook), sizeof(kFrameCallBBytes)) ||
      !write_rel(kPassJumpAt, 0xE9, reinterpret_cast<const void*>(&pass_thunk), sizeof(kPassJumpBytes))) {
    note("VirtualProtect failed: some sites may be patched; each patched site alone keeps the original behaviour");
    return;
  }
  installed = true;
}

LRESULT CALLBACK key_proc(int code, WPARAM removed, LPARAM lparam) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const MSG* m = reinterpret_cast<const MSG*>(lparam);
    if (m->message == WM_KEYDOWN && m->wParam == toggle_key && !(m->lParam & (1 << 30))) {
      spread_on = !spread_on;
      MessageBeep(spread_on ? MB_OK : MB_ICONHAND);
      report(spread_on ? "key: spread ON" : "key: spread OFF (original)");
    }
  }
  return CallNextHookEx(key_hook, code, removed, lparam);
}

void on_game_init() noexcept {
  static bool once = false;
  if (once) return;
  once = true;
  read_settings();
  stats.since = GetTickCount64();
  if (!mode_spread) { note("mode off: no patch"); return; }
  install();
  if (!installed) return;
  note("active: at most %u routine NPC(s) enabled per spawn pass / frame call, the rest queued for the next frames",
       max_per_pass);
  if (toggle_key) {
    key_hook = SetWindowsHookExW(WH_GETMESSAGE, key_proc, nullptr, GetCurrentThreadId());
    note("toggle key 0x%02X %s", toggle_key, key_hook ? "active" : "NOT available");
  }
}

void on_load(const char* event) noexcept {
  report(event);
  clear_queue();
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { on_game_init(); }
extern "C" __declspec(dllexport) void Game_LoadBegin_NewGame() { on_load("load begin (new game)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_SaveGame() { on_load("load begin (save)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_ChangeLevel() { on_load("load begin (change level)"); }
extern "C" __declspec(dllexport) void Game_Exit() { report("exit"); }
