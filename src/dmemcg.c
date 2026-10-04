// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static int fail(const char *operation) {
  if (errno == ETIMEDOUT)
    fprintf(stderr, "dmemcg-run: timed out contacting dmemcg-openrcd\n");
  else
    fprintf(stderr, "dmemcg-run: %s: %s\n", operation, strerror(errno));
  return EXIT_FAILURE;
}

static int parse_number(const char *text, long maximum, long *value) {
  char *end;
  errno = 0;
  long number = strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || number < 0 ||
      number > maximum) {
    errno = EINVAL;
    return -1;
  }
  *value = number;
  return 0;
}

static int receive_group(int *group) {
  struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = DMEMCG_SOCKET};
  const struct timeval timeout = {.tv_sec = 5};
  struct ucred peer;
  socklen_t length = sizeof(peer);
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0 ||
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
      connect(fd, (const struct sockaddr *)&address, sizeof(address)) < 0 ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0)
    goto error;
  if (length != sizeof(peer) || peer.uid != 0) {
    errno = EPERM;
    goto error;
  }

  char reply;
  struct iovec vector = {.iov_base = &reply, .iov_len = sizeof(reply)};
  union {
    struct cmsghdr alignment;
    char bytes[CMSG_SPACE(sizeof(int))];
  } control;
  struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                          .msg_control = control.bytes,
                          .msg_controllen = sizeof(control.bytes)};
  ssize_t received;
  do {
    received = recvmsg(fd, &message, MSG_CMSG_CLOEXEC);
  } while (received < 0 && errno == EINTR);
  if (received < 0)
    goto error;
  struct cmsghdr *header = CMSG_FIRSTHDR(&message);
  if (received != 1 || reply != 'O' ||
      (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 || header == NULL ||
      header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
      header->cmsg_len != CMSG_LEN(sizeof(int)) ||
      CMSG_NXTHDR(&message, header) != NULL) {
    errno = EPROTO;
    goto error;
  }
  memcpy(group, CMSG_DATA(header), sizeof(*group));
  close(fd);
  return 0;
error:;
  int saved_errno = errno;
  close(fd);
  errno = saved_errno == EAGAIN ? ETIMEDOUT : saved_errno;
  return -1;
}

