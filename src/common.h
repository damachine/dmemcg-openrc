// SPDX-License-Identifier: MIT
#ifndef DMEMCG_OPENRC_COMMON_H
#define DMEMCG_OPENRC_COMMON_H

#define DMEMCG_CGROUP_ROOT "/sys/fs/cgroup"
/* The cgroup v2 hierarchy root has kernfs inode 1. */
#define DMEMCG_ROOT_INO 1
#define DMEMCG_DEFAULT_CGROUP DMEMCG_CGROUP_ROOT "/openrc.dmemcg-run"
#define DMEMCG_RUNTIME_DIR "/run/dmemcg-openrc"
#define DMEMCG_LOCK DMEMCG_RUNTIME_DIR "/lock"
#define DMEMCG_SOCKET DMEMCG_RUNTIME_DIR "/control.sock"
#define DMEMCG_HELPER "/usr/libexec/dmemcg-openrc/dmemcg-start"
#define DMEMCG_SOCKET_GROUP "video"
#define DMEMCG_ENV_SEALS (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)

#endif
