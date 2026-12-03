#pragma once
#ifdef __ANDROID__
#include <sys/syscall.h>
#include <unistd.h>
#ifndef getdents64
static inline ssize_t getdents64(int fd, void* dirp, size_t count) {
  return static_cast<ssize_t>(syscall(SYS_getdents64, fd, dirp, count));
}
#endif
#endif