static int contains_self(int group, const char *path) {
  int fd = openat(group, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return -1;
  FILE *stream = fdopen(fd, "r");
  if (stream == NULL) {
    int error = errno;
    close(fd);
    errno = error;
    return -1;
  }
  long self = (long)getpid();
  long pid;
  int result = 0;
  while (fscanf(stream, "%ld", &pid) == 1) {
    if (pid == self) {
      result = 1;
      break;
    }
  }
  if (ferror(stream))
    result = -1;
  int error = errno;
  fclose(stream);
  errno = error;
  return result;
}

static int join_group(int group) {
  struct stat status;
  struct statfs filesystem;
  if (fstat(group, &status) < 0 || fstatfs(group, &filesystem) < 0)
    return -1;
  if (!S_ISDIR(status.st_mode) || status.st_uid != 0 ||
      (status.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
      filesystem.f_type != CGROUP2_SUPER_MAGIC) {
    errno = EPERM;
    return -1;
  }

  int member = contains_self(group, "cgroup.procs");
  if (member != 0)
    return member < 0 ? -1 : 0;
  /* A move from a non-root cgroup could discard its resource restrictions. */
  int parent = openat(group, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (parent < 0)
    return -1;
  struct stat source;
  if (fstat(parent, &source) < 0)
    member = -1;
  else if (source.st_dev != status.st_dev || source.st_ino != DMEMCG_ROOT_INO)
    member = 0;
  else
    member = contains_self(parent, "cgroup.procs");
  int source_error = errno;
  close(parent);
  if (member <= 0) {
    errno = member == 0 ? EXDEV : source_error;
    return -1;
  }

  int procs = openat(group, "cgroup.procs", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
  if (procs < 0)
    return -1;
  ssize_t written;
  do {
    written = write(procs, "0\n", 2);
  } while (written < 0 && errno == EINTR);
  int error = errno;
  if (close(procs) < 0 && written == 2)
    return -1;
  if (written != 2) {
    errno = written < 0 ? error : EIO;
    return -1;
  }
  return 0;
}

static int drop_privileges(uid_t uid, gid_t gid) {
  struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct data[2] = {{0}, {0}};
  /* Supplementary groups belong to the caller. Clearing the permitted and
     inheritable sets also clears ambient capabilities. */
  if (setresgid(gid, gid, gid) < 0 || setresuid(uid, uid, uid) < 0 ||
      syscall(SYS_capset, &header, data) < 0)
    return -1;
  return 0;
}

/* Environment bytes are interpreted only after permanent privilege removal. */
static char **restore_environment(int fd, size_t size) {
  if (size == 0)
    return calloc(1, sizeof(char *));
  char *bytes = malloc(size + 1);
  if (bytes == NULL)
    return NULL;
  size_t offset = 0;
  while (offset < size) {
    ssize_t length = pread(fd, bytes + offset, size - offset, (off_t)offset);
    if (length < 0 && errno == EINTR)
      continue;
    if (length <= 0) {
      int error = length < 0 ? errno : EIO;
      free(bytes);
      errno = error;
      return NULL;
    }
    offset += (size_t)length;
  }
  bytes[size] = '\0';
  if (bytes[size - 1] != '\0') {
    free(bytes);
    errno = EINVAL;
    return NULL;
  }
  size_t count = 0;
  for (size_t i = 0; i < size; i++)
    if (bytes[i] == '\0')
      count++;
  char **entries = calloc(count + 1, sizeof(*entries));
  if (entries == NULL) {
    free(bytes);
    return NULL;
  }
  entries[0] = bytes;
  count = 1;
  for (size_t i = 0; i + 1 < size; i++)
    if (bytes[i] == '\0')
      entries[count++] = bytes + i + 1;
  /* Both allocations remain owned by the process until exec or exit. */
  return entries;
}

int main(int argc, char **argv) {
  uid_t uid = getuid();
  gid_t gid = getgid();
  if (argc < 4 || uid == 0 || geteuid() != 0) {
    errno = EPERM;
    return fail("start helper requires its installed setuid permissions");
  }
  long fd, stdio;
  if (parse_number(argv[1], INT_MAX, &fd) < 0 ||
      parse_number(argv[2], 7, &stdio) < 0)
    return fail("invalid start helper arguments");
  int environment = (int)fd;
  struct stat status;
  int seals = fcntl(environment, F_GET_SEALS);
  long maximum = sysconf(_SC_ARG_MAX);
  if (seals < 0 || fstat(environment, &status) < 0)
    return fail("cannot inspect saved environment");
  if ((seals & DMEMCG_ENV_SEALS) != DMEMCG_ENV_SEALS ||
      !S_ISREG(status.st_mode) || status.st_size < 0 ||
      maximum <= 0 || status.st_size > maximum) {
    errno = EINVAL;
    return fail("invalid saved environment");
  }
  if (fcntl(environment, F_SETFD, FD_CLOEXEC) < 0)
    return fail("cannot secure saved environment descriptor");

  int group;
  if (receive_group(&group) < 0)
    return fail("cannot receive protected cgroup from dmemcg-openrcd");
  if (join_group(group) < 0) {
    if (errno == EXDEV) {
      fprintf(stderr, "dmemcg-run: refusing to leave the current cgroup and discard its resource restrictions\n");
      return EXIT_FAILURE;
    }
    return fail("cannot join protected cgroup");
  }
  close(group);
  if (drop_privileges(uid, gid) < 0)
    return fail("cannot permanently drop start privileges");

  char **saved = restore_environment(environment, (size_t)status.st_size);
  if (saved == NULL)
    return fail("cannot restore command environment");
  close(environment);
  for (int i = 0; i < 3; i++)
    if (((unsigned long)stdio & (1UL << (unsigned int)i)) == 0)
      close(i);
  environ = saved;
  execvp(argv[3], &argv[3]);
  fprintf(stderr, "dmemcg-run: cannot execute %s: %s\n", argv[3], strerror(errno));
  return 127;
}
