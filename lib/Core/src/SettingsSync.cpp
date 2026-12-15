#include "SettingsSync.hpp"

#include <atomic>

namespace {
    std::atomic_flag settingsLock = ATOMIC_FLAG_INIT;
}

void SettingsSync::lock() {
    while (settingsLock.test_and_set(std::memory_order_acquire)) {
    }
}

void SettingsSync::unlock() {
    settingsLock.clear(std::memory_order_release);
}
