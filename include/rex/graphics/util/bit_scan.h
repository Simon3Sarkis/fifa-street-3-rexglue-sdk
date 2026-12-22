#pragma once
/**
 * Bit scans for the code that runs per draw. rex::bit_scan_forward (rex/math.h) lives in the runtime library, so each
 * call goes through the import table and can't be inlined: a few percent of the GPU command thread.
 */
#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace rex::graphics {

// Index of the lowest set bit; false (and the bit count in *index) if there is none.
template <typename T>
inline bool ScanLowestBit(T value, uint32_t* index) {
  *index = uint32_t(std::countr_zero(std::make_unsigned_t<T>(value)));
  return value != 0;
}

// Packs the float4 constants set in a 256-bit map one after another, whole runs at a time: shaders use long runs (bone
// matrices), and a copy per constant was 17 % of the command thread in GRAW.
inline void PackFloatConstants(uint8_t* destination, const uint64_t* map, const void* constants) {
  constexpr size_t kConstantSize = sizeof(float) * 4;
  const uint8_t* source = static_cast<const uint8_t*>(constants);
  for (uint32_t i = 0; i < 4; ++i, source += 64 * kConstantSize) {
    uint64_t bits = map[i];
    while (bits) {
      const uint32_t first = uint32_t(std::countr_zero(bits));
      const uint32_t count = uint32_t(std::countr_one(bits >> first));
      std::memcpy(destination, source + first * kConstantSize, count * kConstantSize);
      destination += count * kConstantSize;
      bits &= count == 64 ? 0 : ~(((uint64_t(1) << count) - 1) << first);
    }
  }
}

}  // namespace rex::graphics
