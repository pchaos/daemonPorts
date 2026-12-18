# Litecore: pure-C single-thread poll daemon for constrained devices

Status: accepted

Gatekeeper targets embedded devices (e.g. ZTE ZX297520 portable WiFi with as little as ~2MB free RAM). The standard C++ build costs ~377KB binary and ~4.2MB RSS. To fit those devices we ship a separate `gatekeeper-lite` binary implemented in pure C99 under `src/lite/`, linked against musl (static) or glibc (dynamic) for ARMv7, with acceptance thresholds: idle RSS ≤ 512KB, one-connection RSS ≤ 1MB, static ARMv7 binary ≤ 150KB.

Litecore deliberately drops everything outside the simple-mode lifecycle: control port, `/reload`, `/run`, `/port/stop`, mixed/hold_port, proxy (SOCKS5), `stop_command`/external-occupant reclamation, TCP connection monitor, system monitor and eviction, wait-page JS refresh controls (`/__set_refresh`). Configuration stays compatible: the same JSON schema is accepted, unsupported fields are ignored with a warning, and `-` reads stdin.

Considered options:
- **Trim the existing C++ code**: rejected; `libstdc++` linkage alone breaks both the static-musl ≤150KB target and the dynamic-glibc no-dependency goal, and per-port threads cost ~1MB of stacks.
- **Per-port threads**: rejected; replaced by a single `poll()` loop with 1s-bounded timers, since port takeover is only active until the first client arrives.
- **NETLINK_INET_DIAG idle monitor**: rejected; replaced by `/proc/net/tcp{,6}` sampling every 30s counting non-LISTEN, non-TIME_WAIT/CLOSE entries.
- **Keep control port**: rejected; a management plane is not worth a thread, HTTP parser and auth surface on a 2MB device.

Consequences:
- Backends are direct children launched shell-free (`execvp`, `VAR=val` prefix supported); SIGTERM then SIGKILL after 10s. Daemonizing backends that exit their parent are treated as gone.
- Runtime configuration changes require restarting the process via the device init script.
