// UnionHighFpsFix — Union plugin for Gothic II NotR 2.6 fix (Kroniki Myrtany): FIX (changes behaviour).
// Removes frame-rate dependent behaviour of the engine so the game can run above 60 fps.
// Stage 1 (WaterDamping): zCAIPlayer::CheckPhysics multiplies a character's velocity by 0.8
// every frame while it is in deep water with physics on (0x50E10B-0x50E14B). At 144 fps that
// damps ~2.4x harder per second than at 60 fps. The three fmul operands of that block are
// redirected from the shared constant 0.8 (0x82F31C, used elsewhere too) to a private factor
// 0.8^(dt/16.667 ms), recomputed right before the block from ztimer->frameTimeFloat.
// Game files are not changed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>

#include "highfps_math.h"

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH]{};
wchar_t ini_path[MAX_PATH]{};

constexpr std::uintptr_t kImageBase = 0x00400000;
constexpr std::uintptr_t kFrameTimeFloat = 0x0099B3D8;  // ztimer (0x99B3D4) + 4, ms after factorMotion and 100 ms clamp
constexpr std::uintptr_t kWaterBlock = 0x0050E10B;      // fld [eax+0C4h] / fmul [0.8] x3 / SetVelocity
constexpr std::uintptr_t kSharedPoint8 = 0x0082F31C;    // float 0.8, shared with other code
// Original bytes 0x50E10B..0x50E14A (64 bytes), checked before patching.
constexpr unsigned char kWaterBytes[64] = {
    0xD9, 0x80, 0xC4, 0x00, 0x00, 0x00, 0xD8, 0x0D, 0x1C, 0xF3, 0x82, 0x00, 0x8B, 0x4E, 0x64, 0xD9,
    0x80, 0xC0, 0x00, 0x00, 0x00, 0x05, 0xBC, 0x00, 0x00, 0x00, 0xD8, 0x0D, 0x1C, 0xF3, 0x82, 0x00,
    0x8D, 0x54, 0x24, 0x54, 0xD9, 0x00, 0x52, 0xD8, 0x0D, 0x1C, 0xF3, 0x82, 0x00, 0xD9, 0x5C, 0x24,
    0x58, 0xD9, 0x5C, 0x24, 0x5C, 0xD9, 0x5C, 0x24, 0x60, 0xE8, 0x17, 0x08, 0x0F, 0x00, 0x8B, 0xC8};
constexpr std::size_t kFmulOperands[3] = {0x08, 0x1C, 0x29};  // offsets of the 0x82F31C operands in the block

float water_factor = 0.8f;  // read by the patched fmul instructions
volatile LONG water_calls = 0;

// Stage SlideCornerCheck: zCVob::UpdatePhysics ends a rigid body's slide mode when none of 4 rays
// from the corners of its world bbox finds ground within 15 units. It skips characters by comparing
// the collision class with zCCollObjectCharacter, but NPCs use the subclass oCCollObjectCharacter,
// so the hero goes through it: with the wide slide-pose bbox on a steep slope every ray misses, the
// slide is ended every frame and CheckFloorSliding restarts it (animation from frame 0, velocity
// reset) - the hero stalls and jerks, worse at high fps. The patch also skips oCCollObjectCharacter;
// a character's slide end is handled by zCAIPlayer::CheckFloorSliding.
constexpr std::uintptr_t kClassCheck = 0x0061D453;        // cmp [ebx+118h], zCCollObjectCharacter def / je 61D884
constexpr unsigned char kClassCheckBytes[16] = {0x81, 0xBB, 0x18, 0x01, 0x00, 0x00, 0x5C, 0x83,
                                                0x8D, 0x00, 0x0F, 0x84, 0x21, 0x04, 0x00, 0x00};
constexpr std::uintptr_t kZCharClass = 0x008D835C;        // zCCollObjectCharacter::s_oCollObjClass
constexpr std::uintptr_t kOCharClass = 0x00AAC26C;        // oCCollObjectCharacter::s_oCollObjClass (oCNpc)
std::uintptr_t class_check_continue = 0x0061D463;         // next instruction after the je
std::uintptr_t class_check_skip = 0x0061D884;             // UpdatePhysics epilogue

