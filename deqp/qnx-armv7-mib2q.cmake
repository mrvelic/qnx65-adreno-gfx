# QNX 6.5 armv7 toolchain + the cross-built zlib/libpng staging dir.
include("/opt/qnx-cross/qnx-armv7.cmake")
list(APPEND CMAKE_FIND_ROOT_PATH "/work/stage")
set(CMAKE_PREFIX_PATH "/work/stage")
