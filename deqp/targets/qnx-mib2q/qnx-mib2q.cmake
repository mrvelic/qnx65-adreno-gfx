#-------------------------------------------------------------------------
# QNX MIB2Q (Audi HU, APQ8064 / Adreno 320) target for dEQP-GLES2/3.
#
# Links against the Mesa Freedreno A3xx driver (mesa-freedreno/), which
# provides libEGL.so.1 + libGLESv2.so.1 on target. Everything is loaded at
# runtime through dlopen() (GLES_ALLOW_DIRECT_LINK stays OFF), so nothing is
# linked against the GL libraries at build time.
#-------------------------------------------------------------------------

message("*** Using QNX MIB2Q (Freedreno A3xx) target")

set(DEQP_TARGET_NAME "QNX-MIB2Q")

# No link-time EGL/GLES libraries: EGL is dlopen'ed and the GLES entry points
# are dlopen'ed from DEQP_GLES2_LIBRARY_PATH. Note that under DE_OS_QNX
# eglw::DefaultLibrary::getLibraryFileName() returns null ("libEGL.so" is
# only returned for ANDROID/UNIX), so our platform file passes the name
# explicitly via DEQP_EGL_LIBRARY_PATH. Deploy libEGL.so -> libEGL.so.1 and
# libGLESv2.so -> libGLESv2.so.1 symlinks next to the binary, or point
# LD_LIBRARY_PATH at the Mesa build dir.
add_definitions(-DDEQP_GLES2_LIBRARY_PATH="libGLESv2.so")
add_definitions(-DDEQP_GLES3_LIBRARY_PATH="libGLESv2.so")
add_definitions(-DDEQP_EGL_LIBRARY_PATH="libEGL.so")

# Link-time EGL: framework/egl/egluUtil.cpp and our platform file contain raw
# egl* C calls (upstream's QNX target does the same), so -lEGL must appear on
# the executable link line. We link against the real Mesa shim; its SONAME is
# libEGL.so.1, so the binary carries DT_NEEDED libEGL.so.1 (matching the
# deployment), and the later dlopen("libEGL.so") resolves to the same loaded
# copy through the deployed libEGL.so symlink.
set(DEQP_MESA_LIB_DIR "/mesa-libs" CACHE PATH "Mesa Freedreno QNX libEGL/libGLESv2")
if (NOT EXISTS "${DEQP_MESA_LIB_DIR}/libEGL.so")
	message(FATAL_ERROR "DEQP_MESA_LIB_DIR=${DEQP_MESA_LIB_DIR} has no libEGL.so")
endif ()
link_directories("${DEQP_MESA_LIB_DIR}")
set(DEQP_EGL_LIBRARIES "-lEGL")
set(DEQP_GLES2_LIBRARIES "")
set(DEQP_GLES3_LIBRARIES "")

# Platform: QNX Screen window support is optional (only needed for
# --deqp-surface-type=window); the default pbuffer path needs no display
# server at all.
set(TCUTIL_PLATFORM_SRCS
	${CMAKE_CURRENT_LIST_DIR}/tcuQnxMib2qPlatform.cpp
	${CMAKE_CURRENT_LIST_DIR}/tcuQnxMib2qPlatform.hpp
	)
include_directories(${CMAKE_CURRENT_LIST_DIR})

# Mesa headers (EGL/, GLES2/, GLES3/, KHR/) from the Freedreno shim build:
# the QNX 6.5 sysroot ships neither EGL/egl.h nor GLES3/.
set(DEQP_MESA_INCLUDE_DIR "/mesa-include" CACHE PATH "Mesa EGL/GLES headers")
if (NOT EXISTS "${DEQP_MESA_INCLUDE_DIR}/EGL/egl.h")
	message(FATAL_ERROR "DEQP_MESA_INCLUDE_DIR=${DEQP_MESA_INCLUDE_DIR} has no EGL/egl.h")
endif ()
include_directories("${DEQP_MESA_INCLUDE_DIR}")

# Platform selection (see also the -DDE_OS/-DDE_CPU flags in the build
# script): framework/delibs/cmake/Defs.cmake is included BEFORE the target
# file (top-level CMakeLists.txt:33 vs :73) and has no QNX branch, so DE_OS
# and DE_CPU must be passed on the CMake command line; the upstream fix is a
# 2-line patch to Defs.cmake (elseif CMAKE_SYSTEM_NAME STREQUAL "QNX" + a
# DE_MAKE_ENV_BOOL("DE_OS" "QNX") entry). The delibs C sources (dethread unix
# backend, deProcess, deSocket, deFile, deClock, ...) however do support
# DE_OS_QNX explicitly, and every CMake consumer gate reads
# "if (DE_OS_IS_UNIX OR DE_OS_IS_QNX)". With DE_OS_QNX:
#   - dethread/deThreadUnix.c stops including <sys/syscall.h> (absent on QNX)
#   - deutil stops asking for -lrt/-ldl (do not exist on QNX)
#   - dethread stops asking for -lpthread (threads are in libc on QNX)
#   - -D_XOPEN_SOURCE=600 is still added (gated UNIX OR QNX)
set(DE_OS_IS_QNX ON)

# framework/platform/CMakeLists.txt:201 links EVERY platform build against
# vkutil/vkscutil (the Vulkan utility library from external/vulkancts, which
# a GLES-only checkout does not contain). This platform does not reference any
# vk:: symbol (tcu::Platform::getVulkanPlatform() throws by default), so
# satisfy those deps with empty interface libraries instead of pulling in the
# whole Vulkan CTS tree.
if (NOT TARGET vkutil)
	add_library(vkutil INTERFACE)
endif ()
if (NOT TARGET vkscutil)
	add_library(vkscutil INTERFACE)
endif ()

# -lsocket is required for the QNX socket layer. Keep empty stub archives
# for -lrt/-ldl/-lpthread so a DE_OS=DE_OS_UNIX configuration still links.
set(DEQP_QNX_STUB_LIBDIR "${PROJECT_BINARY_DIR}/qnx-stubs")
file(MAKE_DIRECTORY "${DEQP_QNX_STUB_LIBDIR}")
file(WRITE "${DEQP_QNX_STUB_LIBDIR}/qnx-stub.c" "typedef int deqpQnxStub;\n")
execute_process(
	COMMAND ${CMAKE_C_COMPILER} -c -o "${DEQP_QNX_STUB_LIBDIR}/qnx-stub.o" "${DEQP_QNX_STUB_LIBDIR}/qnx-stub.c"
	RESULT_VARIABLE _stubRes
	)
if (NOT _stubRes EQUAL 0)
	message(FATAL_ERROR "Failed to build QNX link stubs with ${CMAKE_C_COMPILER}")
endif ()
foreach(_lib rt dl pthread)
	execute_process(
		COMMAND ${CMAKE_AR} rc "${DEQP_QNX_STUB_LIBDIR}/lib${_lib}.a" "${DEQP_QNX_STUB_LIBDIR}/qnx-stub.o"
		COMMAND ${CMAKE_RANLIB} "${DEQP_QNX_STUB_LIBDIR}/lib${_lib}.a"
	)
endforeach()
link_directories("${DEQP_QNX_STUB_LIBDIR}")
if (CMAKE_SYSTEM_NAME STREQUAL "QNX")
	set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static-libstdc++ -static-libgcc -lsocket")
endif ()

