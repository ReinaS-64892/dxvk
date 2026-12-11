// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace dxvk::gaze_control {

  // ABI v1. Little-endian, aligned, lock-free 32-bit words. See GAZE_CONTROL.md.
  enum Field : uint32_t {
    Enabled, R1, R2, FullArea, MidArea, Coarse, MinSize, Debug, Dot, DotRadius,
    Samples, Format, Width, Height, Fake, FlipY, SwapEyes, GainY, FixedY,
    FlipXL, FlipXR, FlipYL, FlipYR, FieldCount
  };

  constexpr uint32_t Magic = 0x31434644; // DFC1
  constexpr uint32_t Version = 1;
  constexpr uint32_t AutoCoarse = ~0u;
  struct alignas(4) Packet { uint32_t words[32]; };
  static_assert(sizeof(Packet) == 128);
  static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));

  inline float floatValue(uint32_t bits) {
    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
  }

  struct Settings {
    uint32_t mask = 0;
    std::array<uint32_t, FieldCount> values = {};

    bool operator==(const Settings& other) const {
      return mask == other.mask && values == other.values;
    }

    bool has(Field field) const { return (mask & (1u << field)) != 0; }
    uint32_t number(Field field, uint32_t fallback) const {
      return has(field) ? values[field] : fallback;
    }
    int32_t tri(Field field, int32_t fallback) const {
      if (!has(field)) return fallback;
      return values[field] == ~0u ? -1 : int32_t(values[field]);
    }
    float real(Field field, float fallback) const {
      return has(field) ? floatValue(values[field]) : fallback;
    }
  };

  inline bool valid(Field field, uint32_t word) {
    auto between = [word](float min, float max) {
      const float value = floatValue(word);
      return std::isfinite(value) && value >= min && value <= max;
    };
    switch (field) {
      case Enabled: case Debug: case Dot: case FlipY: case SwapEyes: return word <= 1u;
      case R1: case R2: return between(0.0f, 10.0f);
      case FullArea: case MidArea: return floatValue(word) == -1.0f || between(0.0f, 100.0f);
      case Coarse: return word == AutoCoarse || (word <= 10u && (word & 3u) <= 2u);
      case MinSize: case Width: case Height: return word <= 32768u;
      case DotRadius: return word >= 1u && word <= 1024u;
      case Samples: return word <= 64u && (word == 0u || (word & (word - 1u)) == 0u);
      case Format: return word <= 0x7fffffffu;
      case Fake: return word <= 5u;
      case GainY: return between(0.0f, 16.0f);
      case FixedY: return between(0.0f, 1.0f);
      case FlipXL: case FlipXR: case FlipYL: case FlipYR: return word <= 1u || word == ~0u;
      default: return false;
    }
  }

  inline bool snapshot(const Packet* packet, Settings& result) {
    auto load = [packet](unsigned index) {
      return __atomic_load_n(&packet->words[index], __ATOMIC_SEQ_CST);
    };
    const uint32_t seq = load(3);
    if (!seq || (seq & 1u) || load(0) != Magic || load(1) != Version || load(2) != sizeof(Packet))
      return false;
    Settings settings;
    settings.mask = load(4);
    if (settings.mask >> FieldCount) return false;
    for (uint32_t i = 0; i < FieldCount; i++) {
      const auto field = Field(i);
      if (!settings.has(field)) continue;
      settings.values[i] = load(5 + i);
      if (!valid(field, settings.values[i])) return false;
    }
    if (load(3) != seq || settings.has(Width) != settings.has(Height)
        || (settings.values[Width] == 0u) != (settings.values[Height] == 0u))
      return false;
    result = settings;
    return true;
  }
}