// Stage VelocityWindow: see highfps::VelocityHistory.
constexpr std::uintptr_t kAdvanceAnis = 0x0057CA90;       // zCModel::AdvanceAnis(), writes one ring sample
constexpr std::uintptr_t kGetVelocityRing = 0x00580B00;   // zCModel::GetVelocityRing() const, hidden zVEC3* result, ret 4
constexpr std::uintptr_t kResetVelocity = 0x00580B60;     // zCModel::ResetVelocity()
constexpr std::uintptr_t kModelInit = 0x00577FD0;         // zCModel::Init(), from the constructor: zeroes the ring
constexpr std::uintptr_t kTotalTimeFloat = 0x0099B3DC;    // ztimer total game time, ms
constexpr std::uintptr_t kRingIndex = 0x194, kRingData = 0x198;  // zCModel: newest index, 8 x zVEC3
float velocity_window_ms = 133.33f;

void init_paths() {
  const DWORD count = GetModuleFileNameW(self_module, log_path, MAX_PATH);
  if (!count || count >= MAX_PATH) { log_path[0] = 0; return; }
  wchar_t* slash = std::wcsrchr(log_path, L'\\');  // ...\System\Autorun\X.dll -> ...\System
  if (!slash) { log_path[0] = 0; return; }
  *slash = 0;
  slash = std::wcsrchr(log_path, L'\\');
  if (slash && _wcsicmp(slash + 1, L"autorun") == 0) *slash = 0;
  wcscpy_s(ini_path, log_path);
  if (wcscat_s(ini_path, L"\\UnionHighFpsFix.ini") != 0) ini_path[0] = 0;
  if (wcscat_s(log_path, L"\\UnionHighFpsFix.log") != 0) log_path[0] = 0;
  // Log=1: write System\UnionHighFpsFix.log (cap source lines, counters); default off
  if (!ini_path[0] || GetPrivateProfileIntW(L"HighFpsFix", L"Log", 0, ini_path) == 0) log_path[0] = 0;
}

void log_line(const char* format, ...) {
  if (!log_path[0]) return;
  char body[400]{};
  va_list args;
  va_start(args, format);
  std::vsnprintf(body, sizeof(body), format, args);
  va_end(args);
  SYSTEMTIME t{};
  GetLocalTime(&t);
  char line[480]{};
  std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u %s\r\n", t.wYear, t.wMonth, t.wDay,
                t.wHour, t.wMinute, t.wSecond, body);
  HANDLE file = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
  CloseHandle(file);
}

int ini_int(const wchar_t* key, int fallback) {
  return ini_path[0] ? static_cast<int>(GetPrivateProfileIntW(L"HighFpsFix", key, fallback, ini_path)) : fallback;
}

// 0 = Gothic2.exe 2.6 fix as analysed, otherwise the number of the failed check.
unsigned check_image() {
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  if (base != kImageBase) return 1;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return 2;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
      nt->FileHeader.TimeDateStamp != 0x3F966D87 || nt->OptionalHeader.SizeOfImage != 0x752000)
    return 3;
  if (*reinterpret_cast<const float*>(kSharedPoint8) != 0.8f) return 4;
  return 0;
}

// Called from the patched block (game thread, FPU stack empty there). Plain C, no engine calls.
extern "C" void __cdecl update_water_factor() {
  water_factor = highfps::water_factor(*reinterpret_cast<const volatile float*>(kFrameTimeFloat));
  InterlockedIncrement(&water_calls);
}

// Replaces the 6-byte "fld dword ptr [eax+0C4h]" at kWaterBlock: refresh the factor, then run
// the displaced instruction. pushad/pushfd keep every register and flag the block relies on.
__declspec(naked) void water_stub() {
  __asm {
    pushad
    pushfd
    call update_water_factor
    popfd
    popad
    fld dword ptr [eax + 0xC4]
    ret
  }
}

bool write_code(std::uintptr_t address, const void* bytes, std::size_t size) {
  DWORD old = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(address), size, PAGE_EXECUTE_READWRITE, &old)) return false;
  std::memcpy(reinterpret_cast<void*>(address), bytes, size);
  DWORD ignored = 0;
  VirtualProtect(reinterpret_cast<void*>(address), size, old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(address), size);
  return true;
}

