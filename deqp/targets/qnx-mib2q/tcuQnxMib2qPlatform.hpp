#ifndef tcuQnxMib2qPlatformH
#define tcuQnxMib2qPlatformH

/*-------------------------------------------------------------------------
 * QNX MIB2Q platform for dEQP (Audi HU / Adreno 320, Mesa Freedreno shim).
 *
 * Adapted from framework/platform/surfaceless/tcuSurfacelessPlatform.cpp
 * (Khronos / Android Open Source Project, Apache-2.0) with the Vulkan
 * platform parts removed so that a GLES-only dEQP build needs nothing but
 * libc + libEGL/libGLESv2 dlopen'ed at runtime. QNX Screen is not used:
 * all rendering is done to EGL pbuffers, which is what the dEQP-GLES2/3
 * conformance runner uses by default.
 *//*--------------------------------------------------------------------*/

#include "tcuDefs.hpp"

namespace tcu
{
class Platform;
}

tcu::Platform *createPlatform(void);

#endif // tcuQnxMib2qPlatformH
