# Portability — layers, and what each needs from the host

Status: **direction.** The goal and the layer model are how the code should
be organised; "As built" says what it does today. Nothing here changes
behaviour by itself.

## Goal

Run on the widest range of old, embedded and $5 Linux devices, and later on
platforms that bring their own sandbox (Android first). Two consequences:

- **The floor is low and explicit.** The least a device must offer is a
  kernel, a filesystem and a route to an LLM endpoint. On that floor cclaw is
  still an agent: the loop, SQLite, self-reconfiguration, and JavaScript.
- **Capability is added in layers, never assumed.** A device that lacks what
  a layer needs loses that layer and nothing below it. `cclaw --doctor` says
  which layers are in force and what the missing one needs.

Two ways to get a binary, both supported on purpose:

- **Release binary** — static musl with curl and TLS inside
  ([static-build.md](static-build.md)). No libc or libcurl floor; the kernel is
  the only "how old" number left. This is the portability vehicle.
- **Source build** — `make` against the host libc and system libcurl, for
  developers and for targets we do not build for.

## The layers

| # | Layer | What it is | Needs from the host |
|---|---|---|---|
| 1 | **Core** | Agent loop, SQLite, config and self-reconfiguration, LLM requests | Kernel, filesystem, a CA bundle for HTTPS |
| 2 | **Mediated tools** | File tools, JavaScript (`js_eval`, extension tools such as `web_fetch`) | Nothing: cclaw's own code is the only thing acting, so cclaw's own code can enforce the policy |
| 3 | **Sandbox** | A boundary imposed from outside on code cclaw cannot inspect | A backend: Linux namespaces/Landlock/seccomp today; a platform sandbox (Android app sandbox) or none elsewhere |
| 4 | **Shell** | Arbitrary programs (`shell_exec`) | Layer 3, or the operator's explicit opt-out (sandbox `none`) |
| 5 | **Daemon** | Channels, cron, webhooks, multi-agent | `fork`/`exec` of the cclaw binary itself, signals |

Layers 1 and 2 are the bare-minimum useful offering: an agent that can read
and write files, fetch from the network, run and author JavaScript tools, and
reconfigure itself — whether or not it has a shell.

Layers 2 and 4 differ in how policy can be enforced. **Mediation** is
enforcement inside cclaw, possible wherever cclaw's code is the actor.
**Sandboxing** (the axis in [trust.md](trust.md)) is enforcement
from outside, required wherever it is not. The shell needs a kernel sandbox because any
command can do anything. File access, HTTP and QuickJS do not, because every
file open and every connection is a line of cclaw's C.

## As built (2026-11-24, step 4b)

Each level of an agent's sandbox is kept by the strongest enforcer the
host has ([sandbox.md](sandbox.md)); what no enforcer can keep is
refused at dispatch. The capability layers a Linux host may have, each probed
by fork-and-try:

| Capability | Kernel | Where it is missing |
|---|---|---|
| user + mount namespaces | 3.8+, unprivileged | Docker's default profile, Ubuntu 23.10+ (AppArmor), hardened kernels, `max_user_namespaces=0` |
| Landlock | 5.13+ (ABI 1; 2 from 5.19, 3 from 6.2, 5 from 6.10, 6 from 6.12), built in and in the LSM list | older kernels; some vendor and embedded kernels |
| seccomp | 3.5+ (ARM 3.8+) | kernels built without it |
| connect() interception | 5.19+ (seccomp user notification with `WAIT_KILLABLE_RECV`, `pidfd_getfd`) | older kernels; Docker's default profile (`pidfd_getfd` needs `CAP_SYS_PTRACE`); i386 (`socketcall`) |

What each policy gets:

