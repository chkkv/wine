/* Wine shared-user-data address for host and PE builds. */
#ifndef __WINE_KUSER_SHARED_DATA_H
#define __WINE_KUSER_SHARED_DATA_H

#ifdef __APPLE__
# include <TargetConditionals.h>
#endif

#if defined(__WINE_IOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
/* ARM64 iOS requires a 4 GiB PAGEZERO. Keep the shared page above it. */
# define WINE_KUSER_SHARED_DATA_ADDRESS 0x17ffe0000ULL
#else
# define WINE_KUSER_SHARED_DATA_ADDRESS 0x7ffe0000
#endif

#endif
