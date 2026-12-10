#include "Memory.hpp"
#include <Psapi.h>
#include <iostream>

namespace ME3Coop {

uintptr_t Memory::GetModuleBase(const wchar_t* moduleName) {
    return reinterpret_cast<uintptr_t>(GetModuleHandleW(moduleName));
}

uintptr_t Memory::PatternScan(uintptr_t moduleBase, const char* signature, const char* mask) {
    if (!moduleBase) return 0;

    MODULEINFO moduleInfo = {};
    if (!GetModuleInformation(GetCurrentProcess(), reinterpret_cast<HMODULE>(moduleBase), &moduleInfo, sizeof(MODULEINFO))) {
        return 0;
    }

    const auto* scanBytes = reinterpret_cast<const uint8_t*>(moduleBase);
    const size_t scanSize = moduleInfo.SizeOfImage;
    const size_t maskLength = strlen(mask);

    for (size_t i = 0; i < scanSize - maskLength; ++i) {
        bool found = true;
        for (size_t j = 0; j < maskLength; ++j) {
            if (mask[j] != '?' && signature[j] != static_cast<char>(scanBytes[i + j])) {
                found = false;
                break;
            }
        }
        if (found) {
            return moduleBase + i;
        }
    }
    return 0;
}

uintptr_t Memory::PatternScan(const char* signature, const char* mask) {
    return PatternScan(GetModuleBase(nullptr), signature, mask);
}

bool Memory::PatchMemory(uintptr_t targetAddress, const uint8_t* patchBytes, size_t size) {
    DWORD oldProtect;
    if (!VirtualProtect(reinterpret_cast<void*>(targetAddress), size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }

    memcpy(reinterpret_cast<void*>(targetAddress), patchBytes, size);
    VirtualProtect(reinterpret_cast<void*>(targetAddress), size, oldProtect, &oldProtect);
    return true;
}

bool Memory::NopMemory(uintptr_t targetAddress, size_t size) {
    std::vector<uint8_t> nops(size, 0x90);
    return PatchMemory(targetAddress, nops.data(), size);
}

} // namespace ME3Coop
