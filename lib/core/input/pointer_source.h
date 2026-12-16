#pragma once

#include <cstdint>

struct zwp_tablet_tool_v2;

struct PointerSource {
  enum class Kind : std::uint8_t { Mouse, Touch, Tablet };

  Kind kind = Kind::Mouse;
  const zwp_tablet_tool_v2* tool = nullptr;

  bool isMouse() const noexcept { return kind == Kind::Mouse; }
  bool isTouch() const noexcept { return kind == Kind::Touch; }
  bool operator==(const PointerSource&) const = default;
};
