#pragma once

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IOS && !TARGET_OS_MACCATALYST
#define HPK_PLATFORM_IOS 1
#else
#define HPK_PLATFORM_IOS 0
#endif
