#pragma once

// Build-time switches for optional diagnostics. CMake defines these as 0/1
// for every target in the ULRE build; defaults keep external consumers
// compatible when they do not use the project CMake configuration.
#ifndef ULRE_ENABLE_DEBUG_BRIDGE
#define ULRE_ENABLE_DEBUG_BRIDGE 1
#endif

#ifndef ULRE_ENABLE_PROFILING
#define ULRE_ENABLE_PROFILING 1
#endif

#ifndef ULRE_ENABLE_DEBUG_VIEW
#define ULRE_ENABLE_DEBUG_VIEW 1
#endif