// Returns a message for the log; nullptr on success.
const char* install_water() {
  if (std::memcmp(reinterpret_cast<const void*>(kWaterBlock), kWaterBytes, sizeof(kWaterBytes)) != 0)
    return "CheckPhysics bytes differ from the expected ones (another plugin patching here?)";
  // Operands first: until the call is in place the factor stays 0.8, i.e. original behaviour.
  const auto factor_address = reinterpret_cast<std::uint32_t>(&water_factor);
  for (std::size_t offset : kFmulOperands)
    if (!write_code(kWaterBlock + offset, &factor_address, 4)) return "VirtualProtect failed (operands)";
  unsigned char call[6] = {0xE8, 0, 0, 0, 0, 0x90};
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&water_stub) - (kWaterBlock + 5));
  std::memcpy(call + 1, &rel, 4);
  if (!write_code(kWaterBlock, call, sizeof(call))) return "VirtualProtect failed (call)";
  return nullptr;
}

// ---------- SlideCornerCheck ----------
volatile LONG class_skips = 0;  // UpdatePhysics calls skipped for oCCollObjectCharacter

// Replaces "cmp [ebx+118h], zCCollObjectCharacter def / je epilogue" (16 bytes at kClassCheck).
// Flags are not live after either target (next instruction is mov ecx, ebx / the epilogue pops).
__declspec(naked) void class_check_stub() {
  __asm {
    cmp dword ptr [ebx + 0x118], 0x008D835C  // kZCharClass (literal: MSVC asm would read a constexpr from memory)
    je skip
    cmp dword ptr [ebx + 0x118], 0x00AAC26C  // kOCharClass
    je counted_skip
    jmp dword ptr [class_check_continue]
  counted_skip:
    lock inc dword ptr [class_skips]
  skip:
    jmp dword ptr [class_check_skip]
  }
}

const char* install_class_check() {
  if (std::memcmp(reinterpret_cast<const void*>(kClassCheck), kClassCheckBytes, sizeof(kClassCheckBytes)) != 0)
    return "UpdatePhysics bytes differ from the expected ones";
  if (*reinterpret_cast<const std::uint32_t*>(kClassCheck + 6) != kZCharClass) return "other collision class in the comparison";
  unsigned char jump[16];
  std::memset(jump, 0x90, sizeof(jump));
  jump[0] = 0xE9;
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&class_check_stub) - (kClassCheck + 5));
  std::memcpy(jump + 1, &rel, 4);
  return write_code(kClassCheck, jump, sizeof(jump)) ? nullptr : "VirtualProtect failed";
}

// ---------- VelocityWindow ----------
struct ModelHistory {
  highfps::VelocityHistory samples;
  float last_time = 0;  // ztimer total time of the newest sample
};
struct HistorySlot { const void* model; ModelHistory* history; };

// Small open-addressing table keyed by zCModel*, game thread only. Entries are dropped when stale
// (no sample for kStaleMs, e.g. model freed or world changed) so a reused address starts empty.
constexpr int kTableSize = 2048;  // power of two, > number of animated models in a world (4 KB history each, allocated on use)
constexpr float kStaleMs = 1000.0f;
HistorySlot table[kTableSize]{};
volatile LONG table_full = 0, ring_overrides = 0;

float now_ms() { return *reinterpret_cast<const volatile float*>(kTotalTimeFloat); }

constexpr int kProbes = 32;
unsigned home_slot(const void* model) {
  return (static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(model)) >> 4) & (kTableSize - 1);
}
bool stale(const ModelHistory* h, float now) { return now - h->last_time > kStaleMs || now < h->last_time; }

// Slots are never emptied, only reused when stale, so a probe chain ends at the first empty slot.
ModelHistory* find_history(const void* model, bool create) {
  const float now = now_ms();
  HistorySlot* reusable = nullptr;
  unsigned i = home_slot(model);
  for (int probe = 0; probe < kProbes; ++probe, i = (i + 1) & (kTableSize - 1)) {
    HistorySlot& slot = table[i];
    if (slot.model == model) return slot.history;
    if (!slot.model) { if (!reusable) reusable = &slot; break; }
    if (!reusable && slot.history && stale(slot.history, now)) reusable = &slot;
  }
  if (!create) return nullptr;
  if (!reusable) { InterlockedIncrement(&table_full); return nullptr; }
  if (!reusable->history) reusable->history = new (std::nothrow) ModelHistory;
  if (!reusable->history) return nullptr;
  reusable->history->samples.clear();
  reusable->history->last_time = now;
  reusable->model = model;
  return reusable->history;
}

