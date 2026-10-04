# dmemcg-run

An OpenRC service and `dmemcg-run` launcher that place selected programs in a DMEM cgroup to help protect their VRAM under memory pressure.

See [A few notes](https://github.com/damachine/dmemcg-openrc/issues/1) for details.

## Requirements

- Unified cgroup v2 with DMEM enabled (Linux 6.15+; `dmem.peak` requires 7.3+)
- A GPU driver that registers at least one DMEM region (NVIDIA 615.71.09+ or AMDGPU; Linux 7.3+ recommended)
- OpenRC 0.62 or newer with its `cgroups` service and a writable unified hierarchy
- An unprivileged user in `video` whose session is in the cgroup v2 root or already in the service's cgroup

The GPU driver must register its regions before the service starts. Load it during
boot on systems that otherwise load it on demand, or start the service after the
driver is ready. Check `/sys/fs/cgroup/dmem.capacity` to see which regions are
available. The daemon enables `dmem` at the hierarchy root if needed.

## Build and install

```sh
make
sudo make install
```

If needed, add your user to `video`, then log in again:

```sh
sudo usermod -aG video "$USER"
```

The Gentoo ebuild in `packaging/gentoo` is intended for a local overlay.

The installation includes `/usr/libexec/dmemcg-openrc/dmemcg-start`, a setuid-root
helper owned by `root:video` with mode `4750`. It must be on a filesystem that
honors setuid. Launches from a session with `no_new_privs` fail.

To remove a manual installation:

```sh
sudo rc-service dmemcg-openrc stop
sudo rc-update del dmemcg-openrc default
sudo make uninstall
```

## Usage

Enable and start the service:

```sh
sudo rc-update add dmemcg-openrc default
sudo rc-service dmemcg-openrc start
```

Run any command through `dmemcg-run`. For example, place it directly before `%command%` in a Steam game's launch options:

```text
gamemoderun dmemcg-run %command%
```

Or run a command directly:

```sh
dmemcg-run blender
```

Show the processes and monitor the DMEM values:

```sh
xargs -r ps -fp < /sys/fs/cgroup/openrc.dmemcg-run/cgroup.procs
```

```sh
watch -n1 'cat /sys/fs/cgroup/openrc.dmemcg-run/dmem.low /sys/fs/cgroup/openrc.dmemcg-run/dmem.current'
```

## Security and lifecycle

The root daemon listens on a `root:video` Unix socket in a root-owned runtime
directory. It sends a directory handle for the shared cgroup. The setuid helper
authenticates the daemon's UID and writes only `0` to `cgroup.procs` to move
itself. The daemon accepts no PID, destination or command from the launcher.

The helper checks its membership in the kernel's cgroup files. A process in any
other non-root cgroup is refused because moving it to a shared sibling can
discard inherited limits, device policies or service tracking. This includes some
OpenRC login and desktop sessions, containers, and per-service or per-user
cgroups. Check `cat /proc/self/cgroup` from the session that will run the
launcher. `0::/` identifies the root on the host. A cgroup namespace can show a
different root.

Before reading the saved command environment or executing the command, the helper
closes its cgroup descriptors, sets its real, effective and saved IDs to the
caller's and clears its effective, permitted, inheritable and ambient
capabilities. The caller's supplementary groups, arguments and environment
carry over to the command. Root launches are refused.

All launched commands and their children share one cgroup. `dmem.low` sets
best-effort protection at each registered region's capacity. It is shared among
the commands and can be overridden by memory pressure. [Kernel DMEM documentation](https://docs.kernel.org/admin-guide/cgroup-v2.html#dmem)

OpenRC reports the service ready after the daemon has configured the cgroup and
opened its socket. If the driver registers new or changed regions, restart the
service to refresh protection. If the daemon exits unexpectedly, restart the
service to resume launches. On a clean stop, the daemon removes an empty group or
clears `dmem.low` in a busy group and leaves its programs running. A subsequent
start reuses the group identified by the daemon's trusted extended attribute.
An existing unmarked cgroup is refused.

## Upgrade from master

1. Stop the old service with `sudo rc-service dmemcg-openrc stop` before updating
   the binaries and init script.
2. Install this version and update any Steam options and scripts from `dmem-run`
   to `dmemcg-run`. For a manual installation, remove the old
   `/usr/bin/dmem-run` after switching its callers.
3. If you customized `/etc/conf.d/dmemcg-openrc`, switch to the new default
   `/sys/fs/cgroup/openrc.dmemcg-run` or choose a fresh direct child of the
   hierarchy root. An old `openrc.dmem-run` cgroup may remain until its programs
   exit. Remove the empty old group with `rmdir` if needed.
4. Start the service again. The existing `dmemcg-openrc` runlevel entry still
   applies. Existing programs keep their old cgroup membership until they exit.

## Inspiration

This is an independent OpenRC implementation inspired by the [SteamOS dmemcg booster](https://gitlab.steamos.cloud/holo/dmemcg-booster) and the foreground-booster work in [Jovian's kcgroups fork](https://github.com/Jovian-Experiments/kcgroups).
