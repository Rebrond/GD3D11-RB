// UnionFilePrefetch - reads the game's archive files once in the background at game start, so
// Windows keeps them in its file cache (RAM outside the game process). Later reads by the game
// (a texture, model or sound seen for the first time) then come from RAM instead of waiting for
// the disk. Does not touch the game: no hooks, no patches, no engine calls.
//
// Memory: the game process gets one 1 MB read buffer and one thread (ended when done). The cached
// file data is held by Windows in system memory (standby), not in the game's 32-bit address space;
// Windows drops it when any program needs the RAM. Files are read with ReadFile (never mapped
// into the process).
// Disk: the files are read in order (opened with FILE_FLAG_RANDOM_ACCESS so the cache keeps the
// pages) with a low I/O priority hint and a lowest-priority thread,
// so the game's own reads go first. Already cached files are read from RAM (fast).
//
// Settings: System\UnionFilePrefetch.ini [Settings]
//   Enabled=1 (0 = do nothing, the original game)
//   Files=<comma-separated archive names in Data\>
//   Speech=0 (1 = also KM_Speech*.mod, ~2.6 GB)
//   DelayMs=0 (wait before starting)
//   Log=0 (1 = System\UnionFilePrefetch.log: per file MB, ms, MB/s; total)
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

namespace {
HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
volatile LONG stop_requested = 0;

const wchar_t kDefaultFiles[] =
    L"KM_Textures.mod,Textures.vdf,Textures_Addon.vdf,KM_GamepadTheme.mod,"
    L"KM_Meshes.mod,Meshes.vdf,Meshes_Addon.vdf,KM_Anims.mod,Anims.vdf,Anims_Addon.vdf,"
    L"KM_Sound.mod,Sounds.vdf,Sounds_Addon.vdf,KM_Music.mod,KM_Worlds.mod";
const DWORD kBufferBytes = 1u << 20;

void note(const char* format, ...) noexcept {
  if (!log_path[0]) return;
  char text[512];
  va_list args;
  va_start(args, format);
  vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  SYSTEMTIME t;
  GetLocalTime(&t);
  FILE* f = nullptr;
  if (_wfopen_s(&f, log_path, L"a") != 0 || !f) return;
  fprintf(f, "%04u-%02u-%02u %02u:%02u:%02u %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, text);
  fclose(f);
}

// Folder of this DLL with a trailing "\Autorun" removed = the game's System folder.
// May throw std::bad_alloc (caught in start()).
bool system_folder(std::wstring& out) {
  wchar_t path[MAX_PATH];
  const DWORD count = GetModuleFileNameW(self_module, path, MAX_PATH);
  if (!count || count >= MAX_PATH) return false;
  wchar_t* slash = std::wcsrchr(path, L'\\');
  if (!slash) return false;
  *slash = 0;
  slash = std::wcsrchr(path, L'\\');
  if (slash && _wcsicmp(slash + 1, L"autorun") == 0) *slash = 0;
  out = path;
  return true;
}

std::wstring trim(const std::wstring& s) {
  const size_t a = s.find_first_not_of(L" \t");
  if (a == std::wstring::npos) return std::wstring();
  const size_t b = s.find_last_not_of(L" \t");
  return s.substr(a, b - a + 1);
}

struct Job {
  std::wstring ini;
  std::wstring data_dir;
  std::vector<std::wstring> files;  // names inside data_dir (filled by the worker)
  DWORD delay_ms = 0;
};

// Worker side: reads the rest of the settings and builds the file list (keeps disk work off the
// game thread).
void read_settings(Job& job) {
  std::vector<wchar_t> list(8192);
  GetPrivateProfileStringW(L"Settings", L"Files", kDefaultFiles, list.data(), static_cast<DWORD>(list.size()),
                           job.ini.c_str());
  const std::wstring all(list.data());
  for (size_t pos = 0; pos <= all.size();) {
    size_t comma = all.find(L',', pos);
    if (comma == std::wstring::npos) comma = all.size();
    const std::wstring name = trim(all.substr(pos, comma - pos));
    if (!name.empty() && name.find_first_of(L"\\/:") == std::wstring::npos) job.files.push_back(name);
    pos = comma + 1;
  }
  if (GetPrivateProfileIntW(L"Settings", L"Speech", 0, job.ini.c_str()) != 0) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((job.data_dir + L"\\KM_Speech*.mod").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) job.files.push_back(fd.cFileName);
      } while (FindNextFileW(f, &fd));
      FindClose(f);
    }
  }
  const UINT delay = GetPrivateProfileIntW(L"Settings", L"DelayMs", 0, job.ini.c_str());
  job.delay_ms = delay > 600000 ? 600000 : delay;
}

