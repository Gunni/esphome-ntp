// Puts an object back to its default state in place. `*this = T{}` builds a stack temporary, which GCC 14 (RISC-V)
// and clang keep: a Source (~7 KB) on ESPHome's 8 KB loop stack crashed an ESP32-P4 at boot. tests/CMakeLists.txt
// holds every frame of the core under a limit.
#pragma once

#include <new>
#include <type_traits>

namespace esphome::ntp::core {

template<typename T> inline void reset_in_place(T *obj) {
  // Nothing to release, and assignable members only: the new object takes the old one's place (C++ [basic.life]).
  static_assert(std::is_trivially_destructible<T>::value, "reset_in_place: T must be trivially destructible");
  static_assert(std::is_default_constructible<T>::value, "reset_in_place: T must be default constructible");
  obj->~T();
  ::new (static_cast<void *>(obj)) T();
}

}  // namespace esphome::ntp::core
