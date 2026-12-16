/* T1 Phase 2 probe shim: sys/ioctl.h declaration surface for MSVC ABI. */
#pragma once
int ioctl(int fd, int request, ...);