// Frees every history and empties the table (world change, load, exit: game thread, no hook running).
void free_histories() {
  for (HistorySlot& slot : table) delete slot.history;
  std::memset(table, 0, sizeof(table));
}

using ModelFn = void(__fastcall*)(void* model, void* edx);
using RingFn = float*(__fastcall*)(const void* model, void* edx, float* out);
ModelFn advance_anis_original = nullptr;
ModelFn reset_velocity_original = nullptr;
ModelFn model_init_original = nullptr;
RingFn velocity_ring_original = nullptr;

void __fastcall advance_anis_hook(void* model, void* edx) {
  const auto base = reinterpret_cast<std::uintptr_t>(model);
  const int before = *reinterpret_cast<const int*>(base + kRingIndex);
  advance_anis_original(model, edx);
  const int after = *reinterpret_cast<const int*>(base + kRingIndex);
  if (after == before || after < 0 || after > 7) return;  // no new sample this call
  ModelHistory* history = find_history(model, true);
  if (!history) return;
  const float now = now_ms();
  const float dt = *reinterpret_cast<const volatile float*>(kFrameTimeFloat);
  const auto entry = [base](int index) { return reinterpret_cast<const float*>(base + kRingData + ((index + 8) % 8) * 12); };
  // Our newest samples must equal the engine ring's older entries. A mismatch means the ring was
  // reset (zCModel::Init, ResetVelocity) or the address belongs to a new model: rebuild from the ring.
  bool consistent = history->samples.count() > 0 && !stale(history, now);
  for (int k = 1; consistent && k <= 7 && k <= history->samples.count(); ++k)
    consistent = std::memcmp(entry(after - k), history->samples.newest(k - 1), 12) == 0;
  if (!consistent) {
    history->samples.clear();
    for (int k = 7; k >= 1; --k) history->samples.push(entry(after - k), dt);  // approximate: current frame time
  }
  history->samples.push(entry(after), dt);
  history->last_time = now;
}

float* __fastcall velocity_ring_hook(const void* model, void* edx, float* out) {
  if (const ModelHistory* history = find_history(model, false)) {
    const float now = now_ms();
    if (now >= history->last_time && now - history->last_time <= kStaleMs &&
        history->samples.average(velocity_window_ms, out)) {
      InterlockedIncrement(&ring_overrides);
      return out;
    }
  }
  return velocity_ring_original(model, edx, out);
}

void __fastcall reset_velocity_hook(void* model, void* edx) {
  if (ModelHistory* history = find_history(model, false)) history->samples.clear();
  reset_velocity_original(model, edx);
}

// A new model at a reused address: drop the old history explicitly (the ring compare in
// advance_anis_hook cannot see a reset when the last samples were zero anyway).
void __fastcall model_init_hook(void* model, void* edx) {
  if (ModelHistory* history = find_history(model, false)) history->samples.clear();
  model_init_original(model, edx);
}

// Detour helpers: copy whole leading instructions (no relative operands) into a trampoline.
void* make_trampoline(std::uintptr_t target, std::size_t stolen) {
  auto* t = static_cast<unsigned char*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!t) return nullptr;
  std::memcpy(t, reinterpret_cast<const void*>(target), stolen);
  t[stolen] = 0xE9;
  const auto back = static_cast<std::int32_t>(target + stolen - reinterpret_cast<std::uintptr_t>(t + stolen + 5));
  std::memcpy(t + stolen + 1, &back, 4);
  FlushInstructionCache(GetCurrentProcess(), t, 32);
  return t;
}
bool detour(std::uintptr_t target, const unsigned char* expected, std::size_t stolen, void* hook, void** original) {
  if (std::memcmp(reinterpret_cast<const void*>(target), expected, stolen) != 0) return false;
  void* tramp = make_trampoline(target, stolen);
  if (!tramp) return false;
  *original = tramp;
  unsigned char patch[8];
  std::memset(patch, 0x90, sizeof(patch));
  patch[0] = 0xE9;
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(hook) - (target + 5));
  std::memcpy(patch + 1, &rel, 4);
  return write_code(target, patch, stolen);
}

