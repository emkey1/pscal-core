#ifndef PSCAL_GLES_H
#define PSCAL_GLES_H

// PSCAL_TARGET_IOS names the in-process runtime (vproc, virtual paths), which the Mac app
// shares with iOS. Which GL there is goes by the platform instead: OpenGL ES on iOS, desktop
// OpenGL on macOS.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(PSCAL_TARGET_IOS) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define PSCAL_USE_GLES 1
#endif

#endif // PSCAL_GLES_H
