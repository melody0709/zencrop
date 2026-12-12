#pragma once

#include <windows.h>
#include <algorithm>

inline int ResolveOcrCpuThreads(int requested, DWORD logicalProcessors) {
    const int cap = logicalProcessors == 0 ? 16 : static_cast<int>((std::min)(logicalProcessors, 16UL));
    return (std::clamp)(requested, 1, cap);
}

inline int ResolveOcrCpuThreads(int requested) {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    return ResolveOcrCpuThreads(requested, info.dwNumberOfProcessors);
}