const char* install_velocity_window() {
  static const unsigned char advance[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8};   // push ebp/mov ebp,esp/and esp,-8
  static const unsigned char ring[6] = {0xD9, 0x05, 0xAC, 0xE8, 0x82, 0x00};      // fld dword ptr [82E8ACh]
  static const unsigned char reset[5] = {0x83, 0xEC, 0x0C, 0x53, 0x55};           // sub esp,0Ch/push ebx/push ebp (ResetVelocity and Init)
  // Getter and reset first: with no samples yet they fall through to the engine.
  if (!detour(kGetVelocityRing, ring, sizeof(ring), reinterpret_cast<void*>(&velocity_ring_hook),
              reinterpret_cast<void**>(&velocity_ring_original)))
    return "GetVelocityRing: other bytes or write error";
  if (!detour(kResetVelocity, reset, sizeof(reset), reinterpret_cast<void*>(&reset_velocity_hook),
              reinterpret_cast<void**>(&reset_velocity_original)))
    return "ResetVelocity: other bytes or write error (GetVelocityRing already hooked, without samples it works like the original)";
  if (!detour(kModelInit, reset, sizeof(reset), reinterpret_cast<void*>(&model_init_hook),
              reinterpret_cast<void**>(&model_init_original)))
    return "zCModel::Init: other bytes or write error (without samples it works like the original)";
  if (!detour(kAdvanceAnis, advance, sizeof(advance), reinterpret_cast<void*>(&advance_anis_hook),
              reinterpret_cast<void**>(&advance_anis_original)))
    return "AdvanceAnis: other bytes or write error (without samples it works like the original)";
  return nullptr;
}

// ---------- CutsceneFpsLimit ----------
// NPC animations in camera cutscenes can run too fast at high fps and stall scripted scenes, so the
// frame rate is capped while a cutscene camera plays. Detection works in plain Gothic II and mods:
// the engine flag zCCSCamera::playing (set by EV_Play, cleared by EV_Stop / OnTick end / removal),
// plus, when the mod's scripts define them, the Kroniki variables ISINCAMERA and
// Q306_FUNERAL_HACKCAMERASYSTEM (set by its zCCSCamera::OnTrigger/OnUntrigger hooks).
// One flag read per frame in Game_Loop; the variables are looked up once per (re)load.
constexpr std::uintptr_t kCsCameraPlaying = 0x008D11B0;  // zCCSCamera::playing
// oCInformationManager singleton (dialogs): object 0xAAC458, constructed lazily (guard bit 0 of 0xAAC4C4);
// IsDone (+0x2C) is 1 after construction, 0 from SetNpc (dialog start) until the dialog ends.
constexpr std::uintptr_t kInfoManager = 0x00AAC458, kInfoManagerGuard = 0x00AAC4C4, kInfoIsDone = 0x2C;
constexpr std::uintptr_t kParser = 0x00AB40C0;           // zCParser object (game scripts)
constexpr std::uintptr_t kParserSymbols = 0x18;          // symtab (+0x10) .table zCArray: array, numAlloc, numInArray
constexpr std::uintptr_t kSymName = 0x00, kSymValue = 0x18, kSymBits = 0x20;  // zCPar_Symbol
constexpr const char* kModCutsceneVars[] = {"ISINCAMERA", "Q306_FUNERAL_HACKCAMERASYSTEM"};
constexpr int kModVarCount = sizeof(kModCutsceneVars) / sizeof(kModCutsceneVars[0]);

int cutscene_fps = 60;
bool cap_in_dialogs = false;  // Gothic II itself uses cutscene cameras in ordinary dialogs
const void* mod_vars[kModVarCount] = {};  // zCPar_Symbol* or nullptr (plain Gothic II)
bool cap_active = false;
long cutscenes_capped = 0;
LARGE_INTEGER qpc_freq{}, last_frame{};
HANDLE wait_timer = nullptr;

