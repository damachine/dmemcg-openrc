// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/magic.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <syslog.h>
#include <unistd.h>

#define OWNER_ATTR "trusted.dmemcg-openrc"

static int write_value(int fd, const char *value, size_t length) {
  ssize_t written;
  do {
    written = write(fd, value, length);
  } while (written < 0 && errno == EINTR);
  if (written < 0)
    return -1;
  if ((size_t)written != length) {
    errno = EIO;
    return -1;
  }
  return 0;
}

static FILE *open_input(int directory, const char *name) {
  int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return NULL;
  FILE *stream = fdopen(fd, "r");
  if (stream == NULL) {
    int error = errno;
    close(fd);
    errno = error;
  }
  return stream;
}

static int update_regions(int root, int group, bool reset) {
  FILE *input = open_input(reset ? group : root, reset ? "dmem.low" : "dmem.capacity");
  if (input == NULL)
    return reset && errno == ENOENT ? 0 : -1;
  int low = openat(group, "dmem.low", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
  if (low < 0) {
    int error = errno;
    fclose(input);
    errno = error;
    return reset && error == ENOENT ? 0 : -1;
  }

  char *line = NULL;
  size_t size = 0;
  bool found = false;
  int error = 0;
  ssize_t length;
  while ((length = getline(&line, &size, input)) >= 0) {
    char *value = strchr(line, ' ');
    if (value == NULL || strlen(value) < 3 || line[length - 1] != '\n') {
      error = EPROTO;
      break;
    }
    found = true;
    if (reset) {
      memcpy(value + 1, "0\n", 2);
      length = value - line + 3;
    }
    if (write_value(low, line, (size_t)length) < 0) {
      error = errno;
      *value = '\0';
      syslog(LOG_WARNING, "cannot set dmem.low for %s: %s", line, strerror(error));
      if (!reset)
        break;
    }
  }
  if (!feof(input) && error == 0)
    error = errno != 0 ? errno : EIO;
  if (!reset && !found && error == 0)
    error = ENODEV;
  free(line);
  if (fclose(input) < 0 && error == 0)
    error = errno;
  if (close(low) < 0 && error == 0)
    error = errno;
  errno = error;
  return error == 0 ? 0 : -1;
}

static int configure_regions(int root, int group, bool reset) {
  int result = update_regions(root, group, reset);
  /* A driver can unregister a region while we apply the kernel's listing. */
  if (result < 0 && (errno == EINVAL || errno == ENODEV))
    result = update_regions(root, group, reset);
  return result;
}

static int check_owner(int directory, const char *name, mode_t type) {
  struct stat status;
  if (fstatat(directory, name, &status, AT_SYMLINK_NOFOLLOW) < 0)
    return -1;
  if ((status.st_mode & S_IFMT) != type || status.st_uid != 0 ||
      (status.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

static int acquire_instance_lock(void) {
  if (mkdir(DMEMCG_RUNTIME_DIR, 0755) < 0 && errno != EEXIST)
    return -1;
  if (check_owner(AT_FDCWD, DMEMCG_RUNTIME_DIR, S_IFDIR) < 0)
    return -1;
  int fd = open(DMEMCG_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0)
    return -1;
  if (check_owner(AT_FDCWD, DMEMCG_LOCK, S_IFREG) < 0 ||
      flock(fd, LOCK_EX | LOCK_NB) < 0) {
    int error = errno;
    close(fd);
    errno = error;
    return -1;
  }
  return fd;
}

static int open_cgroup_root(void) {
  int root = open(DMEMCG_CGROUP_ROOT, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (root < 0)
    return -1;
  struct stat status;
  struct statfs filesystem;
  if (fstat(root, &status) < 0 || fstatfs(root, &filesystem) < 0)
    goto error;
  if (filesystem.f_type != CGROUP2_SUPER_MAGIC || status.st_ino != DMEMCG_ROOT_INO) {
    errno = EINVAL;
    goto error;
  }
  return root;
error:;
  int saved_errno = errno;
  close(root);
  errno = saved_errno;
  return -1;
}

static int enable_dmem(int root) {
  static const char value[] = "+dmem\n";
  int fd = openat(root, "cgroup.subtree_control", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return -1;
  int result = write_value(fd, value, sizeof(value) - 1);
  int error = errno;
  if (close(fd) < 0 && result == 0)
    return -1;
  errno = error;
  return result;
}

static int check_leaf(int group) {
  FILE *controllers = open_input(group, "cgroup.subtree_control");
  if (controllers == NULL)
    return -1;
  char controller[64];
  int read_result = fscanf(controllers, "%63s", controller);
  int read_error = ferror(controllers) ? errno : 0;
  fclose(controllers);
  if (read_result == 1 || read_error != 0) {
    errno = read_error != 0 ? read_error : EBUSY;
    return -1;
  }
  FILE *input = open_input(group, "cgroup.stat");
  if (input == NULL)
    return -1;
  unsigned long count;
  char name[64];
  while (fscanf(input, "%63s %lu", name, &count) == 2) {
    if (strcmp(name, "nr_descendants") == 0) {
      fclose(input);
      if (count == 0)
        return 0;
      errno = ENOTEMPTY;
      return -1;
    }
  }
  int error = ferror(input) ? errno : EPROTO;
  fclose(input);
  errno = error;
  return -1;
}

static int prepare_cgroup(int root, const char *name, bool *created) {
  static const char owner[] = "1";
  if (mkdirat(root, name, 0755) == 0)
    *created = true;
  else if (errno != EEXIST)
    return -1;

  if (check_owner(root, name, S_IFDIR) < 0)
    return -1;
  int group = openat(root, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (group < 0)
    return -1;
  if (*created) {
    if (fsetxattr(group, OWNER_ATTR, owner, sizeof(owner), XATTR_CREATE) < 0)
      goto error;
  } else {
    char marker[sizeof(owner)];
    ssize_t length = fgetxattr(group, OWNER_ATTR, marker, sizeof(marker));
    if (length < 0)
      goto error;
    if (length != (ssize_t)sizeof(owner) || memcmp(marker, owner, sizeof(owner)) != 0) {
      errno = EPERM;
      goto error;
    }
  }

  if (check_leaf(group) < 0 ||
      check_owner(group, "cgroup.procs", S_IFREG) < 0 ||
      check_owner(group, "dmem.low", S_IFREG) < 0)
    goto error;
  return group;
error:;
  int saved_errno = errno;
  close(group);
  errno = saved_errno;
  return -1;
}

static int cleanup_cgroup(int root, const char *name, int group) {
  struct stat current, opened;
  if (fstatat(root, name, &current, AT_SYMLINK_NOFOLLOW) < 0)
    return errno == ENOENT ? 0 : -1;
  if (fstat(group, &opened) < 0)
    return -1;
  if (current.st_dev != opened.st_dev || current.st_ino != opened.st_ino) {
    errno = ESTALE;
    return -1;
  }
  if (unlinkat(root, name, AT_REMOVEDIR) == 0 || errno == ENOENT)
    return 0;
  if (errno != EBUSY && errno != ENOTEMPTY)
    return -1;
  syslog(LOG_NOTICE, "cgroup %s remains because it is not empty", name);
  return configure_regions(root, group, true);
}

static int create_listener(gid_t gid) {
  struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = DMEMCG_SOCKET};
  struct stat status;
  if (lstat(DMEMCG_SOCKET, &status) == 0) {
    if (!S_ISSOCK(status.st_mode) || status.st_uid != 0) {
      errno = EPERM;
      return -1;
    }
    if (unlink(DMEMCG_SOCKET) < 0)
      return -1;
  } else if (errno != ENOENT) {
    return -1;
  }
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0)
    return -1;
  mode_t mask = umask(0077);
  int result = bind(fd, (const struct sockaddr *)&address, sizeof(address));
  umask(mask);
  if (result < 0 || chown(DMEMCG_SOCKET, 0, gid) < 0 ||
      chmod(DMEMCG_SOCKET, 0660) < 0 || listen(fd, 16) < 0) {
    int error = errno;
    if (result == 0 && unlink(DMEMCG_SOCKET) < 0)
      syslog(LOG_WARNING, "cannot remove incomplete control socket: %m");
    close(fd);
    errno = error;
    return -1;
  }
  return fd;
}

static void send_group(int client, int group) {
  char reply = 'O';
  struct iovec vector = {.iov_base = &reply, .iov_len = sizeof(reply)};
  union {
    struct cmsghdr alignment;
    char bytes[CMSG_SPACE(sizeof(group))];
  } control = {0};
  struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                          .msg_control = control.bytes,
                          .msg_controllen = sizeof(control.bytes)};
  struct cmsghdr *header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(group));
  memcpy(CMSG_DATA(header), &group, sizeof(group));
  if (sendmsg(client, &message, MSG_NOSIGNAL) < 0)
    syslog(LOG_WARNING, "cannot send cgroup handle: %m");
}

static int serve(int listener, int stop_fd, int group) {
  struct pollfd descriptors[] = {{.fd = listener, .events = POLLIN},
                                 {.fd = stop_fd, .events = POLLIN}};
  for (;;) {
    if (poll(descriptors, 2, -1) < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if ((descriptors[1].revents & POLLIN) != 0)
      return 0;
    if (((descriptors[0].revents | descriptors[1].revents) &
         (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      errno = EIO;
      return -1;
    }
    if ((descriptors[0].revents & POLLIN) != 0) {
      int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (client < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED)
          continue;
        return -1;
      }
      send_group(client, group);
      close(client);
    }
  }
}

int main(int argc, char **argv) {
  const char *base = DMEMCG_DEFAULT_CGROUP;
  bool notify = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--cgroup") == 0 && i + 1 < argc)
      base = argv[++i];
    else if (strcmp(argv[i], "--notify") == 0)
      notify = true;
    else {
      fprintf(stderr, "Usage: dmemcg-openrcd [--cgroup PATH] [--notify]\n");
      return EXIT_FAILURE;
    }
  }
  const char prefix[] = DMEMCG_CGROUP_ROOT "/";
  const char *name = strrchr(base, '/');
  if (strncmp(base, prefix, sizeof(prefix) - 1) != 0 ||
      name != base + sizeof(prefix) - 2 || name[1] == '\0' ||
      strcmp(name + 1, ".") == 0 || strcmp(name + 1, "..") == 0) {
    fprintf(stderr, "dmemcg-openrcd: cgroup must be a direct child of %s\n",
            DMEMCG_CGROUP_ROOT);
    return EXIT_FAILURE;
  }
  name++;
  if (geteuid() != 0) {
    fprintf(stderr, "dmemcg-openrcd must run as root\n");
    return EXIT_FAILURE;
  }

  /* Keep the readiness descriptor reserved before opening any other files. */
  if (notify && fcntl(3, F_GETFD) < 0) {
    perror("dmemcg-openrcd: missing OpenRC readiness descriptor");
    return EXIT_FAILURE;
  }
  openlog("dmemcg-openrcd", LOG_PID | LOG_PERROR, LOG_DAEMON);
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  if (sigprocmask(SIG_BLOCK, &signals, NULL) < 0) {
    syslog(LOG_ERR, "cannot block stop signals: %m");
    return EXIT_FAILURE;
  }
  int stop_fd = signalfd(-1, &signals, SFD_CLOEXEC);
  if (stop_fd < 0) {
    syslog(LOG_ERR, "cannot receive stop signals: %m");
    return EXIT_FAILURE;
  }
  const struct group *socket_group = getgrnam(DMEMCG_SOCKET_GROUP);
  if (socket_group == NULL) {
    syslog(LOG_ERR, "required group %s does not exist", DMEMCG_SOCKET_GROUP);
    return EXIT_FAILURE;
  }
  int lock = acquire_instance_lock();
  if (lock < 0) {
    syslog(LOG_ERR, "cannot acquire instance lock: %m");
    return EXIT_FAILURE;
  }
  int root = open_cgroup_root();
  if (root < 0) {
    syslog(LOG_ERR, "cannot open the unified cgroup root: %m");
    return EXIT_FAILURE;
  }

  bool created = false;
  bool ready = false;
  int group = -1;
  int handle = -1;
  int listener = -1;
  int result = EXIT_FAILURE;
  if (enable_dmem(root) < 0) {
    syslog(LOG_ERR, "cannot enable the dmem controller: %m");
    goto cleanup;
  }
  group = prepare_cgroup(root, name, &created);
  if (group < 0) {
    syslog(LOG_ERR, "cannot prepare cgroup %s (existing groups must belong to this service): %m", base);
    goto cleanup;
  }
  if (configure_regions(root, group, false) < 0) {
    syslog(LOG_ERR, "cannot configure dmem.low in %s: %m", base);
    goto cleanup;
  }
  handle = openat(group, ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (handle < 0) {
    syslog(LOG_ERR, "cannot obtain cgroup handle: %m");
    goto cleanup;
  }
  listener = create_listener(socket_group->gr_gid);
  if (listener < 0) {
    syslog(LOG_ERR, "cannot create control socket: %m");
    goto cleanup;
  }
  if (notify) {
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || write_value(3, "\n", 1) < 0) {
      syslog(LOG_ERR, "cannot notify OpenRC: %m");
      goto cleanup;
    }
    close(3);
  }
  ready = true;
  if (serve(listener, stop_fd, handle) == 0)
    result = EXIT_SUCCESS;
  else
    syslog(LOG_ERR, "control socket failed: %m");

cleanup:
  if (listener >= 0) {
    close(listener);
    if (unlink(DMEMCG_SOCKET) < 0 && errno != ENOENT) {
      syslog(LOG_WARNING, "cannot remove control socket: %m");
      result = EXIT_FAILURE;
    }
  }
  if ((ready || created) &&
      (group >= 0 ? cleanup_cgroup(root, name, group) :
                    unlinkat(root, name, AT_REMOVEDIR)) < 0) {
    syslog(LOG_WARNING, "cannot clean up cgroup %s: %m", base);
    result = EXIT_FAILURE;
  }
  if (handle >= 0)
    close(handle);
  if (group >= 0)
    close(group);
  close(root);
  close(lock);
  close(stop_fd);
  return result;
}
