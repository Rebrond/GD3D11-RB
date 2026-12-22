// Selftest of UnionFloorFix (included by plugin_g2a.cpp when FLOORFIX_SELFTEST is defined).
// Reference = what the game's floor does for a finite argument (disassembly of 0x007D3FCC /
// 0x007DA21D): control word 0x173F (round down), fld qword, frndint, fstp qword. floor_bits must
// give the same 64 bits for every finite input.
#include <random>

namespace {
std::uint64_t reference(std::uint64_t arg_bits, unsigned short control_word) {
  double x, r;
  std::memcpy(&x, &arg_bits, sizeof(x));
  unsigned short saved;
  __asm {
    fnstcw saved
    fldcw control_word
    fld qword ptr x
    frndint
    fstp qword ptr r
    fldcw saved
  }
  std::uint64_t out;
  std::memcpy(&out, &r, sizeof(out));
  return out;
}

unsigned long long checked = 0, failures = 0;

void check(std::uint64_t bits) {
  if (((bits >> 52) & 0x7FF) == 0x7FF) return;  // infinite / NaN: the plugin sends those to the original
  const std::uint64_t f_ref = reference(bits, 0x173F), f = floor_bits(bits);
  ++checked;
  if (f != f_ref) {
    if (++failures <= 20) std::printf("MISMATCH %016llX: floor %016llX (reference %016llX)\n", bits, f, f_ref);
  }
}
}  // namespace

int main() {
  // every exponent, both signs, a set of fraction patterns around every boundary
  const std::uint64_t fractions[] = {0, 1, 2, 3, 0x8000000000000ull, 0x7FFFFFFFFFFFFull, 0x8000000000001ull,
                                     0xFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFEull, 0x5555555555555ull, 0xAAAAAAAAAAAAAull};
  for (std::uint64_t sign = 0; sign < 2; ++sign)
    for (std::uint64_t e = 0; e < 0x7FF; ++e) {
      for (std::uint64_t f : fractions) check((sign << 63) | (e << 52) | f);
      for (unsigned bit = 0; bit < 52; ++bit) {  // single bits and runs of bits at every position
        check((sign << 63) | (e << 52) | (1ull << bit));
        check((sign << 63) | (e << 52) | ((1ull << bit) - 1));
        check((sign << 63) | (e << 52) | (0xFFFFFFFFFFFFFull & ~((1ull << bit) - 1)));
      }
    }
  // values the game really uses: small numbers with fractions, integers, halves
  for (int i = -200000; i <= 200000; ++i) {
    for (double scale : {1.0, 0.5, 0.25, 0.1, 0.001, 1.0 / 3.0, 7.7, 1024.0}) {
      const double x = i * scale;
      std::uint64_t b;
      std::memcpy(&b, &x, sizeof(b));
      check(b);
      const float xf = static_cast<float>(x);  // the game passes floats widened to double
      const double xd = xf;
      std::memcpy(&b, &xd, sizeof(b));
      check(b);
    }
  }
  // random bit patterns
  std::mt19937_64 rng(20261112);
  for (int i = 0; i < 20000000; ++i) check(rng());
  // random values near integers of every magnitude
  for (int i = 0; i < 5000000; ++i) {
    const std::uint64_t b = rng();
    const std::uint64_t e = 1023 + (b % 54);
    const std::uint64_t frac = (rng() & 0xFFFFFFFFFFFFFull) & ~((1ull << (rng() % 53)) - 1);
    check(((b >> 63) << 63) | (e << 52) | frac);
  }
  std::printf("checked %llu results, failures %llu\n", checked, failures);
  const bool ok = failures == 0 && checked > 30000000;
  std::printf(ok ? "SELFTEST PASSED\n" : "SELFTEST FAILED\n");
  return ok ? 0 : 1;
}