// Reads one file to the end; returns bytes read, -1 if it could not be opened.
long long read_file(const std::wstring& path, char* buffer) {
  // FILE_FLAG_RANDOM_ACCESS although the loop reads sequentially: it turns off the cache manager's
  // sequential-read heuristic, which would release pages behind the read position early - the
  // opposite of what this plugin wants (keep the data cached for the game's later reads).
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return -1;
  FILE_IO_PRIORITY_HINT_INFO hint = {};
  hint.PriorityHint = IoPriorityHintLow;
  SetFileInformationByHandle(h, FileIoPriorityHintInfo, &hint, sizeof(hint));  // best effort
  long long total = 0;
  DWORD got = 0;
  while (!stop_requested && ReadFile(h, buffer, kBufferBytes, &got, nullptr) && got > 0) total += got;
  CloseHandle(h);
  return total;
}

struct Buffer {
  char* p = static_cast<char*>(VirtualAlloc(nullptr, kBufferBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  ~Buffer() {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
  }
};

void run(Job& job) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
  read_settings(job);
  note("start: %u file(s) from %ls, delay %u ms", static_cast<unsigned>(job.files.size()), job.data_dir.c_str(),
       job.delay_ms);
  if (job.delay_ms) Sleep(job.delay_ms);
  Buffer buf;
  if (!buf.p) {
    note("no read buffer, nothing done");
    return;
  }
  char* buffer = buf.p;
  LARGE_INTEGER freq, start, t0, t1;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&start);
  long long all = 0;
  int done = 0;
  for (const std::wstring& name : job.files) {
    if (stop_requested) break;
    QueryPerformanceCounter(&t0);
    const long long bytes = read_file(job.data_dir + L"\\" + name, buffer);
    QueryPerformanceCounter(&t1);
    const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
    if (bytes < 0) {
      note("%ls: not found, skipped", name.c_str());
      continue;
    }
    const double mb = bytes / 1048576.0;
    note("%ls: %.0f MB in %.0f ms (%.0f MB/s)", name.c_str(), mb, ms, ms > 0 ? mb * 1000.0 / ms : 0.0);
    all += bytes;
    ++done;
  }
  LARGE_INTEGER end;
  QueryPerformanceCounter(&end);
  const double ms = (end.QuadPart - start.QuadPart) * 1000.0 / freq.QuadPart;
  note("%s: %d file(s), %.0f MB in %.1f s", stop_requested ? "stopped at game exit" : "done", done, all / 1048576.0,
       ms / 1000.0);
}

DWORD WINAPI worker(LPVOID param) {
  std::unique_ptr<Job> job(static_cast<Job*>(param));
  try {
    run(*job);
  } catch (...) {
    note("error while reading (out of memory?), stopped");
  }
  return 0;
}

// Game thread: only the Enabled and Log switches (small ini reads, as every plugin does) and the thread
// start; no log writes here. Any failure (also std::bad_alloc in the 32-bit game) silently
// disables the prefetch.
void start_impl() {
  std::wstring system;
  if (!system_folder(system)) return;
  if (system.size() + 32 >= MAX_PATH) return;
  std::unique_ptr<Job> job(new Job);
  job->ini = system + L"\\UnionFilePrefetch.ini";
  if (GetPrivateProfileIntW(L"Settings", L"Enabled", 1, job->ini.c_str()) == 0) return;  // off: nothing at all
  const size_t slash = system.find_last_of(L'\\');
  job->data_dir = (slash == std::wstring::npos ? system : system.substr(0, slash)) + L"\\Data";
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, job->ini.c_str()) != 0)  // Log=1 only
    wcscpy_s(log_path, (system + L"\\UnionFilePrefetch.log").c_str());
  HANDLE thread = CreateThread(nullptr, 64 * 1024, worker, job.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (!thread) return;  // job freed here
  job.release();        // owned by the worker now
  CloseHandle(thread);
}

void start() noexcept {
  try {
    start_impl();
  } catch (...) {
  }
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { start(); }
extern "C" __declspec(dllexport) void Game_Exit() { InterlockedExchange(&stop_requested, 1); }