| Policy | With user namespaces | Without them, with Landlock + seccomp | With none of these |
|---|---|---|---|
| Paths, file tools and JS `fs.*` | Mount namespace: an ungranted path is absent | `confined`: the path check in cclaw's code, Landlock beneath it | `confined`: the path check; `private`: refused |
| Files, shell | Mount namespace | `confined`: Landlock (existence visible, no private `/tmp`/`/proc`) | refused |
| `cclaw.db` / `.cclaw_key` | Outside every mount set, masked if a bind would show them | In no Landlock rule; the path check refuses them by path and by inode | The path check |
| Host allowlist, `web_fetch` and JS `http_request` | Network namespace; the only route out is the broker's proxy | curl dials the proxy's unix socket itself (`NE_CODE`): the same `proxy_decide()`, metadata and private-address blocks, SNI check, narrowing and contacted-host log | same |
| Host allowlist, shell | Network namespace + `net_shim`; with interception every TCP `connect()` too, names through a DNS stub | `firewalled`, and `advisory`: with interception every TCP `connect()` goes through the proxy, no UDP (`firewalled`: also no host loopback, no unix socket outside the agent's directories, no `listen()`; `advisory`: those stay); without it `advisory` is the shim and the proxy variables, `firewalled` refused; `none`: seccomp, no sockets | `advisory` as left; `firewalled`/`none`: refused |

So, per shipped sandbox:

| Host | `standard` / `offline` | `basic-firewalled` | `basic` | `none` |
|---|---|---|---|---|
| user namespaces | every runner in the namespace | every runner in the namespace | every runner in the namespace | no boundary |
| Landlock + seccomp + interception (5.19+), no user namespaces | refused, naming `basic-firewalled` | every runner: Landlock files; shell egress forced by interception | every runner: Landlock files; shell egress intercepted, host services open | no boundary |
| Landlock + seccomp, no user namespaces | refused, naming `basic` | file tools and JS; shell refused | every runner: Landlock files; shell egress advisory | no boundary |
| none of these (Landlock without seccomp counts as none) | refused, naming `none` | file tools and JS; shell refused | file tools and JS; shell refused | no boundary |

Expected: AL2023 and Debian 12 (6.1) ABI 2 with namespaces and
interception; Ubuntu 24.04 (6.8) ABI 4, namespaces denied by AppArmor, so
`basic-firewalled` with Landlock and interception; Docker depends on its
profile (the default blocks `unshare` and `pidfd_getfd` and, in recent
versions, allows Landlock and a nested seccomp filter, so `basic` with
advisory egress; `--cap-add SYS_PTRACE` adds interception — check `cclaw
--doctor`).

`--doctor` `[layers]` prints, per agent, each runner's enforcers or refusal.

What is already in good shape:

- **The sandbox backend is cleanly isolated.** `src/sandbox.h` is the one
  interface (policy, planner, path check, child setup, backend hooks);
  `sandbox.c` holds the portable core, `sandbox_linux.c` +
  `sandbox_linux_notif.c` implement the Linux backend, and `sandbox_none.c`
  implements the no-op backend (no capabilities: `basic`'s file and js tools
  and `none` run). What remains Linux-specific outside it is
  `prctl(PR_SET_PDEATHSIG)` in `run_tool.c` and `channel.c`, and reading
  `/proc/self/exe`.
- **Old kernels.** Outside `sandbox_linux.c` the only post-3.x syscalls are
  `getrandom` and `close_range`, and both fall back.
- **One egress decision.** `proxy_decide()` in `proxy.c` is the single
  implementation ([egress-filter.md](egress-filter.md)); mediation reuses it
  over the same socket.

## Boundaries, by what the host offers

- **Host with user namespaces**: everything in [security.md](security.md) and
  [sandbox.md](sandbox.md) holds; `standard`, `offline` and `basic`
  run every runner in a namespaced child.
- **Host without them, with Landlock and seccomp** (Docker, Ubuntu's
  AppArmor restriction): `basic` keeps the shell's files with Landlock and file and JS
  policy in cclaw's code with Landlock beneath it; the shell's network is
  forced through the proxy by connect() interception on 5.19+ (where the
  host allows `pidfd_getfd`), else advisory.
- **Host with neither** (old or vendor kernels, Android): `basic` keeps file
  and JS policy in cclaw's code and refuses the shell, and `none` means what
  it says — the agent acts as the user running cclaw, on any file and any
  host, and agents are not isolated from each other. The device is the
  boundary.

A sandbox never slides from one to the other: a level the host cannot
keep is refused, not weakened.

## Work, in order

Done: the capability probe (`sandbox_caps`), `--doctor` `[layers]`,
sandbox as a backend (`SANDBOX=linux|none`), the startup warning naming a
sandbox the host can keep (with the backend's hint — on Linux whichever of
the AppArmor restriction, `unprivileged_userns_clone` or `max_user_namespaces`
is set against it), and mediation without a namespace (`basic`).

Done in 4b: Landlock for files `confined` (the shell, and a backstop under
the path check), seccomp for network `none`, and a network namespace without a
mount namespace. Step 5: connect() interception (`NE_NOTIF`, and transparent
in the namespace).

1. **Platform backends.** A build for a platform with its own sandbox
   (Android) starts from `sandbox_none.c`.

## Decided

- **No code is loaded into the host's programs.** The `LD_PRELOAD` shim that
  made the sandboxed shell's network transparent to proxy-unaware programs
  was the last host-libc dependency, and was removed in v0.6.1: layer 4 now
  needs layer 3 and nothing else from the host. The cost is that raw-socket
  programs have no network inside the sandbox; ssh goes through `net_shim`'s
  `connect` mode ([shell-networking.md](shell-networking.md)). On 5.19+
  connect() interception gives raw-socket programs their network back from
  outside the program, with no host code loaded into it.
