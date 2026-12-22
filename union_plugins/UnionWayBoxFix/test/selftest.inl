// Selftest of UnionWayBoxFix (included by plugin_g2a.cpp when WAYBOXFIX_SELFTEST is defined).
// Loads the ORIGINAL machine code of oCRtnManager::CollidesWithWayBox from Gothic2.exe (path =
// first argument), redirects its four calls (pool Alloc x2, zCList destructor, pool Free) to
// test stubs and runs it against collides_core() on random way boxes: return value, result list
// (content and order) and every counter must match.
#include <algorithm>
#include <cstdlib>
#include <random>

namespace {
constexpr std::uint32_t kFnStart = 0x00776E90, kFnLength = 506;
constexpr std::uint64_t kExpectedHash = 0x957E93D058DAD3CEull;
// offsets of the E8 opcodes inside the function
constexpr std::uint32_t kCallAlloc1 = 0x00776EFD - kFnStart, kCallAlloc2 = 0x00777008 - kFnStart;
constexpr std::uint32_t kCallListDtor = 0x00777063 - kFnStart, kCallFree = 0x0077706E - kFnStart;

unsigned long long allocs = 0, frees = 0;

void* __fastcall stub_alloc(void* /*pool*/) {
  ++allocs;
  return std::calloc(2, sizeof(void*));
}
// zCList<T>::~zCList (0x00777330): frees every node AFTER this one, clears this node
void __fastcall stub_list_dtor(void* node) {
  void** self = static_cast<void**>(node);
  for (void* n = self[1]; n;) {
    void* next = static_cast<void**>(n)[1];
    ++frees;
    std::free(n);
    n = next;
  }
  self[1] = nullptr;
  self[0] = nullptr;
}
void __fastcall stub_free(void* /*pool*/, void* /*edx*/, void* node) {
  ++frees;
  std::free(node);
}
void* test_alloc() { return stub_alloc(nullptr); }

bool load_original(const char* exe, std::vector<std::uint8_t>& code) {
  FILE* f = nullptr;
  if (fopen_s(&f, exe, "rb") != 0 || !f) return false;
  std::vector<std::uint8_t> data;
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (size <= 0x400) { std::fclose(f); return false; }
  data.resize(static_cast<std::size_t>(size));
  const bool ok = std::fread(data.data(), 1, data.size(), f) == data.size();
  std::fclose(f);
  if (!ok) return false;
  auto u32 = [&](std::size_t at) { std::uint32_t v = 0; if (at + 4 <= data.size()) std::memcpy(&v, &data[at], 4); return v; };
  auto u16 = [&](std::size_t at) { std::uint16_t v = 0; if (at + 2 <= data.size()) std::memcpy(&v, &data[at], 2); return v; };
  const std::uint32_t pe = u32(0x3C);
  if (pe + 0x100 > data.size()) return false;
  const std::uint16_t sections = u16(pe + 6), opt = u16(pe + 20);
  const std::uint32_t base = u32(pe + 24 + 28);
  for (unsigned i = 0; i < sections; ++i) {
    const std::size_t s = pe + 24 + opt + 40u * i;
    const std::uint32_t va = u32(s + 12), raw_size = u32(s + 16), raw = u32(s + 20);
    const std::uint32_t rva = kFnStart - base;
    if (rva >= va && rva + kFnLength <= va + raw_size && raw + (rva - va) + kFnLength <= data.size()) {
      code.assign(data.begin() + raw + (rva - va), data.begin() + raw + (rva - va) + kFnLength);
      return true;
    }
  }
  return false;
}

void redirect(std::uint8_t* code, std::uint32_t at, const void* target) {
  const std::int32_t rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(target) -
                                                     (reinterpret_cast<std::uintptr_t>(code) + at + 5));
  std::memcpy(code + at + 1, &rel, 4);
}

