// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int environment_fd(void) {
  int fd = memfd_create("dmemcg-run environment", MFD_ALLOW_SEALING);
  if (fd < 0)
    return -1;
  for (char **entry = environ; *entry != NULL; entry++) {
    size_t length = strlen(*entry) + 1;
    size_t offset = 0;
    while (offset < length) {
      ssize_t written = write(fd, *entry + offset, length - offset);
      if (written < 0 && errno == EINTR)
        continue;
      if (written <= 0) {
        if (written == 0)
          errno = EIO;
        goto error;
      }
      offset += (size_t)written;
    }
  }
  if (fcntl(fd, F_ADD_SEALS, DMEMCG_ENV_SEALS) < 0)
    goto error;
  return fd;
error:;
  int saved_errno = errno;
  close(fd);
  errno = saved_errno;
  return -1;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: dmemcg-run COMMAND [ARGUMENT ...]\n");
    return EXIT_FAILURE;
  }

  unsigned int stdio = 0;
  for (int i = 0; i < 3; i++) {
    int flags = fcntl(i, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC) == 0)
      stdio |= 1U << (unsigned int)i;
  }

  int environment = environment_fd();
  if (environment < 0) {
    perror("dmemcg-run: cannot save command environment");
    return EXIT_FAILURE;
  }
  char **arguments = calloc((size_t)argc + 3, sizeof(*arguments));
  if (arguments == NULL) {
    perror("dmemcg-run: cannot prepare start helper");
    close(environment);
    return EXIT_FAILURE;
  }
  char fd_value[32], stdio_value[2];
  snprintf(fd_value, sizeof(fd_value), "%d", environment);
  snprintf(stdio_value, sizeof(stdio_value), "%u", stdio);
  arguments[0] = (char *)DMEMCG_HELPER;
  arguments[1] = fd_value;
  arguments[2] = stdio_value;
  memcpy(arguments + 3, argv + 1, (size_t)argc * sizeof(*argv));
  char *empty_environment[] = {NULL};
  execve(DMEMCG_HELPER, arguments, empty_environment);
  perror("dmemcg-run: cannot execute start helper");
  free(arguments);
  close(environment);
  return 127;
}
