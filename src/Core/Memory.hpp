#pragma once

#include <Windows.h>
#include <cstdint>
#include <vector>
#include <string>

namespace ME3Coop {

class Memory {
public:
    static uintptr_t GetModuleBase(const wchar_t* moduleName = nullptr);
    static uintptr_t PatternScan(uintptr_t moduleBase, const char* signature, const char* mask);
    static uintptr_t PatternScan(const char* signature, const char* mask);

    static bool PatchMemory(uintptr_t targetAddress, const uint8_t* patchBytes, size_t size);
    static bool NopMemory(uintptr_t targetAddress, size_t size);
};

} // namespace ME3Coop
