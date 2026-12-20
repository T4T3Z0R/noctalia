#pragma once

#include "core/input/pointer_source.h"

#include <algorithm>
#include <vector>

// Mouse hover remains separate: it drives tooltips, accordion and dock zoom.
// Touch has one seat-owned identity; each tablet tool has its own identity.
class AutoHidePointerPresence {
public:
  void enter(PointerSource source) {
    if (!source.isMouse() && std::ranges::find(m_sources, source) == m_sources.end()) {
      m_sources.push_back(source);
    }
  }
  void leave(PointerSource source) { std::erase(m_sources, source); }
  void clear() { m_sources.clear(); }
  bool active() const noexcept { return !m_sources.empty(); }

private:
  std::vector<PointerSource> m_sources;
};