struct Box {
  float min[3];
  float max[3];
  void* npc;
  int counter;
};
static_assert(sizeof(Box) == 0x20, "way box layout");
struct Node {
  void* compare;
  Box* data;
  Node* next;
};
struct Manager {
  std::uint8_t bytes[0x80];
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::printf("usage: selftest <Gothic2.exe>\n"); return 2; }
  std::vector<std::uint8_t> original_code;
  if (!load_original(argv[1], original_code)) { std::printf("cannot read the function from %s\n", argv[1]); return 2; }
  std::uint64_t hash = 0xCBF29CE484222325ull;
  for (std::uint8_t b : original_code) hash = (hash ^ b) * 0x100000001B3ull;
  if (hash != kExpectedHash) { std::printf("function bytes differ from Gothic2.exe 2.6 fix\n"); return 2; }
  if (original_code[kCallAlloc1] != 0xE8 || original_code[kCallAlloc2] != 0xE8 || original_code[kCallListDtor] != 0xE8 ||
      original_code[kCallFree] != 0xE8) { std::printf("call sites not where expected\n"); return 2; }

  auto* code = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!code) return 2;
  std::memcpy(code, original_code.data(), original_code.size());
  redirect(code, kCallAlloc1, &stub_alloc);
  redirect(code, kCallAlloc2, &stub_alloc);
  redirect(code, kCallListDtor, &stub_list_dtor);
  redirect(code, kCallFree, &stub_free);
  FlushInstructionCache(GetCurrentProcess(), code, 4096);
  const auto original = reinterpret_cast<int(__thiscall*)(void*, const float*, void*)>(code);

  std::mt19937 rng(20261112);
  auto frand = [&](float lo, float hi) { return lo + (hi - lo) * (rng() / 4294967296.0f); };
  Work test_work;
  unsigned long long compared = 0, failures = 0, results_total = 0, nonempty = 0, max_in_x = 0;

  for (int round = 0; round < 400; ++round) {
    const unsigned boxes = round < 20 ? static_cast<unsigned>(round) : 50 + rng() % 4000;
    const unsigned npcs = 1 + rng() % (boxes / 3 + 1);
    const float world = (round % 5 == 0) ? 3000.0f : 60000.0f;  // small world = dense overlaps
    std::vector<Box> box(boxes);
    for (Box& b : box) {
      for (int a = 0; a < 3; ++a) {
        const float range = a == 1 ? world * 0.1f : world;  // heights vary less, like a real world
        const float c = frand(-range, range);
        const float half = (rng() % 8 == 0) ? 0.0f : frand(0.0f, 3000.0f);
        b.min[a] = c - half;
        b.max[a] = c + half;
        if (rng() % 64 == 0) b.min[a] = b.max[a] = static_cast<float>(static_cast<int>(c / 1000.0f)) * 1000.0f;  // ties
      }
      b.npc = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000 + 0x10 * (rng() % npcs)));
      b.counter = static_cast<int>(rng() % 5);  // stale counters from "earlier calls"
    }
    // three sorted lists (by min of each axis); every 7th round one list is left partly unsorted
    std::vector<Node> nodes(3 * boxes);
    Manager manager{};
    for (int a = 0; a < 3; ++a) {
      std::vector<Box*> order(boxes);
      for (unsigned i = 0; i < boxes; ++i) order[i] = &box[i];
      std::stable_sort(order.begin(), order.end(), [a](const Box* l, const Box* r) { return l->min[a] < r->min[a]; });
      if (round % 7 == 6 && boxes > 10 && static_cast<int>(rng() % 3) == a)
        std::swap(order[rng() % boxes], order[rng() % boxes]);
      Node* base = boxes ? &nodes[a * boxes] : nullptr;
      for (unsigned i = 0; i < boxes; ++i) {
        base[i].compare = nullptr;
        base[i].data = order[i];
        base[i].next = i + 1 < boxes ? &base[i + 1] : nullptr;
      }
      const std::uint32_t head = a == 0 ? kListX : (a == 1 ? kListY : kListZ);
      std::memcpy(manager.bytes + head, &base, sizeof(base));
    }

    for (int q = 0; q < 60; ++q) {
      float query[6];
      const float reach = (q % 10 == 0) ? 40000.0f : frand(500.0f, 9000.0f);
      for (int a = 0; a < 3; ++a) {
        const float c = frand(-world, world) * (a == 1 ? 0.1f : 1.0f);
        query[a] = c - reach;
        query[a + 3] = c + reach;
      }
      if (q % 17 == 16 && boxes) {  // touch a box exactly
        const Box& b = box[rng() % boxes];
        query[0] = b.max[0];
        query[3 + 2] = b.min[2];
      }
      // the result list may already hold NPCs (the game passes an empty one)
      std::vector<void*> preset;
      if (q % 6 == 5)
        for (unsigned i = 0, n = rng() % 4; i < n; ++i)
          preset.push_back(reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000 + 0x10 * (rng() % npcs))));
      auto make_list = [&](void* head[2]) {
        head[0] = nullptr;
        head[1] = nullptr;
        for (std::size_t i = preset.size(); i-- > 0;) {
          void** n = static_cast<void**>(stub_alloc(nullptr));
          n[0] = preset[i];
          n[1] = head[1];
          head[1] = n;
        }
      };
      auto take_list = [&](void* head[2], std::vector<void*>& into) {
        for (void* n = head[1]; n;) {
          void* next = static_cast<void**>(n)[1];
          into.push_back(static_cast<void**>(n)[0]);
          ++frees;
          std::free(n);
          n = next;
        }
      };
      std::vector<int> stale(boxes), after_original(boxes), after_fix(boxes);
      for (unsigned i = 0; i < boxes; ++i) stale[i] = box[i].counter;

      void* list_a[2];
      make_list(list_a);
      const int r_original = original(&manager, query, list_a);
      std::vector<void*> expected;
      take_list(list_a, expected);
      for (unsigned i = 0; i < boxes; ++i) after_original[i] = box[i].counter;

      for (unsigned i = 0; i < boxes; ++i) box[i].counter = stale[i];  // same starting state
      void* list_b[2];
      make_list(list_b);
      CallInfo info;
      const int r_fix = collides_core(&manager, query, list_b, &test_alloc, test_work, info);
      std::vector<void*> got;
      take_list(list_b, got);
      for (unsigned i = 0; i < boxes; ++i) after_fix[i] = box[i].counter;

      ++compared;
      results_total += expected.size();
      if (!expected.empty()) ++nonempty;
      if (info.in_x > max_in_x) max_in_x = info.in_x;
      if (r_original != r_fix || expected != got || after_original != after_fix) {
        if (++failures <= 10)
          std::printf("MISMATCH round %d query %d: return %d/%d, results %zu/%zu %s, counters %s\n", round, q, r_original,
                      r_fix, expected.size(), got.size(), expected == got ? "same" : "DIFFERENT",
                      after_original == after_fix ? "same" : "DIFFERENT");
      }
    }
  }
  // PtrSet alone: growth from the smallest size, many generations, membership against a plain list
  {
    PtrSet set;
    unsigned long long set_checks = 0, set_failures = 0;
    for (int round = 0; round < 3000; ++round) {
      const unsigned n = rng() % 700;
      std::vector<void*> in;
      set.begin(round % 3 == 0 ? 0 : n);  // 0 = sized too small on purpose: insert has to grow
      for (unsigned i = 0; i < n; ++i) {
        void* p = reinterpret_cast<void*>(static_cast<std::uintptr_t>(8 * (1 + rng() % 2000)));
        const bool was = std::find(in.begin(), in.end(), p) != in.end();
        if (set.insert(p) == was) ++set_failures;
        if (!was) in.push_back(p);
      }
      for (unsigned i = 0; i < 300; ++i) {
        void* p = reinterpret_cast<void*>(static_cast<std::uintptr_t>(8 * (1 + rng() % 2000)));
        ++set_checks;
        if (set.contains(p) != (std::find(in.begin(), in.end(), p) != in.end())) ++set_failures;
      }
    }
    std::printf("pointer set: %llu membership checks, failures %llu\n", set_checks, set_failures);
    failures += set_failures;
  }
  std::printf("compared %llu queries, failures %llu; results %llu NPCs in %llu non-empty answers, largest x set %llu; "
              "allocs %llu frees %llu\n",
              compared, failures, results_total, nonempty, max_in_x, allocs, frees);
  const bool ok = failures == 0 && nonempty > 2000 && results_total > 50000 && allocs == frees;
  std::printf(ok ? "SELFTEST PASSED\n" : "SELFTEST FAILED\n");
  return ok ? 0 : 1;
}