// Value of an int script symbol (single value stored in place, arrays through a pointer).
int symbol_int(const void* symbol) {
  const auto base = reinterpret_cast<std::uintptr_t>(symbol);
  const unsigned bits = *reinterpret_cast<const unsigned*>(base + kSymBits);
  if (((bits >> 12) & 0xF) != 2) return 0;  // not an int
  if ((bits & 0xFFF) > 1) {
    const int* data = *reinterpret_cast<const int* const*>(base + kSymValue);
    return data ? data[0] : 0;
  }
  return *reinterpret_cast<const int*>(base + kSymValue);
}

void resolve_mod_vars(const char* event) {
  for (auto& v : mod_vars) v = nullptr;
  __try {
    const auto parser = kParser;
    void* const* symbols = *reinterpret_cast<void* const* const*>(parser + kParserSymbols);
    const int count = *reinterpret_cast<const int*>(parser + kParserSymbols + 8);
    for (int i = 0; symbols && i < count; ++i) {
      const auto sym = reinterpret_cast<std::uintptr_t>(symbols[i]);
      if (!sym) continue;
      const char* name = *reinterpret_cast<const char* const*>(sym + kSymName + 8);  // zSTRING ptr
      const unsigned len = *reinterpret_cast<const unsigned*>(sym + kSymName + 12);
      if (!name) continue;
      for (int k = 0; k < kModVarCount; ++k)
        if (len == std::strlen(kModCutsceneVars[k]) && std::memcmp(name, kModCutsceneVars[k], len) == 0)
          mod_vars[k] = symbols[i];
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    for (auto& v : mod_vars) v = nullptr;
  }
  int found = 0;
  for (auto v : mod_vars) found += v != nullptr;
  log_line("%s: cutscenes - mod variables found %d/%d (0 = plain Gothic II, engine camera only)", event, found,
           kModVarCount);
}

bool dialog_running() {
  if (!(*reinterpret_cast<const volatile unsigned char*>(kInfoManagerGuard) & 1)) return false;  // never opened
  return *reinterpret_cast<const volatile int*>(kInfoManager + kInfoIsDone) == 0;
}

bool cutscene_running() {
  const bool engine_camera = *reinterpret_cast<const volatile int*>(kCsCameraPlaying) != 0;
  bool mod_camera = false;
  for (auto v : mod_vars)
    if (!mod_camera && v && symbol_int(v)) mod_camera = true;
  return highfps::cutscene_cap(engine_camera, mod_camera, dialog_running(), cap_in_dialogs);
}

// Wait until the frame has lasted 1000/cutscene_fps ms: high-resolution timer for the bulk, spin the rest.
void wait_frame(const LARGE_INTEGER& now) {
  const double elapsed = (now.QuadPart - last_frame.QuadPart) * 1000.0 / qpc_freq.QuadPart;
  const double wait = highfps::cap_wait_ms(elapsed, cutscene_fps);
  if (wait <= 0) return;
  if (wait > 1.5 && wait_timer) {
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>((wait - 1.0) * 10000.0);  // 100 ns units, relative
    if (SetWaitableTimer(wait_timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(wait_timer, 100);
  }
  const LONGLONG target = last_frame.QuadPart + static_cast<LONGLONG>(qpc_freq.QuadPart * (1.0 / cutscene_fps));
  LARGE_INTEGER t;
  do { YieldProcessor(); QueryPerformanceCounter(&t); } while (t.QuadPart < target);
}

void cutscene_tick() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  bool running = false;
  __try { running = cutscene_running(); } __except (EXCEPTION_EXECUTE_HANDLER) { running = false; }
  if (running != cap_active) {
    cap_active = running;
    if (running) ++cutscenes_capped;
    // Which signal decided: engine camera flag, each mod variable, dialog manager state.
    int camera = 0, var0 = -1, var1 = -1, guard = 0, is_done = -1;
    __try {
      camera = *reinterpret_cast<const volatile int*>(kCsCameraPlaying);
      if (mod_vars[0]) var0 = symbol_int(mod_vars[0]);
      if (mod_vars[1]) var1 = symbol_int(mod_vars[1]);
      guard = *reinterpret_cast<const volatile unsigned char*>(kInfoManagerGuard) & 1;
      if (guard) is_done = *reinterpret_cast<const volatile int*>(kInfoManager + kInfoIsDone);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    log_line("%s (camera=%d %s=%d %s=%d dialogMgr=%d IsDone=%d)",
             running ? "cutscene: cap on" : "cutscene: end, cap off", camera,
             kModCutsceneVars[0], var0, kModCutsceneVars[1], var1, guard, is_done);
  }
  if (running && last_frame.QuadPart) {
    wait_frame(now);
    QueryPerformanceCounter(&now);
  }
  last_frame = now;
}

bool water_installed = false, class_check_installed = false, velocity_installed = false, cutscene_installed = false;
void report(const char* event) {
  if (water_installed) log_line("%s: water - block calls=%ld, last factor=%.4f", event, water_calls, water_factor);
  if (class_check_installed) log_line("%s: corner check skipped for characters %ld times", event, class_skips);
  if (velocity_installed)
    log_line("%s: velocity from the %.0f ms window used %ld times, table full %ld", event, velocity_window_ms, ring_overrides, table_full);
  if (cutscene_installed) log_line("%s: cutscenes capped at %d FPS: %ld", event, cutscene_fps, cutscenes_capped);
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() {
  init_paths();
  if (log_path[0]) DeleteFileW(log_path);
  if (const unsigned check = check_image()) {
    log_line("init: INACTIVE, Gothic2.exe differs from the expected one (check=%u)", check);
    return;
  }
  if (ini_int(L"WaterDamping", 1)) {
    const char* error = install_water();
    water_installed = !error;
    log_line(error ? "init: water INACTIVE - %s" : "init: water active (damping by frame time)", error);
  } else {
    log_line("init: water off in the ini (WaterDamping=0)");
  }
  if (ini_int(L"SlideCornerCheck", 1)) {
    const char* error = install_class_check();
    class_check_installed = !error;
    log_line(error ? "init: slide corner check change INACTIVE - %s" : "init: slide corner check skipped for characters", error);
  } else {
    log_line("init: slide corner check unchanged (SlideCornerCheck=0)");
  }
  const int window = ini_int(L"VelocityWindowMs", 133);
  if (window > 0) {
    const int max_window = static_cast<int>(highfps::VelocityHistory::kMaxWindowMs);
    velocity_window_ms = static_cast<float>(window < 20 ? 20 : window > max_window ? max_window : window);
    const char* error = install_velocity_window();
    velocity_installed = !error;
    if (error) log_line("init: velocity window INACTIVE - %s", error);
    else log_line("init: start velocity from a %.0f ms window", velocity_window_ms);
  } else {
    log_line("init: start velocity unchanged (VelocityWindowMs=0)");
  }
  const int fps = ini_int(L"CutsceneFpsLimit", 60);
  if (fps > 0) {
    cutscene_fps = fps < 20 ? 20 : fps > 240 ? 240 : fps;
    cap_in_dialogs = ini_int(L"CutsceneFpsLimitInDialogs", 0) != 0;
    QueryPerformanceFrequency(&qpc_freq);
    wait_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                        TIMER_ALL_ACCESS);
    if (!wait_timer) wait_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    cutscene_installed = qpc_freq.QuadPart > 0;
    log_line(cutscene_installed ? "init: cutscene FPS cap %d (%s)" : "init: cutscene cap INACTIVE (no QPC) %d %s",
             cutscene_fps, cap_in_dialogs ? "also in dialogues" : "outside dialogues");
    if (cutscene_installed) resolve_mod_vars("init");
  } else {
    log_line("init: no cutscene FPS cap (CutsceneFpsLimit=0)");
  }
}

extern "C" __declspec(dllexport) void Game_Loop() { if (cutscene_installed) cutscene_tick(); }
extern "C" __declspec(dllexport) void Game_LoadEnd_NewGame() { free_histories(); if (cutscene_installed) resolve_mod_vars("new game"); }
extern "C" __declspec(dllexport) void Game_LoadEnd_SaveGame() { free_histories(); if (cutscene_installed) resolve_mod_vars("load"); }
extern "C" __declspec(dllexport) void Game_LoadEnd_ChangeLevel() { free_histories(); if (cutscene_installed) resolve_mod_vars("world change"); }
extern "C" __declspec(dllexport) void Game_SaveEnd() { report("save"); }
extern "C" __declspec(dllexport) void Game_Exit() { report("exit"); free_histories(); }
