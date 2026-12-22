// UnionStackReserveFix - Gothic2.exe declares an 8 MB default thread stack (PE SizeOfStackReserve).
// Every thread created without an explicit size (54 NVIDIA D3D11 driver threads, CRT/pool threads...)
// reserves 8 MB of the 32-bit address space while using a few KB. This plugin lowers the default in the
// in-memory image header only (the exe file is untouched). Threads that already exist (incl. the main
// thread) keep their stacks. Ini: System\UnionStackReserveFix.ini [StackReserveFix] ReserveKB=1024 (0 = off), Log=0 (1 = System\UnionStackReserveFix.log).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>

namespace {
HMODULE self = nullptr;
DWORD old_reserve = 0, new_reserve = 0, patch_error = 0, restore_error = 0, threads_at_patch = 0, config_kb = 0;
bool nvidia_loaded_at_patch = false, d3d11_loaded_at_patch = false;

DWORD count_threads() {
  DWORD n = 0, pid = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 te{sizeof(te)};
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    if (te.th32OwnerProcessID == pid) ++n;
  CloseHandle(snap);
  return n;
}

void system_path(wchar_t* out, const wchar_t* file) {  // DLL lives in System\Autorun
  wchar_t path[MAX_PATH]{};
  GetModuleFileNameW(self, path, MAX_PATH);
  for (int up = 0; up < 2; ++up) { wchar_t* s = wcsrchr(path, L'\\'); if (s) *s = 0; }
  swprintf_s(out, MAX_PATH, L"%s\\%s", path, file);
}

void patch() {
  wchar_t ini[MAX_PATH];
  system_path(ini, L"UnionStackReserveFix.ini");
  const DWORD kb = config_kb = GetPrivateProfileIntW(L"StackReserveFix", L"ReserveKB", 1024, ini);
  auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) { patch_error = 1; return; }
  DWORD& field = nt->OptionalHeader.SizeOfStackReserve;
  old_reserve = field;
  threads_at_patch = count_threads();
  nvidia_loaded_at_patch = GetModuleHandleW(L"nvwgf2um.dll") != nullptr;
  d3d11_loaded_at_patch = GetModuleHandleW(L"d3d11.dll") != nullptr;
  // Never raise it, never go below 256 KB or below the commit size.
  const unsigned long long wanted64 = static_cast<unsigned long long>(kb) * 1024;
  const DWORD wanted = static_cast<DWORD>(wanted64);
  if (!kb || wanted64 >= old_reserve || wanted < 256 * 1024 || wanted < nt->OptionalHeader.SizeOfStackCommit) {
    new_reserve = old_reserve;
    return;
  }
  DWORD protect = 0;
  if (!VirtualProtect(&field, sizeof(field), PAGE_READWRITE, &protect)) { patch_error = GetLastError(); return; }
  field = wanted;
  DWORD ignored = 0;
  if (!VirtualProtect(&field, sizeof(field), protect, &ignored)) restore_error = GetLastError();
  new_reserve = field;
}

// Measures what a new default-size thread really reserves, to prove the patch took effect.
DWORD WINAPI probe_thread(LPVOID) { return 0; }
// Returns 0 on any failure (logged as "pomiar nieudany").
DWORD probe_reserve() {
  DWORD reserve = 0;
  HANDLE t = CreateThread(nullptr, 0, probe_thread, nullptr, CREATE_SUSPENDED, nullptr);
  if (!t) return 0;
  CONTEXT ctx{};
  ctx.ContextFlags = CONTEXT_CONTROL;
  if (GetThreadContext(t, &ctx)) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(ctx.Esp - 16), &mbi, sizeof(mbi))) {
      // Sum all regions of the stack allocation.
      auto* p = static_cast<BYTE*>(mbi.AllocationBase);
      MEMORY_BASIC_INFORMATION r{};
      while (VirtualQuery(p, &r, sizeof(r)) && r.AllocationBase == mbi.AllocationBase) {
        reserve += static_cast<DWORD>(r.RegionSize);
        p += r.RegionSize;
      }
    }
  }
  if (ResumeThread(t) == static_cast<DWORD>(-1) || WaitForSingleObject(t, 2000) != WAIT_OBJECT_0) reserve = 0;
  CloseHandle(t);
  return reserve;
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    self = module;
    patch();  // as early as possible: before the D3D11 device spawns its threads
  }
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() {
  wchar_t ini[MAX_PATH];
  system_path(ini, L"UnionStackReserveFix.ini");
  if (GetPrivateProfileIntW(L"StackReserveFix", L"Log", 0, ini) == 0) return;  // Log=1: write the log below
  wchar_t log[MAX_PATH];
  system_path(log, L"UnionStackReserveFix.log");
  FILE* f = nullptr;
  if (_wfopen_s(&f, log, L"w") || !f) return;
  const char* state = patch_error ? "ERROR" : !config_kb ? "off (ReserveKB=0)"
                    : new_reserve == old_reserve ? "unchanged (ReserveKB out of range)" : "in-memory header changed";
  fprintf(f, "UnionStackReserveFix\nstate: %s\nstack reserve: %lu KB -> %lu KB (ReserveKB=%lu, error %lu, protection restore error %lu)\n",
          state, old_reserve / 1024, new_reserve / 1024, config_kb, patch_error, restore_error);
  fprintf(f, "at the change: threads %lu, nvwgf2um %s, d3d11 %s\n", threads_at_patch,
          nvidia_loaded_at_patch ? "ALREADY LOADED" : "not yet", d3d11_loaded_at_patch ? "ALREADY LOADED" : "not yet");
  const DWORD probe = probe_reserve();
  if (probe) fprintf(f, "Game_Init: threads %lu, a new test thread reserves %lu KB\n", count_threads(), probe / 1024);
  else fprintf(f, "Game_Init: threads %lu, test thread measurement failed\n", count_threads());
  fclose(f);
}
